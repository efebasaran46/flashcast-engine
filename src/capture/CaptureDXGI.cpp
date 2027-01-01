// ZeroCopyStream - CaptureDXGI.cpp
#include "CaptureDXGI.h"

#include <d3d10.h> // ID3D10Multithread (encoder ayni device'i baska thread'den kullanacagi icin)

#include <cstdio>
#include <iterator>
#include <utility>

namespace zcs::capture {
namespace {

using Microsoft::WRL::ComPtr;

std::string FormatHResult(const char* what, HRESULT hr) {
    char code[16] = {};
    std::snprintf(code, sizeof(code), "0x%08X", static_cast<unsigned int>(hr));
    return std::string(what) + " failed (HRESULT " + code + ")";
}

// DXGI device adlari ASCII'dir ("\\.\DISPLAY1"); locale'e bagimli wcstombs yerine
// basit ve guvenli bir daraltma kullanilir.
std::string NarrowAscii(const wchar_t* text) {
    std::string out;
    if (text == nullptr) {
        return out;
    }
    for (; *text != L'\0'; ++text) {
        const wchar_t ch = *text;
        out.push_back((ch > 0 && ch < 0x80) ? static_cast<char>(ch) : '?');
    }
    return out;
}

struct OutputRef {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    DXGI_OUTPUT_DESC desc{};
    uint32_t adapter_index = 0;
};

// Masaustune bagli output'lari DXGI sirasinda toplar. Initialize() ve
// EnumerateMonitors() ayni fonksiyonu kullanir; boylece monitor index'leri
// her iki tarafta da birebir ayni kalir.
std::vector<OutputRef> CollectOutputs(HRESULT* first_error) {
    if (first_error != nullptr) {
        *first_error = S_OK;
    }

    std::vector<OutputRef> outputs;

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        if (first_error != nullptr) {
            *first_error = hr;
        }
        return outputs;
    }

    for (UINT adapter_index = 0;; ++adapter_index) {
        ComPtr<IDXGIAdapter1> adapter;
        hr = factory->EnumAdapters1(adapter_index, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        if (FAILED(hr)) {
            break;
        }

        DXGI_ADAPTER_DESC1 adapter_desc{};
        if (SUCCEEDED(adapter->GetDesc1(&adapter_desc)) &&
            (adapter_desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
            continue; // Microsoft Basic Render Driver vb. atlanir
        }

        for (UINT output_index = 0;; ++output_index) {
            ComPtr<IDXGIOutput> output;
            hr = adapter->EnumOutputs(output_index, &output);
            if (hr == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (FAILED(hr)) {
                break;
            }

            DXGI_OUTPUT_DESC output_desc{};
            if (FAILED(output->GetDesc(&output_desc))) {
                continue;
            }
            if (!output_desc.AttachedToDesktop) {
                continue; // kapali laptop kapagi vb.
            }

            OutputRef ref;
            ref.adapter = adapter;
            ref.output = output;
            ref.desc = output_desc;
            ref.adapter_index = adapter_index;
            outputs.push_back(std::move(ref));
        }
    }

    return outputs;
}

} // namespace

std::vector<MonitorInfo> EnumerateMonitors(std::string* error_message) {
    std::vector<MonitorInfo> monitors;

    HRESULT hr = S_OK;
    const std::vector<OutputRef> outputs = CollectOutputs(&hr);
    if (FAILED(hr)) {
        if (error_message != nullptr) {
            *error_message = FormatHResult("CreateDXGIFactory1", hr);
        }
        return monitors;
    }

    uint32_t index = 0;
    for (const OutputRef& ref : outputs) {
        MonitorInfo info;
        info.index = index++;
        info.adapter_index = ref.adapter_index;
        info.left = ref.desc.DesktopCoordinates.left;
        info.top = ref.desc.DesktopCoordinates.top;
        info.right = ref.desc.DesktopCoordinates.right;
        info.bottom = ref.desc.DesktopCoordinates.bottom;
        info.attached = ref.desc.AttachedToDesktop != FALSE;
        // Birincil monitor genellikle masaustu kokenindedir (0,0).
        info.primary = info.attached && info.left == 0 && info.top == 0;
        const std::string name = NarrowAscii(ref.desc.DeviceName);
        std::snprintf(info.device_name, sizeof(info.device_name), "%s", name.c_str());
        monitors.push_back(info);
    }

    if (monitors.empty() && error_message != nullptr) {
        *error_message = "No desktop-attached outputs were found";
    }
    return monitors;
}

CaptureDXGI::~CaptureDXGI() {
    Shutdown();
}

bool CaptureDXGI::IsInitialized() const noexcept {
    return device_ != nullptr && context_ != nullptr && duplication_ != nullptr;
}

bool CaptureDXGI::Initialize(uint32_t monitor_index,
                             bool include_pointer,
                             std::string* error_message) {
    Shutdown();
    last_error_.clear();
    monitor_index_ = monitor_index;
    include_pointer_ = include_pointer;

    HRESULT hr = S_OK;
    const std::vector<OutputRef> outputs = CollectOutputs(&hr);
    if (FAILED(hr)) {
        return Fail(FormatHResult("CreateDXGIFactory1", hr), error_message);
    }
    if (monitor_index >= outputs.size()) {
        return Fail("Monitor index " + std::to_string(monitor_index) +
                        " is out of range (" + std::to_string(outputs.size()) +
                        " desktop-attached output(s) available)",
                    error_message);
    }

    const OutputRef& ref = outputs[monitor_index];

    if (!CreateDevice(ref.adapter.Get(), error_message)) {
        Shutdown();
        return false;
    }

    ComPtr<IDXGIOutput1> output1;
    hr = ref.output.As(&output1);
    if (FAILED(hr) || output1 == nullptr) {
        Shutdown();
        return Fail(FormatHResult("IDXGIOutput::QueryInterface(IDXGIOutput1)", hr),
                    error_message);
    }

    const RECT& rect = ref.desc.DesktopCoordinates;
    origin_left_ = rect.left;
    origin_top_ = rect.top;
    width_ = static_cast<uint32_t>(rect.right - rect.left);
    height_ = static_cast<uint32_t>(rect.bottom - rect.top);

    if (!CreateDuplication(output1.Get(), error_message)) {
        Shutdown();
        return false;
    }
    return true;
}

bool CaptureDXGI::CreateDevice(IDXGIAdapter1* adapter, std::string* error_message) {
    // BGRA_SUPPORT: Desktop Duplication icin zorunlu.
    // VIDEO_SUPPORT: encoder'in (FFmpeg D3D11VA/NVENC/AMF/QSV) ayni device
    // uzerinde video islem yapabilmesi icin gereklidir.
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };

    HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                                   levels, static_cast<UINT>(std::size(levels)),
                                   D3D11_SDK_VERSION, &device_, nullptr, &context_);

    if (hr == E_INVALIDARG) {
        // Calisma zamani 11_1'i tanimiyorsa 11_0 ile tekrar dene.
        const D3D_FEATURE_LEVEL fallback[] = {D3D_FEATURE_LEVEL_11_0};
        hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                               fallback, static_cast<UINT>(std::size(fallback)),
                               D3D11_SDK_VERSION, &device_, nullptr, &context_);
    }

    if (FAILED(hr) || device_ == nullptr || context_ == nullptr) {
        device_.Reset();
        context_.Reset();
        return Fail(FormatHResult("D3D11CreateDevice", hr), error_message);
    }

    // Encoder bazi arka uclari ayni ID3D11Device'i kendi thread'inden kullanir
    // (ornek: FFmpeg hw_frames_ctx). Bu yuzden device'i thread-safe kil.
    ComPtr<ID3D10Multithread> multithread;
    if (SUCCEEDED(device_.As(&multithread)) && multithread != nullptr) {
        multithread->SetMultithreadProtected(TRUE);
    }
    return true;
}

bool CaptureDXGI::CreateDuplication(IDXGIOutput1* output, std::string* error_message) {
    ComPtr<IDXGIOutputDuplication> duplication;
    HRESULT hr = output->DuplicateOutput(device_.Get(), &duplication);
    if (FAILED(hr) || duplication == nullptr) {
        if (hr == E_ACCESSDENIED) {
            return Fail(FormatHResult(
                            "IDXGIOutput1::DuplicateOutput (access denied: secure desktop or "
                            "another session is active)",
                            hr),
                        error_message);
        }
        if (hr == DXGI_ERROR_UNSUPPORTED) {
            return Fail(FormatHResult(
                            "IDXGIOutput1::DuplicateOutput (desktop duplication is not "
                            "supported on this output)",
                            hr),
                        error_message);
        }
        if (hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) {
            return Fail(FormatHResult(
                            "IDXGIOutput1::DuplicateOutput (too many active duplications or "
                            "session is not active)",
                            hr),
                        error_message);
        }
        return Fail(FormatHResult("IDXGIOutput1::DuplicateOutput", hr), error_message);
    }

    duplication_ = duplication;

    // Gercek modu duplication tanimindan tazele (ekran cozunurlugu/format degismis olabilir).
    DXGI_OUTDUPL_DESC dupl_desc{};
    duplication_->GetDesc(&dupl_desc);
    if (dupl_desc.ModeDesc.Width > 0 && dupl_desc.ModeDesc.Height > 0) {
        width_ = dupl_desc.ModeDesc.Width;
        height_ = dupl_desc.ModeDesc.Height;
    }
    format_ = dupl_desc.ModeDesc.Format;
    return true;
}

void CaptureDXGI::Shutdown() {
    ReleaseFrame();
    cursor_staging_.Reset();
    cursor_staging_w_ = 0;
    cursor_staging_h_ = 0;
    cursor_staging_fmt_ = DXGI_FORMAT_UNKNOWN;
    composited_texture_.Reset();
    cached_pointer_shape_ = PointerShape{};
    has_pointer_shape_ = false;
    cached_pointer_visible_ = false;
    duplication_.Reset();
    context_.Reset();
    device_.Reset();
    width_ = 0;
    height_ = 0;
    format_ = DXGI_FORMAT_UNKNOWN;
    pointer_shape_buffer_size_ = 0;
}

CaptureDXGI::AcquireStatus CaptureDXGI::AcquireFrame(uint32_t timeout_ms,
                                                     ID3D11Texture2D** out_texture,
                                                     FrameMetadata* out_metadata) {
    if (out_texture != nullptr) {
        *out_texture = nullptr;
    }
    if (out_metadata != nullptr) {
        *out_metadata = FrameMetadata{};
    }
    if (duplication_ == nullptr || out_texture == nullptr || out_metadata == nullptr) {
        Fail("AcquireFrame called before Initialize or with null output arguments");
        return AcquireStatus::Error;
    }

    // DXGI ayni anda tek bir kare tutar; birakilmamis kare varsa yenisini vermez.
    // Cagiran unutmus olsa bile akis kilitlenmesin diye onceki kareyi birak.
    if (frame_acquired_) {
        ReleaseFrame();
    }

    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> resource;
    HRESULT hr = duplication_->AcquireNextFrame(timeout_ms, &info, &resource);

    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        ++stats_.acquire_timeouts;
        last_error_.clear(); // Zaman asimi hata degildir.
        return AcquireStatus::Timeout;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        ++stats_.access_lost_events;
        Fail("Desktop duplication access lost (display mode change, lock screen or "
             "session switch); call Reset()");
        return AcquireStatus::AccessLost;
    }
    if (FAILED(hr)) {
        ++stats_.frames_failed;
        Fail(FormatHResult("IDXGIOutputDuplication::AcquireNextFrame", hr));
        return AcquireStatus::Error;
    }

    ComPtr<ID3D11Texture2D> texture;
    hr = resource.As(&texture);
    if (FAILED(hr) || texture == nullptr) {
        // Kare acquire edildi; her durumda iade edilmelidir.
        duplication_->ReleaseFrame();
        ++stats_.frames_failed;
        Fail(FormatHResult("IDXGIResource::QueryInterface(ID3D11Texture2D)", hr));
        return AcquireStatus::Error;
    }

    acquired_texture_ = texture;
    frame_acquired_ = true;
    pointer_shape_buffer_size_ = info.PointerShapeBufferSize;
    ++stats_.frames_acquired;
    const uint64_t frame_id = ++next_frame_id_;

    D3D11_TEXTURE2D_DESC texture_desc{};
    texture->GetDesc(&texture_desc);
    width_ = texture_desc.Width;
    height_ = texture_desc.Height;
    format_ = texture_desc.Format;

    FrameMetadata metadata;
    metadata.frame_id = frame_id;
    metadata.accumulated_frames = info.AccumulatedFrames;
    metadata.width = width_;
    metadata.height = height_;
    metadata.metadata_buffer_size = info.TotalMetadataBufferSize;
    // Son sunum zamani 0 ise masaustu goruntusu degismemistir; sadece imlec
    // guncellenmis olabilir. Bu durumda acquire anini zaman damgasi yap.
    if (info.LastPresentTime.QuadPart != 0) {
        metadata.present_time_qpc = static_cast<int64_t>(info.LastPresentTime.QuadPart);
        metadata.has_new_desktop_image = true;
    } else {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        metadata.present_time_qpc = static_cast<int64_t>(now.QuadPart);
        metadata.has_new_desktop_image = info.AccumulatedFrames > 0;
    }
    metadata.pointer_visible = include_pointer_ && info.PointerPosition.Visible != FALSE;
    metadata.pointer_shape_updated = info.PointerShapeBufferSize > 0;
    metadata.pointer_x = info.PointerPosition.Position.x;
    metadata.pointer_y = info.PointerPosition.Position.y;

    // Imlec sekli ve konumu guncellemelerini onbellekle (DXGI yalnizca degistiginde verir)
    if (include_pointer_) {
        if (info.LastMouseUpdateTime.QuadPart != 0) {
            cached_pointer_visible_ = (info.PointerPosition.Visible != FALSE);
            cached_pointer_x_ = info.PointerPosition.Position.x;
            cached_pointer_y_ = info.PointerPosition.Position.y;
        }
        if (info.PointerShapeBufferSize > 0) {
            PointerShape updated_shape;
            if (GetPointerShape(&updated_shape, nullptr)) {
                cached_pointer_shape_ = std::move(updated_shape);
                has_pointer_shape_ = !cached_pointer_shape_.pixels.empty();
            }
        }
    }

    ID3D11Texture2D* output_texture = texture.Get();
    if (include_pointer_ && cached_pointer_visible_) {
        ID3D11Texture2D* composited = nullptr;
        if (DrawCursorOnTexture(texture.Get(), info, &composited) && composited != nullptr) {
            output_texture = composited;
        }
    }

    *out_metadata = metadata;
    *out_texture = output_texture; // borrowed: ReleaseFrame() sonrasi gecersiz
    return AcquireStatus::Ok;
}

bool CaptureDXGI::DrawCursorOnTexture(ID3D11Texture2D* source,
                                      const DXGI_OUTDUPL_FRAME_INFO& /*info*/,
                                      ID3D11Texture2D** out_composited) {
    if (out_composited == nullptr || source == nullptr ||
        device_ == nullptr || context_ == nullptr ||
        !cached_pointer_visible_ || !has_pointer_shape_) {
        return false;
    }

    const DXGI_OUTDUPL_POINTER_SHAPE_INFO& ps = cached_pointer_shape_.info;
    if (ps.Width == 0 || ps.Height == 0 || ps.Pitch == 0) {
        return false;
    }

    const bool is_mono = (ps.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME);
    const uint32_t cur_w = ps.Width;
    const uint32_t cur_h = is_mono ? (ps.Height / 2u) : ps.Height;
    if (cur_w == 0 || cur_h == 0) {
        return false;
    }

    // Yalnizca BGRA8 masaustu dokulari uzerinde dogrudan piksel birlestirme yap.
    D3D11_TEXTURE2D_DESC src_desc{};
    source->GetDesc(&src_desc);
    if (src_desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM &&
        src_desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
        return false;
    }

    // Imlecin ekrandaki hedef dikdortgeni (hotspot dahil degil; DXGI Position sol-usttur).
    const int32_t dst_left = cached_pointer_x_;
    const int32_t dst_top = cached_pointer_y_;
    const int32_t dst_right = dst_left + static_cast<int32_t>(cur_w);
    const int32_t dst_bottom = dst_top + static_cast<int32_t>(cur_h);

    const int32_t clip_left = (dst_left > 0) ? dst_left : 0;
    const int32_t clip_top = (dst_top > 0) ? dst_top : 0;
    const int32_t clip_right = (dst_right < static_cast<int32_t>(src_desc.Width))
                                   ? dst_right
                                   : static_cast<int32_t>(src_desc.Width);
    const int32_t clip_bottom = (dst_bottom < static_cast<int32_t>(src_desc.Height))
                                    ? dst_bottom
                                    : static_cast<int32_t>(src_desc.Height);
    if (clip_left >= clip_right || clip_top >= clip_bottom) {
        return false; // Imlec bu monitorun disinda
    }

    const uint32_t box_w = static_cast<uint32_t>(clip_right - clip_left);
    const uint32_t box_h = static_cast<uint32_t>(clip_bottom - clip_top);

    // Calisma (composited) dokusunu hazirla ve masaustunu GPU uzerinde kopyala.
    if (composited_texture_) {
        D3D11_TEXTURE2D_DESC cd{};
        composited_texture_->GetDesc(&cd);
        if (cd.Width != src_desc.Width || cd.Height != src_desc.Height || cd.Format != src_desc.Format) {
            composited_texture_.Reset();
        }
    }
    if (!composited_texture_) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = src_desc.Width;
        desc.Height = src_desc.Height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = src_desc.Format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &composited_texture_))) {
            return false;
        }
    }
    context_->CopyResource(composited_texture_.Get(), source);

    // Sadece kucuk imlec bolgesini (ornek: 32x32 px) CPU staging dokusuna al.
    if (!cursor_staging_ || cursor_staging_w_ < box_w || cursor_staging_h_ < box_h ||
        cursor_staging_fmt_ != src_desc.Format) {
        cursor_staging_.Reset();
        const uint32_t sw = (box_w > 128u) ? box_w : 128u;
        const uint32_t sh = (box_h > 128u) ? box_h : 128u;
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = sw;
        sd.Height = sh;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = src_desc.Format;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device_->CreateTexture2D(&sd, nullptr, &cursor_staging_))) {
            return false;
        }
        cursor_staging_w_ = sw;
        cursor_staging_h_ = sh;
        cursor_staging_fmt_ = src_desc.Format;
    }

    D3D11_BOX src_box{
        static_cast<UINT>(clip_left),
        static_cast<UINT>(clip_top),
        0,
        static_cast<UINT>(clip_right),
        static_cast<UINT>(clip_bottom),
        1,
    };
    context_->CopySubresourceRegion(
        cursor_staging_.Get(), 0, 0, 0, 0, composited_texture_.Get(), 0, &src_box);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(cursor_staging_.Get(), 0, D3D11_MAP_READ_WRITE, 0, &mapped))) {
        return false;
    }

    const uint8_t* shape = cached_pointer_shape_.pixels.data();
    const size_t shape_size = cached_pointer_shape_.pixels.size();
    auto* dst_base = static_cast<uint8_t*>(mapped.pData);

    for (uint32_t y = 0; y < box_h; ++y) {
        const uint32_t sy = static_cast<uint32_t>(clip_top - dst_top) + y;
        uint8_t* dst_row = dst_base + static_cast<size_t>(y) * mapped.RowPitch;

        for (uint32_t x = 0; x < box_w; ++x) {
            const uint32_t sx = static_cast<uint32_t>(clip_left - dst_left) + x;
            uint8_t* px = dst_row + static_cast<size_t>(x) * 4u;

            if (ps.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
                const size_t off = static_cast<size_t>(sy) * ps.Pitch + static_cast<size_t>(sx) * 4u;
                if (off + 4u > shape_size) continue;
                const uint32_t a = shape[off + 3];
                if (a == 0u) continue;
                if (a == 255u) {
                    px[0] = shape[off + 0];
                    px[1] = shape[off + 1];
                    px[2] = shape[off + 2];
                    px[3] = 255u;
                } else {
                    const uint32_t inv = 255u - a;
                    px[0] = static_cast<uint8_t>((shape[off + 0] * a + px[0] * inv) / 255u);
                    px[1] = static_cast<uint8_t>((shape[off + 1] * a + px[1] * inv) / 255u);
                    px[2] = static_cast<uint8_t>((shape[off + 2] * a + px[2] * inv) / 255u);
                    px[3] = 255u;
                }
            } else if (ps.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
                const size_t off = static_cast<size_t>(sy) * ps.Pitch + static_cast<size_t>(sx) * 4u;
                if (off + 4u > shape_size) continue;
                if (shape[off + 3] == 0u) {
                    px[0] = shape[off + 0];
                    px[1] = shape[off + 1];
                    px[2] = shape[off + 2];
                    px[3] = 255u;
                } else {
                    px[0] ^= shape[off + 0];
                    px[1] ^= shape[off + 1];
                    px[2] ^= shape[off + 2];
                    px[3] = 255u;
                }
            } else if (is_mono) {
                const size_t and_off = static_cast<size_t>(sy) * ps.Pitch + (sx / 8u);
                const size_t xor_off = static_cast<size_t>(sy + cur_h) * ps.Pitch + (sx / 8u);
                if (xor_off >= shape_size) continue;
                const uint8_t mask = static_cast<uint8_t>(0x80u >> (sx & 7u));
                const bool and_bit = (shape[and_off] & mask) != 0;
                const bool xor_bit = (shape[xor_off] & mask) != 0;
                if (!and_bit && !xor_bit) {
                    px[0] = px[1] = px[2] = 0u;
                    px[3] = 255u;
                } else if (!and_bit && xor_bit) {
                    px[0] = px[1] = px[2] = 255u;
                    px[3] = 255u;
                } else if (and_bit && xor_bit) {
                    px[0] = static_cast<uint8_t>(255u - px[0]);
                    px[1] = static_cast<uint8_t>(255u - px[1]);
                    px[2] = static_cast<uint8_t>(255u - px[2]);
                    px[3] = 255u;
                }
            }
        }
    }

    context_->Unmap(cursor_staging_.Get(), 0);

    // Guncellenmis kucuk imlec kutusunu GPU'daki composited dokuya geri yaz.
    D3D11_BOX staging_box{0, 0, 0, box_w, box_h, 1};
    context_->CopySubresourceRegion(
        composited_texture_.Get(), 0,
        static_cast<UINT>(clip_left), static_cast<UINT>(clip_top), 0,
        cursor_staging_.Get(), 0, &staging_box);

    *out_composited = composited_texture_.Get();
    return true;
}

void CaptureDXGI::ReleaseFrame() {
    if (frame_acquired_ && duplication_ != nullptr) {
        const HRESULT hr = duplication_->ReleaseFrame();
        // ACCESS_LOST / INVALID_CALL: kare zaten gecersiz olmus olabilir; yut.
        if (FAILED(hr) && hr != DXGI_ERROR_ACCESS_LOST && hr != DXGI_ERROR_INVALID_CALL) {
            last_error_ = FormatHResult("IDXGIOutputDuplication::ReleaseFrame", hr);
        }
    }
    acquired_texture_.Reset();
    frame_acquired_ = false;
    pointer_shape_buffer_size_ = 0;
}

bool CaptureDXGI::GetPointerShape(PointerShape* out_shape, std::string* error_message) {
    if (out_shape == nullptr) {
        return Fail("GetPointerShape: null output pointer", error_message);
    }
    *out_shape = PointerShape{};

    if (frame_acquired_ == false || duplication_ == nullptr) {
        return Fail("GetPointerShape must be called between AcquireFrame and ReleaseFrame",
                    error_message);
    }
    if (include_pointer_ == false) {
        return Fail("GetPointerShape: pointer capture is disabled for this instance",
                    error_message);
    }
    if (pointer_shape_buffer_size_ == 0) {
        return Fail("GetPointerShape: pointer shape was not updated in the current frame",
                    error_message);
    }

    UINT buffer_size = pointer_shape_buffer_size_;
    for (int attempt = 0; attempt < 2; ++attempt) {
        out_shape->pixels.resize(buffer_size);
        UINT required = 0;
        DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info{};
        const HRESULT hr = duplication_->GetFramePointerShape(
            buffer_size, out_shape->pixels.data(), &required, &shape_info);

        if (hr == DXGI_ERROR_MORE_DATA && required > buffer_size) {
            buffer_size = required; // surucu beklenenden buyuk tampon istedi
            continue;
        }
        if (FAILED(hr)) {
            out_shape->pixels.clear();
            return Fail(FormatHResult("IDXGIOutputDuplication::GetFramePointerShape", hr),
                        error_message);
        }

        if (required > 0 && required <= buffer_size) {
            out_shape->pixels.resize(required);
        }
        out_shape->info = shape_info;
        return true;
    }

    out_shape->pixels.clear();
    return Fail("GetFramePointerShape: buffer size changed unexpectedly", error_message);
}

bool CaptureDXGI::CopyTexture(ID3D11Texture2D* source,
                              ID3D11Texture2D* destination,
                              std::string* error_message) {
    if (source == nullptr || destination == nullptr || context_ == nullptr ||
        device_ == nullptr) {
        return Fail("CopyTexture: null argument or capture is not initialized",
                    error_message);
    }

    D3D11_TEXTURE2D_DESC src_desc{};
    D3D11_TEXTURE2D_DESC dst_desc{};
    source->GetDesc(&src_desc);
    destination->GetDesc(&dst_desc);
    if (src_desc.Width != dst_desc.Width || src_desc.Height != dst_desc.Height ||
        src_desc.Format != dst_desc.Format) {
        return Fail("CopyTexture: source and destination descriptors do not match",
                    error_message);
    }

    context_->CopyResource(destination, source);

    // GPU komutu asenkron calisir; kaldirma/cikarma hatasini burada yakala.
    const HRESULT removed = device_->GetDeviceRemovedReason();
    if (FAILED(removed)) {
        return Fail(FormatHResult("ID3D11Device removed after CopyResource", removed),
                    error_message);
    }
    return true;
}

bool CaptureDXGI::CopyToOwnedTexture(ID3D11Texture2D* source,
                                     ID3D11Texture2D** out_copy,
                                     std::string* error_message) {
    if (out_copy != nullptr) {
        *out_copy = nullptr;
    }
    if (out_copy == nullptr || source == nullptr || device_ == nullptr) {
        return Fail("CopyToOwnedTexture: null argument or capture is not initialized",
                    error_message);
    }

    D3D11_TEXTURE2D_DESC source_desc{};
    source->GetDesc(&source_desc);

    D3D11_TEXTURE2D_DESC desc = source_desc;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags = 0; // tuketici (encoder) kendi flag'lerini kendi dokusunda belirler
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.ArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;

    ComPtr<ID3D11Texture2D> copy;
    const HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &copy);
    if (FAILED(hr) || copy == nullptr) {
        return Fail(FormatHResult("ID3D11Device::CreateTexture2D (owned copy)", hr),
                    error_message);
    }
    if (!CopyTexture(source, copy.Get(), error_message)) {
        return false;
    }

    *out_copy = copy.Detach(); // AddRef'li; cagiran Release() etmeli
    return true;
}

bool CaptureDXGI::Reset(std::string* error_message) {
    // AccessLost sonrasi en guvenilir yol tam yeniden kurulumdur: device ve
    // duplication yeni moda gore bastan olusturulur. Istatistikler korunur.
    const uint32_t monitor_index = monitor_index_;
    const bool include_pointer = include_pointer_;

    ReleaseFrame();
    duplication_.Reset();
    context_.Reset();
    device_.Reset();

    std::string reset_error;
    if (Initialize(monitor_index, include_pointer, &reset_error)) {
        return true;
    }
    return Fail(reset_error.empty() ? std::string("Reset failed") : reset_error,
                error_message);
}

ID3D11Device* CaptureDXGI::Device() const noexcept {
    return device_.Get();
}

ID3D11DeviceContext* CaptureDXGI::Context() const noexcept {
    return context_.Get();
}

IDXGIOutputDuplication* CaptureDXGI::Duplication() const noexcept {
    return duplication_.Get();
}

uint32_t CaptureDXGI::MonitorIndex() const noexcept {
    return monitor_index_;
}

uint32_t CaptureDXGI::Width() const noexcept {
    return width_;
}

uint32_t CaptureDXGI::Height() const noexcept {
    return height_;
}

DXGI_FORMAT CaptureDXGI::Format() const noexcept {
    return format_;
}

bool CaptureDXGI::IncludePointer() const noexcept {
    return include_pointer_;
}

const CaptureStatistics& CaptureDXGI::Statistics() const noexcept {
    return stats_;
}

const std::string& CaptureDXGI::LastError() const noexcept {
    return last_error_;
}

bool CaptureDXGI::Fail(const std::string& message, std::string* error_message) {
    last_error_ = message;
    if (error_message != nullptr) {
        *error_message = message;
    }
    return false;
}

} // namespace zcs::capture
