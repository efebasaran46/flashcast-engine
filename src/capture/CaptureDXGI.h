// ZeroCopyStream - CaptureDXGI.h
// ---------------------------------------------------------------------------
// Windows DXGI Desktop Duplication (IDXGIOutputDuplication) tabanli ekran
// yakalama modulu. Yakalanan doku GPU'da kalir; CPU'ya kopyalanmaz.
//
// Akis:
//   Initialize() -> [AcquireFrame() -> (encoder ayni ID3D11Device uzerinde
//   dokuyu tuketir) -> ReleaseFrame()] ...
//
// Onemli kurallar:
//   - Sinif thread-safe DEGILDIR; tek bir capture thread'inden kullanilmalidir.
//   - AcquireFrame() ile alinan ID3D11Texture2D isaretcisi (borrowed pointer)
//     ReleaseFrame() cagrilana kadar gecerlidir. Encoder bu dokuyu ya
//     ReleaseFrame()'den once tuketmeli ya da CopyToOwnedTexture() /
//     CopyTexture() ile GPU uzerinde baska bir dokuya kopyalamalidir.
//   - AcquireNextFrame basarisiz olursa (timeout haric) frame acquire edilmis
//     sayilmaz; ReleaseFrame() cagirmak gerekmez.
// ---------------------------------------------------------------------------
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

namespace zcs::capture {

// Sistemdeki masaustune bagli monitor tanimi.
struct MonitorInfo {
    uint32_t index = 0;          // CaptureDXGI::Initialize(monitor_index) ile ayni sira
    uint32_t adapter_index = 0;  // DXGI adapter sirasi
    int32_t  left = 0;
    int32_t  top = 0;
    int32_t  right = 0;
    int32_t  bottom = 0;
    bool     attached = false;
    bool     primary = false;
    char     device_name[64]{};  // Ornek: "\\.\DISPLAY1"
};

// Masaustune bagli output'lari DXGI sirasinda listeler. CaptureDXGI::Initialize
// ile birebir ayni filtreleme/siralama kullanilir (software adapter ve
// masaustune bagli olmayan output'lar atlanir).
std::vector<MonitorInfo> EnumerateMonitors(std::string* error_message = nullptr);

// Tek bir yakalanan kareye ait metadata.
struct FrameMetadata {
    uint64_t frame_id = 0;              // Sonsuz artan yerel kare numarasi
    int64_t  present_time_qpc = 0;      // Sunum zamani (QPC); yoksa acquire ani
    uint64_t accumulated_frames = 0;    // Onceki karelerden biriken guncelleme sayisi
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t metadata_buffer_size = 0;  // Dirty/move rect metadata boyutu (bayt)
    bool     has_new_desktop_image = false; // false ise sadece imlec guncellenmis olabilir
    bool     pointer_visible = false;
    bool     pointer_shape_updated = false;
    int32_t  pointer_x = 0;
    int32_t  pointer_y = 0;
};

// GetFramePointerShape() ciktisi: ham DXGI imlec sekli verisi.
struct PointerShape {
    DXGI_OUTDUPL_POINTER_SHAPE_INFO info{};
    std::vector<uint8_t> pixels;
};

// Modul ici teshis sayaclari.
struct CaptureStatistics {
    uint64_t frames_acquired = 0;
    uint64_t acquire_timeouts = 0;
    uint64_t access_lost_events = 0;
    uint64_t frames_failed = 0;
};

class CaptureDXGI final {
public:
    enum class AcquireStatus {
        Ok,          // Yeni kare alindi; out_texture ve out_metadata gecerli
        Timeout,     // timeout_ms icinde degisiklik yok; ReleaseFrame gerekmez
        AccessLost,  // Duplication erisimi kayboldu; Reset() cagrilmali
        Error        // Diger hata; LastError() detayi verir
    };

    CaptureDXGI() = default;
    ~CaptureDXGI();

    CaptureDXGI(const CaptureDXGI&) = delete;
    CaptureDXGI& operator=(const CaptureDXGI&) = delete;
    CaptureDXGI(CaptureDXGI&&) noexcept = default;
    CaptureDXGI& operator=(CaptureDXGI&&) noexcept = default;

    // monitor_index: EnumerateMonitors() sirasindaki index.
    // include_pointer: false ise pointer metadata raporlanmaz ve imlec sekli
    //   okunmaz (DXGI yine de imlec bilgisini uretir; sadece yok sayilir).
    // Basarida: D3D11 device + IDXGIOutputDuplication hazir.
    // Hata ayrintisi: error_message (opsiyonel) ve LastError().
    bool Initialize(uint32_t monitor_index,
                    bool include_pointer,
                    std::string* error_message = nullptr);

    // Tum kaynaklari serbest birakir; birden fazla cagirmak guvenlidir.
    void Shutdown();

    bool IsInitialized() const noexcept;

    // Siradaki kareyi alir (en fazla timeout_ms bekler).
    // out_texture: sahiplenilmemis isaretci; ReleaseFrame()'e kadar gecerli.
    // Onceki kare birakilmadan cagrilirsa once guvenli sekilde birakilir.
    AcquireStatus AcquireFrame(uint32_t timeout_ms,
                               ID3D11Texture2D** out_texture,
                               FrameMetadata* out_metadata);

    // Alinan kareyi DXGI'ye iade eder ve ilgili GPU referanslarini birakir.
    // Kare alinmamisken cagirmak guvenlidir.
    void ReleaseFrame();

    bool IsFrameAcquired() const noexcept { return frame_acquired_; }

    // Acik karenin imlec seklini okur (yalnizca AcquireFrame ile ReleaseFrame
    // arasinda ve pointer_shape_updated == true ise anlamlidir).
    bool GetPointerShape(PointerShape* out_shape,
                         std::string* error_message = nullptr);

    // GPU -> GPU kopya (CPU'ya inilmez). src ile dst ayni boyut ve formatta
    // olmalidir. AcquireFrame'den sonra ReleaseFrame'den once cagrilmalidir.
    bool CopyTexture(ID3D11Texture2D* source,
                     ID3D11Texture2D* destination,
                     std::string* error_message = nullptr);

    // Kaynagi, modulun olusturdugu yeni bir GPU dokusuna kopyalar (asynchronous
    // encoder hattinin ReleaseFrame'den sonra da kullanabilmesi icin).
    // out_copy: AddRef'li isaretci; cagiran Release() etmelidir.
    bool CopyToOwnedTexture(ID3D11Texture2D* source,
                            ID3D11Texture2D** out_copy,
                            std::string* error_message = nullptr);

    // AccessLost veya ekran modu degisikligi sonrasi yakalamayi yeniden kurar.
    // Ayni monitor index'ini yeniden numaralandirir (tam Initialize).
    bool Reset(std::string* error_message = nullptr);

    // Zero-copy encoder entegrasyonu icin cihaz erisimcileri.
    ID3D11Device* Device() const noexcept;
    ID3D11DeviceContext* Context() const noexcept;
    IDXGIOutputDuplication* Duplication() const noexcept;

    uint32_t MonitorIndex() const noexcept;
    uint32_t Width() const noexcept;
    uint32_t Height() const noexcept;
    DXGI_FORMAT Format() const noexcept;
    bool IncludePointer() const noexcept;
    const CaptureStatistics& Statistics() const noexcept;
    const std::string& LastError() const noexcept;

private:
    bool CreateDevice(IDXGIAdapter1* adapter, std::string* error_message);
    bool CreateDuplication(IDXGIOutput1* output, std::string* error_message);
    bool DrawCursorOnTexture(ID3D11Texture2D* source,
                             const DXGI_OUTDUPL_FRAME_INFO& info,
                             ID3D11Texture2D** out_composited);
    bool Fail(const std::string& message, std::string* error_message = nullptr);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> acquired_texture_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> composited_texture_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cursor_staging_;
    uint32_t cursor_staging_w_ = 0;
    uint32_t cursor_staging_h_ = 0;
    DXGI_FORMAT cursor_staging_fmt_ = DXGI_FORMAT_UNKNOWN;

    PointerShape cached_pointer_shape_{};
    bool has_pointer_shape_ = false;
    bool cached_pointer_visible_ = false;
    int32_t cached_pointer_x_ = 0;
    int32_t cached_pointer_y_ = 0;
    int32_t origin_left_ = 0;
    int32_t origin_top_ = 0;

    uint32_t    monitor_index_ = 0;
    uint32_t    width_ = 0;
    uint32_t    height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    uint32_t    pointer_shape_buffer_size_ = 0;

    uint64_t    next_frame_id_ = 0;
    bool        include_pointer_ = true;
    bool        frame_acquired_ = false;

    CaptureStatistics stats_{};
    std::string last_error_;
};

} // namespace zcs::capture
