// ZeroCopyReceiver - ReceiverEngine.cpp
// ---------------------------------------------------------------------------
// UDP paket birlestirme, Discovery yanitlama ve D3D11VA zero-copy goruntu
// akis dongusu.
// ---------------------------------------------------------------------------
#include "receiver/ReceiverEngine.h"

#include "network/NetworkUDP.h"
#include "receiver/AudioPlayerWASAPI.h"
#include "receiver/D3D11Renderer.h"
#include "receiver/HardwareDecoder.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

namespace zcr {

namespace {

constexpr uint16_t kCap420 = 0x0001u;
constexpr uint16_t kCapHevc = 0x0004u;
constexpr uint16_t kCapH264 = 0x0008u;

struct PendingFrame {
    uint16_t total_packets = 0;
    uint16_t received_packets = 0;
    uint32_t flags = 0;
    uint32_t chunk_size = 0;
    uint64_t timestamp_us = 0;
    std::chrono::steady_clock::time_point first_seen;
    std::vector<std::vector<uint8_t>> parts;
    std::vector<uint8_t> present;
};

zcr_codec_t ToApiCodec(DecoderCodec codec) {
    switch (codec) {
        case DecoderCodec::H264: return ZCR_CODEC_H264;
        case DecoderCodec::Hevc: return ZCR_CODEC_HEVC;
        default: return ZCR_CODEC_AUTO;
    }
}

DecoderCodec ToDecoderCodec(zcr_codec_t codec) {
    switch (codec) {
        case ZCR_CODEC_H264: return DecoderCodec::H264;
        case ZCR_CODEC_HEVC: return DecoderCodec::Hevc;
        default: return DecoderCodec::Auto;
    }
}

} // namespace

ReceiverEngine::ReceiverEngine() {
    stats_.struct_size = sizeof(zcr_stats_t);
}

ReceiverEngine::~ReceiverEngine() {
    Stop();
}

void ReceiverEngine::SetError(zcr_result_t code, const std::string& message) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    stats_.last_result = static_cast<int32_t>(code);
    last_error_ = message;
}

zcr_result_t ReceiverEngine::Configure(const zcr_config_t& config) {
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
    if (running_.load(std::memory_order_acquire)) {
        SetError(ZCR_ERR_ALREADY_RUNNING, "Cannot reconfigure while receiver is running");
        return ZCR_ERR_ALREADY_RUNNING;
    }
    if (config.hwnd == nullptr || !IsWindow(reinterpret_cast<HWND>(config.hwnd))) {
        SetError(ZCR_ERR_INVALID_ARGUMENT, "Invalid HWND handle");
        return ZCR_ERR_INVALID_ARGUMENT;
    }
    config_ = config;
    if (config_.port == 0) {
        config_.port = static_cast<uint16_t>(ZCR_DEFAULT_PORT);
    }
    if (config_.name[0] == '\0') {
        char host[ZCR_MAX_PEER_NAME] = {};
        if (gethostname(host, static_cast<int>(sizeof(host) - 1)) == 0 && host[0] != '\0') {
            std::snprintf(config_.name, sizeof(config_.name), "%s", host);
        } else {
            std::snprintf(config_.name, sizeof(config_.name), "ZeroCopyReceiver");
        }
    }
    configured_ = true;
    return ZCR_OK;
}

zcr_result_t ReceiverEngine::Start() {
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
    if (running_.load(std::memory_order_acquire)) {
        return ZCR_ERR_ALREADY_RUNNING;
    }
    if (!configured_) {
        SetError(ZCR_ERR_NOT_INITIALIZED, "Receiver is not configured");
        return ZCR_ERR_NOT_INITIALIZED;
    }

    std::string wsa_err;
    if (!zcs::network::WinsockAcquire(&wsa_err)) {
        SetError(ZCR_ERR_NETWORK_FAILED, wsa_err);
        return ZCR_ERR_NETWORK_FAILED;
    }

    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        const int code = WSAGetLastError();
        zcs::network::WinsockRelease();
        SetError(ZCR_ERR_NETWORK_FAILED,
                 "UDP socket() failed (WSA error " + std::to_string(code) + ")");
        return ZCR_ERR_NETWORK_FAILED;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    int bcast = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST,
               reinterpret_cast<const char*>(&bcast), sizeof(bcast));
    int rcv_buf = 8 * 1024 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF,
               reinterpret_cast<const char*>(&rcv_buf), sizeof(rcv_buf));

    u_long non_blocking = 1;
    ioctlsocket(sock, FIONBIO, &non_blocking);

    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(config_.port);
    if (bind(sock, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) ==
        SOCKET_ERROR) {
        const int code = WSAGetLastError();
        closesocket(sock);
        zcs::network::WinsockRelease();
        SetError(ZCR_ERR_NETWORK_FAILED,
                 "UDP bind() on port " + std::to_string(config_.port) +
                     " failed (WSA error " + std::to_string(code) + ")");
        return ZCR_ERR_NETWORK_FAILED;
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        stats_ = zcr_stats_t{};
        stats_.struct_size = sizeof(zcr_stats_t);
        stats_.running = 1;
        stats_.codec = static_cast<uint32_t>(config_.codec);
        last_error_.clear();
    }

    stop_requested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);

#if defined(ZCR_HAVE_AUDIO)
    if (config_.enable_audio != 0) {
        try {
            audio_player_ = std::make_unique<AudioPlayerWASAPI>();
            if (!audio_player_->Start()) {
                audio_player_.reset();
            }
        } catch (...) {
            audio_player_.reset();
        }
    }
#endif

    try {
        worker_ = std::thread(&ReceiverEngine::WorkerLoop, this, static_cast<std::uintptr_t>(sock));
    } catch (...) {
        running_.store(false, std::memory_order_release);
#if defined(ZCR_HAVE_AUDIO)
        if (audio_player_) {
            audio_player_->Stop();
            audio_player_.reset();
        }
#endif
        closesocket(sock);
        zcs::network::WinsockRelease();
        SetError(ZCR_ERR_OUT_OF_MEMORY, "Failed to create receiver worker thread");
        return ZCR_ERR_OUT_OF_MEMORY;
    }
    return ZCR_OK;
}

zcr_result_t ReceiverEngine::Stop() {
    std::thread worker;
    {
        std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        if (!running_.load(std::memory_order_acquire) && !worker_.joinable()) {
            return ZCR_OK;
        }
        stop_requested_.store(true, std::memory_order_release);
        worker = std::move(worker_);
    }
    if (worker.joinable()) {
        worker.join();
    }
#if defined(ZCR_HAVE_AUDIO)
    if (audio_player_) {
        audio_player_->Stop();
    }
#endif
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        stats_.running = 0;
    }
    running_.store(false, std::memory_order_release);
    return ZCR_OK;
}

bool ReceiverEngine::IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
}

void ReceiverEngine::GetStats(zcr_stats_t* out_stats) const {
    if (out_stats == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(state_mutex_);
    *out_stats = stats_;
    out_stats->struct_size = sizeof(zcr_stats_t);
}

void ReceiverEngine::GetAudioStats(zcr_audio_stats_t* out_stats) const {
    if (out_stats == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
    *out_stats = zcr_audio_stats_t{};
    out_stats->struct_size = sizeof(zcr_audio_stats_t);
    out_stats->enabled = config_.enable_audio != 0 ? 1u : 0u;
#if defined(ZCR_HAVE_AUDIO)
    if (audio_player_) {
        const AudioPlayerStats stats = audio_player_->GetStats();
        out_stats->running = audio_player_->IsRunning() ? 1u : 0u;
        out_stats->packets_received = stats.packets_received;
        out_stats->packets_decoded = stats.packets_decoded;
        out_stats->samples_played = stats.samples_played;
        out_stats->packets_dropped = stats.packets_dropped;
        out_stats->decode_latency_ms = stats.decode_latency_ms;
    }
#endif
}

std::string ReceiverEngine::GetLastError() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return last_error_;
}

void ReceiverEngine::WorkerLoop(std::uintptr_t socket_handle) {
    const SOCKET sock = static_cast<SOCKET>(socket_handle);
    using clock = std::chrono::steady_clock;

    D3D11Renderer renderer;
    std::string err;
    if (!renderer.Initialize(reinterpret_cast<HWND>(config_.hwnd), config_.vsync != 0, &err)) {
        SetError(ZCR_ERR_RENDER_FAILED, err);
        closesocket(sock);
        zcs::network::WinsockRelease();
        running_.store(false, std::memory_order_release);
        return;
    }

    HardwareDecoder decoder;
    DecoderCodec desired_codec = ToDecoderCodec(config_.codec);
    bool decoder_warned = false;

    std::vector<uint8_t> recv_buf(65536);
    std::vector<uint8_t> frame_buf;
    std::map<uint32_t, PendingFrame> pending;

    bool have_last_frame_id = false;
    uint32_t last_frame_id = 0;
    bool waiting_for_idr = true; // Ilk karede temiz IDR ile basla

    auto stat_window_start = clock::now();
    uint64_t window_decoded = 0;
    uint64_t window_bytes = 0;
    double decode_ms_ema = 0.0;

    auto process_complete_frame = [&](uint32_t frame_id,
                                      uint32_t flags,
                                      const std::vector<uint8_t>& data) {
        bool is_key = (flags & zcs::network::kFrameFlagKeyframe) != 0 ||
                      (flags & zcs::network::kFrameFlagIdr) != 0;

        // Paket kaybi / sira atlamasi varsa sonraki IDR karesine kadar bekle
        if (have_last_frame_id && frame_id != last_frame_id + 1) {
            waiting_for_idr = true;
            std::lock_guard<std::mutex> lock(state_mutex_);
            ++stats_.frames_dropped;
        }
        last_frame_id = frame_id;
        have_last_frame_id = true;

        DecoderCodec detected = HardwareDecoder::DetectCodecFromAnnexB(data.data(), data.size());
        if (detected != DecoderCodec::Auto && desired_codec == DecoderCodec::Auto) {
            desired_codec = detected;
        }
        if (!is_key && HardwareDecoder::ContainsIdrNal(data.data(), data.size(), desired_codec)) {
            is_key = true;
        }

        if (is_key) {
            std::lock_guard<std::mutex> lock(state_mutex_);
            ++stats_.keyframes_received;
        }

        if (waiting_for_idr) {
            if (!is_key) {
                std::lock_guard<std::mutex> lock(state_mutex_);
                ++stats_.frames_dropped;
                return;
            }
            waiting_for_idr = false;
            if (decoder.IsInitialized()) {
                decoder.Flush();
            }
        }

        // Codec henuz belli degilse ilk SPS/PPS gelene kadar bekle
        if (!decoder.IsInitialized()) {
            const DecoderCodec init_codec = (desired_codec != DecoderCodec::Auto)
                                                ? desired_codec
                                                : DecoderCodec::H264;
            if (!decoder.Initialize(renderer.Device(), init_codec, &err)) {
                if (!decoder_warned) {
                    SetError(ZCR_ERR_DECODER_INIT_FAILED, err);
                    decoder_warned = true;
                }
                return;
            }
            std::lock_guard<std::mutex> lock(state_mutex_);
            stats_.codec = static_cast<uint32_t>(ToApiCodec(decoder.ActiveCodec()));
        }

        const auto t0 = clock::now();
        DecodedFrame decoded{};
        bool has_frame = false;
        if (!decoder.DecodeFrame(data.data(), data.size(), &decoded, &has_frame, &err)) {
            SetError(ZCR_ERR_DECODER_FAILED, err);
            waiting_for_idr = true;
            decoder.Flush();
            return;
        }
        if (!has_frame) {
            return;
        }

        const double decode_ms =
            std::chrono::duration<double, std::milli>(clock::now() - t0).count();
        decode_ms_ema = (decode_ms_ema <= 0.0) ? decode_ms : (decode_ms_ema * 0.8 + decode_ms * 0.2);

        bool rendered = false;
        if (decoded.texture != nullptr) {
            rendered = renderer.RenderTexture(
                decoded.texture, decoded.array_slice, decoded.width, decoded.height, &err);
        } else if (decoded.bgra_data != nullptr) {
            rendered = renderer.RenderBgraCpu(
                decoded.bgra_data, decoded.bgra_stride,
                decoded.width, decoded.height, &err);
        } else if (decoded.y_plane != nullptr && decoded.uv_plane != nullptr) {
            rendered = renderer.RenderNV12Cpu(
                decoded.y_plane, decoded.y_stride,
                decoded.uv_plane, decoded.uv_stride,
                decoded.width, decoded.height, &err);
        }
        if (!rendered) {
            SetError(ZCR_ERR_RENDER_FAILED, err);
        }

        ++window_decoded;
        std::lock_guard<std::mutex> lock(state_mutex_);
        ++stats_.frames_decoded;
        if (rendered) {
            ++stats_.frames_rendered;
        }
        stats_.width = decoded.width;
        stats_.height = decoded.height;
        stats_.decode_latency_ms = decode_ms_ema;
    };

    while (!stop_requested_.load(std::memory_order_acquire)) {
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(sock, &read_set);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 20 * 1000; // 20 ms tepki suresi

        const int ready = select(0, &read_set, nullptr, nullptr, &tv);
        if (ready > 0) {
            for (;;) {
                sockaddr_in from{};
                int from_len = sizeof(from);
                const int received = recvfrom(
                    sock, reinterpret_cast<char*>(recv_buf.data()),
                    static_cast<int>(recv_buf.size()), 0,
                    reinterpret_cast<sockaddr*>(&from), &from_len);
                if (received == SOCKET_ERROR) {
                    const int code = WSAGetLastError();
                    if (code != WSAEWOULDBLOCK && code != WSAECONNRESET) {
                        SetError(ZCR_ERR_NETWORK_FAILED,
                                 "recvfrom() failed (WSA error " + std::to_string(code) + ")");
                    }
                    break;
                }
                if (received < 4) {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    ++stats_.packets_invalid;
                    continue;
                }

                window_bytes += static_cast<uint64_t>(received);

                uint32_t magic = 0;
                std::memcpy(&magic, recv_buf.data(), sizeof(magic));

                // 1) Discovery istegi (76 bayt)
                if (magic == zcs::network::kDiscoveryMagic) {
                    if (config_.enable_discovery &&
                        received >= static_cast<int>(sizeof(zcs::network::DiscoveryMessage))) {
                        zcs::network::DiscoveryMessage msg{};
                        std::memcpy(&msg, recv_buf.data(), sizeof(msg));
                        if (msg.type == zcs::network::kDiscoveryTypeRequest) {
                            zcs::network::DiscoveryMessage reply{};
                            reply.magic = zcs::network::kDiscoveryMagic;
                            reply.type = zcs::network::kDiscoveryTypeReply;
                            reply.protocol_version = zcs::network::kDiscoveryProtocolVersion;
                            reply.flags = kCap420 | kCapH264 | kCapHevc;
                            reply.stream_port = config_.port;
                            reply.reserved = 0;
                            std::snprintf(reply.name, sizeof(reply.name), "%s", config_.name);

                            sendto(sock, reinterpret_cast<const char*>(&reply), sizeof(reply), 0,
                                   reinterpret_cast<const sockaddr*>(&from), from_len);
                            std::lock_guard<std::mutex> lock(state_mutex_);
                            ++stats_.discovery_requests;
                            ++stats_.discovery_replies;
                        }
                    }
                    continue;
                }

                // 2) Video paketi (24 bayt baslik + <= 1400 bayt yuk)
                if (magic != zcs::network::kPacketMagic ||
                    received < static_cast<int>(sizeof(zcs::network::PacketHeader))) {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    ++stats_.packets_invalid;
                    continue;
                }

                zcs::network::PacketHeader hdr{};
                std::memcpy(&hdr, recv_buf.data(), sizeof(hdr));
                const uint8_t* payload = recv_buf.data() + sizeof(hdr);
                const size_t payload_size = static_cast<size_t>(received) - sizeof(hdr);

                if (hdr.total_packets == 0 ||
                    hdr.packet_index >= hdr.total_packets ||
                    payload_size == 0 ||
                    payload_size > zcs::network::kMaxUdpPayload) {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    ++stats_.packets_invalid;
                    continue;
                }

                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    ++stats_.packets_received;
                }

                if ((hdr.flags & zcs::network::kFrameFlagAudio) != 0) {
#if defined(ZCR_HAVE_AUDIO)
                    if (hdr.total_packets == 1 && audio_player_) {
                        audio_player_->QueuePacket(payload, payload_size, hdr.timestamp_us,
                            (hdr.flags & zcs::network::kFrameFlagAudioAac) != 0);
                    } else {
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        ++stats_.packets_invalid;
                    }
#endif
                    continue;
                }

                auto& entry = pending[hdr.frame_id];
                if (entry.total_packets == 0) {
                    entry.total_packets = hdr.total_packets;
                    entry.flags = hdr.flags;
                    entry.timestamp_us = hdr.timestamp_us;
                    entry.first_seen = clock::now();
                    entry.parts.resize(hdr.total_packets);
                    entry.present.assign(hdr.total_packets, 0);
                } else if (entry.total_packets != hdr.total_packets) {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    ++stats_.packets_invalid;
                    continue;
                }

                if (!entry.present[hdr.packet_index]) {
                    entry.parts[hdr.packet_index].assign(payload, payload + payload_size);
                    entry.present[hdr.packet_index] = 1;
                    ++entry.received_packets;
                }

                if (entry.received_packets == entry.total_packets) {
                    frame_buf.clear();
                    for (uint16_t i = 0; i < entry.total_packets; ++i) {
                        frame_buf.insert(frame_buf.end(),
                                         entry.parts[i].begin(), entry.parts[i].end());
                    }
                    const uint32_t complete_id = hdr.frame_id;
                    const uint32_t complete_flags = entry.flags;
                    pending.erase(hdr.frame_id);

                    // Eski yarim kalan kareleri temizle (eksik paket -> IDR bekle)
                    auto it = pending.begin();
                    while (it != pending.end()) {
                        if (static_cast<int32_t>(it->first - complete_id) < 0) {
                            it = pending.erase(it);
                            waiting_for_idr = true;
                            std::lock_guard<std::mutex> lock(state_mutex_);
                            ++stats_.frames_dropped;
                        } else {
                            ++it;
                        }
                    }

                    {
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        ++stats_.frames_assembled;
                    }
                    process_complete_frame(complete_id, complete_flags, frame_buf);
                }
            }
        }

        // Zaman asimina ugrayan eksik kareleri temizle
        const auto now = clock::now();
        for (auto it = pending.begin(); it != pending.end();) {
            if (now - it->second.first_seen > std::chrono::milliseconds(200)) {
                it = pending.erase(it);
                waiting_for_idr = true;
                std::lock_guard<std::mutex> lock(state_mutex_);
                ++stats_.frames_dropped;
            } else {
                ++it;
            }
        }

        // 500 ms'de bir FPS / bant genisligi guncelle
        const double window_s = std::chrono::duration<double>(now - stat_window_start).count();
        if (window_s >= 0.5) {
            std::lock_guard<std::mutex> lock(state_mutex_);
            stats_.decode_fps = static_cast<double>(window_decoded) / window_s;
            stats_.recv_bandwidth_mbps = (static_cast<double>(window_bytes) * 8.0) / (window_s * 1e6);
            stat_window_start = now;
            window_decoded = 0;
            window_bytes = 0;
        }
    }

    decoder.Shutdown();
    renderer.Shutdown();
    closesocket(sock);
    zcs::network::WinsockRelease();
    running_.store(false, std::memory_order_release);
}

} // namespace zcr
