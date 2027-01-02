// ZeroCopyStream - HardwareEncoder.cpp
// ---------------------------------------------------------------------------
// FFmpeg D3D11VA tabanli donanim encoder uygulamasi (NVENC / AMF / QSV).
// Ayrintili tasarim notlari HardwareEncoder.h basligindadir.
// ---------------------------------------------------------------------------
#include "encoder/HardwareEncoder.h"

#include <d3d11.h>
#include <d3d11_1.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
}

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

using zcs::encode::Backend;
using zcs::encode::Codec;
using zcs::encode::EncodedPacket;
using zcs::encode::EncoderConfig;
using zcs::encode::EncoderInfo;
using zcs::encode::Profile;

constexpr uint32_t kFramePoolSize = 6;

// ---------------------------------------------------------------------------
// Kucuk yardimcilar
// ---------------------------------------------------------------------------

std::string FormatError(const char* what, int errnum) {
    char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(errnum, buffer, sizeof(buffer));
    return std::string(what) + " failed: " + buffer + " (" + std::to_string(errnum) + ")";
}

std::string FormatHResult(const char* what, long hr) {
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string(what) + " failed (HRESULT=" + buffer + ")";
}

void AppendNote(std::string* notes, const std::string& note) {
    if (notes == nullptr) {
        return;
    }
    if (!notes->empty()) {
        *notes += "; ";
    }
    *notes += note;
}

bool StartsWithStartCode(const uint8_t* data, size_t size) {
    if (size >= 4 && data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1) {
        return true;
    }
    return size >= 3 && data[0] == 0 && data[1] == 0 && data[2] == 1;
}

void AppendStartCode(std::vector<uint8_t>* out) {
    out->push_back(0);
    out->push_back(0);
    out->push_back(0);
    out->push_back(1);
}

// ---------------------------------------------------------------------------
// Annex-B / AVCC NAL analizi ve donusumu
// ---------------------------------------------------------------------------

struct NalSummary {
    bool idr = false;
    bool vps = false;
    bool sps = false;
    bool pps = false;
    int nal_count = 0;
};

bool HeadersComplete(const NalSummary& summary, AVCodecID codec_id) {
    if (codec_id == AV_CODEC_ID_H264) {
        return summary.sps && summary.pps;
    }
    if (codec_id == AV_CODEC_ID_HEVC) {
        return summary.vps && summary.sps && summary.pps;
    }
    return false;
}

// Annex-B akisindaki NAL birimlerini tarar (yalnizca tur tespiti; kopya yok).
NalSummary ScanAnnexB(const uint8_t* data, size_t size, AVCodecID codec_id) {
    NalSummary summary;
    size_t i = 0;
    while (i + 3 <= size) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            const size_t nal_pos = i + 3;
            if (nal_pos < size) {
                const uint8_t header = data[nal_pos];
                ++summary.nal_count;
                if (codec_id == AV_CODEC_ID_H264) {
                    const uint8_t type = header & 0x1F;
                    if (type == 5) {
                        summary.idr = true;
                    } else if (type == 7) {
                        summary.sps = true;
                    } else if (type == 8) {
                        summary.pps = true;
                    }
                } else if (codec_id == AV_CODEC_ID_HEVC) {
                    const uint8_t type = (header >> 1) & 0x3F;
                    if (type == 19 || type == 20) {
                        summary.idr = true;
                    } else if (type == 32) {
                        summary.vps = true;
                    } else if (type == 33) {
                        summary.sps = true;
                    } else if (type == 34) {
                        summary.pps = true;
                    }
                }
            }
            i = nal_pos;
        } else {
            ++i;
        }
    }
    return summary;
}

// Encoder AVCC/HVCC extradata'sini Annex-B parametre setlerine cevirir.
bool ExtractAnnexBHeaders(const AVCodecContext* cc, std::vector<uint8_t>* out) {
    out->clear();
    const uint8_t* ex = cc->extradata;
    const int ex_size = cc->extradata_size;
    if (ex == nullptr || ex_size <= 0) {
        return false;
    }
    if (StartsWithStartCode(ex, static_cast<size_t>(ex_size))) {
        out->assign(ex, ex + ex_size);
        return true;
    }
    if (cc->codec_id == AV_CODEC_ID_H264) {
        if (ex_size < 7 || ex[0] != 1) {
            return false;
        }
        int pos = 5;
        const int num_sps = ex[pos++] & 0x1F;
        for (int i = 0; i < num_sps; ++i) {
            if (pos + 2 > ex_size) {
                return false;
            }
            const int len = (ex[pos] << 8) | ex[pos + 1];
            pos += 2;
            if (len <= 0 || pos + len > ex_size) {
                return false;
            }
            AppendStartCode(out);
            out->insert(out->end(), ex + pos, ex + pos + len);
            pos += len;
        }
        if (pos >= ex_size) {
            return false;
        }
        const int num_pps = ex[pos++];
        for (int i = 0; i < num_pps; ++i) {
            if (pos + 2 > ex_size) {
                return false;
            }
            const int len = (ex[pos] << 8) | ex[pos + 1];
            pos += 2;
            if (len <= 0 || pos + len > ex_size) {
                return false;
            }
            AppendStartCode(out);
            out->insert(out->end(), ex + pos, ex + pos + len);
            pos += len;
        }
        return !out->empty();
    }
    if (cc->codec_id == AV_CODEC_ID_HEVC) {
        if (ex_size < 23 || ex[0] != 1) {
            return false;
        }
        int pos = 23;
        const int num_arrays = ex[22];
        for (int a = 0; a < num_arrays; ++a) {
            if (pos + 3 > ex_size) {
                return false;
            }
            const int nal_type = ex[pos] & 0x3F;
            const int num_nalus = (ex[pos + 1] << 8) | ex[pos + 2];
            pos += 3;
            for (int n = 0; n < num_nalus; ++n) {
                if (pos + 2 > ex_size) {
                    return false;
                }
                const int len = (ex[pos] << 8) | ex[pos + 1];
                pos += 2;
                if (len <= 0 || pos + len > ex_size) {
                    return false;
                }
                if (nal_type == 32 || nal_type == 33 || nal_type == 34) {
                    AppendStartCode(out);
                    out->insert(out->end(), ex + pos, ex + pos + len);
                }
                pos += len;
            }
        }
        return !out->empty();
    }
    return false;
}

int ReadNalLengthSize(const AVCodecContext* cc) {
    const uint8_t* ex = cc->extradata;
    const int ex_size = cc->extradata_size;
    if (ex == nullptr) {
        return 0;
    }
    if (cc->codec_id == AV_CODEC_ID_H264 && ex_size >= 7 && ex[0] == 1) {
        return (ex[4] & 0x03) + 1;
    }
    if (cc->codec_id == AV_CODEC_ID_HEVC && ex_size >= 23 && ex[0] == 1) {
        return (ex[21] & 0x03) + 1;
    }
    return 0;
}

// Paketi Annex-B'ye normalize eder. Paket zaten Annex-B ise kopyalanir; AVCC
// (uzunluk onekli) ise start code'lu Annex-B'ye cevrilir.
bool BuildAnnexB(const AVCodecContext* cc,
                 const uint8_t* data,
                 int size,
                 std::vector<uint8_t>* out,
                 std::string* error) {
    out->clear();
    if (size <= 0) {
        return true;
    }
    if (StartsWithStartCode(data, static_cast<size_t>(size))) {
        out->assign(data, data + size);
        return true;
    }
    const int len_size = ReadNalLengthSize(cc);
    if (len_size < 1 || len_size > 4) {
        *error = "encoded packet is neither Annex-B nor AVCC";
        return false;
    }
    int pos = 0;
    out->reserve(static_cast<size_t>(size) + 16);
    while (pos < size) {
        if (pos + len_size > size) {
            *error = "truncated AVCC NAL length";
            return false;
        }
        uint32_t nal_len = 0;
        for (int i = 0; i < len_size; ++i) {
            nal_len = (nal_len << 8) | data[pos + i];
        }
        pos += len_size;
        if (nal_len == 0 || pos + static_cast<int>(nal_len) > size) {
            *error = "invalid AVCC NAL length";
            return false;
        }
        AppendStartCode(out);
        out->insert(out->end(), data + pos, data + pos + nal_len);
        pos += static_cast<int>(nal_len);
    }
    return true;
}

// ---------------------------------------------------------------------------
// Oturum durumu
// ---------------------------------------------------------------------------

struct PendingPacket {
    std::vector<uint8_t> data;  // Annex-B bit akisi
    int64_t pts = 0;
    bool keyframe = false;
    bool idr = false;
    bool has_headers = false;
};

// Bir encoder oturumunun tum FFmpeg nesneleri. RAII: Reset() / yikici tum
// kaynaklari serbest birakir; move semantigi kaynaklari tasir, kopyalanamaz.
struct Session {
    AVBufferRef* hw_device = nullptr;
    AVBufferRef* hw_frames = nullptr;
    AVCodecContext* codec = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* packet = nullptr;
    AVCodecID codec_id = AV_CODEC_ID_NONE;
    std::deque<PendingPacket> pending;
    bool flush_sent = false;
    bool use_nv12_pool = false;

    // GPU ici BGRA -> NV12 donusumu (AMF/QSV ve 4:2:0 profiller icin zero-copy)
    Microsoft::WRL::ComPtr<ID3D11VideoDevice> video_device;
    Microsoft::WRL::ComPtr<ID3D11VideoContext> video_context;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> vp_enum;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessor> video_processor;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> vp_input_copy;
    uint32_t vp_src_width = 0;
    uint32_t vp_src_height = 0;
    uint32_t vp_dst_width = 0;
    uint32_t vp_dst_height = 0;
    bool vp_output_nv12 = false;
    uint32_t vp_copy_width = 0;
    uint32_t vp_copy_height = 0;

    Session() = default;
    ~Session() { Reset(); }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    Session(Session&& other) noexcept { StealFrom(&other); }

    Session& operator=(Session&& other) noexcept {
        if (this != &other) {
            Reset();
            StealFrom(&other);
        }
        return *this;
    }

    void Reset() {
        pending.clear();
        vp_input_copy.Reset();
        video_processor.Reset();
        vp_enum.Reset();
        video_context.Reset();
        video_device.Reset();
        vp_src_width = 0;
        vp_src_height = 0;
        vp_dst_width = 0;
        vp_dst_height = 0;
        vp_output_nv12 = false;
        vp_copy_width = 0;
        vp_copy_height = 0;
        use_nv12_pool = false;
        if (packet != nullptr) {
            av_packet_free(&packet);
        }
        if (frame != nullptr) {
            av_frame_free(&frame);
        }
        if (codec != nullptr) {
            avcodec_free_context(&codec);
        }
        if (hw_frames != nullptr) {
            av_buffer_unref(&hw_frames);
        }
        if (hw_device != nullptr) {
            av_buffer_unref(&hw_device);
        }
        codec_id = AV_CODEC_ID_NONE;
        flush_sent = false;
    }

private:
    void StealFrom(Session* other) noexcept {
        hw_device = other->hw_device;
        other->hw_device = nullptr;
        hw_frames = other->hw_frames;
        other->hw_frames = nullptr;
        codec = other->codec;
        other->codec = nullptr;
        frame = other->frame;
        other->frame = nullptr;
        packet = other->packet;
        other->packet = nullptr;
        codec_id = other->codec_id;
        other->codec_id = AV_CODEC_ID_NONE;
        pending.swap(other->pending);
        flush_sent = other->flush_sent;
        other->flush_sent = false;
        use_nv12_pool = other->use_nv12_pool;
        other->use_nv12_pool = false;
        video_device = std::move(other->video_device);
        video_context = std::move(other->video_context);
        vp_enum = std::move(other->vp_enum);
        video_processor = std::move(other->video_processor);
        vp_input_copy = std::move(other->vp_input_copy);
        vp_src_width = other->vp_src_width;
        other->vp_src_width = 0;
        vp_src_height = other->vp_src_height;
        other->vp_src_height = 0;
        vp_dst_width = other->vp_dst_width;
        other->vp_dst_width = 0;
        vp_dst_height = other->vp_dst_height;
        other->vp_dst_height = 0;
        vp_output_nv12 = other->vp_output_nv12;
        other->vp_output_nv12 = false;
        vp_copy_width = other->vp_copy_width;
        other->vp_copy_width = 0;
        vp_copy_height = other->vp_copy_height;
        other->vp_copy_height = 0;
    }
};

// Kullanici yapilandirmasinin normalize edilmis hali (varsayilanlar uygulanmis).
struct ResolvedConfig {
    Profile profile = Profile::TvCompatible;
    Codec codec = Codec::Auto;
    Backend backend = Backend::Auto;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 60;
    uint32_t gop_size = 0;
    uint32_t bitrate_kbps = 0;
};

const char* BackendText(Backend backend) {
    switch (backend) {
        case Backend::Nvenc: return "nvenc";
        case Backend::Amf: return "amf";
        case Backend::Qsv: return "qsv";
        default: return "auto";
    }
}

const char* CodecText(Codec codec) {
    switch (codec) {
        case Codec::H264: return "h264";
        case Codec::Hevc: return "hevc";
        default: return "auto";
    }
}

const char* EncoderName(Backend backend, Codec codec) {
    switch (backend) {
        case Backend::Nvenc:
            return codec == Codec::Hevc ? "hevc_nvenc" : "h264_nvenc";
        case Backend::Amf:
            return codec == Codec::Hevc ? "hevc_amf" : "h264_amf";
        case Backend::Qsv:
            return codec == Codec::Hevc ? "hevc_qsv" : "h264_qsv";
        default:
            return "";
    }
}

bool ValidateConfig(const EncoderConfig& config, std::string* error) {
    if (config.width == 0 || config.height == 0) {
        *error = "encoder width and height must be > 0";
        return false;
    }
    if ((config.width & 1u) != 0 || (config.height & 1u) != 0) {
        *error = "encoder width and height must be even (4:2:0 subsampling)";
        return false;
    }
    if (config.width > 16384 || config.height > 16384) {
        *error = "encoder dimensions exceed 16384 pixels";
        return false;
    }
    if (config.fps > 1000) {
        *error = "encoder fps must be 0 (default 60) or <= 1000";
        return false;
    }
    if (config.bitrate_kbps > 1000000) {
        *error = "encoder bitrate_kbps is unreasonably large";
        return false;
    }
    if (config.profile != Profile::PcLossless && config.profile != Profile::TvCompatible) {
        *error = "unknown encoder profile";
        return false;
    }
    if (config.codec != Codec::Auto && config.codec != Codec::H264 && config.codec != Codec::Hevc) {
        *error = "unknown encoder codec";
        return false;
    }
    if (config.backend != Backend::Auto && config.backend != Backend::Nvenc &&
        config.backend != Backend::Amf && config.backend != Backend::Qsv) {
        *error = "unknown encoder backend";
        return false;
    }
    return true;
}

ResolvedConfig ResolveConfig(const EncoderConfig& config) {
    ResolvedConfig resolved;
    resolved.profile = config.profile;
    resolved.codec = config.codec;
    resolved.backend = config.backend;
    resolved.width = config.width;
    resolved.height = config.height;
    resolved.fps = config.fps == 0 ? 60u : config.fps;
    // Varsayilan GOP: 30 (60 fps'te 0.5 saniyede bir IDR -> aninda baslangic ve hizli toparlama)
    resolved.gop_size = config.gop_size == 0 ? 30u : config.gop_size;
    if (config.bitrate_kbps == 0) {
        resolved.bitrate_kbps = resolved.profile == Profile::TvCompatible
                                    ? zcs::encode::HardwareEncoder::kDefaultCompatBitrateKbps
                                    : 0u;
    } else {
        resolved.bitrate_kbps = config.bitrate_kbps;
    }
    return resolved;
}

// ---------------------------------------------------------------------------
// AVOption yardimcilari
// ---------------------------------------------------------------------------

bool SetOption(AVCodecContext* cc,
               const char* key,
               const char* value,
               bool required,
               std::string* notes,
               std::string* error) {
    const int ret = av_opt_set(cc->priv_data, key, value, 0);
    if (ret == 0) {
        return true;
    }
    if (ret == AVERROR_OPTION_NOT_FOUND) {
        if (required) {
            *error = std::string("FFmpeg encoder option '") + key + "' is not available";
            return false;
        }
        return true;
    }
    const std::string detail =
        FormatError((std::string("av_opt_set(") + key + "=" + value + ")").c_str(), ret);
    if (required) {
        *error = detail;
        return false;
    }
    AppendNote(notes, detail);
    return true;
}

// Enum secenegi icin sirali deger dener (surum uyumlulugu: ilki tercih edilir).
bool SetOptionWithFallback(AVCodecContext* cc,
                           const char* key,
                           const char* const* values,
                           int value_count,
                           std::string* notes,
                           std::string* error) {
    std::string last_error;
    for (int i = 0; i < value_count; ++i) {
        const int ret = av_opt_set(cc->priv_data, key, values[i], 0);
        if (ret == 0) {
            if (i > 0) {
                AppendNote(notes, std::string("option ") + key + "=" + values[0] +
                                      " desteklenmedi; " + values[i] + " kullanildi");
            }
            return true;
        }
        if (ret == AVERROR_OPTION_NOT_FOUND) {
            last_error = std::string("FFmpeg encoder option '") + key + "' is not available";
            break;
        }
        last_error =
            FormatError((std::string("av_opt_set(") + key + "=" + values[i] + ")").c_str(), ret);
    }
    *error = last_error;
    return false;
}

// Arka uca ozgu dusuk gecikme / kalite secenekleri.
bool ApplyBackendOptions(AVCodecContext* cc,
                         Backend backend,
                         Codec codec,
                         const ResolvedConfig& rc,
                         std::string* notes,
                         std::string* error) {
    const bool lossless = rc.profile == Profile::PcLossless;
    const bool h264 = codec == Codec::H264;
    auto req = [&](const char* key, const char* value) {
        return SetOption(cc, key, value, true, notes, error);
    };
    auto opt = [&](const char* key, const char* value) {
        return SetOption(cc, key, value, false, notes, error);
    };

    switch (backend) {
        case Backend::Nvenc: {
            if (!req("preset", "p1")) {
                return false;
            }
            if (!req("tune", lossless ? "lossless" : "ull")) {
                return false;
            }
            if (!req("rc", lossless ? "constqp" : "cbr")) {
                return false;
            }
            if (!req("zerolatency", "1")) {
                return false;
            }
            if (!req("delay", "0")) {
                return false;
            }
            if (!req("rc-lookahead", "0")) {
                return false;
            }
            if (!opt("b_adapt", "0")) {
                return false;
            }
            if (!req("no-scenecut", "1")) {
                return false;
            }
            if (!req("forced-idr", "1")) {
                return false;
            }
            const char* profile =
                h264 ? (lossless ? "high444p" : "high") : (lossless ? "rext" : "main");
            if (!req("profile", profile)) {
                return false;
            }
            // BGRA girisi: TV profilinde 4:2:0'ye, kayipsizde 4:4:4'e cevrilir.
            if (lossless) {
                if (!req("rgb_mode", "yuv444")) {
                    return false;
                }
            } else if (!opt("rgb_mode", "yuv420")) {
                return false;
            }
            return true;
        }
        case Backend::Amf: {
            const char* usage_values[] = {"ultralowlatency", "lowlatency",
                                          "lowlatency_high_quality"};
            if (!SetOptionWithFallback(cc, "usage", usage_values, 3, notes, error)) {
                return false;
            }
            if (!req("quality", "speed")) {
                return false;
            }
            if (!req("rc", lossless ? "cqp" : "cbr")) {
                return false;
            }
            if (!req("profile", h264 ? "high" : "main")) {
                return false;
            }
            if (!req("forced_idr", "1")) {
                return false;
            }
            if (!req("async_depth", "1")) {
                return false;
            }
            if (!opt("preanalysis", "0")) {
                return false;
            }
            if (h264) {
                // HEVC AMF'de bu AVOption'lar yok; max_b_frames=0 baglamda zaten set edilir.
                if (!opt("bf", "0")) {
                    return false;
                }
                if (!opt("max_b_frames", "0")) {
                    return false;
                }
            }
            if (lossless) {
                if (!req("qp_i", "0")) {
                    return false;
                }
                if (!req("qp_p", "0")) {
                    return false;
                }
                if (h264 && !opt("qp_b", "0")) {
                    return false;
                }
            }
            return true;
        }
        case Backend::Qsv: {
            // QSV: en iyi caba. Bazi FFmpeg surumleri qsv encoder'larinda D3D11
            // kare kabul etmez; avcodec_open2 basarisiz olursa sonraki aday denenir.
            if (!opt("async_depth", "1")) {
                return false;
            }
            if (!opt("forced_idr", "1")) {
                return false;
            }
            if (!opt("look_ahead", "0")) {
                return false;
            }
            if (!opt("low_delay_brc", "1")) {
                return false;
            }
            if (!opt("preset", "veryfast")) {
                return false;
            }
            if (h264 && !opt("profile", "high")) {
                return false;
            }
            return true;
        }
        default:
            break;
    }
    *error = "unknown encoder backend";
    return false;
}

// ---------------------------------------------------------------------------
// Oturum olusturma / paket toplama
// ---------------------------------------------------------------------------

bool CreateFramePool(Session* session,
                     ID3D11Device* device,
                     const ResolvedConfig& rc,
                     bool use_nv12,
                     std::string* error) {
    // AMD D3D11 surucusu NV12 texture array (ArraySize > 1) icin E_INVALIDARG
    // verdiginden NV12 modunda dogrudan ArraySize=1 harici dokuyu olustur;
    // boylece baslangicta "Could not create the texture (80070057)" logu cikmaz.
    std::string last_error;
    if (use_nv12 && device != nullptr) {
        const UINT kExtBindFlags[] = {
            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
            D3D11_BIND_RENDER_TARGET,
            D3D11_BIND_VIDEO_ENCODER | D3D11_BIND_RENDER_TARGET,
            D3D11_BIND_SHADER_RESOURCE,
            0,
        };
        for (const UINT bind_flags : kExtBindFlags) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = rc.width;
            td.Height = rc.height;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_NV12;
            td.SampleDesc.Count = 1;
            td.SampleDesc.Quality = 0;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = bind_flags;
            td.CPUAccessFlags = 0;
            td.MiscFlags = 0;

            Microsoft::WRL::ComPtr<ID3D11Texture2D> ext_tex;
            const HRESULT hr = device->CreateTexture2D(&td, nullptr, &ext_tex);
            if (FAILED(hr)) {
                last_error = FormatHResult("CreateTexture2D(NV12)", hr);
                continue;
            }

            AVBufferRef* frames = av_hwframe_ctx_alloc(session->hw_device);
            if (frames == nullptr) {
                *error = "av_hwframe_ctx_alloc failed";
                return false;
            }
            auto* fc = reinterpret_cast<AVHWFramesContext*>(frames->data);
            fc->format = AV_PIX_FMT_D3D11;
            fc->sw_format = AV_PIX_FMT_NV12;
            fc->width = static_cast<int>(rc.width);
            fc->height = static_cast<int>(rc.height);
            fc->initial_pool_size = 0;
            auto* hw = reinterpret_cast<AVD3D11VAFramesContext*>(fc->hwctx);
            hw->texture = ext_tex.Get();
            hw->texture->AddRef();
            hw->BindFlags = bind_flags;
            hw->MiscFlags = 0;

            const int ret = av_hwframe_ctx_init(frames);
            if (ret == 0) {
                session->hw_frames = frames;
                session->use_nv12_pool = true;
                return true;
            }
            last_error = FormatError("av_hwframe_ctx_init(NV12)", ret);
            av_buffer_unref(&frames);
        }
        *error = last_error;
        return false;
    }

    // BGRA havuz yolu (ornek: NVENC lossless 4:4:4)
    const UINT kBindOptionsBgra[] = {
        D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
        D3D11_BIND_SHADER_RESOURCE,
        0,
    };
    for (const UINT bind_flags : kBindOptionsBgra) {
        AVBufferRef* frames = av_hwframe_ctx_alloc(session->hw_device);
        if (frames == nullptr) {
            *error = "av_hwframe_ctx_alloc failed";
            return false;
        }
        auto* fc = reinterpret_cast<AVHWFramesContext*>(frames->data);
        fc->format = AV_PIX_FMT_D3D11;
        fc->sw_format = AV_PIX_FMT_BGRA;
        fc->width = static_cast<int>(rc.width);
        fc->height = static_cast<int>(rc.height);
        fc->initial_pool_size = static_cast<int>(kFramePoolSize);
        auto* hw = reinterpret_cast<AVD3D11VAFramesContext*>(fc->hwctx);
        hw->BindFlags = bind_flags;
        hw->MiscFlags = 0;

        const int ret = av_hwframe_ctx_init(frames);
        if (ret == 0) {
            session->hw_frames = frames;
            session->use_nv12_pool = false;
            return true;
        }
        last_error = FormatError("av_hwframe_ctx_init(D3D11 BGRA pool)", ret);
        av_buffer_unref(&frames);
    }

    *error = last_error;
    return false;
}

bool EnsureVideoProcessorForEncode(Session* session,
                                   ID3D11Device* device,
                                   ID3D11DeviceContext* context,
                                   uint32_t src_width,
                                   uint32_t src_height,
                                   uint32_t dst_width,
                                   uint32_t dst_height,
                                   bool output_nv12,
                                   std::string* error) {
    if (session->video_processor && session->vp_enum &&
        session->vp_src_width == src_width && session->vp_src_height == src_height &&
        session->vp_dst_width == dst_width && session->vp_dst_height == dst_height &&
        session->vp_output_nv12 == output_nv12) {
        return true;
    }

    if (!session->video_device) {
        const HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&session->video_device));
        if (FAILED(hr)) {
            *error = FormatHResult("QueryInterface(ID3D11VideoDevice)", hr);
            return false;
        }
    }
    if (!session->video_context) {
        const HRESULT hr = context->QueryInterface(IID_PPV_ARGS(&session->video_context));
        if (FAILED(hr)) {
            *error = FormatHResult("QueryInterface(ID3D11VideoContext)", hr);
            return false;
        }
    }

    session->video_processor.Reset();
    session->vp_enum.Reset();

    // Kaynak ve hedef boyutlar ayri verilir: VideoProcessorBlt GPU uzerinde
    // src -> dst olceklemesini (orn. 1920x1080 -> 1280x720) yapar.
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = src_width;
    desc.InputHeight = src_height;
    desc.OutputWidth = dst_width;
    desc.OutputHeight = dst_height;
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    HRESULT hr = session->video_device->CreateVideoProcessorEnumerator(&desc, &session->vp_enum);
    if (FAILED(hr)) {
        *error = FormatHResult("CreateVideoProcessorEnumerator(BGRA blit)", hr);
        return false;
    }
    hr = session->video_device->CreateVideoProcessor(session->vp_enum.Get(), 0, &session->video_processor);
    if (FAILED(hr)) {
        *error = FormatHResult("CreateVideoProcessor(BGRA blit)", hr);
        return false;
    }

    // Giris BGRA (RGB full BT.709); cikis NV12 ise YCbCr studio BT.709
    // (encoder renk etiketleriyle uyumlu), BGRA ise RGB full BT.709.
    Microsoft::WRL::ComPtr<ID3D11VideoContext1> vc1;
    if (SUCCEEDED(session->video_context.As(&vc1)) && vc1) {
        vc1->VideoProcessorSetStreamColorSpace1(
            session->video_processor.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        vc1->VideoProcessorSetOutputColorSpace1(
            session->video_processor.Get(),
            output_nv12 ? DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709
                        : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    }

    session->vp_src_width = src_width;
    session->vp_src_height = src_height;
    session->vp_dst_width = dst_width;
    session->vp_dst_height = dst_height;
    session->vp_output_nv12 = output_nv12;
    return true;
}

// GPU ici blit: BGRA kaynak dokuyu hedef (NV12 ya da BGRA) doku dilimine
// donusturur ve gerekirse (src != dst) donanimli olarak olcekler.
bool BlitBgraGpu(Session* session,
                 ID3D11Device* device,
                 ID3D11DeviceContext* context,
                 ID3D11Texture2D* src_bgra,
                 uint32_t src_width,
                 uint32_t src_height,
                 ID3D11Texture2D* dst,
                 UINT dst_slice,
                 uint32_t dst_width,
                 uint32_t dst_height,
                 bool dst_nv12,
                 std::string* error) {
    if (!EnsureVideoProcessorForEncode(session, device, context,
                                       src_width, src_height,
                                       dst_width, dst_height, dst_nv12, error)) {
        return false;
    }

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC in_desc{};
    in_desc.FourCC = 0;
    in_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    in_desc.Texture2D.MipSlice = 0;
    in_desc.Texture2D.ArraySlice = 0;

    Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> input_view;
    HRESULT hr = session->video_device->CreateVideoProcessorInputView(
        src_bgra, session->vp_enum.Get(), &in_desc, &input_view);
    if (FAILED(hr)) {
        // Yakalama dokusu dogrudan VP girisi olamiyorsa GPU ici uyumlu BGRA kopyasi kullan.
        if (!session->vp_input_copy || session->vp_copy_width != src_width ||
            session->vp_copy_height != src_height) {
            session->vp_input_copy.Reset();
            D3D11_TEXTURE2D_DESC td{};
            td.Width = src_width;
            td.Height = src_height;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            hr = device->CreateTexture2D(&td, nullptr, &session->vp_input_copy);
            if (FAILED(hr)) {
                *error = FormatHResult("CreateTexture2D(vp_input_copy)", hr);
                return false;
            }
            session->vp_copy_width = src_width;
            session->vp_copy_height = src_height;
        }
        context->CopySubresourceRegion(session->vp_input_copy.Get(), 0, 0, 0, 0, src_bgra, 0, nullptr);
        hr = session->video_device->CreateVideoProcessorInputView(
            session->vp_input_copy.Get(), session->vp_enum.Get(), &in_desc, &input_view);
        if (FAILED(hr)) {
            *error = FormatHResult("CreateVideoProcessorInputView(BGRA copy)", hr);
            return false;
        }
    }

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out_desc{};
    out_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    out_desc.Texture2D.MipSlice = 0;
    // Note: texture array dilimini hedeflemek icin TEXTURE2DARRAY kullan.
    D3D11_TEXTURE2D_DESC dst_desc{};
    dst->GetDesc(&dst_desc);
    if (dst_desc.ArraySize > 1) {
        out_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2DARRAY;
        out_desc.Texture2DArray.MipSlice = 0;
        out_desc.Texture2DArray.FirstArraySlice = dst_slice;
        out_desc.Texture2DArray.ArraySize = 1;
    }

    Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> output_view;
    hr = session->video_device->CreateVideoProcessorOutputView(
        dst, session->vp_enum.Get(), &out_desc, &output_view);
    if (FAILED(hr)) {
        *error = FormatHResult(dst_nv12 ? "CreateVideoProcessorOutputView(NV12)"
                                        : "CreateVideoProcessorOutputView(BGRA)", hr);
        return false;
    }

    RECT src_rect{0, 0, static_cast<LONG>(src_width), static_cast<LONG>(src_height)};
    RECT dst_rect{0, 0, static_cast<LONG>(dst_width), static_cast<LONG>(dst_height)};
    session->video_context->VideoProcessorSetStreamSourceRect(
        session->video_processor.Get(), 0, TRUE, &src_rect);
    session->video_context->VideoProcessorSetStreamDestRect(
        session->video_processor.Get(), 0, TRUE, &dst_rect);
    session->video_context->VideoProcessorSetOutputTargetRect(
        session->video_processor.Get(), TRUE, &dst_rect);

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = input_view.Get();

    hr = session->video_context->VideoProcessorBlt(
        session->video_processor.Get(), output_view.Get(), 0, 1, &stream);
    if (FAILED(hr)) {
        *error = FormatHResult(dst_nv12 ? "VideoProcessorBlt(BGRA->NV12)"
                                        : "VideoProcessorBlt(BGRA->BGRA)", hr);
        return false;
    }
    return true;
}

// Encoder'dan hazir paketleri alir ve Annex-B'ye normalize edip kuyruga koyar.
bool ReceivePackets(Session* session, std::string* error) {
    for (;;) {
        av_packet_unref(session->packet);
        const int ret = avcodec_receive_packet(session->codec, session->packet);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
            return true;
        }
        if (ret < 0) {
            *error = FormatError("avcodec_receive_packet", ret);
            return false;
        }

        PendingPacket pending;
        if (!BuildAnnexB(session->codec, session->packet->data, session->packet->size,
                         &pending.data, error)) {
            av_packet_unref(session->packet);
            return false;
        }
        const NalSummary summary =
            ScanAnnexB(pending.data.data(), pending.data.size(), session->codec_id);
        const bool pkt_key = (session->packet->flags & AV_PKT_FLAG_KEY) != 0;
        const bool is_key = pkt_key || summary.idr;
        bool has_headers = HeadersComplete(summary, session->codec_id);

        // Anahtar karede parametre setleri eksikse extradata'dan one ekle.
        if (is_key && !has_headers) {
            std::vector<uint8_t> headers;
            if (ExtractAnnexBHeaders(session->codec, &headers)) {
                const NalSummary hs =
                    ScanAnnexB(headers.data(), headers.size(), session->codec_id);
                if (HeadersComplete(hs, session->codec_id)) {
                    std::vector<uint8_t> merged;
                    merged.reserve(headers.size() + pending.data.size());
                    merged.insert(merged.end(), headers.begin(), headers.end());
                    merged.insert(merged.end(), pending.data.begin(), pending.data.end());
                    pending.data.swap(merged);
                    has_headers = true;
                }
            }
        }

        pending.pts = session->packet->pts != AV_NOPTS_VALUE ? session->packet->pts : 0;
        pending.keyframe = is_key;
        pending.idr = summary.idr;
        pending.has_headers = has_headers;
        av_packet_unref(session->packet);
        session->pending.push_back(std::move(pending));
    }
}

} // namespace

namespace zcs::encode {

// ===========================================================================
// HardwareEncoder::Impl
// ===========================================================================

struct HardwareEncoder::Impl {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;

    EncoderConfig requested{};
    ResolvedConfig resolved{};
    EncoderInfo info;
    Session session;
    PendingPacket delivered;
    std::atomic<bool> force_keyframe{false};
    std::string last_error;

    bool CreateSession(const ResolvedConfig& rc,
                       Backend backend,
                       Codec codec,
                       Session* out_session,
                       EncoderInfo* out_info,
                       std::string* error);

    bool Reconfigure(const EncoderConfig& new_requested, std::string* error);
    bool Deliver(EncodedPacket* out_packet);
};

bool HardwareEncoder::Impl::CreateSession(const ResolvedConfig& rc,
                                          Backend backend,
                                          Codec codec,
                                          Session* out_session,
                                          EncoderInfo* out_info,
                                          std::string* error) {
    const char* encoder_name = EncoderName(backend, codec);
    const AVCodec* avcodec = avcodec_find_encoder_by_name(encoder_name);
    if (avcodec == nullptr) {
        *error = std::string("encoder '") + encoder_name + "' is not available in this FFmpeg build";
        return false;
    }

    Session s;

    // 1) D3D11VA cihaz baglami: yakalama cihazini sarmalar (yeni cihaz yok).
    s.hw_device = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (s.hw_device == nullptr) {
        *error = "av_hwdevice_ctx_alloc(D3D11VA) failed";
        return false;
    }
    {
        auto* device_ctx = reinterpret_cast<AVHWDeviceContext*>(s.hw_device->data);
        auto* d3d = reinterpret_cast<AVD3D11VADeviceContext*>(device_ctx->hwctx);
        device.Get()->AddRef();
        d3d->device = device.Get();
        context.Get()->AddRef();
        d3d->device_context = context.Get();
        const int ret = av_hwdevice_ctx_init(s.hw_device);
        if (ret < 0) {
            *error = FormatError("av_hwdevice_ctx_init", ret);
            return false;
        }
    }

    // 2) Girdi havuzu (AMF/QSV ve 4:2:0 icin yerel NV12; NVENC lossless 4:4:4 icin BGRA).
    const bool use_nv12 = (backend == Backend::Amf || backend == Backend::Qsv ||
                           rc.profile == Profile::TvCompatible);
    if (!CreateFramePool(&s, device.Get(), rc, use_nv12, error)) {
        return false;
    }

    // 3) Codec baglami
    AVCodecContext* cc = avcodec_alloc_context3(avcodec);
    if (cc == nullptr) {
        *error = "avcodec_alloc_context3 failed";
        return false;
    }
    s.codec = cc;
    s.codec_id = avcodec->id;
    cc->width = static_cast<int>(rc.width);
    cc->height = static_cast<int>(rc.height);
    cc->time_base = AVRational{1, static_cast<int>(rc.fps)};
    cc->framerate = AVRational{static_cast<int>(rc.fps), 1};
    cc->pix_fmt = AV_PIX_FMT_D3D11;
    cc->max_b_frames = 0;
    cc->gop_size = static_cast<int>(rc.gop_size);
    cc->flags |= AV_CODEC_FLAG_LOW_DELAY;
    cc->color_primaries = AVCOL_PRI_BT709;
    cc->color_trc = AVCOL_TRC_BT709;
    cc->colorspace = AVCOL_SPC_BT709;
    cc->color_range = AVCOL_RANGE_MPEG;
    cc->thread_count = 1;

    if (rc.profile == Profile::TvCompatible) {
        const int64_t bitrate = static_cast<int64_t>(rc.bitrate_kbps) * 1000;
        cc->bit_rate = bitrate;
        cc->rc_max_rate = bitrate;
        // Dusuk gecikme HRD tamponu: ~1 karelik bit butcesi (en az 100 kbit).
        int64_t buffer_bits = bitrate / static_cast<int64_t>(rc.fps);
        if (buffer_bits < 100000) {
            buffer_bits = 100000;
        }
        cc->rc_buffer_size = static_cast<int>(buffer_bits);
    }

    cc->hw_frames_ctx = av_buffer_ref(s.hw_frames);
    if (cc->hw_frames_ctx == nullptr) {
        *error = "av_buffer_ref(hw_frames_ctx) failed";
        return false;
    }

    // 4) Arka uca ozgu secenekler
    std::string notes;
    if (!ApplyBackendOptions(cc, backend, codec, rc, &notes, error)) {
        return false;
    }

    // 5) Encoder oturumunu ac
    const int ret = avcodec_open2(cc, avcodec, nullptr);
    if (ret < 0) {
        *error = FormatError((std::string("avcodec_open2(") + encoder_name + ")").c_str(), ret);
        return false;
    }

    // 6) Calisma zamani nesneleri
    s.frame = av_frame_alloc();
    s.packet = av_packet_alloc();
    if (s.frame == nullptr || s.packet == nullptr) {
        *error = "av_frame_alloc / av_packet_alloc failed";
        return false;
    }

    // 7) Tani bilgisi
    EncoderInfo session_info;
    session_info.encoder_name = encoder_name;
    session_info.backend = BackendText(backend);
    session_info.codec = CodecText(codec);
    session_info.profile = rc.profile == Profile::PcLossless ? "LOSSLESS_PC" : "COMPAT_420";
    session_info.input_format =
        use_nv12 ? "NV12 (D3D11VA havuzu, GPU ici VideoProcessorBlt BGRA->NV12; zero-copy)"
                 : "BGRA (D3D11VA havuzu, GPU ici blit; CPU kopyasi yok)";
    session_info.width = rc.width;
    session_info.height = rc.height;
    session_info.fps = rc.fps;
    session_info.gop_size = rc.gop_size;
    session_info.bitrate_kbps = rc.profile == Profile::TvCompatible ? rc.bitrate_kbps : 0u;
    session_info.lossless_mode = rc.profile == Profile::PcLossless;
    session_info.lossless_444 = rc.profile == Profile::PcLossless && backend == Backend::Nvenc;
    if (rc.profile == Profile::PcLossless) {
        if (backend == Backend::Nvenc) {
            AppendNote(&notes, "NVENC lossless: YUV 4:4:4, QP=0 (tune=lossless, rgb_mode=yuv444)");
        } else if (backend == Backend::Amf) {
            AppendNote(&notes,
                       "AMF 4:4:4 giris desteklemiyor: QP=0 CQP, 4:2:0 alt orneklemeli "
                       "(gercek 4:4:4 lossless degil)");
        } else {
            AppendNote(&notes, "QSV: kayipsiz 4:4:4 en iyi caba (destek sinirli)");
        }
    }
    session_info.notes = notes;

    *out_session = std::move(s);
    *out_info = std::move(session_info);
    return true;
}

bool HardwareEncoder::Impl::Reconfigure(const EncoderConfig& new_requested, std::string* error) {
    if (!ValidateConfig(new_requested, error)) {
        last_error = *error;
        return false;
    }
    if (!device || !context) {
        *error = "encoder device is not set";
        last_error = *error;
        return false;
    }

    const ResolvedConfig rc = ResolveConfig(new_requested);
    Backend backend_order[3];
    int backend_count = 0;
    if (rc.backend == Backend::Auto) {
        backend_order[backend_count++] = Backend::Nvenc;
        backend_order[backend_count++] = Backend::Amf;
        backend_order[backend_count++] = Backend::Qsv;
    } else {
        backend_order[backend_count++] = rc.backend;
    }
    const Codec codec = rc.codec == Codec::Auto ? Codec::H264 : rc.codec;

    std::string failures;
    for (int i = 0; i < backend_count; ++i) {
        const Backend backend = backend_order[i];
        Session next_session;
        EncoderInfo next_info;
        std::string attempt_error;
        if (CreateSession(rc, backend, codec, &next_session, &next_info, &attempt_error)) {
            // Yeni oturum hazir; eski oturumu ancak simdi kapat (kesintisiz gecis).
            session = std::move(next_session);
            info = std::move(next_info);
            resolved = rc;
            resolved.backend = backend;
            resolved.codec = codec;
            requested = new_requested;
            delivered = PendingPacket{};
            force_keyframe.store(true, std::memory_order_release);
            last_error.clear();
            return true;
        }
        if (!failures.empty()) {
            failures += "; ";
        }
        failures += std::string(EncoderName(backend, codec)) + ": " + attempt_error;
    }

    *error = "no usable hardware encoder (" + failures + ")";
    last_error = *error;
    return false;
}

bool HardwareEncoder::Impl::Deliver(EncodedPacket* out_packet) {
    *out_packet = EncodedPacket{};
    if (session.pending.empty()) {
        return true;
    }
    delivered = std::move(session.pending.front());
    session.pending.pop_front();
    out_packet->data = delivered.data.empty() ? nullptr : delivered.data.data();
    out_packet->size = delivered.data.size();
    out_packet->pts = delivered.pts;
    out_packet->keyframe = delivered.keyframe;
    out_packet->idr = delivered.idr;
    out_packet->has_headers = delivered.has_headers;
    return true;
}

// ===========================================================================
// HardwareEncoder (genel arayuz)
// ===========================================================================

HardwareEncoder::HardwareEncoder() = default;

HardwareEncoder::~HardwareEncoder() {
    Shutdown();
    impl_.reset();
}

HardwareEncoder::HardwareEncoder(HardwareEncoder&&) noexcept = default;

HardwareEncoder& HardwareEncoder::operator=(HardwareEncoder&&) noexcept = default;

bool HardwareEncoder::Initialize(ID3D11Device* device,
                                 const EncoderConfig& config,
                                 std::string* error_message) {
    std::string local_error;
    std::string* error = error_message != nullptr ? error_message : &local_error;
    error->clear();
    try {
        if (device == nullptr) {
            *error = "device must not be null";
            return false;
        }
        if (!impl_) {
            impl_ = std::make_unique<Impl>();
            if (!impl_) {
                *error = "out of memory";
                return false;
            }
        }
        impl_->session.Reset();
        impl_->info = EncoderInfo{};
        impl_->resolved = ResolvedConfig{};
        impl_->delivered = PendingPacket{};
        impl_->force_keyframe.store(false, std::memory_order_relaxed);

        impl_->device = device;
        impl_->context.Reset();
        device->GetImmediateContext(&impl_->context);
        if (!impl_->context) {
            impl_->device.Reset();
            *error = "ID3D11Device has no immediate context";
            return false;
        }
        if (!impl_->Reconfigure(config, error)) {
            impl_->device.Reset();
            impl_->context.Reset();
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        *error = std::string("Initialize exception: ") + e.what();
        return false;
    } catch (...) {
        *error = "Initialize unknown exception";
        return false;
    }
}

void HardwareEncoder::Shutdown() {
    if (!impl_) {
        return;
    }
    impl_->session.Reset();
    impl_->delivered = PendingPacket{};
    impl_->info = EncoderInfo{};
    impl_->resolved = ResolvedConfig{};
    impl_->requested = EncoderConfig{};
    impl_->force_keyframe.store(false, std::memory_order_relaxed);
    impl_->context.Reset();
    impl_->device.Reset();
}

bool HardwareEncoder::IsInitialized() const noexcept {
    return impl_ && impl_->session.codec != nullptr;
}

bool HardwareEncoder::EncodeTexture(ID3D11Texture2D* texture,
                                    int64_t pts,
                                    EncodedPacket* out_packet,
                                    std::string* error_message) {
    std::string local_error;
    std::string* error = error_message != nullptr ? error_message : &local_error;
    error->clear();
    if (out_packet == nullptr) {
        *error = "out_packet must not be null";
        return false;
    }
    *out_packet = EncodedPacket{};
    try {
        if (!impl_ || impl_->session.codec == nullptr) {
            *error = "encoder is not initialized";
            return false;
        }
        if (texture == nullptr) {
            *error = "texture must not be null";
            return false;
        }
        Impl& m = *impl_;
        if (m.session.flush_sent) {
            *error = "encoder session was flushed; reinitialize before encoding";
            return false;
        }

        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        if (desc.Width == 0 || desc.Height == 0) {
            *error = "texture has zero size";
            return false;
        }
        if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM &&
            desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
            *error = "texture format must be BGRA8 (DXGI_FORMAT_B8G8R8A8_UNORM)";
            return false;
        }

        // Girdi havuzundan bir dilim al (kare CPU'ya inmez).
        av_frame_unref(m.session.frame);
        m.session.frame->format = AV_PIX_FMT_D3D11;
        m.session.frame->width = static_cast<int>(m.resolved.width);
        m.session.frame->height = static_cast<int>(m.resolved.height);
        int ret = av_hwframe_get_buffer(m.session.hw_frames, m.session.frame, 0);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR(ENOMEM)) {
            // Havuz gecici olarak dolu: once bekleyen encoder paketlerini bosalt.
            if (!ReceivePackets(&m.session, error)) {
                return false;
            }
            ret = av_hwframe_get_buffer(m.session.hw_frames, m.session.frame, 0);
        }
        if (ret < 0) {
            *error = FormatError("av_hwframe_get_buffer", ret);
            return false;
        }

        auto* dst_texture = reinterpret_cast<ID3D11Texture2D*>(m.session.frame->data[0]);
        const UINT dst_slice =
            static_cast<UINT>(reinterpret_cast<intptr_t>(m.session.frame->data[1]));
        if (m.session.use_nv12_pool) {
            if (!BlitBgraGpu(&m.session, m.device.Get(), m.context.Get(),
                             texture, desc.Width, desc.Height,
                             dst_texture, dst_slice,
                             m.resolved.width, m.resolved.height,
                             true, error)) {
                av_frame_unref(m.session.frame);
                return false;
            }
        } else if (desc.Width != m.resolved.width || desc.Height != m.resolved.height) {
            // BGRA havuz (NVENC lossless): hedef kucukse GPU VideoProcessor ile olcekle.
            if (!BlitBgraGpu(&m.session, m.device.Get(), m.context.Get(),
                             texture, desc.Width, desc.Height,
                             dst_texture, dst_slice,
                             m.resolved.width, m.resolved.height,
                             false, error)) {
                av_frame_unref(m.session.frame);
                return false;
            }
        } else {
            m.context->CopySubresourceRegion(dst_texture, dst_slice, 0, 0, 0, texture, 0, nullptr);
        }
        const HRESULT removed = m.device->GetDeviceRemovedReason();
        if (FAILED(removed)) {
            av_frame_unref(m.session.frame);
            *error = FormatHResult("ID3D11Device::GetDeviceRemovedReason", removed);
            return false;
        }

        m.session.frame->pts = pts;
        m.session.frame->duration = 1;
        if (m.force_keyframe.exchange(false, std::memory_order_acq_rel)) {
            m.session.frame->pict_type = AV_PICTURE_TYPE_I;
            m.session.frame->flags |= AV_FRAME_FLAG_KEY;
        }

        // Gonder; kuyruk doluysa (EAGAIN) once paketleri toplayip tekrar dene.
        for (int attempt = 0; attempt < 3; ++attempt) {
            ret = avcodec_send_frame(m.session.codec, m.session.frame);
            if (ret != AVERROR(EAGAIN)) {
                break;
            }
            if (!ReceivePackets(&m.session, error)) {
                av_frame_unref(m.session.frame);
                return false;
            }
        }
        av_frame_unref(m.session.frame);
        if (ret == AVERROR(EAGAIN)) {
            *error = "encoder input queue is full";
            return false;
        }
        if (ret < 0) {
            *error = FormatError("avcodec_send_frame", ret);
            return false;
        }

        if (!ReceivePackets(&m.session, error)) {
            return false;
        }
        return m.Deliver(out_packet);
    } catch (const std::exception& e) {
        *error = std::string("EncodeTexture exception: ") + e.what();
        return false;
    } catch (...) {
        *error = "EncodeTexture unknown exception";
        return false;
    }
}

bool HardwareEncoder::Drain(EncodedPacket* out_packet, std::string* error_message) {
    std::string local_error;
    std::string* error = error_message != nullptr ? error_message : &local_error;
    error->clear();
    if (out_packet == nullptr) {
        *error = "out_packet must not be null";
        return false;
    }
    *out_packet = EncodedPacket{};
    try {
        if (!impl_ || impl_->session.codec == nullptr) {
            *error = "encoder is not initialized";
            return false;
        }
        Impl& m = *impl_;
        if (!m.session.pending.empty()) {
            return m.Deliver(out_packet);
        }
        if (m.session.flush_sent) {
            return true; // Tum paketler teslim edildi; bos paket = akis sonu
        }
        const int ret = avcodec_send_frame(m.session.codec, nullptr);
        m.session.flush_sent = true;
        if (ret < 0 && ret != AVERROR_EOF) {
            *error = FormatError("avcodec_send_frame(flush)", ret);
            return false;
        }
        if (!ReceivePackets(&m.session, error)) {
            return false;
        }
        return m.Deliver(out_packet);
    } catch (const std::exception& e) {
        *error = std::string("Drain exception: ") + e.what();
        return false;
    } catch (...) {
        *error = "Drain unknown exception";
        return false;
    }
}

bool HardwareEncoder::ForceKeyFrame() {
    if (!impl_ || impl_->session.codec == nullptr) {
        return false;
    }
    impl_->force_keyframe.store(true, std::memory_order_release);
    return true;
}

bool HardwareEncoder::UpdateBitrate(uint32_t bitrate_kbps, std::string* error_message) {
    std::string local_error;
    std::string* error = error_message != nullptr ? error_message : &local_error;
    error->clear();
    try {
        if (!impl_ || impl_->session.codec == nullptr) {
            *error = "encoder is not initialized";
            return false;
        }
        if (bitrate_kbps > 1000000) {
            *error = "encoder bitrate_kbps is unreasonably large";
            return false;
        }
        Impl& m = *impl_;
        if (m.requested.profile == Profile::PcLossless) {
            // Kayipsiz profil bit hizini kullanmaz; yalnizca ileride TV profiline
            // gecis icin sakla, oturumu bosuna yeniden acma.
            m.requested.bitrate_kbps = bitrate_kbps;
            return true;
        }
        const uint32_t effective =
            bitrate_kbps == 0 ? kDefaultCompatBitrateKbps : bitrate_kbps;
        if (m.resolved.bitrate_kbps == effective) {
            m.requested.bitrate_kbps = bitrate_kbps;
            return true;
        }
        EncoderConfig next = m.requested;
        next.bitrate_kbps = bitrate_kbps;
        return m.Reconfigure(next, error);
    } catch (const std::exception& e) {
        *error = std::string("UpdateBitrate exception: ") + e.what();
        return false;
    } catch (...) {
        *error = "UpdateBitrate unknown exception";
        return false;
    }
}

bool HardwareEncoder::UpdateProfile(Profile profile, std::string* error_message) {
    std::string local_error;
    std::string* error = error_message != nullptr ? error_message : &local_error;
    error->clear();
    try {
        if (!impl_ || impl_->session.codec == nullptr) {
            *error = "encoder is not initialized";
            return false;
        }
        if (profile != Profile::PcLossless && profile != Profile::TvCompatible) {
            *error = "unknown encoder profile";
            return false;
        }
        if (impl_->requested.profile == profile) {
            return true;
        }
        EncoderConfig next = impl_->requested;
        next.profile = profile;
        return impl_->Reconfigure(next, error);
    } catch (const std::exception& e) {
        *error = std::string("UpdateProfile exception: ") + e.what();
        return false;
    } catch (...) {
        *error = "UpdateProfile unknown exception";
        return false;
    }
}

const std::string& HardwareEncoder::BackendName() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->info.backend : kEmpty;
}

const std::string& HardwareEncoder::CodecName() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->info.codec : kEmpty;
}

const EncoderInfo& HardwareEncoder::Info() const noexcept {
    static const EncoderInfo kEmpty;
    return impl_ ? impl_->info : kEmpty;
}

uint32_t HardwareEncoder::BitrateKbps() const noexcept {
    return impl_ ? impl_->info.bitrate_kbps : 0u;
}

const std::string& HardwareEncoder::LastError() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->last_error : kEmpty;
}

} // namespace zcs::encode
