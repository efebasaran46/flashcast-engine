#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace zcr {

struct AudioPlayerStats {
    uint64_t packets_received = 0;
    uint64_t packets_decoded = 0;
    uint64_t samples_played = 0;
    uint64_t packets_dropped = 0;
    double decode_latency_ms = 0.0;
};

class AudioPlayerWASAPI final {
public:
    AudioPlayerWASAPI() = default;
    ~AudioPlayerWASAPI();

    AudioPlayerWASAPI(const AudioPlayerWASAPI&) = delete;
    AudioPlayerWASAPI& operator=(const AudioPlayerWASAPI&) = delete;

    bool Start();
    void QueuePacket(const uint8_t* data, size_t size, uint64_t timestamp_us, bool aac_codec);
    void Stop();
    bool IsRunning() const noexcept;
    AudioPlayerStats GetStats() const noexcept;

private:
    struct QueuedPacket {
        std::vector<uint8_t> data;
        uint64_t timestamp_us = 0;
        bool aac_codec = false;
    };

    void Loop();

    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> packets_received_{0};
    std::atomic<uint64_t> packets_decoded_{0};
    std::atomic<uint64_t> samples_played_{0};
    std::atomic<uint64_t> packets_dropped_{0};
    std::atomic<double> decode_latency_ms_{0.0};
    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<QueuedPacket> queue_;
    std::thread thread_;
};

} // namespace zcr
