// ZeroCopyStream - StreamEngine.h
// ---------------------------------------------------------------------------
// Cekirdek motor: CaptureDXGI -> HardwareEncoder -> NetworkUDP hattini ve
// kesif servisini yoneten sinif. stream_api.cpp (C-ABI) bu sinifa ince bir
// sarmalayici olarak baglanir.
//
// Kilit duzeni (olu kilitlemeden kacinmak icin):
//   lifecycle_mutex_ -> encode_mutex_ -> mutex_
//   - callbacks_ olusturulduktan sonra degismez; kilit gerektirmez.
//   - Callback'ler (log/error/state/stats/peer) HICBIR motor kilidi
//     tutulmadan cagrilir; callback icinden diger API'ler guvenle cagrilabilir
//     (DestroyEngine ve StopStream haric).
// ---------------------------------------------------------------------------
#pragma once

#include "stream_api.h"

#include "network/NetworkUDP.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct ID3D11Texture2D;

namespace zcs::capture {
class CaptureDXGI;
}

namespace zcs::encode {
class HardwareEncoder;
}

namespace zcs::audio {
class AudioCaptureWASAPI;
}

namespace zcs::core {

class StreamEngine final {
public:
    StreamEngine(const zcs_config_t& config, const zcs_callbacks_t& callbacks);
    ~StreamEngine();

    StreamEngine(const StreamEngine&) = delete;
    StreamEngine& operator=(const StreamEngine&) = delete;

    zcs_result_t StartStream();
    zcs_result_t StopStream();
    zcs_result_t SetProfile(zcs_profile_t profile);
    zcs_result_t SetTarget(const char* address, uint16_t port);
    zcs_result_t RequestKeyFrame();
    zcs_result_t GetStats(zcs_stats_t* out_stats) const;
    zcs_result_t GetAudioStats(zcs_audio_stats_t* out_stats) const;
    zcs_result_t GetLastError(char* buffer, uint32_t buffer_size) const;
    zcs_result_t StartDiscovery();
    zcs_result_t StopDiscovery();
    std::vector<zcs::network::DiscoveredPeer> GetDiscoveredPeers() const;

private:
    struct PeerNotify;

    zcs_result_t Fail(zcs_result_t code, const std::string& message);
    void EmitLog(zcs_log_level_t level, const std::string& message) const;
    void EmitState(zcs_state_t new_state);
    zcs_stats_t SnapshotStats() const;
    void LoopMain();

#if defined(ZCS_HAVE_FFMPEG)
    // encode_mutex_ TUTULURKEN cagrilmalidir. capture_ hazir olmalidir.
    bool CreateEncoderLocked(const zcs_config_t& cfg, std::string* error_message);
#endif

    // Olusturulduktan sonra degismez.
    const zcs_callbacks_t callbacks_;
    const std::chrono::steady_clock::time_point created_at_;

    mutable std::mutex mutex_;          // config_, state_, last_error_, last_result_
    zcs_config_t config_{};
    zcs_state_t state_ = ZCS_STATE_IDLE;
    std::string last_error_;
    zcs_result_t last_result_ = ZCS_OK;

    std::mutex lifecycle_mutex_;        // StartStream / StopStream
    std::mutex encode_mutex_;           // encoder_ (+ encoder uzerinden ag gonderimi)

    std::unique_ptr<zcs::capture::CaptureDXGI> capture_;
#if defined(ZCS_HAVE_FFMPEG)
    std::unique_ptr<zcs::encode::HardwareEncoder> encoder_;
#endif

    zcs::network::NetworkUDP network_;
    zcs::network::DiscoveryService discovery_;
    std::shared_ptr<PeerNotify> peer_notify_;
#if defined(ZCS_HAVE_AUDIO)
    std::unique_ptr<zcs::audio::AudioCaptureWASAPI> audio_capture_;
#endif

    std::thread thread_;
    std::atomic<bool> stop_requested_{false};

    // Cikis thread'i tarafindan guncellenen sayaclar (kilit gerekmez).
    std::atomic<uint64_t> frames_captured_{0};
    std::atomic<uint64_t> frames_encoded_{0};
    std::atomic<uint64_t> frames_sent_{0};
    std::atomic<uint64_t> frames_dropped_{0};
    std::atomic<uint64_t> packets_sent_{0};
    std::atomic<uint64_t> bytes_sent_{0};
    std::atomic<uint64_t> keyframes_sent_{0};
    std::atomic<double> capture_fps_{0.0};
    std::atomic<double> encode_fps_{0.0};
    std::atomic<double> encode_latency_ms_{0.0};
    std::atomic<double> send_bandwidth_mbps_{0.0};
};

} // namespace zcs::core
