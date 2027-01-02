// ZeroCopyStream - stream_api.cpp
// ---------------------------------------------------------------------------
// stream_api.h'de tanimlanan C-ABI fonksiyonlarinin uygulamasi.
//
// Bu dosya "yapistirici" katmandir: dis dunyaya yalnizca saf C tipleri ve
// fonksiyon pointer'lari acilir; C++ istisnalari asla C sinirindan disari
// sizmaz. Tum akis mantigi zcs::core::StreamEngine sinifindadir.
// ---------------------------------------------------------------------------
#include "stream_api.h"

#include "capture/CaptureDXGI.h"
#include "core/StreamEngine.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

// Opaque tutakagin gercek tanimi (stream_api.h'de sadece on bildirimi var).
struct zcs_engine {
    std::unique_ptr<zcs::core::StreamEngine> core;
};

namespace {

// ---------------------------------------------------------------------------
// Dogrulama yardimcilari (ZCS_InitEngine giris dogrulamasi)
// ---------------------------------------------------------------------------

bool IsValidProfile(zcs_profile_t profile) {
    return profile == ZCS_PROFILE_LOSSLESS_PC || profile == ZCS_PROFILE_COMPAT_420;
}

bool IsValidCodec(zcs_codec_t codec) {
    return codec == ZCS_CODEC_AUTO || codec == ZCS_CODEC_H264 || codec == ZCS_CODEC_HEVC;
}

bool IsValidEncoder(zcs_encoder_t encoder) {
    return encoder == ZCS_ENCODER_AUTO || encoder == ZCS_ENCODER_NVENC ||
           encoder == ZCS_ENCODER_AMF || encoder == ZCS_ENCODER_QSV ||
           encoder == ZCS_ENCODER_SOFTWARE;
}

// NUL sonlandiricisina kadar (en fazla max_length karakter) uzunluk dondurur.
// max_length'e ulastiysa dizi NUL ile sonlanmamis demektir.
size_t BoundedLength(const char* text, size_t max_length) {
    size_t length = 0;
    while (length < max_length && text[length] != '\0') {
        ++length;
    }
    return length;
}

bool ValidateConfig(const zcs_config_t& config, std::string* error) {
    if (config.abi_version != ZCS_ABI_VERSION) {
        *error = "config.abi_version does not match ZCS_ABI_VERSION (" +
                 std::to_string(ZCS_ABI_VERSION) + ")";
        return false;
    }
    if (config.struct_size < sizeof(zcs_config_t)) {
        *error = "config.struct_size is smaller than sizeof(zcs_config_t); "
                 "initialize it with ZCS_InitDefaultConfig()";
        return false;
    }
    if (!IsValidProfile(config.profile)) {
        *error = "config.profile is not a valid zcs_profile_t value";
        return false;
    }
    if (!IsValidCodec(config.codec)) {
        *error = "config.codec is not a valid zcs_codec_t value";
        return false;
    }
    if (!IsValidEncoder(config.encoder)) {
        *error = "config.encoder is not a valid zcs_encoder_t value";
        return false;
    }
    if (config.monitor_index < 0) {
        *error = "config.monitor_index must be >= 0";
        return false;
    }
    if (config.target_port == 0) {
        *error = "config.target_port must be in range 1..65535";
        return false;
    }
    if (config.fps > 1000) {
        *error = "config.fps must be 0 (uncapped) or <= 1000";
        return false;
    }
    if (config.bitrate_kbps > 1000000) {
        *error = "config.bitrate_kbps is unreasonably large";
        return false;
    }
    if (config.max_payload_size > ZCS_MAX_UDP_PAYLOAD) {
        *error = "config.max_payload_size must not exceed ZCS_MAX_UDP_PAYLOAD (" +
                 std::to_string(ZCS_MAX_UDP_PAYLOAD) + " bytes)";
        return false;
    }
    if (BoundedLength(config.target_address, ZCS_MAX_ADDRESS_LENGTH) ==
        ZCS_MAX_ADDRESS_LENGTH) {
        *error = "config.target_address is not NUL-terminated";
        return false;
    }
    if ((config.target_width & 1u) != 0 || (config.target_height & 1u) != 0) {
        *error = "config.target_width/target_height must be 0 or even (4:2:0 subsampling)";
        return false;
    }
    if (config.target_width > 16384 || config.target_height > 16384) {
        *error = "config.target_width/target_height exceed 16384 pixels";
        return false;
    }
    return true;
}

bool ValidateCallbacks(const zcs_callbacks_t& callbacks, std::string* error) {
    // struct_size == 0: cagiran alani doldurmamis olabilir; hosgorulu davran.
    if (callbacks.struct_size != 0 && callbacks.struct_size < sizeof(zcs_callbacks_t)) {
        *error = "callbacks.struct_size is smaller than sizeof(zcs_callbacks_t)";
        return false;
    }
    return true;
}

} // namespace

// ===========================================================================
// C-ABI uygulamalari
// ===========================================================================

ZCS_API uint32_t ZCS_CALL ZCS_GetApiVersion(void) {
    return ZCS_ABI_VERSION;
}

ZCS_API const char* ZCS_CALL ZCS_GetVersionString(void) {
    static const char kVersion[] = "0.1.0";
    return kVersion;
}

ZCS_API zcs_result_t ZCS_CALL ZCS_InitDefaultConfig(zcs_config_t* config) {
    if (config == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    std::memset(config, 0, sizeof(*config));
    config->struct_size = static_cast<uint32_t>(sizeof(zcs_config_t));
    config->abi_version = ZCS_ABI_VERSION;

    config->profile = ZCS_PROFILE_LOSSLESS_PC;
    config->codec = ZCS_CODEC_AUTO;
    config->encoder = ZCS_ENCODER_AUTO;

    config->monitor_index = 0;
    config->include_cursor = 1;

    config->target_address[0] = '\0';
    config->target_port = static_cast<uint16_t>(ZCS_DEFAULT_PORT);
    config->discovery_port = 0; // 0: ZCS_DEFAULT_PORT

    config->fps = 60;
    config->bitrate_kbps = 0; // 0: profile gore otomatik
    config->max_payload_size = ZCS_MAX_UDP_PAYLOAD;

    config->enable_discovery = 1;
    config->enable_audio = 1;
    config->target_width = 0;  // 0: monitorun dogal cozunurlugu
    config->target_height = 0;
    return ZCS_OK;
}

ZCS_API zcs_result_t ZCS_CALL ZCS_EnumerateMonitors(zcs_monitor_info_t* monitors,
                                                    uint32_t capacity,
                                                    uint32_t* count) {
    if (count == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    *count = 0;
    if (monitors == nullptr && capacity != 0) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }

    try {
        std::string error;
        const std::vector<zcs::capture::MonitorInfo> list =
            zcs::capture::EnumerateMonitors(&error);
        const uint32_t needed = static_cast<uint32_t>(list.size());
        *count = needed;

        if (monitors == nullptr || capacity == 0) {
            return ZCS_OK; // Yalnizca boyut sorgusu
        }

        const uint32_t copy_count = needed < capacity ? needed : capacity;
        for (uint32_t i = 0; i < copy_count; ++i) {
            const zcs::capture::MonitorInfo& src = list[i];
            zcs_monitor_info_t& dst = monitors[i];
            std::memset(&dst, 0, sizeof(dst));
            dst.struct_size = static_cast<uint32_t>(sizeof(zcs_monitor_info_t));
            dst.index = static_cast<int32_t>(src.index);
            dst.adapter_index = static_cast<int32_t>(src.adapter_index);
            dst.left = src.left;
            dst.top = src.top;
            dst.right = src.right;
            dst.bottom = src.bottom;
            dst.width = static_cast<uint32_t>(src.right - src.left);
            dst.height = static_cast<uint32_t>(src.bottom - src.top);
            dst.is_primary = src.primary ? 1u : 0u;
            std::snprintf(dst.device_name, sizeof(dst.device_name), "%s", src.device_name);
        }
        return needed > capacity ? ZCS_ERR_BUFFER_TOO_SMALL : ZCS_OK;
    } catch (...) {
        return ZCS_ERR_UNKNOWN;
    }
}

ZCS_API zcs_result_t ZCS_CALL ZCS_InitEngine(const zcs_config_t* config,
                                             const zcs_callbacks_t* callbacks,
                                             zcs_engine_t* out_engine) {
    if (out_engine == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    *out_engine = nullptr;

    try {
        if (config == nullptr) {
            return ZCS_ERR_INVALID_ARGUMENT;
        }

        std::string error;
        if (!ValidateConfig(*config, &error)) {
            return ZCS_ERR_INVALID_ARGUMENT;
        }
        if (callbacks != nullptr && !ValidateCallbacks(*callbacks, &error)) {
            return ZCS_ERR_INVALID_ARGUMENT;
        }

        zcs_callbacks_t effective_callbacks{};
        if (callbacks != nullptr) {
            effective_callbacks = *callbacks;
        }

        auto engine = std::make_unique<zcs_engine>();
        engine->core = std::make_unique<zcs::core::StreamEngine>(*config, effective_callbacks);
        *out_engine = engine.release();
        return ZCS_OK;
    } catch (const std::bad_alloc&) {
        return ZCS_ERR_OUT_OF_MEMORY;
    } catch (...) {
        return ZCS_ERR_UNKNOWN;
    }
}

ZCS_API void ZCS_CALL ZCS_DestroyEngine(zcs_engine_t engine) {
    if (engine == nullptr) {
        return;
    }
    try {
        delete engine;
    } catch (...) {
        // C sinirindan istisna sizmamali.
    }
}

ZCS_API zcs_result_t ZCS_CALL ZCS_StartStream(zcs_engine_t engine) {
    if (engine == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    try {
        return engine->core->StartStream();
    } catch (...) {
        return ZCS_ERR_UNKNOWN;
    }
}

ZCS_API zcs_result_t ZCS_CALL ZCS_StopStream(zcs_engine_t engine) {
    if (engine == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    try {
        return engine->core->StopStream();
    } catch (...) {
        return ZCS_ERR_UNKNOWN;
    }
}

ZCS_API zcs_result_t ZCS_CALL ZCS_SetProfile(zcs_engine_t engine, zcs_profile_t profile) {
    if (engine == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    try {
        return engine->core->SetProfile(profile);
    } catch (...) {
        return ZCS_ERR_UNKNOWN;
    }
}

ZCS_API zcs_result_t ZCS_CALL ZCS_SetTarget(zcs_engine_t engine,
                                            const char* address,
                                            uint16_t port) {
    if (engine == nullptr || address == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    try {
        return engine->core->SetTarget(address, port);
    } catch (...) {
        return ZCS_ERR_UNKNOWN;
    }
}

ZCS_API zcs_result_t ZCS_CALL ZCS_RequestKeyFrame(zcs_engine_t engine) {
    if (engine == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    try {
        return engine->core->RequestKeyFrame();
    } catch (...) {
        return ZCS_ERR_UNKNOWN;
    }
}

ZCS_API zcs_result_t ZCS_CALL ZCS_GetStats(zcs_engine_t engine, zcs_stats_t* stats) {
    if (engine == nullptr || stats == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    try {
        return engine->core->GetStats(stats);
    } catch (...) {
        return ZCS_ERR_UNKNOWN;
    }
}

ZCS_API zcs_result_t ZCS_CALL ZCS_GetAudioStats(zcs_engine_t engine,
                                                zcs_audio_stats_t* stats) {
    if (engine == nullptr || !engine->core || stats == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    try {
        return engine->core->GetAudioStats(stats);
    } catch (...) {
        return ZCS_ERR_UNKNOWN;
    }
}

ZCS_API zcs_result_t ZCS_CALL ZCS_GetLastError(zcs_engine_t engine,
                                               char* buffer,
                                               uint32_t buffer_size) {
    if (engine == nullptr || buffer == nullptr || buffer_size == 0) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    try {
        return engine->core->GetLastError(buffer, buffer_size);
    } catch (...) {
        return ZCS_ERR_UNKNOWN;
    }
}

ZCS_API zcs_result_t ZCS_CALL ZCS_StartDiscovery(zcs_engine_t engine) {
    if (engine == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    try {
        return engine->core->StartDiscovery();
    } catch (...) {
        return ZCS_ERR_UNKNOWN;
    }
}

ZCS_API zcs_result_t ZCS_CALL ZCS_StopDiscovery(zcs_engine_t engine) {
    if (engine == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    try {
        return engine->core->StopDiscovery();
    } catch (...) {
        return ZCS_ERR_UNKNOWN;
    }
}

ZCS_API zcs_result_t ZCS_CALL ZCS_GetDiscoveredPeers(zcs_engine_t engine,
                                                     zcs_peer_info_t** out_peers,
                                                     uint32_t* out_count) {
    if (engine == nullptr || out_peers == nullptr || out_count == nullptr) {
        return ZCS_ERR_INVALID_ARGUMENT;
    }
    *out_peers = nullptr;
    *out_count = 0;
    try {
        const std::vector<zcs::network::DiscoveredPeer> peers = engine->core->GetDiscoveredPeers();
        if (peers.empty()) {
            return ZCS_OK;
        }
        const size_t bytes = peers.size() * sizeof(zcs_peer_info_t);
        auto* array = static_cast<zcs_peer_info_t*>(std::calloc(1, bytes));
        if (array == nullptr) {
            return ZCS_ERR_OUT_OF_MEMORY;
        }
        for (size_t i = 0; i < peers.size(); ++i) {
            const zcs::network::DiscoveredPeer& src = peers[i];
            zcs_peer_info_t& dst = array[i];
            dst.struct_size = static_cast<uint32_t>(sizeof(zcs_peer_info_t));
            dst.capabilities = src.capabilities;
            dst.port = src.port;
            dst.protocol_version = src.protocol_version;
            dst.reserved = 0;
            std::snprintf(dst.name, sizeof(dst.name), "%s", src.name.c_str());
            std::snprintf(dst.address, sizeof(dst.address), "%s", src.address.c_str());
        }
        *out_peers = array;
        *out_count = static_cast<uint32_t>(peers.size());
        return ZCS_OK;
    } catch (...) {
        return ZCS_ERR_UNKNOWN;
    }
}

ZCS_API void ZCS_CALL ZCS_FreeBuffer(void* buffer) {
    // Yalnizca DLL'in ayirdigi (calloc vb.) tamponlar icin.
    std::free(buffer);
}
