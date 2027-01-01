package com.zerocopystream.receiver;

import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;
import android.media.MediaCodec;
import android.media.MediaFormat;
import android.os.Build;
import android.util.Log;
import android.view.Surface;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.SocketTimeoutException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.TimeUnit;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;

/**
 * UDP uzerinden ZeroCopyStream paketlerini alir, 24 baytlik PacketHeader ile
 * kareleri birlestirir, 76 baytlik Discovery isteklerine yanit verir ve
 * tam Annex-B karelerini LowLatencyDecoder'a besler.
 */
public final class UdpStreamReceiver {

    private static final String TAG = "UdpStreamReceiver";
    private static final int RECV_BUFFER_BYTES = 8 * 1024 * 1024;
    private static final int SOCKET_TIMEOUT_MS = 100;
    private static final long FRAME_TIMEOUT_NS = 200_000_000L;     // 200 ms
    private static final long STREAM_IDLE_RESET_NS = 1_500_000_000L; // 1.5 s

    public interface StatsListener {
        void onStats(Stats stats);

        default void onStreamState(boolean streaming) {
        }

        default void onReceiverError(String message) {
        }
    }

    public static final class Stats {
        public final String codec;
        public final int width;
        public final int height;
        public final double fps;
        public final double decodeLatencyMs;
        public final double bandwidthMbps;
        public final long packetsReceived;
        public final long framesDropped;
        public final long discoveryReplies;
          public final boolean audioActive;

        Stats(String codec, int width, int height, double fps, double decodeLatencyMs,
              double bandwidthMbps, long packetsReceived, long framesDropped,
              long discoveryReplies, boolean audioActive) {
            this.codec = codec;
            this.width = width;
            this.height = height;
            this.fps = fps;
            this.decodeLatencyMs = decodeLatencyMs;
            this.bandwidthMbps = bandwidthMbps;
            this.packetsReceived = packetsReceived;
            this.framesDropped = framesDropped;
            this.discoveryReplies = discoveryReplies;
            this.audioActive = audioActive;
        }
    }

    private static final class PendingFrame {
        final int totalPackets;
        final int flags;
        final long timestampUs;
        final long firstSeenNs;
        final byte[][] parts;
        int receivedPackets;
        int totalBytes;

        PendingFrame(int totalPackets, int flags, long timestampUs, long nowNs) {
            this.totalPackets = totalPackets;
            this.flags = flags;
            this.timestampUs = timestampUs;
            this.firstSeenNs = nowNs;
            this.parts = new byte[totalPackets][];
        }
    }

    private static final class VideoFrame {
        final long frameId;
        final int flags;
        final long timestampUs;
        final byte[] data;

        VideoFrame(long frameId, int flags, long timestampUs, byte[] data) {
            this.frameId = frameId;
            this.flags = flags;
            this.timestampUs = timestampUs;
            this.data = data;
        }
    }

    private final int listenPort;
    private final String deviceName;
    private final StatsListener statsListener;
    private final LowLatencyDecoder decoder = new LowLatencyDecoder();
    private final ArrayBlockingQueue<VideoFrame> videoQueue = new ArrayBlockingQueue<>(3);
    private final ArrayBlockingQueue<AudioPacket> audioQueue = new ArrayBlockingQueue<>(64);
    private final AtomicBoolean recoveryRequired = new AtomicBoolean(true);
    private final AtomicLong packetsReceivedTotal = new AtomicLong();
    private final AtomicLong framesDroppedTotal = new AtomicLong();
    private final AtomicLong discoveryRepliesTotal = new AtomicLong();
    private final AtomicLong bytesReceivedTotal = new AtomicLong();
    private final AtomicLong lastVideoPacketNs = new AtomicLong();
    private final AtomicLong lastAudioPacketNs = new AtomicLong();
    private final AtomicLong audioPacketsPlayed = new AtomicLong();

    private final Object decoderLock = new Object();
    private volatile boolean running;
    private volatile Surface targetSurface;
    private Thread workerThread;
    private Thread videoThread;
    private Thread audioThread;
    private volatile DatagramSocket socket;

    // Surface henuz hazir degilken gelen son gecerli IDR karesi
    private byte[] pendingIdrData;
    private String pendingIdrMime;
    private byte[] pendingIdrCsd0;
    private byte[] pendingIdrCsd1;
    private long pendingIdrPtsUs;
    private volatile String activeMime;
    private byte[] lastCsd0;
    private byte[] lastCsd1;
    private volatile boolean waitingForIdr = true;
    private volatile boolean videoStreaming;
    private volatile boolean audioActive;

    private static final class AudioPacket {
        final byte[] data;
        final long timestampUs;
        final boolean aacCodec;

        AudioPacket(byte[] data, long timestampUs, boolean aacCodec) {
            this.data = data;
            this.timestampUs = timestampUs;
            this.aacCodec = aacCodec;
        }
    }

    public UdpStreamReceiver(int listenPort, String deviceName, StatsListener statsListener) {
        this.listenPort = listenPort > 0 ? listenPort : StreamProtocol.DEFAULT_PORT;
        this.deviceName = (deviceName != null && !deviceName.isEmpty())
                ? deviceName
                : (Build.MANUFACTURER + " " + Build.MODEL);
        this.statsListener = statsListener;
    }

    public void setSurface(Surface surface) {
        synchronized (decoderLock) {
            this.targetSurface = surface;
            if (surface == null || !surface.isValid()) {
                decoder.release();
                waitingForIdr = true;
                return;
            }

            // Surface hazir oldugu an bellekte bekleyen IDR varsa hic beklemeden
            // MediaCodec'i kur ve ilk kareyi hemen ekrana bas.
            if (pendingIdrData != null && pendingIdrMime != null && pendingIdrCsd0 != null) {
                activeMime = pendingIdrMime;
                lastCsd0 = pendingIdrCsd0;
                lastCsd1 = pendingIdrCsd1;
                if (decoder.configure(activeMime, surface, 1920, 1080, lastCsd0, lastCsd1)) {
                    int rendered = decoder.decodeFrame(
                            pendingIdrData, pendingIdrData.length, pendingIdrPtsUs, true);
                    if (rendered >= 0) {
                        waitingForIdr = false;
                        pendingIdrData = null;
                        Log.i(TAG, "Started immediately from cached pendingIdrFrame");
                    } else {
                        decoder.release();
                        waitingForIdr = true;
                    }
                }
            }
        }
    }

    public synchronized void start() {
        if (running) {
            return;
        }
        running = true;
        workerThread = new Thread(this::runLoop, "ZeroCopyUdpReceiver");
        workerThread.setPriority(Thread.NORM_PRIORITY + 1);
        workerThread.start();
        videoThread = new Thread(this::decodeLoop, "ZeroCopyVideoDecoder");
        videoThread.setPriority(Thread.NORM_PRIORITY + 1);
        videoThread.start();
        audioThread = new Thread(this::audioLoop, "ZeroCopyOpusAudio");
        audioThread.setPriority(Thread.NORM_PRIORITY + 1);
        audioThread.start();
    }

    public synchronized void stop() {
        running = false;
        if (socket != null) {
            socket.close();
            socket = null;
        }
        if (workerThread != null) {
            workerThread.interrupt();
            try {
                workerThread.join(1000);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
            workerThread = null;
        }
        if (videoThread != null) {
            videoThread.interrupt();
            try {
                videoThread.join(1000);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
            videoThread = null;
        }
        if (audioThread != null) {
            audioThread.interrupt();
            try {
                audioThread.join(1000);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
            audioThread = null;
        }
        videoQueue.clear();
        audioQueue.clear();
        setVideoStreaming(false);
    }

    private void runLoop() {
        try {
            socket = new DatagramSocket(null);
            socket.setReuseAddress(true);
            socket.setBroadcast(true);
            try {
                socket.setReceiveBufferSize(RECV_BUFFER_BYTES);
            } catch (IOException bufferError) {
                Log.w(TAG, "Could not set 8 MB UDP receive buffer: " + bufferError.getMessage());
            }
            socket.setSoTimeout(SOCKET_TIMEOUT_MS);
            socket.bind(new InetSocketAddress("0.0.0.0", listenPort));
            Log.i(TAG, "Listening on UDP 0.0.0.0:" + listenPort + " as '" + deviceName + "'");
        } catch (IOException e) {
            Log.e(TAG, "Failed to bind UDP socket on port " + listenPort, e);
            running = false;
            if (statsListener != null) {
                statsListener.onReceiverError("UDP " + listenPort + " bind edilemedi: " + e.getMessage());
            }
            return;
        }

        final byte[] recvBuf = new byte[65536];
        final DatagramPacket packet = new DatagramPacket(recvBuf, recvBuf.length);
        final StreamProtocol.PacketHeader hdr = new StreamProtocol.PacketHeader();
        final Map<Long, PendingFrame> pending = new LinkedHashMap<>();
        final ByteArrayOutputStream frameOut = new ByteArrayOutputStream(256 * 1024);

        final short caps = StreamProtocol.CAP_420 | StreamProtocol.CAP_H264 | StreamProtocol.CAP_HEVC;
        final byte[] discoveryReply = StreamProtocol.buildDiscoveryReply(listenPort, deviceName, caps);

        packetsReceivedTotal.set(0);
        framesDroppedTotal.set(0);
        discoveryRepliesTotal.set(0);
        bytesReceivedTotal.set(0);
        audioPacketsPlayed.set(0);
        lastVideoPacketNs.set(0);
        lastAudioPacketNs.set(0);
        recoveryRequired.set(true);
        videoQueue.clear();
        audioQueue.clear();
        synchronized (decoderLock) {
            waitingForIdr = true;
            activeMime = null;
            lastCsd0 = null;
            lastCsd1 = null;
            pendingIdrData = null;
            pendingIdrMime = null;
            pendingIdrCsd0 = null;
            pendingIdrCsd1 = null;
        }

        while (running) {
            try {
                packet.setLength(recvBuf.length);
                socket.receive(packet);
            } catch (SocketTimeoutException timeout) {
                // Zaman asimina ugrayan eksik kareleri temizle
                long nowNs = System.nanoTime();
                Iterator<Map.Entry<Long, PendingFrame>> it = pending.entrySet().iterator();
                while (it.hasNext()) {
                    if (nowNs - it.next().getValue().firstSeenNs > FRAME_TIMEOUT_NS) {
                        it.remove();
                        recoveryRequired.set(true);
                        framesDroppedTotal.incrementAndGet();
                    }
                }
                continue;
            } catch (IOException e) {
                if (running) {
                    Log.w(TAG, "UDP receive error: " + e.getMessage());
                    running = false;
                    reportReceiverError("UDP alımı durdu: " + e.getMessage());
                }
                break;
            }

            int length = packet.getLength();
            if (length < 4) {
                continue;
            }
            bytesReceivedTotal.addAndGet(length);
            int magic = StreamProtocol.readMagicLe(recvBuf, length);

            // 1) Discovery istegi (76 bayt) -> otomatik yanit
            if (magic == StreamProtocol.DISCOVERY_MAGIC) {
                if (StreamProtocol.isDiscoveryRequest(recvBuf, length)) {
                    try {
                        InetAddress sender = packet.getAddress();
                        int senderPort = packet.getPort();
                        DatagramPacket reply = new DatagramPacket(
                                discoveryReply, discoveryReply.length, sender, senderPort);
                        socket.send(reply);
                        discoveryRepliesTotal.incrementAndGet();
                    } catch (IOException e) {
                        Log.w(TAG, "Discovery reply failed: " + e.getMessage());
                    }
                }
                continue;
            }

            // 2) Video paketi (24 bayt baslik + <= 1400 bayt yuk)
            if (!StreamProtocol.parsePacketHeader(recvBuf, length, hdr)) {
                continue;
            }
            int payloadLen = length - StreamProtocol.PACKET_HEADER_SIZE;
            if (payloadLen <= 0 || payloadLen > StreamProtocol.MAX_UDP_PAYLOAD) {
                continue;
            }
            packetsReceivedTotal.incrementAndGet();
            long nowNs = System.nanoTime();
            if ((hdr.flags & StreamProtocol.FLAG_AUDIO) != 0) {
                lastAudioPacketNs.set(nowNs);
                if (hdr.totalPackets == 1) {
                    byte[] audioData = Arrays.copyOfRange(recvBuf,
                            StreamProtocol.PACKET_HEADER_SIZE, length);
                        AudioPacket audio = new AudioPacket(audioData, hdr.timestampUs,
                            (hdr.flags & StreamProtocol.FLAG_AUDIO_AAC) != 0);
                        if (!audioQueue.offer(audio)) {
                        audioQueue.poll();
                        audioQueue.offer(audio);
                    }
                }
                continue;
            }
            lastVideoPacketNs.set(nowNs);
            PendingFrame entry = pending.get(hdr.frameId);
            if (entry == null) {
                if (pending.size() >= 8) {
                    Iterator<Map.Entry<Long, PendingFrame>> stale = pending.entrySet().iterator();
                    if (stale.hasNext()) {
                        stale.next();
                        stale.remove();
                        recoveryRequired.set(true);
                        framesDroppedTotal.incrementAndGet();
                    }
                }
                entry = new PendingFrame(hdr.totalPackets, hdr.flags, hdr.timestampUs, nowNs);
                pending.put(hdr.frameId, entry);
            } else if (entry.totalPackets != hdr.totalPackets) {
                continue;
            }

            if (entry.parts[hdr.packetIndex] == null) {
                byte[] chunk = new byte[payloadLen];
                System.arraycopy(recvBuf, StreamProtocol.PACKET_HEADER_SIZE, chunk, 0, payloadLen);
                entry.parts[hdr.packetIndex] = chunk;
                entry.totalBytes += payloadLen;
                entry.receivedPackets++;
            }

            if (entry.receivedPackets == entry.totalPackets) {
                pending.remove(hdr.frameId);
                frameOut.reset();
                for (int i = 0; i < entry.totalPackets; i++) {
                    frameOut.write(entry.parts[i], 0, entry.parts[i].length);
                }
                byte[] frameData = frameOut.toByteArray();
                enqueueVideoFrame(new VideoFrame(hdr.frameId, entry.flags, entry.timestampUs, frameData));
            }
        }

        if (socket != null) {
            socket.close();
            socket = null;
        }
    }

    private void audioLoop() {
        MediaCodec codec = null;
        AudioTrack track = null;
        String activeAudioMime = null;
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        try {
            int minBuffer = AudioTrack.getMinBufferSize(48000,
                    AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT);
            AudioTrack.Builder builder = new AudioTrack.Builder()
                    .setAudioAttributes(new AudioAttributes.Builder()
                            .setUsage(AudioAttributes.USAGE_MEDIA)
                            .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                            .build())
                    .setAudioFormat(new AudioFormat.Builder()
                            .setSampleRate(48000)
                            .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                            .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                            .build())
                    .setBufferSizeInBytes(Math.max(minBuffer * 2, 3840));
            if (Build.VERSION.SDK_INT >= 26) {
                builder.setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY);
            }
            track = builder.build();
            track.play();

            while (running || !audioQueue.isEmpty()) {
                AudioPacket audio = audioQueue.poll();
                if (audio == null) {
                    long lastAudioNs = lastAudioPacketNs.get();
                    if (lastAudioNs == 0 || System.nanoTime() - lastAudioNs > 1_000_000_000L) {
                        audioActive = false;
                    }
                    try {
                        Thread.sleep(2);
                    } catch (InterruptedException interrupted) {
                        if (!running) break;
                    }
                    continue;
                }
                String packetMime = audio.aacCodec ? "audio/mp4a-latm" : "audio/opus";
                if (!packetMime.equals(activeAudioMime)) {
                    if (codec != null) {
                        try {
                            codec.stop();
                        } catch (IllegalStateException ignored) {
                        }
                        codec.release();
                    }
                    codec = MediaCodec.createDecoderByType(packetMime);
                    MediaFormat format = MediaFormat.createAudioFormat(packetMime, 48000, 2);
                    format.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 4096);
                    if (audio.aacCodec) {
                        format.setByteBuffer("csd-0", ByteBuffer.wrap(createAacAudioSpecificConfig()));
                    } else {
                        format.setByteBuffer("csd-0", ByteBuffer.wrap(createOpusHead()));
                        format.setByteBuffer("csd-1", createOpusLongCsd(0L));
                        format.setByteBuffer("csd-2", createOpusLongCsd(80_000_000L));
                    }
                    codec.configure(format, null, null, 0);
                    codec.start();
                    activeAudioMime = packetMime;
                }
                int inputIndex = codec.dequeueInputBuffer(0);
                if (inputIndex >= 0) {
                    ByteBuffer input = codec.getInputBuffer(inputIndex);
                    if (input != null && input.remaining() >= audio.data.length) {
                        input.clear();
                        input.put(audio.data);
                        codec.queueInputBuffer(inputIndex, 0, audio.data.length,
                                audio.timestampUs, 0);
                    } else {
                        codec.queueInputBuffer(inputIndex, 0, 0, audio.timestampUs, 0);
                    }
                } else {
                    audioQueue.offer(audio);
                }

                int outputIndex;
                while ((outputIndex = codec.dequeueOutputBuffer(info, 0)) >= 0) {
                    ByteBuffer output = codec.getOutputBuffer(outputIndex);
                    if (output != null && info.size > 0) {
                        output.position(info.offset);
                        output.limit(info.offset + info.size);
                        if (track.write(output, info.size, AudioTrack.WRITE_BLOCKING) > 0) {
                            audioPacketsPlayed.incrementAndGet();
                            audioActive = true;
                        }
                    }
                    codec.releaseOutputBuffer(outputIndex, false);
                }
            }
        } catch (Exception e) {
            if (running) {
                Log.w(TAG, "Opus audio playback unavailable; video remains active: " + e.getMessage());
            }
        } finally {
            if (track != null) {
                try {
                    track.pause();
                    track.flush();
                } catch (IllegalStateException ignored) {
                }
                track.release();
            }
            if (codec != null) {
                try {
                    codec.stop();
                } catch (IllegalStateException ignored) {
                }
                codec.release();
            }
        }
    }

    private void enqueueVideoFrame(VideoFrame frame) {
        if (videoQueue.offer(frame)) {
            return;
        }
        videoQueue.poll();
        framesDroppedTotal.incrementAndGet();
        recoveryRequired.set(true);
        if (!videoQueue.offer(frame)) {
            framesDroppedTotal.incrementAndGet();
        }
    }

    private void setVideoStreaming(boolean streaming) {
        if (videoStreaming == streaming) {
            return;
        }
        videoStreaming = streaming;
        if (statsListener != null) {
            statsListener.onStreamState(streaming);
        }
    }

    private void decodeLoop() {
        boolean haveLastFrameId = false;
        long lastFrameId = 0;
        long statStartNs = System.nanoTime();
        long previousBytes = bytesReceivedTotal.get();
        long windowFrames = 0;
        double decodeMsEma = 0.0;

        while (running || !videoQueue.isEmpty()) {
            VideoFrame frame;
            try {
                frame = videoQueue.poll(100, TimeUnit.MILLISECONDS);
            } catch (InterruptedException interrupted) {
                if (!running) break;
                continue;
            }
            long nowNs = System.nanoTime();
            if (frame == null) {
                long lastVideoNs = lastVideoPacketNs.get();
                if (lastVideoNs > 0 && nowNs - lastVideoNs > STREAM_IDLE_RESET_NS &&
                        lastVideoPacketNs.compareAndSet(lastVideoNs, 0)) {
                    synchronized (decoderLock) {
                        decoder.release();
                        activeMime = null;
                        lastCsd0 = null;
                        lastCsd1 = null;
                        pendingIdrData = null;
                        pendingIdrMime = null;
                        pendingIdrCsd0 = null;
                        pendingIdrCsd1 = null;
                        waitingForIdr = true;
                    }
                    haveLastFrameId = false;
                    setVideoStreaming(false);
                    Log.i(TAG, "Video idle; decoder reset and waiting for IDR");
                }
                long elapsed = nowNs - statStartNs;
                if (elapsed >= 500_000_000L) {
                    previousBytes = emitStats(elapsed, windowFrames, decodeMsEma, previousBytes);
                    statStartNs = nowNs;
                    windowFrames = 0;
                }
                continue;
            }

            if (recoveryRequired.getAndSet(false)) {
                waitingForIdr = true;
            }
            if (haveLastFrameId && frame.frameId != ((lastFrameId + 1L) & 0xFFFFFFFFL)) {
                waitingForIdr = true;
                framesDroppedTotal.incrementAndGet();
            }
            lastFrameId = frame.frameId;
            haveLastFrameId = true;

            int frameLen = frame.data.length;
            String detected = StreamProtocol.detectMimeFromAnnexB(frame.data, frameLen);
            synchronized (decoderLock) {
                String candidateMime = detected != null ? detected : activeMime;
                boolean isKey = (frame.flags & (StreamProtocol.FLAG_KEYFRAME | StreamProtocol.FLAG_IDR)) != 0
                        || StreamProtocol.containsIdrNal(frame.data, frameLen, candidateMime);
                Surface surface = targetSurface;

                if (isKey && candidateMime != null) {
                    byte[][] csd = StreamProtocol.extractCsdBuffers(frame.data, frameLen, candidateMime);
                    if (csd != null) {
                        if (surface == null || !surface.isValid()) {
                            pendingIdrData = Arrays.copyOf(frame.data, frameLen);
                            pendingIdrMime = candidateMime;
                            pendingIdrCsd0 = csd[0];
                            pendingIdrCsd1 = csd[1];
                            pendingIdrPtsUs = frame.timestampUs;
                            continue;
                        }
                        boolean mimeChanged = !candidateMime.equals(activeMime);
                        boolean csdChanged = !Arrays.equals(csd[0], lastCsd0)
                                || !Arrays.equals(csd[1], lastCsd1);
                        if (!decoder.isConfigured() || mimeChanged || csdChanged) {
                            activeMime = candidateMime;
                            lastCsd0 = csd[0];
                            lastCsd1 = csd[1];
                            pendingIdrData = null;
                            if (!decoder.configure(activeMime, surface, 1920, 1080, lastCsd0, lastCsd1)) {
                                waitingForIdr = true;
                                continue;
                            }
                            waitingForIdr = false;
                        }
                    }
                }

                if (waitingForIdr) {
                    if (!isKey || !decoder.isConfigured()) {
                        framesDroppedTotal.incrementAndGet();
                        continue;
                    }
                    waitingForIdr = false;
                    decoder.flush();
                }
                if (surface == null || !surface.isValid() || !decoder.isConfigured()) {
                    continue;
                }

                long decodeStartNs = System.nanoTime();
                int rendered = decoder.decodeFrame(frame.data, frameLen, frame.timestampUs, isKey);
                if (rendered < 0) {
                    waitingForIdr = true;
                    lastCsd0 = null;
                    lastCsd1 = null;
                    decoder.release();
                    framesDroppedTotal.incrementAndGet();
                } else if (rendered > 0) {
                    double decodeMs = (System.nanoTime() - decodeStartNs) / 1_000_000.0;
                    decodeMsEma = decodeMsEma <= 0.0 ? decodeMs : decodeMsEma * 0.8 + decodeMs * 0.2;
                    windowFrames += rendered;
                    setVideoStreaming(true);
                }
            }

            long elapsed = System.nanoTime() - statStartNs;
            if (elapsed >= 500_000_000L) {
                previousBytes = emitStats(elapsed, windowFrames, decodeMsEma, previousBytes);
                statStartNs = System.nanoTime();
                windowFrames = 0;
            }
        }

        synchronized (decoderLock) {
            decoder.release();
        }
        setVideoStreaming(false);
    }

    private long emitStats(long elapsedNs, long windowFrames, double decodeMsEma, long previousBytes) {
        if (statsListener == null || elapsedNs <= 0) {
            return previousBytes;
        }
        long totalBytes = bytesReceivedTotal.get();
        long deltaBytes = totalBytes >= previousBytes ? totalBytes - previousBytes : 0;
        double seconds = elapsedNs / 1_000_000_000.0;
        double fps = windowFrames / seconds;
        double mbps = deltaBytes * 8.0 / (seconds * 1_000_000.0);
        String mime = activeMime;
        String codecLabel = StreamProtocol.MIME_HEVC.equals(mime) ? "HEVC"
                : StreamProtocol.MIME_H264.equals(mime) ? "H.264" : "...";
        statsListener.onStats(new Stats(
                codecLabel,
                decoder.getWidth(),
                decoder.getHeight(),
                fps,
                decodeMsEma,
                mbps,
                packetsReceivedTotal.get(),
                framesDroppedTotal.get(),
                discoveryRepliesTotal.get(),
                audioActive
        ));
        return totalBytes;
    }

    private void reportReceiverError(String message) {
        if (statsListener != null) {
            statsListener.onReceiverError(message);
        }
    }

    private static byte[] createOpusHead() {
        return new byte[] {
                'O', 'p', 'u', 's', 'H', 'e', 'a', 'd',
                1, 2, 0, 0, (byte) 0x80, (byte) 0xBB, 0, 0,
                0, 0, 0
        };
    }

    private static byte[] createAacAudioSpecificConfig() {
        return new byte[] {0x11, (byte) 0x90};
    }

    private static ByteBuffer createOpusLongCsd(long value) {
        ByteBuffer buffer = ByteBuffer.allocate(Long.BYTES).order(ByteOrder.LITTLE_ENDIAN);
        buffer.putLong(value);
        buffer.flip();
        return buffer;
    }

}
