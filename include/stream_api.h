/*
 * ZeroCopyStream - stream_api.h
 * ---------------------------------------------------------------------------
 * ZeroCopyStream cekirdek motorunun tek genel C-ABI arayuzu (ABI version 1).
 *
 * Tasarim kurallari:
 *   - Yalnizca temel veri tipleri (int, uint32_t, double, const char*, uint8_t*)
 *     ve sabit boyutlu struct'lar kullanilir; std::string / std::vector gibi
 *     C++ tipleri sinirdan gecmez. Boylece C, C#, Python (ctypes), Go, Rust,
 *     Unity ve diger C++ projeleri ayni basliga baglanabilir.
 *   - Cagri kurali ZCS_CALL (__cdecl) olarak sabitlenmistir.
 *   - Bellek sahipligi: DLL'in ayirdigi her tampon ZCS_FreeBuffer() ile
 *     serbest birakilir. Cagiranin verdigi tamponlara DLL asla free() uygulamaz.
 *   - Struct'larin ilk alanlari struct_size / abi_version'dir; ileride alan
 *     eklenirse eski istemciler bozulmaz.
 *
 * Bu baslik hem C hem C++ olarak derlenebilir.
 */
#ifndef ZEROCOPYSTREAM_STREAM_API_H
#define ZEROCOPYSTREAM_STREAM_API_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * 1. Cagri kurali (calling convention) ve sembol export makrolari
 * =========================================================================== */
#if defined(_WIN32)
  #define ZCS_CALL __cdecl
  #if defined(ZCS_STATIC)
    #define ZCS_API
  #elif defined(ZCS_BUILDING_DLL)
    #define ZCS_API __declspec(dllexport)
  #else
    #define ZCS_API __declspec(dllimport)
  #endif
#else
  #define ZCS_CALL
  #if defined(ZCS_BUILDING_DLL)
    #define ZCS_API __attribute__((visibility("default")))
  #else
    #define ZCS_API
  #endif
#endif

/* ===========================================================================
 * 2. Sabitler
 * =========================================================================== */
#define ZCS_ABI_VERSION            1u
#define ZCS_MAX_ERROR_LENGTH       256u
#define ZCS_MAX_ADDRESS_LENGTH     64u   /* IPv4 / hostname + sonlandirici NUL */
#define ZCS_MAX_MONITOR_NAME       64u
#define ZCS_MAX_PEER_NAME          64u
#define ZCS_DEFAULT_PORT           47810u
#define ZCS_MAX_UDP_PAYLOAD        1400u /* MTU dostu ust sinir (bayt) */

/* ===========================================================================
 * 3. Temel tipler
 * =========================================================================== */

/* Opaque motor tutamagi (isaretci). Olusturma: ZCS_InitEngine, yok etme: ZCS_DestroyEngine. */
typedef struct zcs_engine zcs_engine;
typedef zcs_engine* zcs_engine_t;

/* Islem sonuc kodlari. ZCS_OK disindakiler negatiftir. */
typedef enum zcs_result {
    ZCS_OK                          =  0,
    ZCS_ERR_UNKNOWN                 = -1,
    ZCS_ERR_INVALID_ARGUMENT        = -2,
    ZCS_ERR_NOT_INITIALIZED         = -3,
    ZCS_ERR_ALREADY_RUNNING         = -4,
    ZCS_ERR_NOT_RUNNING             = -5,
    ZCS_ERR_NOT_SUPPORTED           = -6,
    ZCS_ERR_NOT_IMPLEMENTED         = -7,
    ZCS_ERR_OUT_OF_MEMORY           = -8,
    ZCS_ERR_BUFFER_TOO_SMALL        = -9,
    ZCS_ERR_CAPTURE_UNAVAILABLE     = -10, /* Uygun monitor / duplication yok */
    ZCS_ERR_CAPTURE_ACCESS_LOST     = -11, /* Ekran kilitlendi, cozunurluk degisti vb. */
    ZCS_ERR_ENCODER_INIT_FAILED     = -12,
    ZCS_ERR_ENCODER_FAILED          = -13,
    ZCS_ERR_NETWORK_FAILED          = -14,
    ZCS_ERR_INVALID_STATE           = -15
} zcs_result_t;

/* Aktarim profilleri. */
typedef enum zcs_profile {
    ZCS_PROFILE_LOSSLESS_PC = 0, /* PC -> PC: gercek kayipsiz YUV 4:4:4 */
    ZCS_PROFILE_COMPAT_420  = 1  /* Android TV / mobil: yuksek bit hizli 4:2:0 */
} zcs_profile_t;

/* Video codec secimi. */
typedef enum zcs_codec {
    ZCS_CODEC_AUTO = 0,
    ZCS_CODEC_H264 = 1,
    ZCS_CODEC_HEVC = 2
} zcs_codec_t;

/* Donanim encoder arka ucu. */
typedef enum zcs_encoder {
    ZCS_ENCODER_AUTO     = 0, /* Uygun olani otomatik sec */
    ZCS_ENCODER_NVENC    = 1,
    ZCS_ENCODER_AMF      = 2,
    ZCS_ENCODER_QSV      = 3,
    ZCS_ENCODER_SOFTWARE = 4  /* Test / yedek amacli yazilim encoder */
} zcs_encoder_t;

/* Motor durum makinesi. */
typedef enum zcs_state {
    ZCS_STATE_IDLE      = 0, /* Henuz baslatilmadi */
    ZCS_STATE_READY     = 1, /* Baslatildi, akis yok */
    ZCS_STATE_STREAMING = 2, /* Capture -> Encoder -> UDP aktif */
    ZCS_STATE_STOPPING  = 3,
    ZCS_STATE_ERROR     = 4
} zcs_state_t;

/* Log seviyesi. */
typedef enum zcs_log_level {
    ZCS_LOG_TRACE = 0,
    ZCS_LOG_DEBUG = 1,
    ZCS_LOG_INFO  = 2,
    ZCS_LOG_WARN  = 3,
    ZCS_LOG_ERROR = 4
} zcs_log_level_t;

/* Kesif ile bulunan alici yetenek bit maskesi (zcs_peer_info_t::capabilities). */
#define ZCS_PEER_CAP_420        0x0001u
#define ZCS_PEER_CAP_LOSSLESS   0x0002u
#define ZCS_PEER_CAP_HEVC       0x0004u
#define ZCS_PEER_CAP_H264       0x0008u

/* ===========================================================================
 * 4. Yapilar
 * =========================================================================== */

/*
 * Motor yapilandirmasi.
 * Once ZCS_InitDefaultConfig() ile doldurulur, sonra istenen alanlar degistirilir.
 * struct_size ve abi_version ZCS_InitDefaultConfig tarafindan dogru atanir.
 */
typedef struct zcs_config {
    uint32_t                struct_size;      /* sizeof(zcs_config_t) */
    uint32_t                abi_version;      /* ZCS_ABI_VERSION */

    zcs_profile_t           profile;          /* Aktarim profili */
    zcs_codec_t             codec;            /* AUTO: profile gore secilir */
    zcs_encoder_t           encoder;          /* AUTO: donanima gore secilir */

    int32_t                 monitor_index;    /* ZCS_EnumerateMonitors sirasi; 0 = ilk monitor */
    uint32_t                include_cursor;   /* 1: imleci kareye dahil et, 0: haric tut */

    char                    target_address[ZCS_MAX_ADDRESS_LENGTH]; /* "" ise kesif/broadcast */
    uint16_t                target_port;      /* 0 degil; varsayilan ZCS_DEFAULT_PORT */
    uint16_t                discovery_port;   /* 0: ZCS_DEFAULT_PORT kullanilir */

    uint32_t                fps;              /* 0: sinirsiz (ekran degistikce) */
    uint32_t                bitrate_kbps;     /* 0: profile gore otomatik (4:2:0 icin 40-80 Mbps) */
    uint32_t                max_payload_size; /* UDP paket govdesi; 0 -> 1400, ust sinir 1400 */

    uint32_t                enable_discovery; /* 1: UDP broadcast/mDNS kesif acik */
    uint32_t                enable_audio;     /* 1: WASAPI loopback + Opus (FFmpeg/libopus varsa) */
    uint32_t                target_width;     /* 0: monitorun dogal genisligi; else GPU ile olcekle */
    uint32_t                target_height;    /* 0: monitorun dogal yuksekligi; else GPU ile olcekle */
    uint32_t                reserved[5];      /* Ilerideki alanlar icin; sifir olmali */
} zcs_config_t;

/* Monitor bilgisi (ZCS_EnumerateMonitors ciktisi). */
typedef struct zcs_monitor_info {
    uint32_t struct_size;
    int32_t  index;           /* ZCS_EnumerateMonitors / config.monitor_index sirasi */
    int32_t  adapter_index;   /* DXGI adapter sirasi */
    int32_t  left;
    int32_t  top;
    int32_t  right;
    int32_t  bottom;
    uint32_t width;
    uint32_t height;
    uint32_t is_primary;      /* 1: birincil monitor */
    uint32_t reserved;
    char     device_name[ZCS_MAX_MONITOR_NAME]; /* Ornek: "\\.\DISPLAY1" */
} zcs_monitor_info_t;

/* Kesif ile bulunan alici cihaz. */
typedef struct zcs_peer_info {
    uint32_t struct_size;
    uint32_t capabilities;    /* ZCS_PEER_CAP_* bit maskesi */
    uint16_t port;            /* Alicinin dinledigi UDP portu */
    uint16_t protocol_version;
    uint32_t reserved;
    char     name[ZCS_MAX_PEER_NAME];
    char     address[ZCS_MAX_ADDRESS_LENGTH]; /* IPv4 metin karsiligi */
} zcs_peer_info_t;

/* Anlik performans sayaclari (ZCS_GetStats ciktisi). */
typedef struct zcs_stats {
    uint32_t struct_size;
    uint32_t state;                 /* zcs_state_t degeri */
    int32_t  last_result;           /* Son hata kodu (zcs_result_t), 0 = hata yok */
    uint32_t reserved;

    uint64_t uptime_ms;             /* Motorun olusturulmasindan bu yana */
    uint64_t frames_captured;
    uint64_t frames_encoded;
    uint64_t frames_sent;
    uint64_t frames_dropped;
    uint64_t packets_sent;
    uint64_t bytes_sent;
    uint64_t keyframes_sent;

    double   capture_fps;
    double   encode_fps;
    double   encode_latency_ms;     /* Ortalama encode suresi */
    double   send_bandwidth_mbps;   /* Ortalama gonderim hizi */
} zcs_stats_t;

/* Ses sayaclari; mevcut zcs_stats_t boyutu ve ABI'si degismez. */
typedef struct zcs_audio_stats {
  uint32_t struct_size;
  uint32_t enabled;
  uint32_t running;
  uint32_t reserved;
  uint64_t frames_encoded;
  uint64_t packets_sent;
  uint64_t bytes_sent;
  uint64_t frames_dropped;
  double encode_latency_ms;
} zcs_audio_stats_t;

/* ===========================================================================
 * 5. Callback'ler
 * ---------------------------------------------------------------------------
 * UYARI: Callback'ler motorun kendi thread'lerinden cagrilir (capture / network).
 *  - Cagri aninda motorun ic kilitleri TUTULMAZ; callback icinden guvenle API
 *    cagrilabilir (DestroyEngine / StopStream haric).
 *  - Callback hizli donmelidir; agir isler (disk, encoder, UI bekleme) baska
 *    thread'e aktarilmalidir.
 * =========================================================================== */

/* Genel log mesaji. */
typedef void (ZCS_CALL *zcs_log_callback_t)(zcs_log_level_t level,
                                            const char* message,
                                            void* user_data);

/* Hata bildirimi. code ilgili zcs_result_t degeridir. */
typedef void (ZCS_CALL *zcs_error_callback_t)(zcs_result_t code,
                                              const char* message,
                                              void* user_data);

/* Durum degisimi. */
typedef void (ZCS_CALL *zcs_state_callback_t)(zcs_state_t old_state,
                                              zcs_state_t new_state,
                                              void* user_data);

/* Periyodik istatistik (eger motor etkinlestirirse). */
typedef void (ZCS_CALL *zcs_stats_callback_t)(const zcs_stats_t* stats,
                                              void* user_data);

/* Yeni alici cihaz kesfedildiginde. */
typedef void (ZCS_CALL *zcs_peer_callback_t)(const zcs_peer_info_t* peer,
                                             void* user_data);

typedef struct zcs_callbacks {
    uint32_t               struct_size;       /* sizeof(zcs_callbacks_t) veya 0 */
    void*                  user_data;         /* Tum callback'lere aynen iletilir */
    zcs_log_callback_t     on_log;
    zcs_error_callback_t   on_error;
    zcs_state_callback_t   on_state_changed;
    zcs_stats_callback_t   on_stats;
    zcs_peer_callback_t    on_peer_discovered;
} zcs_callbacks_t;

/* ===========================================================================
 * 6. C-ABI fonksiyonlari
 * ---------------------------------------------------------------------------
 * Tum fonksiyonlar C++ exception firlatmaz; hatalar zcs_result_t ile doner.
 * =========================================================================== */

/* ABI surumunu (ZCS_ABI_VERSION) dondurur. */
ZCS_API uint32_t ZCS_CALL ZCS_GetApiVersion(void);

/*
 * Surum metni ("0.1.0"). Donen isaretci DLL icindeki statik metne isaret eder;
 * serbest BIRAKILMAMALIDIR ve motor yok edildikten sonra da gecerlidir.
 */
ZCS_API const char* ZCS_CALL ZCS_GetVersionString(void);

/*
 * Yapilandirmayi guvenli varsayilanlarla doldurur:
 *   profil=LOSSLESS_PC, codec/encoder=AUTO, monitor=0, imlec dahil,
 *   hedef port=ZCS_DEFAULT_PORT, fps=60, bitrate=otomatik, payload=1400,
 *   kesif acik, hedef adres bos, hedef cozunurluk 0x0 (dogal).
 * Donus: ZCS_OK veya ZCS_ERR_INVALID_ARGUMENT.
 */
ZCS_API zcs_result_t ZCS_CALL ZCS_InitDefaultConfig(zcs_config_t* config);

/*
 * Sistemdeki masaustune bagli monitorleri listeler.
 * Iki asamali kullanim:
 *   1) monitors=NULL, capacity=0, &count  -> count = gerekli kayit sayisi
 *   2) capacity >= count olacak sekilde caller-allocated dizi ile tekrar cagir
 * Yetersiz kapasitede ilk `capacity` kayit doldurulur, *count = gerekli sayi
 * olur ve ZCS_ERR_BUFFER_TOO_SMALL doner.
 * Bellek cagiran tarafindan ayrilir; ZCS_FreeBuffer gerekmez.
 */
ZCS_API zcs_result_t ZCS_CALL ZCS_EnumerateMonitors(zcs_monitor_info_t* monitors,
                                                    uint32_t capacity,
                                                    uint32_t* count);

/*
 * Motoru olusturur ve dogrulama sonrasi READY durumuna alir.
 *  - config    : zorunlu; ZCS_InitDefaultConfig ile hazirlanmis olmali.
 *  - callbacks : opsiyonel (NULL olabilir); callback'ler motor olustuktan
 *                hemen sonra cagrilmaya baslayabilir.
 *  - out_engine: zorunlu; basarida motor tutamagi yazilir. Basarisizlikta NULL.
 * Donus: ZCS_OK, ZCS_ERR_INVALID_ARGUMENT, ZCS_ERR_OUT_OF_MEMORY, ZCS_ERR_UNKNOWN.
 */
ZCS_API zcs_result_t ZCS_CALL ZCS_InitEngine(const zcs_config_t* config,
                                             const zcs_callbacks_t* callbacks,
                                             zcs_engine_t* out_engine);

/*
 * Akisi durdurur (gerekiyorsa) ve motorun tum kaynaklarini serbest birakir.
 * Tutamak bu cagridan sonra gecersizdir. NULL ile cagirmak guvenlidir.
 */
ZCS_API void ZCS_CALL ZCS_DestroyEngine(zcs_engine_t engine);

/*
 * Capture -> Encoder -> UDP hattini baslatir.
 * Donus: ZCS_OK, ZCS_ERR_ALREADY_RUNNING, ZCS_ERR_CAPTURE_UNAVAILABLE,
 *        ZCS_ERR_CAPTURE_ACCESS_LOST, ZCS_ERR_ENCODER_INIT_FAILED,
 *        ZCS_ERR_NETWORK_FAILED, ZCS_ERR_INVALID_STATE.
 * (Hata ayrintisi ZCS_GetLastError ve on_error callback'i ile bildirilir.)
 */
ZCS_API zcs_result_t ZCS_CALL ZCS_StartStream(zcs_engine_t engine);

/*
 * Akisi durdurur; motor READY durumuna doner. Akis yokken cagirmak guvenlidir
 * (ZCS_OK). Donus: ZCS_OK, ZCS_ERR_INVALID_ARGUMENT, ZCS_ERR_UNKNOWN.
 */
ZCS_API zcs_result_t ZCS_CALL ZCS_StopStream(zcs_engine_t engine);

/*
 * Aktarim profilini degistirir.
 * Akis sirasinda cagrilirsa encoder yeniden yapilandirilir; bu islem motor
 * tarafindan guvenli sekilde (kare sinirinda) uygulanir.
 * Donus: ZCS_OK, ZCS_ERR_INVALID_ARGUMENT.
 */
ZCS_API zcs_result_t ZCS_CALL ZCS_SetProfile(zcs_engine_t engine,
                                             zcs_profile_t profile);

/*
 * Hedef alici adresini/portunu gunceller. Akis sirasinda da cagrilabilir;
 * sonraki paketlerden itibaren gecerlidir. address bos olamaz, en fazla
 * ZCS_MAX_ADDRESS_LENGTH-1 karakterdir. port 1..65535 araliginda olmalidir.
 */
ZCS_API zcs_result_t ZCS_CALL ZCS_SetTarget(zcs_engine_t engine,
                                            const char* address,
                                            uint16_t port);

/*
 * Bir sonraki karenin anahtar kare (IDR) olarak kodlanmasini ister.
 * Paket kaybi sonrasi goruntu bozulmalarini hizli toparlamak icindir.
 * Donus: ZCS_OK, ZCS_ERR_NOT_RUNNING, ZCS_ERR_INVALID_ARGUMENT.
 */
ZCS_API zcs_result_t ZCS_CALL ZCS_RequestKeyFrame(zcs_engine_t engine);

/*
 * Anlik sayaclari kopyalar. stats->struct_size alani cikti olarak doldurulur;
 * cagiran tarafindan tam zcs_stats_t alani ayrilmis olmalidir.
 */
ZCS_API zcs_result_t ZCS_CALL ZCS_GetStats(zcs_engine_t engine,
                                           zcs_stats_t* stats);

/* Opsiyonel ses aktariminin sayaclarini dondurur. */
ZCS_API zcs_result_t ZCS_CALL ZCS_GetAudioStats(zcs_engine_t engine,
                                                zcs_audio_stats_t* stats);

/*
 * Son hata mesajini (NUL sonlandirilmis) cagiranin tamponuna kopyalar.
 * Hata yoksa bos metin yazar ve ZCS_OK doner. Tampon kucukse mesaji kirpar,
 * NUL ile sonlandirir ve ZCS_ERR_BUFFER_TOO_SMALL doner.
 * Bellek cagiran tarafindan ayrilir; ZCS_FreeBuffer gerekmez.
 */
ZCS_API zcs_result_t ZCS_CALL ZCS_GetLastError(zcs_engine_t engine,
                                               char* buffer,
                                               uint32_t buffer_size);

/*
 * Alici cihaz kesfini baslatir (UDP broadcast / mDNS).
 * Bulunan cihazlar on_peer_discovered callback'i ve ZCS_GetDiscoveredPeers
 * ile raporlanir.
 */
ZCS_API zcs_result_t ZCS_CALL ZCS_StartDiscovery(zcs_engine_t engine);

/* Kesfi durdurur. Kapaliyken cagirmak guvenlidir (ZCS_OK). */
ZCS_API zcs_result_t ZCS_CALL ZCS_StopDiscovery(zcs_engine_t engine);

/*
 * Kesfedilen alicilarin anlik listesini DLL'in ayirdigi bellekte dondurur.
 *  - out_peers : DLL tarafindan ayrilmis zcs_peer_info_t dizisi (NULL olabilir)
 *  - out_count : dizi eleman sayisi
 * Liste bos ise out_peers == NULL, out_count == 0, ZCS_OK doner.
 * BOS OLMASI DURUMUNDA: ZCS_FreeBuffer(*out_peers) cagrilmalidir.
 * Liste bir anlik goruntudur; motor calismaya devam ederken gecersiz olmaz.
 */
ZCS_API zcs_result_t ZCS_CALL ZCS_GetDiscoveredPeers(zcs_engine_t engine,
                                                     zcs_peer_info_t** out_peers,
                                                     uint32_t* out_count);

/*
 * DLL tarafindan ayrilan (ZCS_GetDiscoveredPeers vb.) tamponlari serbest
 * birakir. Cagiranin kendi ayirdigi bellek icin KULLANILMAMALIDIR.
 * NULL ile cagirmak guvenlidir.
 */
ZCS_API void ZCS_CALL ZCS_FreeBuffer(void* buffer);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* ZEROCOPYSTREAM_STREAM_API_H */
