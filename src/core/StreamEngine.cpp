// ZeroCopyStream - StreamEngine.cpp
// ---------------------------------------------------------------------------
// Cekirdek motor uygulamasi: yakalama + kodlama + UDP gonderim dongusu,
// durum makinesi, istatistikler ve callback dagitimi.
// ---------------------------------------------------------------------------
#include "core/StreamEngine.h"

#include "capture/CaptureDXGI.h"

#if defined(ZCS_HAVE_FFMPEG)
#include "encoder/HardwareEncoder.h"
#endif
#if defined(ZCS_HAVE_AUDIO)
#include "audio/AudioCaptureWASAPI.h"
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <utility>
#include <wrl/client.h>

namespace zcs::core {

struct StreamEngine::PeerNotify {
    zcs_peer_callback_t callback = nullptr;
    void* user_data = nullptr;
};

namespace {

const char* ProfileName(zcs_profile_t profile) {
    switch (profile) {
        case ZCS_PROFILE_LOSSLESS_PC:
            return "LOSSLESS_PC";
        case ZCS_PROFILE_COMPAT_420:
            return "COMPAT_420";
        default:
            return "UNKNOWN";
    }
}

bool IsValidProfile(zcs_profile_t profile) {
    return profile == ZCS_PROFILE_LOSSLESS_PC || profile == ZCS_PROFILE_COMPAT_420;
}

// NUL sonlandiricisina kadar (en fazla max_length karakter) uzunluk.
size_t BoundedLength(const char* text, size_t max_length) {
    size_t length = 0;
    while (length < max_length && text[length] != '\0') {
        ++length;
    }
    return length;
}

// Kesif hata callback'inin motor yok edildikten sonra da guvenle calismasi
// icin kendi kendine yeterli bildirim blogu.
struct DiscoveryErrorNotify {
    zcs_error_callback_t callback = nullptr;
    void* user_data = nullptr;
};

} // namespace

// ===========================================================================
// Kurulum / yikim
// ===========================================================================

StreamEngine::StreamEngine(const zcs_config_t& config, const zcs_callbacks_t& callbacks)
    : callbacks_(callbacks), created_at_(std::chrono::steady_clock::now()), config_(config) {
#if defined(ZCS_HAVE_AUDIO)
    audio_capture_ = std::make_unique<zcs::audio::AudioCaptureWASAPI>();
#endif
    config_.target_address[ZCS_MAX_ADDRESS_LENGTH - 1] = '\0';
    if (config_.max_payload_size == 0 || config_.max_payload_size > ZCS_MAX_UDP_PAYLOAD) {
        config_.max_payload_size = ZCS_MAX_UDP_PAYLOAD;
    }
    if (config_.discovery_port == 0) {
        config_.discovery_port = static_cast<uint16_t>(ZCS_DEFAULT_PORT);
    }

    peer_notify_ = std::make_shared<PeerNotify>(
        PeerNotify{callbacks_.on_peer_discovered, callbacks_.user_data});
    std::weak_ptr<PeerNotify> weak_notify = peer_notify_;
    discovery_.SetPeerCallback([weak_notify](const zcs::network::DiscoveredPeer& peer) {
        const std::shared_ptr<PeerNotify> notify = weak_notify.lock();
        if (!notify || notify->callback == nullptr) {
            return;
        }
        zcs_peer_info_t info{};
        info.struct_size = static_cast<uint32_t>(sizeof(zcs_peer_info_t));
        info.capabilities = peer.capabilities;
        info.port = peer.port;
        info.protocol_version = peer.protocol_version;
        std::snprintf(info.name, sizeof(info.name), "%s", peer.name.c_str());
        std::snprintf(info.address, sizeof(info.address), "%s", peer.address.c_str());
        notify->callback(&info, notify->user_data);
    });

    EmitLog(ZCS_LOG_INFO,
            std::string("ZeroCopyStream engine initialized (profile=") + ProfileName(config_.profile) +
                ", monitor=" + std::to_string(config_.monitor_index) + ")");
    EmitState(ZCS_STATE_READY);
}

StreamEngine::~StreamEngine() {
    try {
        StopStream();
    } catch (...) {
    }
    try {
        discovery_.Stop();
    } catch (...) {
    }
}

// ===========================================================================
// Callback / hata yardimcilari
// ===========================================================================

zcs_result_t StreamEngine::Fail(zcs_result_t code, const std::string& message) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_error_ = message;
        last_result_ = code;
    }
    if (callbacks_.on_error != nullptr) {
        callbacks_.on_error(code, message.c_str(), callbacks_.user_data);
    }
    return code;
}

void StreamEngine::EmitLog(zcs_log_level_t level, const std::string& message) const {
    if (callbacks_.on_log != nullptr) {
        callbacks_.on_log(level, message.c_str(), callbacks_.user_data);
    }
}

void StreamEngine::EmitState(zcs_state_t new_state) {
    zcs_state_t old_state = ZCS_STATE_IDLE;
    zcs_state_callback_t callback = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        old_state = state_;
        if (old_state == new_state) {
            return;
        }
        state_ = new_state;
        callback = callbacks_.on_state_changed;
    }
    if (callback != nullptr) {
        callback(old_state, new_state, callbacks_.user_data);
    }
}

zcs_stats_t StreamEngine::SnapshotStats() const {
    zcs_stats_t stats{};
    stats.struct_size = static_cast<uint32_t>(sizeof(zcs_stats_t));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stats.state = static_cast<uint32_t>(state_);
        stats.last_result = static_cast<int32_t>(last_result_);
    }
    const auto now = std::chrono::steady_clock::now();
    stats.uptime_ms =
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now - created_at_).count());
    stats.frames_captured = frames_captured_.load(std::memory_order_relaxed);
    stats.frames_encoded = frames_encoded_.load(std::memory_order_relaxed);
    stats.frames_sent = frames_sent_.load(std::memory_order_relaxed);
    stats.frames_dropped = frames_dropped_.load(std::memory_order_relaxed);
    stats.packets_sent = packets_sent_.load(std::memory_order_relaxed);
    stats.bytes_sent = bytes_sent_.load(std::memory_order_relaxed);
    stats.keyframes_sent = keyframes_sent_.load(std::memory_order_relaxed);
    stats.capture_fps = capture_fps_.load(std::memory_order_relaxed);
    stats.encode_fps = encode_fps_.load(std::memory_order_relaxed);
    stats.encode_latency_ms = encode_latency_ms_.load(std::memory_order_relaxed);
    stats.send_bandwidth_mbps = send_bandwidth_mbps_.load(std::memory_order_relaxed);
    return stats;
}

zcs_result_t StreamEngine::GetAudioStats(zcs_audio_stats_t* out_stats) const {
    if (out_stats == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    *out_stats = zcs_audio_stats_t{};
    out_stats->struct_size = static_cast<uint32_t>(sizeof(zcs_audio_stats_t));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        out_stats->enabled = config_.enable_audio != 0 ? 1u : 0u;
    }
#if defined(ZCS_HAVE_AUDIO)
    if (audio_capture_) {
        const zcs::audio::AudioCaptureStats stats = audio_capture_->GetStats();
        out_stats->running = audio_capture_->IsRunning() ? 1u : 0u;
        out_stats->frames_encoded = stats.frames_encoded;
        out_stats->packets_sent = stats.packets_sent;
        out_stats->bytes_sent = stats.bytes_sent;
        out_stats->frames_dropped = stats.frames_dropped;
        out_stats->encode_latency_ms = stats.encode_latency_ms;
    }
#endif
    return ZCS_OK;
}

// ===========================================================================
// Encoder yardimcisi
// ===========================================================================

#if defined(ZCS_HAVE_FFMPEG)
bool StreamEngine::CreateEncoderLocked(const zcs_config_t& cfg, std::string* error_message) {
    if (!capture_) {
        if (error_message != nullptr) {
            *error_message = "capture is not initialized";
        }
        return false;
    }
    if (encoder_) {
        encoder_->Shutdown();
        encoder_.reset();
    }

    zcs::encode::EncoderConfig encoder_config;
    encoder_config.profile = cfg.profile == ZCS_PROFILE_LOSSLESS_PC ? zcs::encode::Profile::PcLossless
                                                                     : zcs::encode::Profile::TvCompatible;
    switch (cfg.codec) {
        case ZCS_CODEC_HEVC:
            encoder_config.codec = zcs::encode::Codec::Hevc;
            break;
        case ZCS_CODEC_H264:
            encoder_config.codec = zcs::encode::Codec::H264;
            break;
        default:
            encoder_config.codec = zcs::encode::Codec::Auto;
            break;
    }
    switch (cfg.encoder) {
        case ZCS_ENCODER_NVENC:
            encoder_config.backend = zcs::encode::Backend::Nvenc;
            break;
        case ZCS_ENCODER_AMF:
            encoder_config.backend = zcs::encode::Backend::Amf;
            break;
        case ZCS_ENCODER_QSV:
            encoder_config.backend = zcs::encode::Backend::Qsv;
            break;
        default:
            encoder_config.backend = zcs::encode::Backend::Auto;
            break;
    }
    // Hedef cozunurluk 0 ise monitorun dogal boyutu kullanilir; aksi halde
    // encoder havuzu/kodekci hedef boyutta acilir ve GPU VideoProcessorBlt
    // yakalanan dokuyu CPU'ya indirmeden hedefe olcekler.
    encoder_config.width = cfg.target_width != 0 ? cfg.target_width : capture_->Width();
    encoder_config.height = cfg.target_height != 0 ? cfg.target_height : capture_->Height();
    encoder_config.fps = cfg.fps;
    encoder_config.bitrate_kbps = cfg.bitrate_kbps;

    auto encoder = std::make_unique<zcs::encode::HardwareEncoder>();
    std::string detail;
    if (!encoder->Initialize(capture_->Device(), encoder_config, &detail)) {
        if (error_message != nullptr) {
            *error_message = detail.empty() ? std::string("hardware encoder could not be opened") : detail;
        }
        return false;
    }
    encoder_ = std::move(encoder);
    return true;
}
#endif

// ===========================================================================
// Akis yasam dongusu
// ===========================================================================

zcs_result_t StreamEngine::StartStream() {
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ == ZCS_STATE_STREAMING || state_ == ZCS_STATE_STOPPING) {
            return ZCS_ERR_ALREADY_RUNNING;
        }
    }

    zcs_config_t cfg;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cfg = config_;
    }

    if (cfg.target_address[0] == '\0') {
        return Fail(ZCS_ERR_NETWORK_FAILED,
                    "StartStream: target address is empty; call ZCS_SetTarget or start discovery first");
    }
    if (cfg.encoder == ZCS_ENCODER_SOFTWARE) {
        return Fail(ZCS_ERR_NOT_SUPPORTED,
                    "StartStream: software encoder is not supported; use AUTO/NVENC/AMF/QSV");
    }

#if !defined(ZCS_HAVE_FFMPEG)
    return Fail(ZCS_ERR_ENCODER_INIT_FAILED,
                "StartStream: hardware encoder module is not available (FFmpeg missing at build time)");
#else
    auto capture = std::make_unique<zcs::capture::CaptureDXGI>();
    std::string error;
    if (!capture->Initialize(static_cast<uint32_t>(cfg.monitor_index), cfg.include_cursor != 0, &error)) {
        return Fail(ZCS_ERR_CAPTURE_UNAVAILABLE, "StartStream: capture init failed: " + error);
    }
    capture_ = std::move(capture);

    if (!network_.Initialize(cfg.target_address, cfg.target_port, cfg.max_payload_size, &error)) {
        capture_.reset();
        return Fail(ZCS_ERR_NETWORK_FAILED, "StartStream: network init failed: " + error);
    }

    {
        std::lock_guard<std::mutex> lock(encode_mutex_);
        if (!CreateEncoderLocked(cfg, &error)) {
            network_.Shutdown();
            capture_.reset();
            return Fail(ZCS_ERR_ENCODER_INIT_FAILED, "StartStream: encoder init failed: " + error);
        }
    }

    std::string info_summary;
    std::string info_notes;
    {
        std::lock_guard<std::mutex> lock(encode_mutex_);
        if (encoder_) {
            const zcs::encode::EncoderInfo& info = encoder_->Info();
            info_summary = "encoder=" + info.encoder_name + " codec=" + info.codec + " profile=" +
                           info.profile + " " + std::to_string(info.width) + "x" +
                           std::to_string(info.height) + " fps=" + std::to_string(info.fps) +
                           " bitrate_kbps=" + std::to_string(info.bitrate_kbps);
            info_notes = info.notes;
        }
    }

    stop_requested_.store(false, std::memory_order_release);
    frames_captured_.store(0);
    frames_encoded_.store(0);
    frames_sent_.store(0);
    frames_dropped_.store(0);
    packets_sent_.store(0);
    bytes_sent_.store(0);
    keyframes_sent_.store(0);
    capture_fps_.store(0.0);
    encode_fps_.store(0.0);
    encode_latency_ms_.store(0.0);
    send_bandwidth_mbps_.store(0.0);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_error_.clear();
        last_result_ = ZCS_OK;
    }

    EmitState(ZCS_STATE_STREAMING);
    EmitLog(ZCS_LOG_INFO, "Stream started: " + info_summary + " target=" + cfg.target_address + ":" +
                              std::to_string(cfg.target_port));
    if (!info_notes.empty()) {
        EmitLog(ZCS_LOG_WARN, "Encoder note: " + info_notes);
    }

    try {
        thread_ = std::thread(&StreamEngine::LoopMain, this);
    } catch (...) {
        {
            std::lock_guard<std::mutex> lock(encode_mutex_);
            if (encoder_) {
                encoder_->Shutdown();
                encoder_.reset();
            }
        }
        network_.Shutdown();
        capture_.reset();
        EmitState(ZCS_STATE_READY);
        return Fail(ZCS_ERR_UNKNOWN, "StartStream: failed to create stream thread");
    }
#if defined(ZCS_HAVE_AUDIO)
    if (cfg.enable_audio != 0 && audio_capture_ &&
        !audio_capture_->Start(&network_, [this](const std::string& message) {
            EmitLog(ZCS_LOG_INFO, message);
        })) {
        EmitLog(ZCS_LOG_WARN, "Audio capture thread could not start; video stream remains active");
    }
#endif
    return ZCS_OK;
#endif
}

zcs_result_t StreamEngine::StopStream() {
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != ZCS_STATE_STREAMING && state_ != ZCS_STATE_STOPPING) {
            return ZCS_OK; // Akis yok / zaten durdurulmus: idempotent
        }
    }

    EmitState(ZCS_STATE_STOPPING);
    stop_requested_.store(true, std::memory_order_release);
    if (thread_.joinable()) {
        if (thread_.get_id() == std::this_thread::get_id()) {
            // Callback icinden cagrilmas sozlesme geregi yasak; yine de join
            // etmeye calisip kilitlenmemek icin detach et.
            thread_.detach();
        } else {
            thread_.join();
        }
    }

    {
        std::lock_guard<std::mutex> lock(encode_mutex_);
#if defined(ZCS_HAVE_FFMPEG)
        if (encoder_) {
            encoder_->Shutdown();
            encoder_.reset();
        }
#endif
    }
#if defined(ZCS_HAVE_AUDIO)
    if (audio_capture_) {
        audio_capture_->Stop();
    }
#endif
    network_.Shutdown();
    capture_.reset();

    capture_fps_.store(0.0);
    encode_fps_.store(0.0);
    encode_latency_ms_.store(0.0);
    send_bandwidth_mbps_.store(0.0);

    EmitLog(ZCS_LOG_INFO, "Stream stopped");
    EmitState(ZCS_STATE_READY);
    return ZCS_OK;
}

// ===========================================================================
// Calisma zamani denetimleri
// ===========================================================================

zcs_result_t StreamEngine::SetProfile(zcs_profile_t profile) {
    if (!IsValidProfile(profile)) {
        return Fail(ZCS_ERR_INVALID_ARGUMENT, "SetProfile: unknown profile value");
    }

    bool streaming = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        streaming = state_ == ZCS_STATE_STREAMING;
        if (!streaming) {
            config_.profile = profile;
        }
    }
    if (!streaming) {
        EmitLog(ZCS_LOG_INFO, std::string("Profile set to ") + ProfileName(profile));
        return ZCS_OK;
    }

#if !defined(ZCS_HAVE_FFMPEG)
    return Fail(ZCS_ERR_NOT_IMPLEMENTED, "SetProfile: encoder module was not built (FFmpeg missing)");
#else
    bool updated = false;
    std::string error;
    {
        std::lock_guard<std::mutex> lock(encode_mutex_);
        if (encoder_ && encoder_->IsInitialized()) {
            const zcs::encode::Profile target = profile == ZCS_PROFILE_LOSSLESS_PC
                                                    ? zcs::encode::Profile::PcLossless
                                                    : zcs::encode::Profile::TvCompatible;
            updated = encoder_->UpdateProfile(target, &error);
        } else {
            error = "encoder is not active";
        }
    }
    if (!updated) {
        return Fail(ZCS_ERR_ENCODER_FAILED, "SetProfile: " + error);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_.profile = profile;
    }
    EmitLog(ZCS_LOG_INFO, std::string("Profile switched live to ") + ProfileName(profile));
    return ZCS_OK;
#endif
}

zcs_result_t StreamEngine::SetTarget(const char* address, uint16_t port) {
    if (address == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    const size_t length = BoundedLength(address, ZCS_MAX_ADDRESS_LENGTH);
    if (length == 0) {
        return Fail(ZCS_ERR_INVALID_ARGUMENT, "SetTarget: address must not be empty");
    }
    if (length == ZCS_MAX_ADDRESS_LENGTH) {
        return Fail(ZCS_ERR_INVALID_ARGUMENT, "SetTarget: address is not NUL-terminated or is too long");
    }
    if (port == 0) {
        return Fail(ZCS_ERR_INVALID_ARGUMENT, "SetTarget: port must be in range 1..65535");
    }

    std::string error;
    if (!network_.SetTarget(address, port, &error)) {
        return Fail(ZCS_ERR_NETWORK_FAILED, "SetTarget: " + error);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::memcpy(config_.target_address, address, length + 1);
        config_.target_port = port;
    }
    EmitLog(ZCS_LOG_INFO, std::string("Target updated to ") + address + ":" + std::to_string(port));
    return ZCS_OK;
}

zcs_result_t StreamEngine::RequestKeyFrame() {
    zcs_state_t state = ZCS_STATE_IDLE;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state = state_;
    }
    if (state != ZCS_STATE_STREAMING) {
        return Fail(ZCS_ERR_NOT_RUNNING, "RequestKeyFrame: stream is not running");
    }

#if !defined(ZCS_HAVE_FFMPEG)
    return Fail(ZCS_ERR_NOT_IMPLEMENTED, "RequestKeyFrame: encoder module was not built (FFmpeg missing)");
#else
    bool accepted = false;
    {
        std::lock_guard<std::mutex> lock(encode_mutex_);
        accepted = encoder_ && encoder_->IsInitialized() && encoder_->ForceKeyFrame();
    }
    if (!accepted) {
        return Fail(ZCS_ERR_ENCODER_FAILED, "RequestKeyFrame: encoder is not active");
    }
    return ZCS_OK;
#endif
}

zcs_result_t StreamEngine::GetStats(zcs_stats_t* out_stats) const {
    if (out_stats == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    *out_stats = SnapshotStats();
    return ZCS_OK;
}

zcs_result_t StreamEngine::GetLastError(char* buffer, uint32_t buffer_size) const {
    if (buffer == nullptr || buffer_size == 0) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string& message = last_error_;
    if (message.size() + 1 > buffer_size) {
        const size_t copy_length = buffer_size - 1;
        if (copy_length > 0) {
            std::memcpy(buffer, message.data(), copy_length);
        }
        buffer[copy_length] = '\0';
        return ZCS_ERR_BUFFER_TOO_SMALL;
    }
    std::memcpy(buffer, message.data(), message.size());
    buffer[message.size()] = '\0';
    return ZCS_OK;
}

// ===========================================================================
// Kesif
// ===========================================================================

zcs_result_t StreamEngine::StartDiscovery() {
    if (discovery_.IsRunning()) {
        return ZCS_OK; // Idempotent
    }

    uint16_t port = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        port = config_.discovery_port;
    }

    auto notify = std::make_shared<DiscoveryErrorNotify>(
        DiscoveryErrorNotify{callbacks_.on_error, callbacks_.user_data});
    auto on_error = [notify](const std::string& message) {
        if (notify->callback != nullptr) {
            notify->callback(ZCS_ERR_NETWORK_FAILED, message.c_str(), notify->user_data);
        }
    };

    std::string error;
    if (!discovery_.Start(port, std::string(), 1000, std::move(on_error), &error)) {
        return Fail(ZCS_ERR_NETWORK_FAILED, "StartDiscovery: " + error);
    }
    EmitLog(ZCS_LOG_INFO, "Discovery started on UDP port " + std::to_string(port));
    return ZCS_OK;
}

zcs_result_t StreamEngine::StopDiscovery() {
    discovery_.Stop();
    return ZCS_OK; // Kesif calismiyorken de guvenli
}

std::vector<zcs::network::DiscoveredPeer> StreamEngine::GetDiscoveredPeers() const {
    return discovery_.GetPeers();
}

// ===========================================================================
// Cikis dongusu (stream thread'i)
// ===========================================================================

void StreamEngine::LoopMain() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    uint32_t fps = 60;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fps = config_.fps;
    }
    const auto frame_interval = fps > 0 ? std::chrono::microseconds(1000000 / fps) : std::chrono::microseconds(0);
    using clock = std::chrono::steady_clock;
    const auto stream_start = clock::now();
    auto next_slot = stream_start;

    uint32_t frame_id = 0;
#if defined(ZCS_HAVE_FFMPEG)
    int64_t pts = 0;
#endif
    Microsoft::WRL::ComPtr<ID3D11Texture2D> last_texture;
    int startup_idrs_sent = 0;
    auto next_startup_idr = stream_start;

    uint64_t prev_captured = 0;
    uint64_t prev_encoded = 0;
    uint64_t prev_bytes = 0;
    auto last_stats_time = clock::now();
    auto last_access_lost_log = last_stats_time - std::chrono::seconds(2);
    auto last_encode_error = last_stats_time - std::chrono::seconds(2);
    auto last_send_error = last_stats_time - std::chrono::seconds(2);
    auto last_capture_error = last_stats_time - std::chrono::seconds(2);
    auto last_reset_error = last_stats_time - std::chrono::seconds(2);
    auto last_reinit_error = last_stats_time - std::chrono::seconds(2);
    double encode_latency_ewma = 0.0;
    bool have_encode_latency = false;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        // FPS sinirlamasi: kare araligini bolerek bekle (durdurma istegine
        // hizli tepki icin 5 ms'lik dilimler).
        if (frame_interval.count() > 0) {
            const auto now = clock::now();
            if (now < next_slot) {
                auto remaining = next_slot - now;
                constexpr auto kSlice = std::chrono::milliseconds(5);
                while (remaining > kSlice && !stop_requested_.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(kSlice);
                    remaining = next_slot - clock::now();
                }
                if (remaining.count() > 0 && !stop_requested_.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(remaining);
                }
            }
        }
        if (stop_requested_.load(std::memory_order_acquire)) {
            break;
        }

        ID3D11Texture2D* texture = nullptr;
        zcs::capture::FrameMetadata metadata{};
        const zcs::capture::CaptureDXGI::AcquireStatus acquire =
            capture_->AcquireFrame(10, &texture, &metadata);

        auto encode_and_send = [&](ID3D11Texture2D* src_texture) {
            frames_captured_.fetch_add(1, std::memory_order_relaxed);
            const auto encode_start = clock::now();

            bool encode_ok = false;
            bool have_packet = false;
            bool send_ok = false;
            bool packet_keyframe = false;
            uint32_t sent_packets = 0;
            uint64_t sent_bytes = 0;
            std::string error_text;

            {
                std::lock_guard<std::mutex> lock(encode_mutex_);
#if defined(ZCS_HAVE_FFMPEG)
                if (encoder_ && encoder_->IsInitialized()) {
                    // Ilk 2 saniye boyunca her 0.5 saniyede bir zorla IDR gonder (aninda baslangic)
                    if (startup_idrs_sent < 4 && encode_start >= next_startup_idr) {
                        encoder_->ForceKeyFrame();
                        ++startup_idrs_sent;
                        next_startup_idr = encode_start + std::chrono::milliseconds(500);
                    }
                    const uint64_t timestamp_us = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(encode_start - stream_start)
                            .count());
                    zcs::encode::EncodedPacket packet;
                    encode_ok = encoder_->EncodeTexture(src_texture, pts, &packet, &error_text);
                    if (encode_ok) {
                        ++pts;
                        if (packet.size > 0 && packet.data != nullptr) {
                            have_packet = true;
                            packet_keyframe = packet.keyframe;
                            uint32_t flags = 0;
                            if (packet.keyframe) {
                                flags |= zcs::network::kFrameFlagKeyframe;
                            }
                            if (packet.idr) {
                                flags |= zcs::network::kFrameFlagIdr;
                            }
                            zcs::network::SendSummary summary{};
                            send_ok = network_.SendFrame(packet.data, packet.size, frame_id, timestamp_us,
                                                         flags, &summary, &error_text);
                            sent_packets = summary.packets;
                            sent_bytes = summary.bytes;
                        }
                    } else if (error_text.empty()) {
                        error_text = encoder_->LastError();
                    }
                } else {
                    error_text = "encoder is not active";
                }
#else
                error_text = "encoder module is not available (FFmpeg missing at build time)";
#endif
            }

            const auto encode_end = clock::now();
            if (encode_ok) {
                frames_encoded_.fetch_add(1, std::memory_order_relaxed);
                const double latency_ms =
                    std::chrono::duration<double, std::milli>(encode_end - encode_start).count();
                if (have_encode_latency) {
                    encode_latency_ewma = encode_latency_ewma * 0.9 + latency_ms * 0.1;
                } else {
                    encode_latency_ewma = latency_ms;
                    have_encode_latency = true;
                }

                if (have_packet) {
                    if (send_ok) {
                        frames_sent_.fetch_add(1, std::memory_order_relaxed);
                        if (packet_keyframe) {
                            keyframes_sent_.fetch_add(1, std::memory_order_relaxed);
                        }
                        packets_sent_.fetch_add(sent_packets, std::memory_order_relaxed);
                        bytes_sent_.fetch_add(sent_bytes, std::memory_order_relaxed);
                        ++frame_id;
                        if (frame_interval.count() > 0) {
                            next_slot = encode_end + frame_interval;
                        }
                    } else {
                        frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                        if (encode_end - last_send_error >= std::chrono::seconds(1)) {
                            last_send_error = encode_end;
                            Fail(ZCS_ERR_NETWORK_FAILED, "Send failed: " + error_text);
                        }
                    }
                }
            } else {
                frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                if (encode_end - last_encode_error >= std::chrono::seconds(1)) {
                    last_encode_error = encode_end;
                    Fail(ZCS_ERR_ENCODER_FAILED, "Encode failed: " + error_text);
                }
            }
        };

        if (acquire == zcs::capture::CaptureDXGI::AcquireStatus::Ok) {
            // Son gecerli dokuyu GPU icinde sakla (Timeout durumunda sabit 60 FPS pompalamak icin)
            D3D11_TEXTURE2D_DESC td{};
            texture->GetDesc(&td);
            bool need_alloc = !last_texture;
            if (!need_alloc) {
                D3D11_TEXTURE2D_DESC ld{};
                last_texture->GetDesc(&ld);
                if (ld.Width != td.Width || ld.Height != td.Height || ld.Format != td.Format) {
                    need_alloc = true;
                }
            }
            if (need_alloc) {
                ID3D11Texture2D* owned = nullptr;
                if (capture_->CopyToOwnedTexture(texture, &owned, nullptr) && owned != nullptr) {
                    last_texture.Attach(owned);
                }
            } else {
                capture_->CopyTexture(texture, last_texture.Get(), nullptr);
            }

            encode_and_send(texture);
            capture_->ReleaseFrame();
        } else if (acquire == zcs::capture::CaptureDXGI::AcquireStatus::Timeout) {
            // Sabit FPS: ekran degismemis olsa bile son dokuyu hedef FPS hizinda pompala
            if (last_texture) {
                encode_and_send(last_texture.Get());
            }
        } else if (acquire == zcs::capture::CaptureDXGI::AcquireStatus::AccessLost) {
            last_texture.Reset();
            frames_dropped_.fetch_add(1, std::memory_order_relaxed);
            const auto now = clock::now();
            if (now - last_access_lost_log >= std::chrono::seconds(1)) {
                last_access_lost_log = now;
                EmitLog(ZCS_LOG_WARN, "Capture access lost; resetting desktop duplication");
            }

            zcs_config_t cfg_snapshot;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                cfg_snapshot = config_;
            }

            std::string reset_error;
            if (capture_->Reset(&reset_error)) {
                bool rebuilt = false;
                std::string encoder_error;
                {
                    std::lock_guard<std::mutex> lock(encode_mutex_);
#if defined(ZCS_HAVE_FFMPEG)
                    rebuilt = CreateEncoderLocked(cfg_snapshot, &encoder_error);
#else
                    encoder_error = "encoder module is not available (FFmpeg missing at build time)";
#endif
                }
                if (rebuilt) {
                    EmitLog(ZCS_LOG_INFO, "Capture reset after access loss; encoder recreated");
                } else {
                    const auto t = clock::now();
                    if (t - last_reinit_error >= std::chrono::seconds(1)) {
                        last_reinit_error = t;
                        Fail(ZCS_ERR_ENCODER_INIT_FAILED,
                             "Encoder reinit after capture reset failed: " + encoder_error);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
            } else {
                const auto t = clock::now();
                if (t - last_reset_error >= std::chrono::seconds(1)) {
                    last_reset_error = t;
                    Fail(ZCS_ERR_CAPTURE_ACCESS_LOST, "Capture reset failed: " + reset_error);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
        } else if (acquire == zcs::capture::CaptureDXGI::AcquireStatus::Error) {
            const auto now = clock::now();
            if (now - last_capture_error >= std::chrono::seconds(1)) {
                last_capture_error = now;
                Fail(ZCS_ERR_CAPTURE_UNAVAILABLE, "Capture error: " + capture_->LastError());
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        // Timeout: yeni kare yok; asagidaki periyodik istatistik adimina gecilir.

        const auto stats_now = clock::now();
        const auto stats_elapsed = stats_now - last_stats_time;
        if (stats_elapsed >= std::chrono::seconds(1)) {
            const double seconds = std::chrono::duration<double>(stats_elapsed).count();
            const uint64_t captured = frames_captured_.load(std::memory_order_relaxed);
            const uint64_t encoded = frames_encoded_.load(std::memory_order_relaxed);
            const uint64_t bytes = bytes_sent_.load(std::memory_order_relaxed);
            capture_fps_.store(static_cast<double>(captured - prev_captured) / seconds);
            encode_fps_.store(static_cast<double>(encoded - prev_encoded) / seconds);
            send_bandwidth_mbps_.store(static_cast<double>(bytes - prev_bytes) * 8.0 / seconds / 1e6);
            encode_latency_ms_.store(encode_latency_ewma);
            prev_captured = captured;
            prev_encoded = encoded;
            prev_bytes = bytes;
            last_stats_time = stats_now;

            if (callbacks_.on_stats != nullptr) {
                const zcs_stats_t snapshot = SnapshotStats();
                callbacks_.on_stats(&snapshot, callbacks_.user_data);
            }
        }
    }

    // Dongu sonu: encoder kuyrugunda kalan paketleri (varsa) bosalt.
#if defined(ZCS_HAVE_FFMPEG)
    {
        std::lock_guard<std::mutex> lock(encode_mutex_);
        if (encoder_ && encoder_->IsInitialized()) {
            for (int guard = 0; guard < 64; ++guard) {
                zcs::encode::EncodedPacket packet;
                std::string drain_error;
                if (!encoder_->Drain(&packet, &drain_error)) {
                    break;
                }
                if (packet.size == 0 || packet.data == nullptr) {
                    break;
                }
                uint32_t flags = 0;
                if (packet.keyframe) {
                    flags |= zcs::network::kFrameFlagKeyframe;
                }
                if (packet.idr) {
                    flags |= zcs::network::kFrameFlagIdr;
                }
                const uint64_t timestamp_us = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - stream_start).count());
                zcs::network::SendSummary summary{};
                std::string send_error;
                if (!network_.SendFrame(packet.data, packet.size, frame_id, timestamp_us, flags, &summary,
                                        &send_error)) {
                    break;
                }
                frames_sent_.fetch_add(1, std::memory_order_relaxed);
                if (packet.keyframe) {
                    keyframes_sent_.fetch_add(1, std::memory_order_relaxed);
                }
                packets_sent_.fetch_add(summary.packets, std::memory_order_relaxed);
                bytes_sent_.fetch_add(summary.bytes, std::memory_order_relaxed);
                ++frame_id;
            }
        }
    }
#endif
}

} // namespace zcs::core
