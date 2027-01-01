// ZeroCopyReceiver - D3D11Renderer.h
// ---------------------------------------------------------------------------
// Verilen Win32 HWND penceresine Direct3D11 Flip-Discard SwapChain uzerinden
// sifir kopya (zero-copy) ve V-Sync beklemeden goruntu basan cizim modulu.
//
// Video cozucu (D3D11VA) bu modulun ID3D11Device nesnesini paylasir; cozulen
// NV12/BGRA doku dilimi VideoProcessorBlt ile dogrudan GPU icinde back buffer
// uzerine aktarilir ve DXGI_PRESENT_ALLOW_TEARING ile aninda gosterilir.
// ---------------------------------------------------------------------------
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace zcr {

class D3D11Renderer final {
public:
    D3D11Renderer();
    ~D3D11Renderer();

    D3D11Renderer(const D3D11Renderer&) = delete;
    D3D11Renderer& operator=(const D3D11Renderer&) = delete;

    // D3D11 cihazi ve HWND icin DXGI_SWAP_EFFECT_FLIP_DISCARD SwapChain kurar.
    bool Initialize(HWND hwnd, bool vsync, std::string* error_message = nullptr);
    void Shutdown();

    bool IsInitialized() const noexcept;
    ID3D11Device* Device() const noexcept;
    ID3D11DeviceContext* Context() const noexcept;

    // GPU dokusunu (ornek: D3D11VA ciktisi NV12 texture array veya BGRA doku)
    // dogrudan swap chain back buffer'ina cizer ve ekrana basar.
    bool RenderTexture(ID3D11Texture2D* texture,
                       uint32_t array_slice,
                       uint32_t src_width,
                       uint32_t src_height,
                       std::string* error_message = nullptr);

    // Yazilim (CPU) NV12 veya BGRA verisi icin yedek yol (fallback).
    bool RenderNV12Cpu(const uint8_t* y_plane, int y_stride,
                       const uint8_t* uv_plane, int uv_stride,
                       uint32_t width, uint32_t height,
                       std::string* error_message = nullptr);

    bool RenderBgraCpu(const uint8_t* data, int stride,
                       uint32_t width, uint32_t height,
                       std::string* error_message = nullptr);

    std::string LastError() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace zcr
