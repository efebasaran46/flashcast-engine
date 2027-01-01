#include "receiver/AudioPlayerWASAPI.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <avrt.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <chrono>
#include <cstring>
#include <utility>

namespace zcr {

AudioPlayerWASAPI::~AudioPlayerWASAPI() {
    Stop();
}

bool AudioPlayerWASAPI::Start() {
    if (thread_.joinable()) {
        return false;
    }
    stop_requested_.store(false, std::memory_order_release);
    try {
        thread_ = std::thread(&AudioPlayerWASAPI::Loop, this);
    } catch (...) {
        return false;
    }
    return true;
}

void AudioPlayerWASAPI::QueuePacket(const uint8_t* data, size_t size,
                                    uint64_t timestamp_us, bool aac_codec) {
    if (data == nullptr || size == 0) {
        packets_dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    QueuedPacket packet{};
    packet.data.assign(data, data + size);
    packet.timestamp_us = timestamp_us;
    packet.aac_codec = aac_codec;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        packets_received_.fetch_add(1, std::memory_order_relaxed);
        constexpr size_t kMaxQueuedPackets = 64;
        if (queue_.size() >= kMaxQueuedPackets) {
            queue_.pop_front();
            packets_dropped_.fetch_add(1, std::memory_order_relaxed);
        }
        queue_.push_back(std::move(packet));
    }
    queue_cv_.notify_one();
}

void AudioPlayerWASAPI::Stop() {
    stop_requested_.store(true, std::memory_order_release);
    queue_cv_.notify_all();
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) {
        thread_.join();
    }
}

bool AudioPlayerWASAPI::IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
}

AudioPlayerStats AudioPlayerWASAPI::GetStats() const noexcept {
    AudioPlayerStats stats{};
    stats.packets_received = packets_received_.load(std::memory_order_relaxed);
    stats.packets_decoded = packets_decoded_.load(std::memory_order_relaxed);
    stats.samples_played = samples_played_.load(std::memory_order_relaxed);
    stats.packets_dropped = packets_dropped_.load(std::memory_order_relaxed);
    stats.decode_latency_ms = decode_latency_ms_.load(std::memory_order_relaxed);
    return stats;
}

void AudioPlayerWASAPI::Loop() {
    const HRESULT com_result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(com_result)) {
        return;
    }

    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
    Microsoft::WRL::ComPtr<IMMDevice> device;
    Microsoft::WRL::ComPtr<IAudioClient> audio_client;
    Microsoft::WRL::ComPtr<IAudioRenderClient> render_client;
    AVCodecContext* decoder = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    SwrContext* resampler = nullptr;
    bool audio_started = false;

    auto cleanup = [&]() {
        running_.store(false, std::memory_order_release);
        if (audio_started) {
            audio_client->Stop();
        }
        if (frame != nullptr) av_frame_free(&frame);
        if (packet != nullptr) av_packet_free(&packet);
        if (resampler != nullptr) swr_free(&resampler);
        if (decoder != nullptr) avcodec_free_context(&decoder);
        render_client.Reset();
        audio_client.Reset();
        device.Reset();
        enumerator.Reset();
        CoUninitialize();
    };

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(enumerator.GetAddressOf()));
    if (FAILED(hr) || FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf())) ||
        FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(audio_client.GetAddressOf())))) {
        cleanup();
        return;
    }

    WAVEFORMATEX output_format{};
    output_format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    output_format.nChannels = 2;
    output_format.nSamplesPerSec = 48000;
    output_format.wBitsPerSample = 32;
    output_format.nBlockAlign = 8;
    output_format.nAvgBytesPerSec = output_format.nSamplesPerSec * output_format.nBlockAlign;
    if (FAILED(audio_client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 100000, 0,
                                        &output_format, nullptr)) ||
        FAILED(audio_client->GetService(IID_PPV_ARGS(render_client.GetAddressOf())))) {
        cleanup();
        return;
    }

    packet = av_packet_alloc();
    frame = av_frame_alloc();
    if (packet == nullptr || frame == nullptr || FAILED(audio_client->Start())) {
        cleanup();
        return;
    }
    audio_started = true;

    DWORD task_index = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);
    running_.store(true, std::memory_order_release);
    bool decoder_ready = false;

    auto configure_decoder = [&](bool aac_codec) {
        decoder_ready = false;
        if (decoder != nullptr) avcodec_free_context(&decoder);
        if (resampler != nullptr) swr_free(&resampler);
        const AVCodecID codec_id = aac_codec ? AV_CODEC_ID_AAC : AV_CODEC_ID_OPUS;
        const AVCodec* codec = avcodec_find_decoder(codec_id);
        if (codec == nullptr) return false;
        decoder = avcodec_alloc_context3(codec);
        if (decoder == nullptr) return false;
        decoder->sample_rate = 48000;
        decoder->time_base = AVRational{1, 48000};
        av_channel_layout_default(&decoder->ch_layout, 2);
        decoder->flags |= AV_CODEC_FLAG_LOW_DELAY;
        if (aac_codec) {
            decoder->extradata = static_cast<uint8_t*>(av_mallocz(2 + AV_INPUT_BUFFER_PADDING_SIZE));
            if (decoder->extradata == nullptr) return false;
            decoder->extradata[0] = 0x11;
            decoder->extradata[1] = 0x90;
            decoder->extradata_size = 2;
        }
        if (avcodec_open2(decoder, codec, nullptr) < 0) {
            avcodec_free_context(&decoder);
            return false;
        }

        AVChannelLayout output_layout{};
        av_channel_layout_default(&output_layout, 2);
        const AVSampleFormat input_format = decoder->sample_fmt != AV_SAMPLE_FMT_NONE
            ? decoder->sample_fmt : AV_SAMPLE_FMT_FLTP;
        const int swr_result = swr_alloc_set_opts2(&resampler, &output_layout, AV_SAMPLE_FMT_FLT, 48000,
                                                   &decoder->ch_layout, input_format, 48000,
                                                   0, nullptr);
        av_channel_layout_uninit(&output_layout);
        if (swr_result < 0 || resampler == nullptr || swr_init(resampler) < 0) {
            if (resampler != nullptr) swr_free(&resampler);
            avcodec_free_context(&decoder);
            return false;
        }
        decoder_ready = true;
        return true;
    };

    while (!stop_requested_.load(std::memory_order_acquire)) {
        QueuedPacket queued{};
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait_for(lock, std::chrono::milliseconds(10), [this] {
                return stop_requested_.load(std::memory_order_acquire) || !queue_.empty();
            });
            if (stop_requested_.load(std::memory_order_acquire)) {
                break;
            }
            if (queue_.empty()) {
                continue;
            }
            queued = std::move(queue_.front());
            queue_.pop_front();
        }

        if (!decoder_ready || decoder == nullptr ||
            (queued.aac_codec != (decoder->codec_id == AV_CODEC_ID_AAC))) {
            if (!configure_decoder(queued.aac_codec)) {
                packets_dropped_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
        }

        av_packet_unref(packet);
        if (av_new_packet(packet, static_cast<int>(queued.data.size())) < 0) {
            packets_dropped_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        std::memcpy(packet->data, queued.data.data(), queued.data.size());
        packet->pts = static_cast<int64_t>(queued.timestamp_us * 48000ull / 1000000ull);
        const auto decode_start = std::chrono::steady_clock::now();
        if (avcodec_send_packet(decoder, packet) < 0) {
            packets_dropped_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        packets_decoded_.fetch_add(1, std::memory_order_relaxed);
        decode_latency_ms_.store(std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - decode_start).count(), std::memory_order_relaxed);

        while (avcodec_receive_frame(decoder, frame) == 0) {
            const int output_capacity = swr_get_out_samples(resampler, frame->nb_samples);
            uint8_t** output = nullptr;
            int output_linesize = 0;
            if (output_capacity <= 0 ||
                av_samples_alloc_array_and_samples(&output, &output_linesize, 2, output_capacity,
                                                   AV_SAMPLE_FMT_FLT, 0) < 0) {
                av_frame_unref(frame);
                packets_dropped_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const int output_samples = swr_convert(resampler, output, output_capacity,
                                                   const_cast<const uint8_t**>(frame->extended_data),
                                                   frame->nb_samples);
            if (output_samples > 0) {
                UINT32 padding = 0;
                UINT32 buffer_frames = 0;
                if (SUCCEEDED(audio_client->GetCurrentPadding(&padding)) &&
                    SUCCEEDED(audio_client->GetBufferSize(&buffer_frames))) {
                    while (buffer_frames - std::min(buffer_frames, padding) < static_cast<UINT32>(output_samples) &&
                           !stop_requested_.load(std::memory_order_acquire)) {
                        Sleep(2);
                        if (FAILED(audio_client->GetCurrentPadding(&padding))) break;
                    }
                    if (!stop_requested_.load(std::memory_order_acquire) &&
                        buffer_frames - std::min(buffer_frames, padding) >= static_cast<UINT32>(output_samples)) {
                        BYTE* destination = nullptr;
                        if (SUCCEEDED(render_client->GetBuffer(static_cast<UINT32>(output_samples), &destination))) {
                            std::memcpy(destination, output[0], static_cast<size_t>(output_samples) * 2 * sizeof(float));
                            if (SUCCEEDED(render_client->ReleaseBuffer(static_cast<UINT32>(output_samples), 0))) {
                                samples_played_.fetch_add(static_cast<uint64_t>(output_samples), std::memory_order_relaxed);
                            } else {
                                packets_dropped_.fetch_add(1, std::memory_order_relaxed);
                            }
                        } else {
                            packets_dropped_.fetch_add(1, std::memory_order_relaxed);
                        }
                    } else {
                        packets_dropped_.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            av_freep(&output[0]);
            av_freep(&output);
            av_frame_unref(frame);
        }
    }

    if (mmcss != nullptr) {
        AvRevertMmThreadCharacteristics(mmcss);
    }
    cleanup();
}

} // namespace zcr
