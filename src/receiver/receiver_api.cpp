// ZeroCopyReceiver - receiver_api.cpp
// ---------------------------------------------------------------------------
// receiver_api.h icindeki C-ABI fonksiyonlarinin ince sarmalayici uygulamasi.
// ---------------------------------------------------------------------------
#include "receiver_api.h"

#include "receiver/ReceiverEngine.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

struct zcr_receiver {
    std::unique_ptr<zcr::ReceiverEngine> core;
};

namespace {

std::mutex& DefaultMutex() {
    static std::mutex m;
    return m;
}

std::unique_ptr<zcr::ReceiverEngine>& DefaultEngine() {
    static std::unique_ptr<zcr::ReceiverEngine> engine;
    return engine;
}

zcr_result_t CopyErrorString(const std::string& msg, char* buffer, uint32_t buffer_size) {
    if (buffer == nullptr || buffer_size == 0) {
        return ZCR_ERR_INVALID_ARGUMENT;
    }
    if (msg.size() + 1 > buffer_size) {
        std::memcpy(buffer, msg.data(), buffer_size - 1);
        buffer[buffer_size - 1] = '\0';
        return ZCR_ERR_BUFFER_TOO_SMALL;
    }
    std::memcpy(buffer, msg.c_str(), msg.size() + 1);
    return ZCR_OK;
}

} // namespace

extern "C" {

ZCR_API uint32_t ZCR_CALL ZCR_GetApiVersion(void) {
    return ZCR_ABI_VERSION;
}

ZCR_API const char* ZCR_CALL ZCR_GetVersionString(void) {
    return "0.1.0";
}

ZCR_API zcr_result_t ZCR_CALL ZCR_InitDefaultConfig(zcr_config_t* config) {
    if (config == nullptr) {
        return ZCR_ERR_INVALID_ARGUMENT;
    }
    std::memset(config, 0, sizeof(*config));
    config->struct_size = sizeof(zcr_config_t);
    config->abi_version = ZCR_ABI_VERSION;
    config->port = static_cast<uint16_t>(ZCR_DEFAULT_PORT);
    config->enable_discovery = 1;
    config->codec = ZCR_CODEC_AUTO;
    config->vsync = 0; // Sifir gecikme (V-Sync kapali)
    config->enable_audio = 1;
    std::snprintf(config->name, sizeof(config->name), "ZeroCopyReceiver");
    return ZCR_OK;
}

ZCR_API zcr_result_t ZCR_CALL ZCR_StartReceiver(void* hwnd, uint16_t port) {
    if (hwnd == nullptr) {
        return ZCR_ERR_INVALID_ARGUMENT;
    }
    zcr_config_t cfg{};
    ZCR_InitDefaultConfig(&cfg);
    cfg.hwnd = hwnd;
    cfg.port = (port != 0) ? port : static_cast<uint16_t>(ZCR_DEFAULT_PORT);

    std::lock_guard<std::mutex> lock(DefaultMutex());
    auto& engine = DefaultEngine();
    if (!engine) {
        try {
            engine = std::make_unique<zcr::ReceiverEngine>();
        } catch (...) {
            return ZCR_ERR_OUT_OF_MEMORY;
        }
    }
    if (engine->IsRunning()) {
        engine->Stop();
    }
    zcr_result_t res = engine->Configure(cfg);
    if (res != ZCR_OK) {
        return res;
    }
    return engine->Start();
}

ZCR_API zcr_result_t ZCR_CALL ZCR_StopReceiver(void) {
    std::lock_guard<std::mutex> lock(DefaultMutex());
    auto& engine = DefaultEngine();
    if (!engine) {
        return ZCR_OK;
    }
    return engine->Stop();
}

ZCR_API zcr_result_t ZCR_CALL ZCR_GetReceiverStats(zcr_stats_t* stats) {
    if (stats == nullptr) {
        return ZCR_ERR_INVALID_ARGUMENT;
    }
    std::lock_guard<std::mutex> lock(DefaultMutex());
    auto& engine = DefaultEngine();
    if (!engine) {
        std::memset(stats, 0, sizeof(*stats));
        stats->struct_size = sizeof(zcr_stats_t);
        return ZCR_ERR_NOT_INITIALIZED;
    }
    engine->GetStats(stats);
    return ZCR_OK;
}

ZCR_API zcr_result_t ZCR_CALL ZCR_GetReceiverLastError(char* buffer, uint32_t buffer_size) {
    std::lock_guard<std::mutex> lock(DefaultMutex());
    auto& engine = DefaultEngine();
    if (!engine) {
        return CopyErrorString("", buffer, buffer_size);
    }
    return CopyErrorString(engine->GetLastError(), buffer, buffer_size);
}

ZCR_API zcr_result_t ZCR_CALL ZCR_CreateReceiver(const zcr_config_t* config,
                                                 zcr_receiver_t* out_receiver) {
    if (config == nullptr || out_receiver == nullptr) {
        return ZCR_ERR_INVALID_ARGUMENT;
    }
    *out_receiver = nullptr;
    if (config->struct_size < sizeof(zcr_config_t) || config->abi_version != ZCR_ABI_VERSION) {
        return ZCR_ERR_INVALID_ARGUMENT;
    }

    try {
        auto wrapper = std::make_unique<zcr_receiver>();
        wrapper->core = std::make_unique<zcr::ReceiverEngine>();
        zcr_result_t res = wrapper->core->Configure(*config);
        if (res != ZCR_OK) {
            return res;
        }
        *out_receiver = wrapper.release();
        return ZCR_OK;
    } catch (...) {
        return ZCR_ERR_OUT_OF_MEMORY;
    }
}

ZCR_API zcr_result_t ZCR_CALL ZCR_Start(zcr_receiver_t receiver) {
    if (receiver == nullptr || !receiver->core) {
        return ZCR_ERR_INVALID_ARGUMENT;
    }
    return receiver->core->Start();
}

ZCR_API zcr_result_t ZCR_CALL ZCR_Stop(zcr_receiver_t receiver) {
    if (receiver == nullptr || !receiver->core) {
        return ZCR_ERR_INVALID_ARGUMENT;
    }
    return receiver->core->Stop();
}

ZCR_API zcr_result_t ZCR_CALL ZCR_GetStats(zcr_receiver_t receiver, zcr_stats_t* stats) {
    if (receiver == nullptr || !receiver->core || stats == nullptr) {
        return ZCR_ERR_INVALID_ARGUMENT;
    }
    receiver->core->GetStats(stats);
    return ZCR_OK;
}

ZCR_API zcr_result_t ZCR_CALL ZCR_GetAudioStats(zcr_receiver_t receiver,
                                                zcr_audio_stats_t* stats) {
    if (receiver == nullptr || !receiver->core || stats == nullptr) {
        return ZCR_ERR_INVALID_ARGUMENT;
    }
    receiver->core->GetAudioStats(stats);
    return ZCR_OK;
}

ZCR_API zcr_result_t ZCR_CALL ZCR_GetLastError(zcr_receiver_t receiver,
                                               char* buffer,
                                               uint32_t buffer_size) {
    if (receiver == nullptr || !receiver->core) {
        return ZCR_ERR_INVALID_ARGUMENT;
    }
    return CopyErrorString(receiver->core->GetLastError(), buffer, buffer_size);
}

ZCR_API void ZCR_CALL ZCR_DestroyReceiver(zcr_receiver_t receiver) {
    if (receiver != nullptr) {
        if (receiver->core) {
            receiver->core->Stop();
        }
        delete receiver;
    }
}

} // extern "C"
