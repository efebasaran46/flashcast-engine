// ZeroCopyStream - test_encoder.cpp
// ---------------------------------------------------------------------------
// HardwareEncoder modulu icin canli DXGI testi:
//   - Masaustunden gercek kareler yakalar (CaptureDXGI),
//   - GPU uzerinde (CPU'ya inmeden) encoder'a besler,
//   - Paket boyutlarini, PTS sirasini, anahtar kare/IDR ve SPS/PPS varligini
//     bagimsiz NAL taramasiyla dogrular.
// Varsayilan: 10 kare TvCompatible CBR + zorlanmis IDR, calisma aninda
// UpdateBitrate, ardindan PcLossless profiline gecis ve 10 kare kayipsiz.
// ---------------------------------------------------------------------------
#include "capture/CaptureDXGI.h"
#include "encoder/HardwareEncoder.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using zcs::capture::CaptureDXGI;
using zcs::encode::Backend;
using zcs::encode::Codec;
using zcs::encode::EncodedPacket;
using zcs::encode::EncoderConfig;
using zcs::encode::EncoderInfo;
using zcs::encode::HardwareEncoder;
using zcs::encode::Profile;

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& message) {
    if (!condition) {
        ++g_failures;
        std::printf("  [FAIL] %s\n", message.c_str());
    }
}

struct NalCounts {
    int total = 0;
    int idr = 0;
    int vps = 0;
    int sps = 0;
    int pps = 0;
};

NalCounts CountNals(const uint8_t* data, size_t size, bool hevc) {
    NalCounts counts;
    for (size_t i = 0; i + 3 <= size; ++i) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            const size_t nal_pos = i + 3;
            if (nal_pos < size) {
                const uint8_t header = data[nal_pos];
                ++counts.total;
                if (!hevc) {
                    const int type = header & 0x1F;
                    if (type == 5) {
                        ++counts.idr;
                    } else if (type == 7) {
                        ++counts.sps;
                    } else if (type == 8) {
                        ++counts.pps;
                    }
                } else {
                    const int type = (header >> 1) & 0x3F;
                    if (type == 19 || type == 20) {
                        ++counts.idr;
                    } else if (type == 32) {
                        ++counts.vps;
                    } else if (type == 33) {
                        ++counts.sps;
                    } else if (type == 34) {
                        ++counts.pps;
                    }
                }
            }
            i = nal_pos;
        }
    }
    return counts;
}

struct PacketRecord {
    int64_t pts = 0;
    size_t size = 0;
    bool keyframe = false;
    bool idr = false;
    bool has_headers = false;
    NalCounts nal;
};

bool Contains(const std::vector<size_t>& values, size_t value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

// Masaustunden taze kare ceker; statik ekranda son kareyi tekrar kullanir.
struct FrameSource {
    explicit FrameSource(CaptureDXGI& cap) : capture(cap) {}

    CaptureDXGI& capture;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cached;
    uint64_t fresh_frames = 0;
    uint64_t reused_frames = 0;

    bool Next(ID3D11Texture2D** out_texture, std::string* error) {
        for (int attempt = 0; attempt < 12; ++attempt) {
            ID3D11Texture2D* texture = nullptr;
            zcs::capture::FrameMetadata metadata{};
            const auto status = capture.AcquireFrame(150, &texture, &metadata);
            if (status == CaptureDXGI::AcquireStatus::Ok) {
                Microsoft::WRL::ComPtr<ID3D11Texture2D> owned;
                if (!capture.CopyToOwnedTexture(texture, owned.GetAddressOf(), error)) {
                    capture.ReleaseFrame();
                    return false;
                }
                capture.ReleaseFrame();
                cached = owned;
                ++fresh_frames;
                *out_texture = cached.Get();
                return true;
            }
            if (status == CaptureDXGI::AcquireStatus::AccessLost) {
                if (!capture.Reset(error)) {
                    return false;
                }
                cached.Reset();
                continue;
            }
            if (status == CaptureDXGI::AcquireStatus::Error) {
                *error = "capture error: " + capture.LastError();
                return false;
            }
            if (cached) {
                break; // Zaman asimi + onbellekte kare var
            }
        }
        if (cached) {
            ++reused_frames;
            *out_texture = cached.Get();
            return true;
        }
        *error = "no desktop frame available";
        return false;
    }
};

void PrintPacket(const char* label, long long frame_no, const EncodedPacket& pkt, bool hevc) {
    const NalCounts nal = CountNals(pkt.data, pkt.size, hevc);
    std::printf(
        "[%s] frame %2lld pts=%lld size=%7zu key=%d idr=%d hdr=%d "
        "nal(total=%d idr=%d vps=%d sps=%d pps=%d)\n",
        label, frame_no, static_cast<long long>(pkt.pts), pkt.size, pkt.keyframe ? 1 : 0,
        pkt.idr ? 1 : 0, pkt.has_headers ? 1 : 0, nal.total, nal.idr, nal.vps, nal.sps, nal.pps);
}

// Bir senaryoyu calistirir, paketleri toplar ve sozlesmeyi dogrular.
void RunScenario(HardwareEncoder& encoder, FrameSource& source, size_t frame_count,
                 const std::vector<size_t>& forced_indices, bool expect_first_keyframe,
                 const char* label) {
    const bool hevc = encoder.CodecName() == "hevc";
    std::vector<PacketRecord> packets;
    const int failures_before = g_failures;

    for (size_t i = 0; i < frame_count; ++i) {
        if (Contains(forced_indices, i) && !encoder.ForceKeyFrame()) {
            Check(false, std::string(label) + ": ForceKeyFrame returned false");
            break;
        }
        ID3D11Texture2D* texture = nullptr;
        std::string error;
        if (!source.Next(&texture, &error)) {
            Check(false, std::string(label) + ": frame capture failed: " + error);
            break;
        }
        EncodedPacket pkt;
        if (!encoder.EncodeTexture(texture, static_cast<int64_t>(i), &pkt, &error)) {
            Check(false, std::string(label) + ": EncodeTexture failed at frame " +
                             std::to_string(i) + ": " + error);
            break;
        }
        if (pkt.size > 0) {
            PrintPacket(label, static_cast<long long>(i), pkt, hevc);
            PacketRecord record;
            record.pts = pkt.pts;
            record.size = pkt.size;
            record.keyframe = pkt.keyframe;
            record.idr = pkt.idr;
            record.has_headers = pkt.has_headers;
            record.nal = CountNals(pkt.data, pkt.size, hevc);
            packets.push_back(record);
        } else {
            std::printf("[%s] frame %2zu: no packet yet (delayed)\n", label, i);
        }
    }

    // Drain: encoder tamponunda kalan paketler (varsa)
    for (;;) {
        EncodedPacket pkt;
        std::string error;
        if (!encoder.Drain(&pkt, &error)) {
            Check(false, std::string(label) + ": Drain failed: " + error);
            break;
        }
        if (pkt.size == 0) {
            break;
        }
        PrintPacket(label, static_cast<long long>(packets.size()), pkt, hevc);
        PacketRecord record;
        record.pts = pkt.pts;
        record.size = pkt.size;
        record.keyframe = pkt.keyframe;
        record.idr = pkt.idr;
        record.has_headers = pkt.has_headers;
        record.nal = CountNals(pkt.data, pkt.size, hevc);
        packets.push_back(record);
    }

    Check(packets.size() == frame_count,
          std::string(label) + ": packet count " + std::to_string(packets.size()) +
              " != frame count " + std::to_string(frame_count));

    size_t total_bytes = 0;
    size_t key_count = 0;
    size_t min_size = packets.empty() ? 0 : packets.front().size;
    size_t max_size = min_size;
    for (size_t i = 0; i < packets.size(); ++i) {
        const PacketRecord& r = packets[i];
        const bool expected_key = (i == 0 && expect_first_keyframe) || Contains(forced_indices, i);
        const std::string where = std::string(label) + " frame " + std::to_string(i);
        Check(r.size > 0, where + ": packet size > 0");
        Check(r.pts == static_cast<int64_t>(i),
              where + ": pts " + std::to_string(r.pts) + " != " + std::to_string(i));
        Check(r.keyframe == expected_key, where + ": keyframe flag");
        Check(r.idr == expected_key, where + ": idr flag");
        Check(r.has_headers == expected_key, where + ": has_sps_pps flag");
        if (expected_key) {
            ++key_count;
            Check(r.nal.idr >= 1, where + ": independent scan found IDR NAL");
            Check(r.nal.sps >= 1 && r.nal.pps >= 1, where + ": SPS and PPS present");
            Check(!hevc || r.nal.vps >= 1, where + ": HEVC VPS present");
        } else {
            Check(r.nal.idr == 0, where + ": P frame has no IDR NAL");
            Check(r.nal.sps == 0 && r.nal.pps == 0 && r.nal.vps == 0,
                  where + ": P frame has no SPS/PPS/VPS");
        }
        total_bytes += r.size;
        min_size = std::min(min_size, r.size);
        max_size = std::max(max_size, r.size);
    }
    if (!packets.empty()) {
        std::printf("[%s] summary: packets=%zu keys=%zu total_bytes=%zu min=%zu max=%zu "
                    "avg=%.0f %s\n",
                    label, packets.size(), key_count, total_bytes, min_size, max_size,
                    static_cast<double>(total_bytes) / static_cast<double>(packets.size()),
                    g_failures == failures_before ? "OK" : "FAILED");
    }
}

void PrintInfo(const char* tag, const HardwareEncoder& encoder) {
    const EncoderInfo& info = encoder.Info();
    std::printf("[%s] encoder=%s backend=%s codec=%s profile=%s %ux%u@%u gop=%u "
                "bitrate=%u kbps lossless=%d lossless444=%d\n",
                tag, info.encoder_name.c_str(), info.backend.c_str(), info.codec.c_str(),
                info.profile.c_str(), info.width, info.height, info.fps, info.gop_size,
                info.bitrate_kbps, info.lossless_mode ? 1 : 0, info.lossless_444 ? 1 : 0);
    std::printf("[%s] input=%s\n", tag, info.input_format.c_str());
    if (!info.notes.empty()) {
        std::printf("[%s] notes=%s\n", tag, info.notes.c_str());
    }
}

Backend ParseBackend(const std::string& text) {
    if (text == "nvenc") {
        return Backend::Nvenc;
    }
    if (text == "amf") {
        return Backend::Amf;
    }
    if (text == "qsv") {
        return Backend::Qsv;
    }
    return Backend::Auto;
}

Codec ParseCodec(const std::string& text) {
    if (text == "h264") {
        return Codec::H264;
    }
    if (text == "hevc") {
        return Codec::Hevc;
    }
    return Codec::Auto;
}

void PrintUsage() {
    std::printf("Usage: test_encoder [--frames N] [--fps N] [--kbps N] [--gop N]\n"
                "                    [--profile tv|lossless|both] [--codec h264|hevc]\n"
                "                    [--backend auto|nvenc|amf|qsv]\n");
}

} // namespace

int main(int argc, char** argv) {
    size_t frames = 10;
    uint32_t fps = 60;
    uint32_t kbps = 0;
    uint32_t gop = 0;
    std::string profile_arg = "both";
    std::string codec_arg = "h264";
    std::string backend_arg = "auto";

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool has_value = (i + 1) < argc;
        if (arg == "--help" || arg == "-h") {
            PrintUsage();
            return 0;
        }
        if (!has_value) {
            std::printf("missing value for %s\n", arg.c_str());
            PrintUsage();
            return 2;
        }
        const std::string value = argv[++i];
        if (arg == "--frames") {
            frames = static_cast<size_t>(std::strtoul(value.c_str(), nullptr, 10));
        } else if (arg == "--fps") {
            fps = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
        } else if (arg == "--kbps") {
            kbps = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
        } else if (arg == "--gop") {
            gop = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
        } else if (arg == "--profile") {
            profile_arg = value;
        } else if (arg == "--codec") {
            codec_arg = value;
        } else if (arg == "--backend") {
            backend_arg = value;
        } else {
            std::printf("unknown argument: %s\n", arg.c_str());
            PrintUsage();
            return 2;
        }
    }
    if (frames == 0) {
        frames = 1;
    }
    if (profile_arg != "tv" && profile_arg != "lossless" && profile_arg != "both") {
        std::printf("invalid --profile value: %s\n", profile_arg.c_str());
        return 2;
    }
    if (codec_arg != "h264" && codec_arg != "hevc") {
        std::printf("invalid --codec value: %s\n", codec_arg.c_str());
        return 2;
    }
    if (backend_arg != "auto" && backend_arg != "nvenc" && backend_arg != "amf" &&
        backend_arg != "qsv") {
        std::printf("invalid --backend value: %s\n", backend_arg.c_str());
        return 2;
    }

    std::printf("ZeroCopyStream encoder test (frames=%zu fps=%u kbps=%u gop=%u profile=%s "
                "codec=%s backend=%s)\n",
                frames, fps, kbps, gop, profile_arg.c_str(), codec_arg.c_str(),
                backend_arg.c_str());

    std::string error;
    const std::vector<zcs::capture::MonitorInfo> monitors = zcs::capture::EnumerateMonitors(&error);
    if (monitors.empty()) {
        std::printf("no monitors found: %s\n", error.c_str());
        return 2;
    }
    {
        const zcs::capture::MonitorInfo& m = monitors[0];
        std::printf("monitor[0]: %s %dx%d%s (total monitors=%zu)\n", m.device_name,
                    m.right - m.left, m.bottom - m.top, m.primary ? " primary" : "",
                    monitors.size());
    }

    CaptureDXGI capture;
    if (!capture.Initialize(0, true, &error)) {
        std::printf("capture init failed: %s\n", error.c_str());
        return 2;
    }
    std::printf("capture: %ux%u format=%d\n", capture.Width(), capture.Height(),
                static_cast<int>(capture.Format()));

    EncoderConfig config;
    config.width = capture.Width();
    config.height = capture.Height();
    config.fps = fps;
    config.bitrate_kbps = kbps;
    config.gop_size = gop;
    config.codec = ParseCodec(codec_arg);
    config.backend = ParseBackend(backend_arg);

    HardwareEncoder encoder;
    FrameSource source(capture);
    const std::vector<size_t> forced = {frames / 2};

    if (profile_arg != "lossless") {
        EncoderConfig tv = config;
        tv.profile = Profile::TvCompatible;
        if (!encoder.Initialize(capture.Device(), tv, &error)) {
            std::printf("[tv] Initialize FAILED: %s\n", error.c_str());
            return 1;
        }
        PrintInfo("tv", encoder);
        RunScenario(encoder, source, frames, forced, true, "tv");

        if (profile_arg == "both") {
            const uint32_t new_kbps = kbps == 0 ? 30000u : std::max(1000u, kbps / 2);
            if (!encoder.UpdateBitrate(new_kbps, &error)) {
                Check(false, "UpdateBitrate failed: " + error);
            } else {
                std::printf("[tv-bitrate] bitrate updated to %u kbps\n", encoder.BitrateKbps());
                Check(encoder.BitrateKbps() == new_kbps,
                      "BitrateKbps() reflects updated bitrate");
                Check(encoder.Info().bitrate_kbps == new_kbps,
                      "Info().bitrate_kbps reflects updated bitrate");
                RunScenario(encoder, source, 3, {}, true, "tv-bitrate");
            }

            if (!encoder.UpdateProfile(Profile::PcLossless, &error)) {
                Check(false, "UpdateProfile(PcLossless) failed: " + error);
            } else {
                PrintInfo("lossless", encoder);
                Check(encoder.Info().profile == "LOSSLESS_PC",
                      "profile is LOSSLESS_PC after live switch");
                Check(encoder.Info().lossless_mode, "lossless_mode active after live switch");
                RunScenario(encoder, source, frames, forced, true, "lossless");
            }
        }
    } else {
        EncoderConfig lossless = config;
        lossless.profile = Profile::PcLossless;
        if (!encoder.Initialize(capture.Device(), lossless, &error)) {
            std::printf("[lossless] Initialize FAILED: %s\n", error.c_str());
            return 1;
        }
        PrintInfo("lossless", encoder);
        RunScenario(encoder, source, frames, forced, true, "lossless");
    }

    std::printf("capture frames: fresh=%llu reused=%llu\n",
                static_cast<unsigned long long>(source.fresh_frames),
                static_cast<unsigned long long>(source.reused_frames));

    encoder.Shutdown();
    if (g_failures == 0) {
        std::printf("RESULT: PASS\n");
        return 0;
    }
    std::printf("RESULT: FAIL (%d checks failed)\n", g_failures);
    return 1;
}
