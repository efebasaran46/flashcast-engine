// ZeroCopyStream - HardwareEncoder.h
// ---------------------------------------------------------------------------
// FFmpeg (libavcodec) uzerinden D3D11VA donanim hizlandirmali video encoder.
//
// Tasarim:
//   - Yakalama cihazi (ID3D11Device) yeniden kullanilir; kareler CPU'ya
//     inmeden GPU uzerinde encoder girdi havuzuna kopyalanir (D3D11VA
//     zero-copy, GPU ici tek blit).
//   - Arka uc secimi: NVENC -> AMF -> QSV (Backend::Auto). Uyumsuz arka uc
//     avcodec_open2 asamasinda hizlica ve temiz sekilde basarisiz olur.
//   - B kare yoktur (max_b_frames=0, LOW_DELAY); her paket hemen cikar.
//   - Bit akisi Annex-B'dir. Her IDR oncesi SPS/PPS (HEVC'de VPS dahil)
//     paket icinde bulunur; encoder gondermediyse extradata'dan eklenir.
//   - Profiller:
//       PcLossless  : NVENC'de tune=lossless + YUV 4:4:4 (QP=0).
//                     AMF/QSV 4:4:4 girisi desteklemedigi icin QP=0 CQP
//                     (4:2:0) ile en iyi caba uygulanir; Info().notes bildirir.
//       TvCompatible: dusuk gecikmeli CBR, 4:2:0, HRD tamponu ~1 kare.
//
// Thread modeli:
//   - EncodeTexture / Drain / Initialize / Shutdown / Update* ayni anda
//     yalnizca TEK thread'den cagrilmalidir.
//   - ForceKeyFrame herhangi bir thread'den cagrilabilir (atomik isaret).
// ---------------------------------------------------------------------------
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

struct ID3D11Device;
struct ID3D11Texture2D;

namespace zcs::encode {

// Aktarim profili (stream_api.h'deki zcs_profile_t karsiligi).
enum class Profile {
    PcLossless,   // PC -> PC: kayipsiz (NVENC'de YUV 4:4:4 + QP=0)
    TvCompatible  // Android TV / mobil: 4:2:0 CBR, dusuk gecikme
};

// Video codec secimi. Auto -> H264 (en genis donanim/cozucu destegi).
enum class Codec { Auto, H264, Hevc };

// Donanim encoder arka ucu. Auto -> NVENC, AMF, QSV sirasiyla denenir.
enum class Backend { Auto, Nvenc, Amf, Qsv };

struct EncoderConfig {
    Profile profile = Profile::TvCompatible;
    Codec codec = Codec::Auto;
    Backend backend = Backend::Auto;
    uint32_t width = 0;         // Cift olmali (4:2:0 alt ornekleme)
    uint32_t height = 0;        // Cift olmali
    uint32_t fps = 60;          // 0 -> 60
    uint32_t bitrate_kbps = 0;  // 0 -> profil varsayilani (TvCompatible: 60000; PcLossless: sinirsiz)
    uint32_t gop_size = 0;      // 0 -> fps * 2 (kare bazinda; IDR ayni zamanda istenebilir)
};

// Kodlanmis tek bir video paketi (Annex-B bit akisi).
struct EncodedPacket {
    // Isaretci, encoder uzerindeki bir sonraki cagriya (EncodeTexture / Drain /
    // Shutdown / Update*) kadar gecerlidir.
    const uint8_t* data = nullptr;
    size_t size = 0;
    int64_t pts = 0;
    bool keyframe = false;    // AV_PKT_FLAG_KEY veya IDR NAL'i
    bool idr = false;         // Pakette IDR NAL'i var (H.264 tip 5; HEVC tip 19/20)
    bool has_headers = false; // Pakette SPS/PPS (HEVC'de VPS+SPS+PPS) mevcut
};

// Secilen encoder oturumunun tani bilgisi.
struct EncoderInfo {
    std::string encoder_name;   // Ornek: "h264_amf"
    std::string backend;        // "nvenc" / "amf" / "qsv"
    std::string codec;          // "h264" / "hevc"
    std::string profile;        // "LOSSLESS_PC" / "COMPAT_420"
    std::string input_format;   // Girdi formati / kopyalama notu
    std::string notes;          // Profil veya arka uc kaynakli uyarilar
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    uint32_t gop_size = 0;
    uint32_t bitrate_kbps = 0;  // 0: kayipsiz / sinirsiz (PcLossless)
    bool lossless_mode = false; // QP=0 / tune=lossless etkin
    bool lossless_444 = false;  // Gercek YUV 4:4:4 kayipsiz (yalniz NVENC)
};

class HardwareEncoder final {
public:
    static constexpr uint32_t kDefaultCompatBitrateKbps = 60000;

    HardwareEncoder();
    ~HardwareEncoder();
    HardwareEncoder(const HardwareEncoder&) = delete;
    HardwareEncoder& operator=(const HardwareEncoder&) = delete;
    HardwareEncoder(HardwareEncoder&&) noexcept;
    HardwareEncoder& operator=(HardwareEncoder&&) noexcept;

    // Cihazi sarmalar ve uygun encoder oturumunu acar. Ayni cihaz uzerinde
    // zaten acik bir oturum varsa once kapatilir. Donanim encoder acilamazsa
    // (orn. FFmpeg'de encoder yok) false doner ve error_message doldurulur.
    bool Initialize(ID3D11Device* device,
                    const EncoderConfig& config,
                    std::string* error_message = nullptr);

    // Tum kaynaklari serbest birakir; birden fazla cagirmak guvenlidir.
    void Shutdown();

    bool IsInitialized() const noexcept;

    // Kaynak dokuyu GPU uzerinde encoder girdi havuzuna kopyalar ve kodlar.
    //  - texture : yakalama dokusu (BGRA, encoder boyutlariyla ayni olmali)
    //  - pts     : kare sunum zamani (encoder time_base birimlerinde)
    //  - Donus   : false ise hata. true ise out_packet dolu olabilir veya
    //              encoder henuz paket uretmediyse bos (size == 0) olabilir.
    bool EncodeTexture(ID3D11Texture2D* texture,
                       int64_t pts,
                       EncodedPacket* out_packet,
                       std::string* error_message = nullptr);

    // Encoder tamponlarini bosaltir (akis sonu). Kuyrukta kalan paketleri
    // sirayla teslim eder; paket kalmadiginda out_packet bos doner ve true
    // doner. Cagridan sonra EncodeTexture calismaz (yeniden Initialize gerekir).
    bool Drain(EncodedPacket* out_packet, std::string* error_message = nullptr);

    // Bir sonraki kareyi zorla IDR yapar. Herhangi bir thread'den cagrilabilir.
    bool ForceKeyFrame();

    // Calisma aninda hedef bit hizini degistirir (oturum guvenli sekilde
    // yeniden yapilandirilir; ilk yeni kare IDR olur). PcLossless profilinde
    // bit hizi anlamsizdir; yalnizca saklanir.
    bool UpdateBitrate(uint32_t bitrate_kbps, std::string* error_message = nullptr);

    // Calisma aninda profili degistirir (oturum yeniden yapilandirilir; eski
    // oturum yeni oturum acilana kadar kesintisiz calismaya devam eder; ilk
    // yeni kare IDR olur).
    bool UpdateProfile(Profile profile, std::string* error_message = nullptr);

    const std::string& BackendName() const noexcept;
    const std::string& CodecName() const noexcept;
    const EncoderInfo& Info() const noexcept;
    uint32_t BitrateKbps() const noexcept;
    const std::string& LastError() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace zcs::encode
