// ZeroCopyReceiver - ReceiverEngine.h
// ---------------------------------------------------------------------------
// UDP paket birlestirme + Discovery yanitlayici + HardwareDecoder +
// D3D11Renderer orkestrasyon motoru.
// ---------------------------------------------------------------------------
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include "receiver_api.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace zcr {

class AudioPlayerWASAPI;

class ReceiverEngine final {
public:
    ReceiverEngine();
    ~ReceiverEngine();

    ReceiverEngine(const ReceiverEngine&) = delete;
    ReceiverEngine& operator=(const ReceiverEngine&) = delete;

    zcr_result_t Configure(const zcr_config_t& config);
    zcr_result_t Start();
    zcr_result_t Stop();

    bool IsRunning() const noexcept;
    void GetStats(zcr_stats_t* out_stats) const;
    void GetAudioStats(zcr_audio_stats_t* out_stats) const;
    std::string GetLastError() const;

private:
    void SetError(zcr_result_t code, const std::string& message);
    void WorkerLoop(std::uintptr_t socket_handle);

    mutable std::mutex lifecycle_mutex_;
    mutable std::mutex state_mutex_;

    zcr_config_t config_{};
    bool configured_ = false;
#if defined(ZCR_HAVE_AUDIO)
    std::unique_ptr<AudioPlayerWASAPI> audio_player_;
#endif

    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> running_{false};
    std::thread worker_;

    zcr_stats_t stats_{};
    std::string last_error_;
};

} // namespace zcr
