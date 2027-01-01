// ZeroCopyReceiver - D3D11Renderer.cpp
// ---------------------------------------------------------------------------
// Direct3D11 Flip-Discard SwapChain + VideoProcessorBlt (GPU zero-copy)
// ---------------------------------------------------------------------------
#include "receiver/D3D11Renderer.h"

#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace zcr {

using Microsoft::WRL::ComPtr;

namespace {

std::string FormatHr(const char* what, HRESULT hr) {
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string(what) + " failed (HRESULT=" + buf + ")";
}

void QueryClientSize(HWND hwnd, uint32_t* out_w, uint32_t* out_h) {
    RECT rc{};
    if (hwnd != nullptr && GetClientRect(hwnd, &rc)) {
        const long w = rc.right - rc.left;
        const long h = rc.bottom - rc.top;
        *out_w = w > 1 ? static_cast<uint32_t>(w) : 1280u;
        *out_h = h > 1 ? static_cast<uint32_t>(h) : 720u;
        return;
    }
    *out_w = 1280u;
    *out_h = 720u;
}

} // namespace

struct D3D11Renderer::Impl {
    HWND hwnd = nullptr;
    bool vsync = false;
    bool tearing_supported = false;
    bool initialized = false;

    uint32_t swap_width = 0;
    uint32_t swap_height = 0;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIFactory2> factory;
    ComPtr<IDXGISwapChain1> swap_chain;

    ComPtr<ID3D11VideoDevice> video_device;
    ComPtr<ID3D11VideoContext> video_context;
    ComPtr<ID3D11VideoProcessorEnumerator> vp_enum;
    ComPtr<ID3D11VideoProcessor> video_processor;
    ComPtr<ID3D11VideoProcessorOutputView> vp_output_view;
    ID3D11Texture2D* cached_back_buffer = nullptr;

    uint32_t vp_src_w = 0;
    uint32_t vp_src_h = 0;
    uint32_t vp_dst_w = 0;
    uint32_t vp_dst_h = 0;

    // Yazilim (CPU) fallback dokusu (GPU default + CPU-write staging cifti)
    ComPtr<ID3D11Texture2D> cpu_texture;
    ComPtr<ID3D11Texture2D> staging_texture;
    DXGI_FORMAT cpu_format = DXGI_FORMAT_UNKNOWN;
    uint32_t cpu_w = 0;
    uint32_t cpu_h = 0;

    std::string last_error;

    bool Fail(const std::string& msg, std::string* error_message) {
        last_error = msg;
        if (error_message != nullptr) {
            *error_message = msg;
        }
        return false;
    }

    bool EnsureSwapChainSize(uint32_t width, uint32_t height, std::string* error_message) {
        if (width == swap_width && height == swap_height) {
            return true;
        }
        vp_output_view.Reset();
        cached_back_buffer = nullptr;

        const UINT flags = tearing_supported ? static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : 0u;
        const HRESULT hr = swap_chain->ResizeBuffers(
            2, width, height, DXGI_FORMAT_B8G8R8A8_UNORM, flags);
        if (FAILED(hr)) {
            return Fail(FormatHr("IDXGISwapChain1::ResizeBuffers", hr), error_message);
        }
        swap_width = width;
        swap_height = height;
        return true;
    }

    bool EnsureVideoProcessor(uint32_t src_w, uint32_t src_h,
                              uint32_t dst_w, uint32_t dst_h,
                              std::string* error_message) {
        if (!video_device) {
            HRESULT hr = device.As(&video_device);
            if (FAILED(hr)) {
                return Fail(FormatHr("QueryInterface(ID3D11VideoDevice)", hr), error_message);
            }
        }
        if (!video_context) {
            HRESULT hr = context.As(&video_context);
            if (FAILED(hr)) {
                return Fail(FormatHr("QueryInterface(ID3D11VideoContext)", hr), error_message);
            }
        }
        if (video_processor && vp_enum &&
            vp_src_w == src_w && vp_src_h == src_h &&
            vp_dst_w == dst_w && vp_dst_h == dst_h) {
            return true;
        }

        video_processor.Reset();
        vp_enum.Reset();
        vp_output_view.Reset();
        cached_back_buffer = nullptr;

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputWidth = src_w;
        desc.InputHeight = src_h;
        desc.OutputWidth = dst_w;
        desc.OutputHeight = dst_h;
        desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        HRESULT hr = video_device->CreateVideoProcessorEnumerator(&desc, &vp_enum);
        if (FAILED(hr)) {
            return Fail(FormatHr("CreateVideoProcessorEnumerator", hr), error_message);
        }
        hr = video_device->CreateVideoProcessor(vp_enum.Get(), 0, &video_processor);
        if (FAILED(hr)) {
            return Fail(FormatHr("CreateVideoProcessor", hr), error_message);
        }
        vp_src_w = src_w;
        vp_src_h = src_h;
        vp_dst_w = dst_w;
        vp_dst_h = dst_h;
        return true;
    }

    bool EnsureOutputView(ID3D11Texture2D* back_buffer, std::string* error_message) {
        if (vp_output_view && cached_back_buffer == back_buffer) {
            return true;
        }
        vp_output_view.Reset();
        cached_back_buffer = nullptr;

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out_desc{};
        out_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        out_desc.Texture2D.MipSlice = 0;

        const HRESULT hr = video_device->CreateVideoProcessorOutputView(
            back_buffer, vp_enum.Get(), &out_desc, &vp_output_view);
        if (FAILED(hr)) {
            return Fail(FormatHr("CreateVideoProcessorOutputView", hr), error_message);
        }
        cached_back_buffer = back_buffer;
        return true;
    }

    bool EnsureCpuTexture(DXGI_FORMAT fmt, uint32_t width, uint32_t height,
                          std::string* error_message) {
        if (fmt == DXGI_FORMAT_NV12) {
            width = (width + 1u) & ~1u;
            height = (height + 1u) & ~1u;
        }
        if (cpu_texture && staging_texture &&
            cpu_format == fmt && cpu_w == width && cpu_h == height) {
            return true;
        }
        cpu_texture.Reset();
        staging_texture.Reset();

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = fmt;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        HRESULT hr = device->CreateTexture2D(&desc, nullptr, &cpu_texture);
        if (FAILED(hr)) {
            return Fail(FormatHr("CreateTexture2D(CPU default)", hr), error_message);
        }

        D3D11_TEXTURE2D_DESC stage_desc = desc;
        stage_desc.Usage = D3D11_USAGE_STAGING;
        stage_desc.BindFlags = 0;
        stage_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

        hr = device->CreateTexture2D(&stage_desc, nullptr, &staging_texture);
        if (FAILED(hr)) {
            cpu_texture.Reset();
            return Fail(FormatHr("CreateTexture2D(CPU staging)", hr), error_message);
        }

        cpu_format = fmt;
        cpu_w = width;
        cpu_h = height;
        return true;
    }
};

D3D11Renderer::D3D11Renderer()
    : impl_(std::make_unique<Impl>()) {}

D3D11Renderer::~D3D11Renderer() {
    Shutdown();
}

bool D3D11Renderer::Initialize(HWND hwnd, bool vsync, std::string* error_message) {
    Shutdown();

    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return impl_->Fail("Invalid HWND handle", error_message);
    }

    impl_->hwnd = hwnd;
    impl_->vsync = vsync;

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    D3D_FEATURE_LEVEL actual_level = D3D_FEATURE_LEVEL_11_0;

    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
        levels, static_cast<UINT>(sizeof(levels) / sizeof(levels[0])),
        D3D11_SDK_VERSION,
        &impl_->device, &actual_level, &impl_->context);
    if (FAILED(hr)) {
        // VIDEO_SUPPORT olmadan tekrar dene (eski suruculer)
        flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            levels, static_cast<UINT>(sizeof(levels) / sizeof(levels[0])),
            D3D11_SDK_VERSION,
            &impl_->device, &actual_level, &impl_->context);
        if (FAILED(hr)) {
            return impl_->Fail(FormatHr("D3D11CreateDevice", hr), error_message);
        }
    }

    // D3D11VA decode thread'i ve render thread'i icin multithread korumasi
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(impl_->device.As(&mt)) && mt) {
        mt->SetMultithreadProtected(TRUE);
    }

    ComPtr<IDXGIDevice> dxgi_device;
    hr = impl_->device.As(&dxgi_device);
    if (FAILED(hr)) {
        Shutdown();
        return impl_->Fail(FormatHr("QueryInterface(IDXGIDevice)", hr), error_message);
    }

    ComPtr<IDXGIAdapter> adapter;
    hr = dxgi_device->GetAdapter(&adapter);
    if (FAILED(hr)) {
        Shutdown();
        return impl_->Fail(FormatHr("IDXGIDevice::GetAdapter", hr), error_message);
    }

    hr = adapter->GetParent(IID_PPV_ARGS(&impl_->factory));
    if (FAILED(hr)) {
        Shutdown();
        return impl_->Fail(FormatHr("IDXGIAdapter::GetParent(IDXGIFactory2)", hr), error_message);
    }

    // DXGI_FEATURE_PRESENT_ALLOW_TEARING kontrolu (V-Sync kapali sifir gecikme)
    ComPtr<IDXGIFactory5> factory5;
    BOOL allow_tearing = FALSE;
    if (SUCCEEDED(impl_->factory.As(&factory5)) && factory5) {
        if (SUCCEEDED(factory5->CheckFeatureSupport(
                DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow_tearing, sizeof(allow_tearing)))) {
            impl_->tearing_supported = (allow_tearing == TRUE);
        }
    }

    uint32_t w = 0;
    uint32_t h = 0;
    QueryClientSize(hwnd, &w, &h);

    DXGI_SWAP_CHAIN_DESC1 sc_desc{};
    sc_desc.Width = w;
    sc_desc.Height = h;
    sc_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sc_desc.Stereo = FALSE;
    sc_desc.SampleDesc.Count = 1;
    sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc_desc.BufferCount = 2;
    sc_desc.Scaling = DXGI_SCALING_STRETCH;
    sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sc_desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sc_desc.Flags = impl_->tearing_supported ? static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : 0u;

    hr = impl_->factory->CreateSwapChainForHwnd(
        impl_->device.Get(), hwnd, &sc_desc, nullptr, nullptr, &impl_->swap_chain);
    if (FAILED(hr)) {
        Shutdown();
        return impl_->Fail(FormatHr("CreateSwapChainForHwnd", hr), error_message);
    }

    // Alt+Enter varsayilan fullscreen yakalamasini kapat
    impl_->factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    impl_->swap_width = w;
    impl_->swap_height = h;
    impl_->initialized = true;
    impl_->last_error.clear();
    return true;
}

void D3D11Renderer::Shutdown() {
    if (!impl_) {
        return;
    }
    impl_->staging_texture.Reset();
    impl_->cpu_texture.Reset();
    impl_->vp_output_view.Reset();
    impl_->cached_back_buffer = nullptr;
    impl_->video_processor.Reset();
    impl_->vp_enum.Reset();
    impl_->video_context.Reset();
    impl_->video_device.Reset();
    impl_->swap_chain.Reset();
    impl_->factory.Reset();
    impl_->context.Reset();
    impl_->device.Reset();
    impl_->hwnd = nullptr;
    impl_->swap_width = 0;
    impl_->swap_height = 0;
    impl_->vp_src_w = 0;
    impl_->vp_src_h = 0;
    impl_->vp_dst_w = 0;
    impl_->vp_dst_h = 0;
    impl_->initialized = false;
}

bool D3D11Renderer::IsInitialized() const noexcept {
    return impl_ && impl_->initialized;
}

ID3D11Device* D3D11Renderer::Device() const noexcept {
    return impl_ ? impl_->device.Get() : nullptr;
}

ID3D11DeviceContext* D3D11Renderer::Context() const noexcept {
    return impl_ ? impl_->context.Get() : nullptr;
}

bool D3D11Renderer::RenderTexture(ID3D11Texture2D* texture,
                                  uint32_t array_slice,
                                  uint32_t src_width,
                                  uint32_t src_height,
                                  std::string* error_message) {
    if (!impl_->initialized || texture == nullptr) {
        return impl_->Fail("Renderer not initialized or null texture", error_message);
    }

    D3D11_TEXTURE2D_DESC tex_desc{};
    texture->GetDesc(&tex_desc);
    const uint32_t sw = src_width > 0 ? (std::min)(src_width, tex_desc.Width) : tex_desc.Width;
    const uint32_t sh = src_height > 0 ? (std::min)(src_height, tex_desc.Height) : tex_desc.Height;

    uint32_t dst_w = 0;
    uint32_t dst_h = 0;
    QueryClientSize(impl_->hwnd, &dst_w, &dst_h);
    if (!impl_->EnsureSwapChainSize(dst_w, dst_h, error_message)) {
        return false;
    }

    ComPtr<ID3D11Texture2D> back_buffer;
    HRESULT hr = impl_->swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer));
    if (FAILED(hr)) {
        return impl_->Fail(FormatHr("IDXGISwapChain1::GetBuffer", hr), error_message);
    }

    // BGRA ve boyutlar esitse dogrudan GPU kopyasi (en hizli yol)
    if (tex_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM &&
        sw == dst_w && sh == dst_h) {
        D3D11_BOX box{0, 0, 0, sw, sh, 1};
        impl_->context->CopySubresourceRegion(
            back_buffer.Get(), 0, 0, 0, 0, texture, array_slice, &box);
    } else {
        // NV12 -> BGRA veya olcekleme: ID3D11VideoProcessorBlt (tamamen GPU uzerinde)
        if (!impl_->EnsureVideoProcessor(sw, sh, dst_w, dst_h, error_message)) {
            return false;
        }
        if (!impl_->EnsureOutputView(back_buffer.Get(), error_message)) {
            return false;
        }

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC in_desc{};
        in_desc.FourCC = 0;
        in_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        in_desc.Texture2D.MipSlice = 0;
        in_desc.Texture2D.ArraySlice = array_slice;

        ComPtr<ID3D11VideoProcessorInputView> input_view;
        hr = impl_->video_device->CreateVideoProcessorInputView(
            texture, impl_->vp_enum.Get(), &in_desc, &input_view);
        if (FAILED(hr)) {
            // Bazi suruculer D3D11VA texture array dilimini dogrudan VP girisi
            // olarak kabul etmeyebilir: uyumlu DEFAULT dokuya GPU ici kopyala.
            if (impl_->EnsureCpuTexture(tex_desc.Format, tex_desc.Width, tex_desc.Height, nullptr)) {
                D3D11_BOX copy_box{0, 0, 0, tex_desc.Width, tex_desc.Height, 1};
                impl_->context->CopySubresourceRegion(
                    impl_->cpu_texture.Get(), 0, 0, 0, 0, texture, array_slice, &copy_box);
                in_desc.Texture2D.ArraySlice = 0;
                hr = impl_->video_device->CreateVideoProcessorInputView(
                    impl_->cpu_texture.Get(), impl_->vp_enum.Get(), &in_desc, &input_view);
            }
            if (FAILED(hr)) {
                return impl_->Fail(FormatHr("CreateVideoProcessorInputView", hr), error_message);
            }
        }

        RECT src_rect{0, 0, static_cast<LONG>(sw), static_cast<LONG>(sh)};
        RECT dst_rect{0, 0, static_cast<LONG>(dst_w), static_cast<LONG>(dst_h)};
        impl_->video_context->VideoProcessorSetStreamSourceRect(
            impl_->video_processor.Get(), 0, TRUE, &src_rect);
        impl_->video_context->VideoProcessorSetStreamDestRect(
            impl_->video_processor.Get(), 0, TRUE, &dst_rect);
        impl_->video_context->VideoProcessorSetOutputTargetRect(
            impl_->video_processor.Get(), TRUE, &dst_rect);

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = input_view.Get();

        hr = impl_->video_context->VideoProcessorBlt(
            impl_->video_processor.Get(),
            impl_->vp_output_view.Get(),
            0, 1, &stream);
        if (FAILED(hr)) {
            return impl_->Fail(FormatHr("VideoProcessorBlt", hr), error_message);
        }
    }

    const UINT sync_interval = impl_->vsync ? 1u : 0u;
    const UINT present_flags = (!impl_->vsync && impl_->tearing_supported)
                                   ? DXGI_PRESENT_ALLOW_TEARING
                                   : 0u;
    hr = impl_->swap_chain->Present(sync_interval, present_flags);
    if (FAILED(hr)) {
        return impl_->Fail(FormatHr("IDXGISwapChain1::Present", hr), error_message);
    }
    return true;
}

bool D3D11Renderer::RenderNV12Cpu(const uint8_t* y_plane, int y_stride,
                                  const uint8_t* uv_plane, int uv_stride,
                                  uint32_t width, uint32_t height,
                                  std::string* error_message) {
    if (!impl_->initialized || y_plane == nullptr || uv_plane == nullptr ||
        width == 0 || height == 0 || y_stride == 0 || uv_stride == 0) {
        return impl_->Fail("RenderNV12Cpu: invalid input", error_message);
    }
    if (!impl_->EnsureCpuTexture(DXGI_FORMAT_NV12, width, height, error_message)) {
        return false;
    }

    // Staging doku + Map/Unmap ile surucunun istedigi RowPitch hizalamasina
    // birebir uyarak Y ve UV duzlemlerini yukle (UpdateSubresource NV12 sorununu onler).
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hr = impl_->context->Map(
        impl_->staging_texture.Get(), 0, D3D11_MAP_WRITE, 0, &mapped);
    if (FAILED(hr)) {
        return impl_->Fail(FormatHr("ID3D11DeviceContext::Map(NV12 staging)", hr), error_message);
    }

    auto* dst = static_cast<uint8_t*>(mapped.pData);
    const size_t dst_pitch = mapped.RowPitch;
    const size_t tex_h = impl_->cpu_h;
    const size_t uv_h = (height + 1u) / 2u;
    const size_t copy_w = width;

    // Y duzlemi (width x height)
    for (uint32_t r = 0; r < height; ++r) {
        const uint8_t* src_row = y_plane + static_cast<ptrdiff_t>(r) * y_stride;
        std::memcpy(dst + r * dst_pitch, src_row, copy_w);
    }

    // UV duzlemi (NV12'de tex_h satir sonra baslar, satirlar arası offset yine dst_pitch)
    uint8_t* dst_uv = dst + tex_h * dst_pitch;
    const size_t copy_uv_w = (width + 1u) & ~1u;
    for (size_t r = 0; r < uv_h; ++r) {
        const uint8_t* src_row = uv_plane + static_cast<ptrdiff_t>(r) * uv_stride;
        const size_t uv_bytes = (std::min)(copy_uv_w, static_cast<size_t>(uv_stride > 0 ? uv_stride : -uv_stride));
        std::memcpy(dst_uv + r * dst_pitch, src_row, uv_bytes);
    }

    impl_->context->Unmap(impl_->staging_texture.Get(), 0);
    impl_->context->CopyResource(impl_->cpu_texture.Get(), impl_->staging_texture.Get());

    return RenderTexture(impl_->cpu_texture.Get(), 0, width, height, error_message);
}

bool D3D11Renderer::RenderBgraCpu(const uint8_t* data, int stride,
                                  uint32_t width, uint32_t height,
                                  std::string* error_message) {
    if (!impl_->initialized || data == nullptr || width == 0 || height == 0 || stride == 0) {
        return impl_->Fail("RenderBgraCpu: invalid input", error_message);
    }
    if (!impl_->EnsureCpuTexture(DXGI_FORMAT_B8G8R8A8_UNORM, width, height, error_message)) {
        return false;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hr = impl_->context->Map(
        impl_->staging_texture.Get(), 0, D3D11_MAP_WRITE, 0, &mapped);
    if (FAILED(hr)) {
        return impl_->Fail(FormatHr("ID3D11DeviceContext::Map(BGRA staging)", hr), error_message);
    }

    auto* dst = static_cast<uint8_t*>(mapped.pData);
    const size_t dst_pitch = mapped.RowPitch;
    const size_t row_bytes = static_cast<size_t>(width) * 4u;
    for (uint32_t r = 0; r < height; ++r) {
        const uint8_t* src_row = data + static_cast<ptrdiff_t>(r) * stride;
        std::memcpy(dst + r * dst_pitch, src_row, row_bytes);
    }

    impl_->context->Unmap(impl_->staging_texture.Get(), 0);
    impl_->context->CopyResource(impl_->cpu_texture.Get(), impl_->staging_texture.Get());

    return RenderTexture(impl_->cpu_texture.Get(), 0, width, height, error_message);
}

std::string D3D11Renderer::LastError() const {
    return impl_ ? impl_->last_error : std::string{};
}

} // namespace zcr
