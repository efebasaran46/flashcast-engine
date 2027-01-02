package com.zerocopystream.receiver;

import android.content.Context;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioPlaybackCaptureConfiguration;
import android.media.AudioRecord;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.media.projection.MediaProjection;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Surface;

import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.nio.ByteBuffer;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Ekrani MediaProjection + VirtualDisplay ile yakalar, MediaCodec donanim
 * kodlayici ile H.264/H.265'e cevirir ve 24 baytlik PacketHeader ile
 * 1400 baytlik UDP parcalari halinde hedef aliciya gonderir.
 * Android 10+ uzerinde AudioPlaybackCaptureConfiguration ile sistem sesi
 * AAC-LC olarak (FLAG_AUDIO | FLAG_AUDIO_AAC) gonderilir.
 */
public final class ScreenStreamer {

    private static final String TAG = "ScreenStreamer";
    private static final int AUDIO_SAMPLE_RATE = 48000;
    private static final int AUDIO_CHANNELS = 2;
    private static final int AUDIO_BITRATE = 128000;

    public interface Listener {
        default void onStatus(String message) {
        }

        default void onError(String message) {
        }

        default void onStats(double fps, double mbps) {
        }

        default void onStopped() {
        }
    }

    private final Context appContext;
    private final MediaProjection projection;
    private final String targetIp;
    private final int targetPort;
    private final int width;
    private final int height;
    private final int bitrateBps;
    private final int fps;
    private final String codecMime;
    private final boolean audioEnabled;
    private final Listener listener;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final AtomicLong bytesSent = new AtomicLong();
    private final Object sendLock = new Object();

    private volatile boolean running;
    private volatile DatagramSocket socket;
    private volatile InetAddress targetAddress;
    private volatile AudioRecord audioRecord;
    private volatile MediaProjection.Callback projectionCallback;
    private boolean projectionClosed;

    private Thread videoThread;
    private Thread audioThread;
    private long streamStartUs;

    public ScreenStreamer(Context context, MediaProjection projection, String targetIp, int targetPort,
                          int width, int height, int bitrateBps, int fps, String codecMime,
                          boolean audioEnabled, Listener listener) {
        this.appContext = context.getApplicationContext();
        this.projection = projection;
        this.targetIp = targetIp;
        this.targetPort = targetPort;
        this.width = width;
        this.height = height;
        this.bitrateBps = bitrateBps;
        this.fps = fps > 0 ? fps : 60;
        this.codecMime = (codecMime == null || codecMime.isEmpty())
                ? StreamProtocol.MIME_H264 : codecMime;
        this.audioEnabled = audioEnabled;
        this.listener = listener;
    }

    /**
     * Secilen codec ve cozunurluk icin verilen FPS degerinin donanim kodlayici
     * tarafindan desteklenip desteklenmedigini kontrol eder (90/120 FPS icin).
     */
    public static boolean isFpsSupported(String mime, int width, int height, int fps) {
        if (mime == null || width <= 0 || height <= 0 || fps <= 0) {
            return false;
        }
        try {
            MediaCodecList codecList = new MediaCodecList(MediaCodecList.REGULAR_CODECS);
            for (MediaCodecInfo info : codecList.getCodecInfos()) {
                if (!info.isEncoder()) {
                    continue;
                }
                boolean mimeMatches = false;
                for (String type : info.getSupportedTypes()) {
                    if (mime.equalsIgnoreCase(type)) {
                        mimeMatches = true;
                        break;
                    }
                }
                if (!mimeMatches) {
                    continue;
                }
                try {
                    MediaCodecInfo.VideoCapabilities caps =
                            info.getCapabilitiesForType(mime).getVideoCapabilities();
                    if (caps != null && caps.areSizeAndRateSupported(width, height, fps)) {
                        return true;
                    }
                } catch (Exception ignored) {
                }
            }
        } catch (Exception ignored) {
        }
        return false;
    }

    public void start() {
        if (running) {
            return;
        }
        try {
            targetAddress = InetAddress.getByName(targetIp);
            DatagramSocket newSocket = new DatagramSocket();
            try {
                newSocket.setSendBufferSize(2 * 1024 * 1024);
            } catch (Exception ignored) {
            }
            socket = newSocket;
        } catch (Exception e) {
            notifyError("Hedef adres gecersiz: " + e.getMessage());
            return;
        }
        streamStartUs = System.nanoTime() / 1000;
        running = true;
        projectionCallback = new MediaProjection.Callback() {
            @Override
            public void onStop() {
                if (running) {
                    running = false;
                    closeSocket();
                    stopAudioRecord();
                    notifyStatus("Ekran paylasimi sistem tarafindan durduruldu.");
                    notifyStopped();
                }
            }
        };
        try {
            projection.registerCallback(projectionCallback, mainHandler);
        } catch (Exception e) {
            Log.w(TAG, "MediaProjection callback could not be registered: " + e.getMessage());
        }

        videoThread = new Thread(this::runVideo, "ScreenStreamerVideo");
        videoThread.start();
        if (audioEnabled) {
            audioThread = new Thread(this::runAudio, "ScreenStreamerAudio");
            audioThread.start();
        }
    }

    public void stop() {
        running = false;
        closeSocket();
        stopAudioRecord();
        joinThread(videoThread);
        joinThread(audioThread);
        videoThread = null;
        audioThread = null;
        synchronized (this) {
            if (!projectionClosed) {
                projectionClosed = true;
                if (projectionCallback != null) {
                    try {
                        projection.unregisterCallback(projectionCallback);
                    } catch (Exception ignored) {
                    }
                    projectionCallback = null;
                }
                if (projection != null) {
                    try {
                        projection.stop();
                    } catch (Exception ignored) {
                    }
                }
            }
        }
    }

    private void joinThread(Thread thread) {
        if (thread == null || thread == Thread.currentThread()) {
            return;
        }
        thread.interrupt();
        try {
            thread.join(2500);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    private void closeSocket() {
        DatagramSocket current = socket;
        socket = null;
        if (current != null) {
            try {
                current.close();
            } catch (Exception ignored) {
            }
        }
    }

    private void stopAudioRecord() {
        AudioRecord record = audioRecord;
        if (record != null) {
            try {
                record.stop();
            } catch (Exception ignored) {
            }
        }
    }

    private void runVideo() {
        MediaCodec codec = null;
        Surface inputSurface = null;
        VirtualDisplay virtualDisplay = null;
        byte[] cachedCsd = null;
        try {
            String mime = codecMime;
            String fallbackNote = null;
            try {
                codec = MediaCodec.createEncoderByType(mime);
            } catch (Exception requestedError) {
                String fallbackMime = StreamProtocol.MIME_HEVC.equals(mime)
                        ? StreamProtocol.MIME_H264 : StreamProtocol.MIME_HEVC;
                codec = MediaCodec.createEncoderByType(fallbackMime);
                fallbackNote = StreamProtocol.MIME_HEVC.equals(mime)
                        ? "H.265 desteklenmiyor; H.264 kullaniliyor."
                        : "H.264 desteklenmiyor; H.265 kullaniliyor.";
                mime = fallbackMime;
            }
            MediaFormat format = MediaFormat.createVideoFormat(mime, width, height);
            format.setInteger(MediaFormat.KEY_COLOR_FORMAT,
                    MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
            format.setInteger(MediaFormat.KEY_BIT_RATE, bitrateBps);
            format.setInteger(MediaFormat.KEY_FRAME_RATE, fps);
            format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
            try {
                format.setInteger(MediaFormat.KEY_OPERATING_RATE, fps);
            } catch (Exception ignored) {
            }
            try {
                format.setInteger(MediaFormat.KEY_PRIORITY, 0);
            } catch (Exception ignored) {
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N_MR1) {
                try {
                    format.setInteger(MediaFormat.KEY_LATENCY, 1);
                } catch (Exception ignored) {
                }
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                try {
                    format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1);
                } catch (Exception ignored) {
                }
            }
            codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            inputSurface = codec.createInputSurface();
            codec.start();

            int densityDpi = appContext.getResources().getDisplayMetrics().densityDpi;
            if (densityDpi <= 0) {
                densityDpi = 320;
            }
            virtualDisplay = projection.createVirtualDisplay("FlashCastScreen",
                    width, height, densityDpi,
                    DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
                    inputSurface, null, null);
            if (virtualDisplay == null) {
                throw new IllegalStateException("VirtualDisplay olusturulamadi");
            }
            String codecLabel = mime.equals(StreamProtocol.MIME_HEVC) ? "H.265" : "H.264";
            String startMessage = codecLabel + " ekran yayini baslatildi ("
                    + width + "x" + height + " @ " + fps + " FPS).";
            notifyStatus(fallbackNote != null ? fallbackNote + " " + startMessage : startMessage);

            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            long frameId = 0;
            long statStartNs = System.nanoTime();
            long statStartBytes = bytesSent.get();
            long statFrames = 0;
            long syncStartNs = System.nanoTime();
            final long[] syncRequestAtNs = {200_000_000L, 1_200_000_000L};
            int syncRequestsDone = 0;

            while (running) {
                if (syncRequestsDone < syncRequestAtNs.length
                        && System.nanoTime() - syncStartNs >= syncRequestAtNs[syncRequestsDone]) {
                    requestSyncFrame(codec);
                    syncRequestsDone++;
                }
                int index = codec.dequeueOutputBuffer(info, 10000);
                if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    if (cachedCsd == null) {
                        cachedCsd = readCsdFromFormat(codec.getOutputFormat());
                    }
                } else if (index == MediaCodec.INFO_TRY_AGAIN_LATER) {
                    // bos gec
                } else if (index >= 0) {
                    try {
                        if ((info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) {
                            ByteBuffer buffer = codec.getOutputBuffer(index);
                            if (buffer != null && info.size > 0) {
                                byte[] csd = new byte[info.size];
                                buffer.position(info.offset);
                                buffer.get(csd, 0, info.size);
                                cachedCsd = csd;
                            }
                        } else if (info.size > 0) {
                            ByteBuffer buffer = codec.getOutputBuffer(index);
                            if (buffer != null) {
                                buffer.position(info.offset);
                                buffer.limit(info.offset + info.size);
                                boolean keyFrame =
                                        (info.flags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0;
                                byte[] payload;
                                if (keyFrame && cachedCsd != null && cachedCsd.length > 0) {
                                    payload = new byte[cachedCsd.length + info.size];
                                    System.arraycopy(cachedCsd, 0, payload, 0, cachedCsd.length);
                                    buffer.get(payload, cachedCsd.length, info.size);
                                } else {
                                    payload = new byte[info.size];
                                    buffer.get(payload, 0, info.size);
                                }
                                int flags = keyFrame
                                        ? (StreamProtocol.FLAG_KEYFRAME | StreamProtocol.FLAG_IDR)
                                        : 0;
                                long timestampUs = info.presentationTimeUs > 0
                                        ? info.presentationTimeUs
                                        : (System.nanoTime() / 1000 - streamStartUs);
                                sendMediaPacket(payload, frameId, flags, timestampUs);
                                frameId = (frameId + 1L) & 0xFFFFFFFFL;
                                statFrames++;
                            }
                        }
                    } finally {
                        codec.releaseOutputBuffer(index, false);
                    }
                }

                long nowNs = System.nanoTime();
                if (nowNs - statStartNs >= 500_000_000L) {
                    double seconds = (nowNs - statStartNs) / 1_000_000_000.0;
                    long totalBytes = bytesSent.get();
                    double fps = statFrames / seconds;
                    double mbps = (totalBytes - statStartBytes) * 8.0
                            / (seconds * 1_000_000.0);
                    notifyStats(fps, mbps);
                    statStartNs = nowNs;
                    statStartBytes = totalBytes;
                    statFrames = 0;
                }
            }
        } catch (Exception e) {
            if (running) {
                running = false;
                closeSocket();
                stopAudioRecord();
                notifyError("Ekran yayini baslatilamadi: " + e.getMessage());
            } else {
                Log.i(TAG, "Video thread ended: " + e.getMessage());
            }
        } finally {
            if (virtualDisplay != null) {
                try {
                    virtualDisplay.release();
                } catch (Exception ignored) {
                }
            }
            if (codec != null) {
                try {
                    codec.stop();
                } catch (Exception ignored) {
                }
                try {
                    codec.release();
                } catch (Exception ignored) {
                }
            }
            if (inputSurface != null) {
                try {
                    inputSurface.release();
                } catch (Exception ignored) {
                }
            }
        }
    }

    private static void requestSyncFrame(MediaCodec codec) {
        try {
            Bundle params = new Bundle();
            params.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
            codec.setParameters(params);
        } catch (Exception ignored) {
        }
    }

    private byte[] readCsdFromFormat(MediaFormat format) {
        if (format == null) {
            return null;
        }
        try {
            ByteBuffer csd0 = format.getByteBuffer("csd-0");
            if (csd0 == null || !csd0.hasRemaining()) {
                return null;
            }
            byte[] data = new byte[csd0.remaining()];
            csd0.get(data);
            return data;
        } catch (Exception e) {
            return null;
        }
    }

    private void runAudio() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) {
            notifyStatus("Sistem sesi aktarimi Android 10+ gerektirir; video devam ediyor.");
            return;
        }
        AudioRecord record = null;
        MediaCodec encoder = null;
        try {
            AudioPlaybackCaptureConfiguration captureConfig =
                    new AudioPlaybackCaptureConfiguration.Builder(projection)
                            .addMatchingUsage(AudioAttributes.USAGE_MEDIA)
                            .addMatchingUsage(AudioAttributes.USAGE_GAME)
                            .addMatchingUsage(AudioAttributes.USAGE_UNKNOWN)
                            .build();
            int minBuffer = AudioRecord.getMinBufferSize(AUDIO_SAMPLE_RATE,
                    AudioFormat.CHANNEL_IN_STEREO, AudioFormat.ENCODING_PCM_16BIT);
            if (minBuffer <= 0) {
                minBuffer = 3840;
            }
            AudioFormat audioFormat = new AudioFormat.Builder()
                    .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                    .setSampleRate(AUDIO_SAMPLE_RATE)
                    .setChannelMask(AudioFormat.CHANNEL_IN_STEREO)
                    .build();
            record = new AudioRecord.Builder()
                    .setAudioFormat(audioFormat)
                    .setBufferSizeInBytes(Math.max(minBuffer * 2, 3840))
                    .setAudioPlaybackCaptureConfig(captureConfig)
                    .build();
            audioRecord = record;

            encoder = MediaCodec.createEncoderByType(StreamProtocol.MIME_AAC);
            MediaFormat aacFormat = MediaFormat.createAudioFormat(
                    StreamProtocol.MIME_AAC, AUDIO_SAMPLE_RATE, AUDIO_CHANNELS);
            aacFormat.setInteger(MediaFormat.KEY_AAC_PROFILE,
                    MediaCodecInfo.CodecProfileLevel.AACObjectLC);
            aacFormat.setInteger(MediaFormat.KEY_BIT_RATE, AUDIO_BITRATE);
            aacFormat.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 16384);
            encoder.configure(aacFormat, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            encoder.start();
            record.startRecording();

            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            long audioFrameId = 0;
            while (running) {
                int inputIndex = encoder.dequeueInputBuffer(10000);
                if (inputIndex >= 0) {
                    ByteBuffer input = encoder.getInputBuffer(inputIndex);
                    if (input != null) {
                        input.clear();
                        int capacity = Math.min(input.remaining(), 4096);
                        int read = record.read(input, capacity, AudioRecord.READ_BLOCKING);
                        if (read > 0) {
                            long ptsUs = System.nanoTime() / 1000 - streamStartUs;
                            encoder.queueInputBuffer(inputIndex, 0, read, ptsUs, 0);
                        } else {
                            encoder.queueInputBuffer(inputIndex, 0, 0, 0, 0);
                        }
                    } else {
                        encoder.queueInputBuffer(inputIndex, 0, 0, 0, 0);
                    }
                }
                while (true) {
                    int outputIndex = encoder.dequeueOutputBuffer(info, 0);
                    if (outputIndex == MediaCodec.INFO_TRY_AGAIN_LATER) {
                        break;
                    }
                    if (outputIndex == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                        continue;
                    }
                    if (outputIndex < 0) {
                        continue;
                    }
                    try {
                        if ((info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0
                                && info.size > 0
                                && info.size <= StreamProtocol.MAX_UDP_PAYLOAD) {
                            ByteBuffer output = encoder.getOutputBuffer(outputIndex);
                            if (output != null) {
                                output.position(info.offset);
                                output.limit(info.offset + info.size);
                                byte[] payload = new byte[info.size];
                                output.get(payload);
                                long ptsUs = info.presentationTimeUs > 0
                                        ? info.presentationTimeUs
                                        : (System.nanoTime() / 1000 - streamStartUs);
                                sendMediaPacket(payload, audioFrameId,
                                        StreamProtocol.FLAG_AUDIO | StreamProtocol.FLAG_AUDIO_AAC,
                                        ptsUs);
                                audioFrameId = (audioFrameId + 1L) & 0xFFFFFFFFL;
                            }
                        }
                    } finally {
                        encoder.releaseOutputBuffer(outputIndex, false);
                    }
                }
            }
        } catch (Exception e) {
            if (running) {
                notifyStatus("Sistem sesi aktarilamiyor: " + e.getMessage());
            }
        } finally {
            if (audioRecord == record) {
                audioRecord = null;
            }
            if (record != null) {
                try {
                    record.stop();
                } catch (Exception ignored) {
                }
                try {
                    record.release();
                } catch (Exception ignored) {
                }
            }
            if (encoder != null) {
                try {
                    encoder.stop();
                } catch (Exception ignored) {
                }
                try {
                    encoder.release();
                } catch (Exception ignored) {
                }
            }
        }
    }

    private void sendMediaPacket(byte[] payload, long frameId, int flags, long timestampUs) {
        if (payload == null || payload.length == 0) {
            return;
        }
        DatagramSocket currentSocket = socket;
        InetAddress address = targetAddress;
        if (currentSocket == null || currentSocket.isClosed() || address == null) {
            return;
        }
        int totalPackets = (payload.length + StreamProtocol.MAX_UDP_PAYLOAD - 1)
                / StreamProtocol.MAX_UDP_PAYLOAD;
        if (totalPackets <= 0 || totalPackets > 0xFFFF) {
            return;
        }
        for (int i = 0; i < totalPackets; i++) {
            int offset = i * StreamProtocol.MAX_UDP_PAYLOAD;
            int chunk = Math.min(StreamProtocol.MAX_UDP_PAYLOAD, payload.length - offset);
            byte[] header = StreamProtocol.buildPacketHeader(
                    frameId, i, totalPackets, flags, timestampUs);
            byte[] datagram = new byte[header.length + chunk];
            System.arraycopy(header, 0, datagram, 0, header.length);
            System.arraycopy(payload, offset, datagram, header.length, chunk);
            DatagramPacket packet = new DatagramPacket(
                    datagram, datagram.length, address, targetPort);
            try {
                synchronized (sendLock) {
                    currentSocket.send(packet);
                }
                bytesSent.addAndGet(datagram.length);
            } catch (Exception e) {
                if (running) {
                    Log.w(TAG, "UDP send failed: " + e.getMessage());
                }
                return;
            }
        }
    }

    private void notifyStatus(String message) {
        if (listener != null) {
            listener.onStatus(message);
        }
    }

    private void notifyError(String message) {
        if (listener != null) {
            listener.onError(message);
        }
    }

    private void notifyStats(double fps, double mbps) {
        if (listener != null) {
            listener.onStats(fps, mbps);
        }
    }

    private void notifyStopped() {
        if (listener != null) {
            listener.onStopped();
        }
    }
}
