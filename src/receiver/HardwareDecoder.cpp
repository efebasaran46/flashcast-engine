// ZeroCopyReceiver - HardwareDecoder.cpp
// ---------------------------------------------------------------------------
// FFmpeg D3D11VA / DXVA2 / Software donanim hizlandirmali video cozucu.
// ---------------------------------------------------------------------------
#include "receiver/HardwareDecoder.h"

#include <cstring>
#include <string>
#include <vector>

#if defined(ZCR_HAVE_FFMPEG)
#include <d3d11.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/pixfmt.h>
#if defined(ZCR_HAVE_SWSCALE)
#include <libswscale/swscale.h>
#endif
}
#endif

namespace zcr {

// ---------------------------------------------------------------------------
// Annex-B yardimcilari (FFmpeg olsun olmasin her zaman kullanilabilir)
// ---------------------------------------------------------------------------
DecoderCodec HardwareDecoder::DetectCodecFromAnnexB(const uint8_t* data, size_t size) {
    if (data == nullptr || size < 4) {
        return DecoderCodec::Auto;
    }
    bool saw_h264_sps = false;
    bool saw_h264_pps = false;
    bool saw_hevc_vps = false;
    bool saw_hevc_sps = false;

    size_t i = 0;
    while (i + 3 <= size) {
        size_t sc = 0;
        if (data[i] == 0 && data[i + 1] == 0) {
            if (data[i + 2] == 1) {
                sc = 3;
            } else if (i + 4 <= size && data[i + 2] == 0 && data[i + 3] == 1) {
                sc = 4;
            }
        }
        if (sc == 0) {
            ++i;
            continue;
        }
        const size_t pos = i + sc;
        if (pos < size) {
            const uint8_t b = data[pos];
            const uint8_t h264_type = b & 0x1Fu;
            const uint8_t hevc_type = (b >> 1) & 0x3Fu;

            if (h264_type == 7) saw_h264_sps = true;
            else if (h264_type == 8) saw_h264_pps = true;

            if (hevc_type == 32) saw_hevc_vps = true;
            else if (hevc_type == 33) saw_hevc_sps = true;
        }
        i = pos + 1;
    }

    if (saw_hevc_vps && saw_hevc_sps) return DecoderCodec::Hevc;
    if (saw_h264_sps && saw_h264_pps) return DecoderCodec::H264;
    return DecoderCodec::Auto;
}

bool HardwareDecoder::ContainsIdrNal(const uint8_t* data, size_t size, DecoderCodec codec) {
    if (data == nullptr || size < 4) {
        return false;
    }
    size_t i = 0;
    while (i + 3 <= size) {
        size_t sc = 0;
        if (data[i] == 0 && data[i + 1] == 0) {
            if (data[i + 2] == 1) {
                sc = 3;
            } else if (i + 4 <= size && data[i + 2] == 0 && data[i + 3] == 1) {
                sc = 4;
            }
        }
        if (sc == 0) {
            ++i;
            continue;
        }
        const size_t pos = i + sc;
        if (pos < size) {
            const uint8_t b = data[pos];
            if (codec == DecoderCodec::H264 || codec == DecoderCodec::Auto) {
                const uint8_t t = b & 0x1Fu;
                if (t == 5) return true;
            }
            if (codec == DecoderCodec::Hevc || codec == DecoderCodec::Auto) {
                const uint8_t t = (b >> 1) & 0x3Fu;
                if (t == 19 || t == 20) return true;
            }
        }
        i = pos + 1;
    }
    return false;
}

#if defined(ZCR_HAVE_FFMPEG)

namespace {

std::string AvErr(const char* what, int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(errnum, buf, sizeof(buf));
    return std::string(what) + " failed: " + buf + " (" + std::to_string(errnum) + ")";
}

enum AVPixelFormat GetD3D11Format(AVCodecContext* /*ctx*/, const enum AVPixelFormat* pix_fmts) {
    for (const enum AVPixelFormat* p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_D3D11) {
            return *p;
        }
    }
    return AV_PIX_FMT_NONE;
}

enum AVPixelFormat GetDxva2Format(AVCodecContext* /*ctx*/, const enum AVPixelFormat* pix_fmts) {
    for (const enum AVPixelFormat* p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_DXVA2_VLD) {
            return *p;
        }
    }
    return AV_PIX_FMT_NONE;
}

} // namespace

struct HardwareDecoder::Impl {
    AVCodecContext* codec_ctx = nullptr;
    AVBufferRef* hw_device_ctx = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    AVFrame* sw_frame = nullptr;

#if defined(ZCR_HAVE_SWSCALE)
    SwsContext* sws_ctx = nullptr;
    int sws_src_w = 0;
    int sws_src_h = 0;
    AVPixelFormat sws_src_fmt = AV_PIX_FMT_NONE;
    std::vector<uint8_t> bgra_buf;
#endif
    std::vector<uint8_t> nv12_uv_buf;

    DecoderCodec codec = DecoderCodec::Auto;
    DecoderBackend backend = DecoderBackend::None;
    bool initialized = false;
    std::string last_error;

    bool Fail(const std::string& msg, std::string* error_message) {
        last_error = msg;
        if (error_message != nullptr) {
            *error_message = msg;
        }
        return false;
    }

    void Release() {
#if defined(ZCR_HAVE_SWSCALE)
        if (sws_ctx != nullptr) {
            sws_freeContext(sws_ctx);
            sws_ctx = nullptr;
        }
        sws_src_w = 0;
        sws_src_h = 0;
        sws_src_fmt = AV_PIX_FMT_NONE;
        bgra_buf.clear();
#endif
        nv12_uv_buf.clear();
        if (sw_frame != nullptr) {
            av_frame_free(&sw_frame);
        }
        if (frame != nullptr) {
            av_frame_free(&frame);
        }
        if (packet != nullptr) {
            av_packet_free(&packet);
        }
        if (codec_ctx != nullptr) {
            avcodec_free_context(&codec_ctx);
        }
        if (hw_device_ctx != nullptr) {
            av_buffer_unref(&hw_device_ctx);
        }
        backend = DecoderBackend::None;
        initialized = false;
    }

    bool TryOpenD3D11VA(const AVCodec* dec, ID3D11Device* d3d_device) {
        if (d3d_device == nullptr) {
            return false;
        }
        AVBufferRef* hw_ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
        if (hw_ref == nullptr) {
            return false;
        }
        auto* dev_ctx = reinterpret_cast<AVHWDeviceContext*>(hw_ref->data);
        auto* d3d11_ctx = reinterpret_cast<AVD3D11VADeviceContext*>(dev_ctx->hwctx);
        d3d_device->AddRef();
        d3d11_ctx->device = d3d_device;

        if (av_hwdevice_ctx_init(hw_ref) < 0) {
            av_buffer_unref(&hw_ref);
            return false;
        }

        AVCodecContext* ctx = avcodec_alloc_context3(dec);
        if (ctx == nullptr) {
            av_buffer_unref(&hw_ref);
            return false;
        }
        ctx->hw_device_ctx = av_buffer_ref(hw_ref);
        ctx->get_format = GetD3D11Format;
        ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
        ctx->flags2 |= AV_CODEC_FLAG2_FAST;
        ctx->thread_count = 1;
        ctx->thread_type = 0;

        if (avcodec_open2(ctx, dec, nullptr) < 0) {
            avcodec_free_context(&ctx);
            av_buffer_unref(&hw_ref);
            return false;
        }

        codec_ctx = ctx;
        hw_device_ctx = hw_ref;
        backend = DecoderBackend::D3D11VA;
        return true;
    }

    bool TryOpenDXVA2(const AVCodec* dec) {
        AVBufferRef* hw_ref = nullptr;
        if (av_hwdevice_ctx_create(&hw_ref, AV_HWDEVICE_TYPE_DXVA2, nullptr, nullptr, 0) < 0) {
            return false;
        }
        AVCodecContext* ctx = avcodec_alloc_context3(dec);
        if (ctx == nullptr) {
            av_buffer_unref(&hw_ref);
            return false;
        }
        ctx->hw_device_ctx = av_buffer_ref(hw_ref);
        ctx->get_format = GetDxva2Format;
        ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
        ctx->flags2 |= AV_CODEC_FLAG2_FAST;
        ctx->thread_count = 1;
        ctx->thread_type = 0;

        if (avcodec_open2(ctx, dec, nullptr) < 0) {
            avcodec_free_context(&ctx);
            av_buffer_unref(&hw_ref);
            return false;
        }

        codec_ctx = ctx;
        hw_device_ctx = hw_ref;
        backend = DecoderBackend::DXVA2;
        return true;
    }

    bool TryOpenSoftware(const AVCodec* dec, std::string* error_message) {
        AVCodecContext* ctx = avcodec_alloc_context3(dec);
        if (ctx == nullptr) {
            return Fail("avcodec_alloc_context3 failed", error_message);
        }
        ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
        ctx->flags2 |= AV_CODEC_FLAG2_FAST;
        ctx->thread_count = 1;
        ctx->thread_type = 0;

        const int rc = avcodec_open2(ctx, dec, nullptr);
        if (rc < 0) {
            avcodec_free_context(&ctx);
            return Fail(AvErr("avcodec_open2(software)", rc), error_message);
        }

        codec_ctx = ctx;
        backend = DecoderBackend::Software;
        return true;
    }
};

HardwareDecoder::HardwareDecoder()
    : impl_(std::make_unique<Impl>()) {}

HardwareDecoder::~HardwareDecoder() {
    Shutdown();
}

bool HardwareDecoder::Initialize(ID3D11Device* device,
                                 DecoderCodec codec,
                                 std::string* error_message) {
    Shutdown();

    if (codec == DecoderCodec::Auto) {
        codec = DecoderCodec::H264;
    }
    const AVCodecID av_id = (codec == DecoderCodec::Hevc)
                                ? AV_CODEC_ID_HEVC
                                : AV_CODEC_ID_H264;
    const AVCodec* dec = avcodec_find_decoder(av_id);
    if (dec == nullptr) {
        return impl_->Fail("FFmpeg decoder not found for codec", error_message);
    }

    impl_->packet = av_packet_alloc();
    impl_->frame = av_frame_alloc();
    impl_->sw_frame = av_frame_alloc();
    if (!impl_->packet || !impl_->frame || !impl_->sw_frame) {
        impl_->Release();
        return impl_->Fail("Failed to allocate FFmpeg packet/frame", error_message);
    }

    // 1. Oncelik: D3D11VA (zero-copy)
    bool opened = impl_->TryOpenD3D11VA(dec, device);
    // 2. Yedek: DXVA2
    if (!opened) {
        opened = impl_->TryOpenDXVA2(dec);
    }
    // 3. Son care: Yazilim
    if (!opened) {
        opened = impl_->TryOpenSoftware(dec, error_message);
    }
    if (!opened) {
        impl_->Release();
        return false;
    }

    impl_->codec = codec;
    impl_->initialized = true;
    impl_->last_error.clear();
    return true;
}

void HardwareDecoder::Shutdown() {
    if (impl_) {
        impl_->Release();
    }
}

bool HardwareDecoder::IsInitialized() const noexcept {
    return impl_ && impl_->initialized;
}

DecoderCodec HardwareDecoder::ActiveCodec() const noexcept {
    return impl_ ? impl_->codec : DecoderCodec::Auto;
}

DecoderBackend HardwareDecoder::ActiveBackend() const noexcept {
    return impl_ ? impl_->backend : DecoderBackend::None;
}

const char* HardwareDecoder::BackendName() const noexcept {
    if (!impl_) return "none";
    switch (impl_->backend) {
        case DecoderBackend::D3D11VA: return "d3d11va";
        case DecoderBackend::DXVA2: return "dxva2";
        case DecoderBackend::Software: return "software";
        default: return "none";
    }
}

bool HardwareDecoder::DecodeFrame(const uint8_t* data,
                                  size_t size,
                                  DecodedFrame* out_frame,
                                  bool* has_frame,
                                  std::string* error_message) {
    if (has_frame != nullptr) *has_frame = false;
    if (out_frame != nullptr) *out_frame = DecodedFrame{};

    if (!impl_->initialized || data == nullptr || size == 0 || out_frame == nullptr) {
        return impl_->Fail("DecodeFrame: decoder not initialized or empty input", error_message);
    }

    av_packet_unref(impl_->packet);
    impl_->packet->data = const_cast<uint8_t*>(data);
    impl_->packet->size = static_cast<int>(size);

    int rc = avcodec_send_packet(impl_->codec_ctx, impl_->packet);
    if (rc < 0 && rc != AVERROR(EAGAIN)) {
        return impl_->Fail(AvErr("avcodec_send_packet", rc), error_message);
    }

    av_frame_unref(impl_->frame);
    rc = avcodec_receive_frame(impl_->codec_ctx, impl_->frame);
    if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) {
        return true;
    }
    if (rc < 0) {
        return impl_->Fail(AvErr("avcodec_receive_frame", rc), error_message);
    }

    out_frame->width = static_cast<uint32_t>(impl_->frame->width);
    out_frame->height = static_cast<uint32_t>(impl_->frame->height);

    // D3D11VA zero-copy yolu: data[0] = ID3D11Texture2D*, data[1] = array slice
    if (impl_->frame->format == AV_PIX_FMT_D3D11 && impl_->frame->data[0] != nullptr) {
        out_frame->texture = reinterpret_cast<ID3D11Texture2D*>(impl_->frame->data[0]);
        out_frame->array_slice = static_cast<uint32_t>(
            reinterpret_cast<uintptr_t>(impl_->frame->data[1]));
        out_frame->is_hardware = true;
        if (has_frame != nullptr) *has_frame = true;
        return true;
    }

    // DXVA2 -> CPU NV12 transfer yedek yolu
    const AVFrame* src = impl_->frame;
    if (impl_->frame->format == AV_PIX_FMT_DXVA2_VLD) {
        av_frame_unref(impl_->sw_frame);
        rc = av_hwframe_transfer_data(impl_->sw_frame, impl_->frame, 0);
        if (rc < 0) {
            return impl_->Fail(AvErr("av_hwframe_transfer_data(DXVA2)", rc), error_message);
        }
        src = impl_->sw_frame;
        out_frame->is_hardware = true;
    }

    if (src->format == AV_PIX_FMT_NV12 && src->data[0] != nullptr && src->data[1] != nullptr) {
        out_frame->y_plane = src->data[0];
        out_frame->y_stride = src->linesize[0];
        out_frame->uv_plane = src->data[1];
        out_frame->uv_stride = src->linesize[1];
        if (has_frame != nullptr) *has_frame = true;
        return true;
    }

#if defined(ZCR_HAVE_SWSCALE)
    // YUV420P ve diger CPU formatlarini sws_scale ile hizali BGRA tamponuna cevir.
    const auto src_fmt = static_cast<AVPixelFormat>(src->format);
    if (impl_->sws_ctx == nullptr ||
        impl_->sws_src_w != src->width ||
        impl_->sws_src_h != src->height ||
        impl_->sws_src_fmt != src_fmt) {
        if (impl_->sws_ctx != nullptr) {
            sws_freeContext(impl_->sws_ctx);
        }
        impl_->sws_ctx = sws_getContext(
            src->width, src->height, src_fmt,
            src->width, src->height, AV_PIX_FMT_BGRA,
            SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
        if (impl_->sws_ctx == nullptr) {
            return impl_->Fail("sws_getContext(BGRA) failed", error_message);
        }
        impl_->sws_src_w = src->width;
        impl_->sws_src_h = src->height;
        impl_->sws_src_fmt = src_fmt;
    }

    const int dst_stride = src->width * 4;
    const size_t needed = static_cast<size_t>(dst_stride) * static_cast<size_t>(src->height);
    if (impl_->bgra_buf.size() < needed) {
        impl_->bgra_buf.resize(needed);
    }

    uint8_t* dst_data[4] = { impl_->bgra_buf.data(), nullptr, nullptr, nullptr };
    int dst_linesize[4] = { dst_stride, 0, 0, 0 };
    const int scaled_h = sws_scale(
        impl_->sws_ctx, src->data, src->linesize, 0, src->height,
        dst_data, dst_linesize);
    if (scaled_h <= 0) {
        return impl_->Fail("sws_scale(BGRA) failed", error_message);
    }

    out_frame->bgra_data = impl_->bgra_buf.data();
    out_frame->bgra_stride = dst_stride;
    if (has_frame != nullptr) *has_frame = true;
    return true;
#else
    // swscale olmadan YUV420P -> NV12 UV duzlemi birlestirme (yedek yol)
    if ((src->format == AV_PIX_FMT_YUV420P || src->format == AV_PIX_FMT_YUVJ420P) &&
        src->data[0] != nullptr && src->data[1] != nullptr && src->data[2] != nullptr) {
        const uint32_t w = static_cast<uint32_t>(src->width);
        const uint32_t h = static_cast<uint32_t>(src->height);
        const uint32_t uv_w = (w + 1u) / 2u;
        const uint32_t uv_h = (h + 1u) / 2u;
        const int uv_stride = static_cast<int>(uv_w * 2u);
        impl_->nv12_uv_buf.resize(static_cast<size_t>(uv_stride) * uv_h);

        for (uint32_t r = 0; r < uv_h; ++r) {
            const uint8_t* u_row = src->data[1] + static_cast<ptrdiff_t>(r) * src->linesize[1];
            const uint8_t* v_row = src->data[2] + static_cast<ptrdiff_t>(r) * src->linesize[2];
            uint8_t* dst_row = impl_->nv12_uv_buf.data() + static_cast<size_t>(r) * uv_stride;
            for (uint32_t c = 0; c < uv_w; ++c) {
                dst_row[c * 2u] = u_row[c];
                dst_row[c * 2u + 1u] = v_row[c];
            }
        }
        out_frame->y_plane = src->data[0];
        out_frame->y_stride = src->linesize[0];
        out_frame->uv_plane = impl_->nv12_uv_buf.data();
        out_frame->uv_stride = uv_stride;
        if (has_frame != nullptr) *has_frame = true;
        return true;
    }

    return impl_->Fail("Unsupported decoded pixel format", error_message);
#endif
}

void HardwareDecoder::Flush() {
    if (impl_ && impl_->codec_ctx != nullptr) {
        avcodec_flush_buffers(impl_->codec_ctx);
    }
}

std::string HardwareDecoder::LastError() const {
    return impl_ ? impl_->last_error : std::string{};
}

#else // !defined(ZCR_HAVE_FFMPEG)

struct HardwareDecoder::Impl {
    std::string last_error;
};

HardwareDecoder::HardwareDecoder()
    : impl_(std::make_unique<Impl>()) {}

HardwareDecoder::~HardwareDecoder() = default;

bool HardwareDecoder::Initialize(ID3D11Device* /*device*/,
                                 DecoderCodec /*codec*/,
                                 std::string* error_message) {
    impl_->last_error = "ZeroCopyReceiver was built without FFmpeg (set ZCS_FFMPEG_ROOT to enable D3D11VA/DXVA2 decoding)";
    if (error_message != nullptr) {
        *error_message = impl_->last_error;
    }
    return false;
}

void HardwareDecoder::Shutdown() {}
bool HardwareDecoder::IsInitialized() const noexcept { return false; }
DecoderCodec HardwareDecoder::ActiveCodec() const noexcept { return DecoderCodec::Auto; }
DecoderBackend HardwareDecoder::ActiveBackend() const noexcept { return DecoderBackend::None; }
const char* HardwareDecoder::BackendName() const noexcept { return "disabled"; }

bool HardwareDecoder::DecodeFrame(const uint8_t* /*data*/,
                                  size_t /*size*/,
                                  DecodedFrame* /*out_frame*/,
                                  bool* has_frame,
                                  std::string* error_message) {
    if (has_frame != nullptr) *has_frame = false;
    impl_->last_error = "FFmpeg decoder disabled at build time";
    if (error_message != nullptr) {
        *error_message = impl_->last_error;
    }
    return false;
}

void HardwareDecoder::Flush() {}
std::string HardwareDecoder::LastError() const { return impl_->last_error; }

#endif // ZCR_HAVE_FFMPEG

} // namespace zcr
