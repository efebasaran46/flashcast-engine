// ZeroCopyReceiver - HardwareDecoder.h
// ---------------------------------------------------------------------------
// FFmpeg donanim hizlandirmali H.264 / HEVC cozucu.
//
// Arka uc sirasi:
//   1. D3D11VA (ID3D11Device paylasimli, zero-copy GPU cikti -> NV12 texture array)
//   2. DXVA2   (yedek donanim cozucu; gerekirse av_hwframe_transfer_data)
//   3. Yazilim (son care; CPU -> GPU dokusuna aktarilir)
//
// Dusuk gecikme ayarlari:
//   AV_CODEC_FLAG_LOW_DELAY | AV_CODEC_FLAG2_FAST | thread_count=1
// ---------------------------------------------------------------------------
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

struct ID3D11Device;
struct ID3D11Texture2D;

namespace zcr {

enum class DecoderCodec {
    Auto = 0,
    H264 = 1,
    Hevc = 2
};

enum class DecoderBackend {
    None = 0,
    D3D11VA,
    DXVA2,
    Software
};

struct DecodedFrame {
    // D3D11VA zero-copy yolu (texture != nullptr ise dogrudan GPU uzerinden ciz)
    ID3D11Texture2D* texture = nullptr;
    uint32_t array_slice = 0;

    // Yazilim / DXVA2 CPU transfer yedek yolu (NV12)
    const uint8_t* y_plane = nullptr;
    int y_stride = 0;
    const uint8_t* uv_plane = nullptr;
    int uv_stride = 0;

    // Yazilim sws_scale yedek yolu (BGRA - YUV420P vb. formatlardan donusturulur)
    const uint8_t* bgra_data = nullptr;
    int bgra_stride = 0;

    uint32_t width = 0;
    uint32_t height = 0;
    bool is_hardware = false;
};

class HardwareDecoder final {
public:
    HardwareDecoder();
    ~HardwareDecoder();

    HardwareDecoder(const HardwareDecoder&) = delete;
    HardwareDecoder& operator=(const HardwareDecoder&) = delete;

    // D3D11 cihazi ile donanim cozucu oturumunu baslatir.
    bool Initialize(ID3D11Device* device,
                    DecoderCodec codec,
                    std::string* error_message = nullptr);

    void Shutdown();
    bool IsInitialized() const noexcept;

    DecoderCodec ActiveCodec() const noexcept;
    DecoderBackend ActiveBackend() const noexcept;
    const char* BackendName() const noexcept;

    // Tek bir Annex-B karesini cozer. Basarili ve kare hazirsa *has_frame = true.
    bool DecodeFrame(const uint8_t* data,
                     size_t size,
                     DecodedFrame* out_frame,
                     bool* has_frame,
                     std::string* error_message = nullptr);

    // Paket kaybindan sonra cozucu durumunu sifirlar (sonraki IDR beklenir).
    void Flush();

    std::string LastError() const;

    // Annex-B NAL basliklarindan codec tahmini (bulunamazsa DecoderCodec::Auto).
    static DecoderCodec DetectCodecFromAnnexB(const uint8_t* data, size_t size);

    // Paket icinde IDR NAL'i (H.264 tip 5, HEVC tip 19/20) var mi?
    static bool ContainsIdrNal(const uint8_t* data, size_t size, DecoderCodec codec);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace zcr
