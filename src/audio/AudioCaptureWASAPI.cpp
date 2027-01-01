#include "audio/AudioCaptureWASAPI.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <avrt.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <vector>

namespace zcs::audio {
namespace {

AVSampleFormat GetWasapiSampleFormat(const WAVEFORMATEX* format) {
    bool is_float = format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    if (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE && format->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        const auto* extended = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(format);
        const GUID& subtype = extended->SubFormat;
        is_float = subtype.Data1 == WAVE_FORMAT_IEEE_FLOAT && subtype.Data2 == 0 &&
                   subtype.Data3 == 0x0010 && subtype.Data4[0] == 0x80 &&
                   subtype.Data4[1] == 0x00 && subtype.Data4[2] == 0x00 &&
                   subtype.Data4[3] == 0xAA && subtype.Data4[4] == 0x00 &&
                   subtype.Data4[5] == 0x38 && subtype.Data4[6] == 0x9B &&
                   subtype.Data4[7] == 0x71;
    }
    if (is_float && format->wBitsPerSample == 32) {
        return AV_SAMPLE_FMT_FLT;
    }
    if (!is_float && format->wBitsPerSample == 16) {
        return AV_SAMPLE_FMT_S16;
    }
    if (!is_float && format->wBitsPerSample == 32) {
        return AV_SAMPLE_FMT_S32;
    }
    return AV_SAMPLE_FMT_NONE;
}

} // namespace

AudioCaptureWASAPI::~AudioCaptureWASAPI() {
    Stop();
}

bool AudioCaptureWASAPI::Start(zcs::network::NetworkUDP* network, LogCallback log_callback) {
    if (network == nullptr || thread_.joinable()) {
        return false;
    }
    stop_requested_.store(false, std::memory_order_release);
    try {
        thread_ = std::thread(&AudioCaptureWASAPI::Loop, this, network, std::move(log_callback));
    } catch (...) {
        return false;
    }
    return true;
}

void AudioCaptureWASAPI::Stop() {
    stop_requested_.store(true, std::memory_order_release);
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) {
        thread_.join();
    }
}

bool AudioCaptureWASAPI::IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
}

AudioCaptureStats AudioCaptureWASAPI::GetStats() const noexcept {
    AudioCaptureStats stats{};
    stats.frames_encoded = frames_encoded_.load(std::memory_order_relaxed);
    stats.packets_sent = packets_sent_.load(std::memory_order_relaxed);
    stats.bytes_sent = bytes_sent_.load(std::memory_order_relaxed);
    stats.frames_dropped = frames_dropped_.load(std::memory_order_relaxed);
    stats.encode_latency_ms = encode_latency_ms_.load(std::memory_order_relaxed);
    return stats;
}

void AudioCaptureWASAPI::Loop(zcs::network::NetworkUDP* network, LogCallback log_callback) {
    const auto report = [&log_callback](const std::string& message) {
        if (log_callback) {
            try {
                log_callback(message);
            } catch (...) {
            }
        }
    };
    const HRESULT com_result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(com_result)) {
        report("Audio disabled: CoInitializeEx failed (HRESULT " + std::to_string(com_result) + ")");
        return;
    }

    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
    Microsoft::WRL::ComPtr<IMMDevice> device;
    Microsoft::WRL::ComPtr<IAudioClient> audio_client;
    Microsoft::WRL::ComPtr<IAudioCaptureClient> capture_client;
    WAVEFORMATEX* mix_format = nullptr;
    HANDLE audio_event = nullptr;
    AVCodecContext* encoder = nullptr;
    AVAudioFifo* fifo = nullptr;
    SwrContext* resampler = nullptr;
    AVPacket* encoded = nullptr;
    AVFrame* frame = nullptr;
    bool audio_started = false;

    auto cleanup = [&]() {
        running_.store(false, std::memory_order_release);
        if (audio_started) {
            audio_client->Stop();
        }
        if (frame != nullptr) av_frame_free(&frame);
        if (encoded != nullptr) av_packet_free(&encoded);
        if (fifo != nullptr) av_audio_fifo_free(fifo);
        if (resampler != nullptr) swr_free(&resampler);
        if (encoder != nullptr) avcodec_free_context(&encoder);
        if (mix_format != nullptr) CoTaskMemFree(mix_format);
        if (audio_event != nullptr) CloseHandle(audio_event);
        capture_client.Reset();
        audio_client.Reset();
        device.Reset();
        enumerator.Reset();
        CoUninitialize();
    };

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(enumerator.GetAddressOf()));
    if (FAILED(hr) || FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf())) ||
        FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(audio_client.GetAddressOf()))) ||
        FAILED(audio_client->GetMixFormat(&mix_format))) {
        report("Audio disabled: default WASAPI output endpoint is unavailable");
        cleanup();
        return;
    }

    const AVSampleFormat input_format = GetWasapiSampleFormat(mix_format);
    if (input_format == AV_SAMPLE_FMT_NONE || mix_format->nChannels == 0 || mix_format->nSamplesPerSec == 0) {
        report("Audio disabled: unsupported WASAPI mix format");
        cleanup();
        return;
    }

    const std::array<const AVCodec*, 3> codecs{
        avcodec_find_encoder_by_name("libopus"),
        avcodec_find_encoder_by_name("opus"),
        avcodec_find_encoder(AV_CODEC_ID_AAC)
    };
    const AVCodec* active_codec = nullptr;
    for (size_t i = 0; i < codecs.size(); ++i) {
        const AVCodec* candidate = codecs[i];
        if (candidate == nullptr ||
            std::find(codecs.begin(), codecs.begin() + static_cast<std::ptrdiff_t>(i), candidate) !=
                codecs.begin() + static_cast<std::ptrdiff_t>(i)) {
            continue;
        }

        encoder = avcodec_alloc_context3(candidate);
        if (encoder == nullptr) {
            continue;
        }
        encoder->sample_rate = 48000;
        encoder->sample_fmt = AV_SAMPLE_FMT_FLTP;
        encoder->bit_rate = 128000;
        encoder->time_base = AVRational{1, 48000};
        encoder->flags |= AV_CODEC_FLAG_LOW_DELAY;
        encoder->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
        av_channel_layout_default(&encoder->ch_layout, 2);

        AVDictionary* options = nullptr;
        if (candidate->id == AV_CODEC_ID_OPUS) {
            av_dict_set(&options, "application", "lowdelay", 0);
            av_dict_set(&options, "frame_duration", "20", 0);
        } else if (candidate->id == AV_CODEC_ID_AAC) {
            encoder->profile = AV_PROFILE_AAC_LOW;
        }
        const int open_result = avcodec_open2(encoder, candidate, &options);
        av_dict_free(&options);
        if (open_result >= 0 && encoder->frame_size > 0) {
            active_codec = candidate;
            break;
        }

        char error[AV_ERROR_MAX_STRING_SIZE]{};
        av_strerror(open_result, error, sizeof(error));
        report(std::string("Audio encoder ") + candidate->name + " failed: " + error);
        avcodec_free_context(&encoder);
    }
    if (active_codec == nullptr) {
        report("Audio disabled: no usable libopus, opus, or AAC encoder was found");
        cleanup();
        return;
    }
    report(std::string("WASAPI audio capture started: encoder=") + active_codec->name +
           " sample_rate=48000 channels=2 frame_size=" + std::to_string(encoder->frame_size));

    AVChannelLayout input_layout{};
    AVChannelLayout output_layout{};
    av_channel_layout_default(&input_layout, mix_format->nChannels);
    av_channel_layout_default(&output_layout, 2);
    int resample_result = swr_alloc_set_opts2(&resampler, &output_layout, encoder->sample_fmt,
                                              encoder->sample_rate,
                                              &input_layout, input_format,
                                              static_cast<int>(mix_format->nSamplesPerSec), 0, nullptr);
    av_channel_layout_uninit(&input_layout);
    av_channel_layout_uninit(&output_layout);
    if (resample_result < 0 || resampler == nullptr || swr_init(resampler) < 0) {
        report("Audio disabled: FFmpeg sample-rate/channel conversion could not initialize");
        cleanup();
        return;
    }

    fifo = av_audio_fifo_alloc(encoder->sample_fmt, 2, encoder->frame_size * 4);
    encoded = av_packet_alloc();
    frame = av_frame_alloc();
    if (fifo == nullptr || encoded == nullptr || frame == nullptr) {
        report("Audio disabled: could not allocate encoder frame buffers");
        cleanup();
        return;
    }

    audio_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (audio_event == nullptr ||
        FAILED(audio_client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                        AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                        200000, 0, mix_format, nullptr)) ||
        FAILED(audio_client->SetEventHandle(audio_event)) ||
        FAILED(audio_client->GetService(IID_PPV_ARGS(capture_client.GetAddressOf()))) ||
        FAILED(audio_client->Start())) {
        report("Audio disabled: WASAPI loopback capture could not start");
        cleanup();
        return;
    }
    audio_started = true;

    DWORD task_index = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);
    running_.store(true, std::memory_order_release);
    const auto started_at = std::chrono::steady_clock::now();
    int64_t pts = 0;
    uint32_t audio_frame_id = 0;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        const DWORD wait_result = WaitForSingleObject(audio_event, 100);
        if (wait_result != WAIT_OBJECT_0) {
            continue;
        }
        UINT32 packet_frames = 0;
        while (SUCCEEDED(capture_client->GetNextPacketSize(&packet_frames)) && packet_frames > 0) {
            BYTE* input = nullptr;
            UINT32 frames = 0;
            DWORD buffer_flags = 0;
            if (FAILED(capture_client->GetBuffer(&input, &frames, &buffer_flags, nullptr, nullptr))) {
                break;
            }

            std::vector<uint8_t> silence;
            if ((buffer_flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0) {
                const size_t input_bytes = static_cast<size_t>(frames) * mix_format->nBlockAlign;
                silence.assign(input_bytes, 0);
                input = silence.data();
            }
            const int output_capacity = swr_get_out_samples(resampler, static_cast<int>(frames));
            uint8_t** converted = nullptr;
            int converted_linesize = 0;
            if (output_capacity > 0 &&
                av_samples_alloc_array_and_samples(&converted, &converted_linesize, 2, output_capacity,
                                                   encoder->sample_fmt, 0) >= 0) {
                const uint8_t* input_planes[] = {input};
                const int converted_frames = swr_convert(resampler, converted, output_capacity,
                                                          input_planes, static_cast<int>(frames));
                if (converted_frames > 0 && av_audio_fifo_realloc(fifo, av_audio_fifo_size(fifo) + converted_frames) >= 0) {
                    av_audio_fifo_write(fifo, reinterpret_cast<void**>(converted), converted_frames);
                }
                av_freep(&converted[0]);
                av_freep(&converted);
            }
            capture_client->ReleaseBuffer(frames);

            while (av_audio_fifo_size(fifo) >= encoder->frame_size) {
                av_frame_unref(frame);
                frame->format = encoder->sample_fmt;
                frame->sample_rate = encoder->sample_rate;
                frame->nb_samples = encoder->frame_size;
                frame->pts = pts;
                av_channel_layout_copy(&frame->ch_layout, &encoder->ch_layout);
                if (av_frame_get_buffer(frame, 0) < 0 ||
                    av_audio_fifo_read(fifo, reinterpret_cast<void**>(frame->data), encoder->frame_size) != encoder->frame_size) {
                    frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                const auto encode_start = std::chrono::steady_clock::now();
                pts += frame->nb_samples;
                if (avcodec_send_frame(encoder, frame) < 0) {
                    frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                frames_encoded_.fetch_add(1, std::memory_order_relaxed);
                encode_latency_ms_.store(std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - encode_start).count(), std::memory_order_relaxed);
                while (avcodec_receive_packet(encoder, encoded) == 0) {
                    const uint64_t timestamp_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - started_at).count());
                    zcs::network::SendSummary summary{};
                    uint32_t audio_flags = zcs::network::kFrameFlagAudio;
                    if (active_codec->id == AV_CODEC_ID_AAC) {
                        audio_flags |= zcs::network::kFrameFlagAudioAac;
                    }
                    if (network->SendFrame(encoded->data, static_cast<size_t>(encoded->size), audio_frame_id++,
                                           timestamp_us, audio_flags, &summary, nullptr)) {
                        packets_sent_.fetch_add(summary.packets, std::memory_order_relaxed);
                        bytes_sent_.fetch_add(summary.bytes, std::memory_order_relaxed);
                    } else {
                        frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                    }
                    av_packet_unref(encoded);
                }
            }
            if (FAILED(capture_client->GetNextPacketSize(&packet_frames))) {
                break;
            }
        }
    }

    if (mmcss != nullptr) {
        AvRevertMmThreadCharacteristics(mmcss);
    }
    cleanup();
}

} // namespace zcs::audio
