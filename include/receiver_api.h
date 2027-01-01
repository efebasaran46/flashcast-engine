/*
 * ZeroCopyReceiver - receiver_api.h
 * ---------------------------------------------------------------------------
 * ZeroCopyReceiver donanim hizlandirmali UDP video alici motorunun saf C-ABI
 * arayuzu (ABI version 1).
 *
 * Tasarim kurallari:
 *   - Yalnizca temel C tipleri ve sabit boyutlu struct'lar sinirdan gecer.
 *   - Python (Tkinter/PyQt), C#, Go, Java gibi diller kendi pencerelerinin
 *     HWND degerini vererek goruntuyu sifir kopyayla (D3D11VA + FlipDiscard
 *     SwapChain) dogrudan pencere icine cizdirebilir.
 *   - Cagri kurali ZCR_CALL (__cdecl) olarak sabitlenmistir.
 *   - Basit kullanim: ZCR_StartReceiver(hwnd, port) / ZCR_StopReceiver().
 *   - Gelismis kullanim: ZCR_CreateReceiver / ZCR_Start / ZCR_Stop /
 *     ZCR_DestroyReceiver.
 */
#ifndef ZEROCOPYSTREAM_RECEIVER_API_H
#define ZEROCOPYSTREAM_RECEIVER_API_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * 1. Cagri kurali ve sembol export makrolari
 * =========================================================================== */
#if defined(_WIN32)
  #define ZCR_CALL __cdecl
  #if defined(ZCR_STATIC)
    #define ZCR_API
  #elif defined(ZCR_BUILDING_DLL)
    #define ZCR_API __declspec(dllexport)
  #else
    #define ZCR_API __declspec(dllimport)
  #endif
#else
  #define ZCR_CALL
  #if defined(ZCR_BUILDING_DLL)
    #define ZCR_API __attribute__((visibility("default")))
  #else
    #define ZCR_API
  #endif
#endif

/* ===========================================================================
 * 2. Sabitler
 * =========================================================================== */
#define ZCR_ABI_VERSION        1u
#define ZCR_DEFAULT_PORT       47810u
#define ZCR_MAX_ERROR_LENGTH   256u
#define ZCR_MAX_PEER_NAME      64u

/* ===========================================================================
 * 3. Temel tipler
 * =========================================================================== */
typedef struct zcr_receiver zcr_receiver;
typedef zcr_receiver* zcr_receiver_t;

typedef enum zcr_result {
    ZCR_OK                      =  0,
    ZCR_ERR_UNKNOWN             = -1,
    ZCR_ERR_INVALID_ARGUMENT    = -2,
    ZCR_ERR_NOT_INITIALIZED     = -3,
    ZCR_ERR_ALREADY_RUNNING     = -4,
    ZCR_ERR_NOT_RUNNING         = -5,
    ZCR_ERR_NOT_SUPPORTED       = -6,
    ZCR_ERR_OUT_OF_MEMORY       = -8,
    ZCR_ERR_BUFFER_TOO_SMALL    = -9,
    ZCR_ERR_DECODER_INIT_FAILED = -12,
    ZCR_ERR_DECODER_FAILED      = -13,
    ZCR_ERR_NETWORK_FAILED      = -14,
    ZCR_ERR_RENDER_FAILED       = -15
} zcr_result_t;

typedef enum zcr_codec {
    ZCR_CODEC_AUTO = 0,
    ZCR_CODEC_H264 = 1,
    ZCR_CODEC_HEVC = 2
} zcr_codec_t;

/* ===========================================================================
 * 4. Yapilar
 * =========================================================================== */
typedef struct zcr_config {
    uint32_t    struct_size;                 /* sizeof(zcr_config_t) */
    uint32_t    abi_version;                 /* ZCR_ABI_VERSION */
    void*       hwnd;                        /* Hedef pencere HWND degeri */
    uint16_t    port;                        /* Dinlenecek UDP portu (0 -> ZCR_DEFAULT_PORT) */
    uint16_t    enable_discovery;            /* 1: Discovery isteklerine 76B yanit ver */
    zcr_codec_t codec;                       /* AUTO / H264 / HEVC */
    uint32_t    vsync;                       /* 0: V-Sync kapali (0 gecikme), 1: acik */
    char        name[ZCR_MAX_PEER_NAME];     /* Kesif yanitinda gorunecek cihaz adi */
    uint32_t    enable_audio;                /* 1: gelen Opus sesini cal */
    uint32_t    reserved[7];                 /* Ilerideki alanlar icin; sifir olmali */
} zcr_config_t;

typedef struct zcr_stats {
    uint32_t struct_size;
    uint32_t running;                        /* 1: aktif, 0: durdu */
    int32_t  last_result;                    /* Son zcr_result_t kodu */
    uint32_t codec;                          /* Cozulen codec (zcr_codec_t) */

    uint32_t width;                          /* Video genisligi */
    uint32_t height;                         /* Video yuksekligi */

    uint64_t packets_received;
    uint64_t packets_invalid;
    uint64_t frames_assembled;
    uint64_t frames_dropped;
    uint64_t frames_decoded;
    uint64_t frames_rendered;
    uint64_t keyframes_received;
    uint64_t discovery_requests;
    uint64_t discovery_replies;

    double   decode_fps;
    double   decode_latency_ms;
    double   recv_bandwidth_mbps;
} zcr_stats_t;

/* Ses sayaclari; mevcut zcr_stats_t boyutu ve ABI'si degismez. */
typedef struct zcr_audio_stats {
  uint32_t struct_size;
  uint32_t enabled;
  uint32_t running;
  uint32_t reserved;
  uint64_t packets_received;
  uint64_t packets_decoded;
  uint64_t samples_played;
  uint64_t packets_dropped;
  double decode_latency_ms;
} zcr_audio_stats_t;

/* ===========================================================================
 * 5. C-ABI fonksiyonlari
 * =========================================================================== */

ZCR_API uint32_t ZCR_CALL ZCR_GetApiVersion(void);
ZCR_API const char* ZCR_CALL ZCR_GetVersionString(void);

ZCR_API zcr_result_t ZCR_CALL ZCR_InitDefaultConfig(zcr_config_t* config);

/*
 * Basit tek-cagrili arayuz (varsayilan global alici ornegi):
 *   hwnd : hedef pencerenin Win32 HWND degeri (zorunlu)
 *   port : dinlenecek UDP portu (0 -> ZCR_DEFAULT_PORT = 47810)
 */
ZCR_API zcr_result_t ZCR_CALL ZCR_StartReceiver(void* hwnd, uint16_t port);
ZCR_API zcr_result_t ZCR_CALL ZCR_StopReceiver(void);
ZCR_API zcr_result_t ZCR_CALL ZCR_GetReceiverStats(zcr_stats_t* stats);
ZCR_API zcr_result_t ZCR_CALL ZCR_GetReceiverLastError(char* buffer,
                                                       uint32_t buffer_size);

/*
 * Coklu ornek (handle tabanli) arayuz:
 */
ZCR_API zcr_result_t ZCR_CALL ZCR_CreateReceiver(const zcr_config_t* config,
                                                 zcr_receiver_t* out_receiver);
ZCR_API zcr_result_t ZCR_CALL ZCR_Start(zcr_receiver_t receiver);
ZCR_API zcr_result_t ZCR_CALL ZCR_Stop(zcr_receiver_t receiver);
ZCR_API zcr_result_t ZCR_CALL ZCR_GetStats(zcr_receiver_t receiver,
                                           zcr_stats_t* stats);
ZCR_API zcr_result_t ZCR_CALL ZCR_GetAudioStats(zcr_receiver_t receiver,
                                                zcr_audio_stats_t* stats);
ZCR_API zcr_result_t ZCR_CALL ZCR_GetLastError(zcr_receiver_t receiver,
                                               char* buffer,
                                               uint32_t buffer_size);
ZCR_API void ZCR_CALL ZCR_DestroyReceiver(zcr_receiver_t receiver);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* ZEROCOPYSTREAM_RECEIVER_API_H */
