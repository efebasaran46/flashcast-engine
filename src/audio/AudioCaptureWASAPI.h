#pragma once

#include "network/NetworkUDP.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

namespace zcs::audio {

struct AudioCaptureStats {
    uint64_t frames_encoded = 0;
    uint64_t packets_sent = 0;
    uint64_t bytes_sent = 0;
    uint64_t frames_dropped = 0;
    double encode_latency_ms = 0.0;
};

class AudioCaptureWASAPI final {
public:
    using LogCallback = std::function<void(const std::string&)>;

    AudioCaptureWASAPI() = default;
    ~AudioCaptureWASAPI();

    AudioCaptureWASAPI(const AudioCaptureWASAPI&) = delete;
    AudioCaptureWASAPI& operator=(const AudioCaptureWASAPI&) = delete;

    bool Start(zcs::network::NetworkUDP* network, LogCallback log_callback);
    void Stop();
    bool IsRunning() const noexcept;
    AudioCaptureStats GetStats() const noexcept;

private:
    void Loop(zcs::network::NetworkUDP* network, LogCallback log_callback);

    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> frames_encoded_{0};
    std::atomic<uint64_t> packets_sent_{0};
    std::atomic<uint64_t> bytes_sent_{0};
    std::atomic<uint64_t> frames_dropped_{0};
    std::atomic<double> encode_latency_ms_{0.0};
    std::thread thread_;
};

} // namespace zcs::audio
