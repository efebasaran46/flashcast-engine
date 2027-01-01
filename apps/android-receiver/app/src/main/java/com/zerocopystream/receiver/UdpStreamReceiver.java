package com.zerocopystream.receiver;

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
import java.util.Arrays;
import java.util.HashMap;
import java.util.Iterator;
import java.util.Map;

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

        Stats(String codec, int width, int height, double fps, double decodeLatencyMs,
              double bandwidthMbps, long packetsReceived, long framesDropped, long discoveryReplies) {
            this.codec = codec;
            this.width = width;
            this.height = height;
            this.fps = fps;
            this.decodeLatencyMs = decodeLatencyMs;
            this.bandwidthMbps = bandwidthMbps;
            this.packetsReceived = packetsReceived;
            this.framesDropped = framesDropped;
            this.discoveryReplies = discoveryReplies;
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

    private final int listenPort;
    private final String deviceName;
    private final StatsListener statsListener;
    private final LowLatencyDecoder decoder = new LowLatencyDecoder();

    private final Object decoderLock = new Object();
    private volatile boolean running;
    private volatile Surface targetSurface;
    private Thread workerThread;
    private DatagramSocket socket;

    // Surface henuz hazir degilken gelen son gecerli IDR karesi
    private byte[] pendingIdrData;
    private String pendingIdrMime;
    private byte[] pendingIdrCsd0;
    private byte[] pendingIdrCsd1;
    private long pendingIdrPtsUs;
    private String activeMime;
    private byte[] lastCsd0;
    private byte[] lastCsd1;
    private volatile boolean waitingForIdr = true;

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
        workerThread.setPriority(Thread.MAX_PRIORITY);
        workerThread.start();
    }

    public synchronized void stop() {
        running = false;
        if (socket != null) {
            socket.close();
            socket = null;
        }
        if (workerThread != null) {
            try {
                workerThread.join(1000);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
            workerThread = null;
        }
        decoder.release();
    }

    private void runLoop() {
        try {
            socket = new DatagramSocket(null);
            socket.setReuseAddress(true);
            socket.setBroadcast(true);
            socket.setReceiveBufferSize(RECV_BUFFER_BYTES);
            socket.setSoTimeout(SOCKET_TIMEOUT_MS);
            socket.bind(new InetSocketAddress("0.0.0.0", listenPort));
            Log.i(TAG, "Listening on UDP 0.0.0.0:" + listenPort + " as '" + deviceName + "'");
        } catch (IOException e) {
            Log.e(TAG, "Failed to bind UDP socket on port " + listenPort, e);
            running = false;
            return;
        }

        final byte[] recvBuf = new byte[65536];
        final DatagramPacket packet = new DatagramPacket(recvBuf, recvBuf.length);
        final StreamProtocol.PacketHeader hdr = new StreamProtocol.PacketHeader();
        final Map<Long, PendingFrame> pending = new HashMap<>();
        final ByteArrayOutputStream frameOut = new ByteArrayOutputStream(256 * 1024);

        final short caps = StreamProtocol.CAP_420 | StreamProtocol.CAP_H264 | StreamProtocol.CAP_HEVC;
        final byte[] discoveryReply = StreamProtocol.buildDiscoveryReply(listenPort, deviceName, caps);

        boolean haveLastFrameId = false;
        long lastFrameId = 0;
        long lastPacketNs = 0;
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

        long statStartNs = System.nanoTime();
        long windowBytes = 0;
        long windowFrames = 0;
        double decodeMsEma = 0.0;
        long packetsReceived = 0;
        long framesDropped = 0;
        long discoveryReplies = 0;

        while (running) {
            try {
                socket.receive(packet);
            } catch (SocketTimeoutException timeout) {
                // Zaman asimina ugrayan eksik kareleri temizle
                long nowNs = System.nanoTime();
                Iterator<Map.Entry<Long, PendingFrame>> it = pending.entrySet().iterator();
                while (it.hasNext()) {
                    if (nowNs - it.next().getValue().firstSeenNs > FRAME_TIMEOUT_NS) {
                        it.remove();
                        waitingForIdr = true;
                        framesDropped++;
                    }
                }
                // 1.5 saniye hic paket gelmediyse decoder'i sifirla (yeni yayin gelince bastan kur)
                if (lastPacketNs > 0 && nowNs - lastPacketNs > STREAM_IDLE_RESET_NS) {
                    synchronized (decoderLock) {
                        if (decoder.isConfigured() || activeMime != null || !waitingForIdr || pendingIdrData != null) {
                            Log.i(TAG, "Stream idle >1.5s; resetting decoder to wait for IDR");
                            decoder.release();
                            pending.clear();
                            activeMime = null;
                            lastCsd0 = null;
                            lastCsd1 = null;
                            pendingIdrData = null;
                            pendingIdrMime = null;
                            pendingIdrCsd0 = null;
                            pendingIdrCsd1 = null;
                            haveLastFrameId = false;
                            waitingForIdr = true;
                        }
                    }
                    lastPacketNs = 0;
                }
                statStartNs = maybeEmitStats(statStartNs, windowFrames, windowBytes,
                        decodeMsEma, activeMime, packetsReceived, framesDropped, discoveryReplies);
                if (nowNs - statStartNs < 50_000_000L) {
                    windowFrames = 0;
                    windowBytes = 0;
                }
                continue;
            } catch (IOException e) {
                if (running) {
                    Log.w(TAG, "UDP receive error: " + e.getMessage());
                }
                break;
            }

            int length = packet.getLength();
            if (length < 4) {
                continue;
            }
            windowBytes += length;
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
                        discoveryReplies++;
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
            packetsReceived++;
            long nowNs = System.nanoTime();
            lastPacketNs = nowNs;
            PendingFrame entry = pending.get(hdr.frameId);
            if (entry == null) {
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

                // Daha eski yarim kalan kareleri temizle -> paket kaybi varsa IDR bekle
                Iterator<Map.Entry<Long, PendingFrame>> it = pending.entrySet().iterator();
                while (it.hasNext()) {
                    long otherId = it.next().getKey();
                    int diff = (int) (otherId - hdr.frameId);
                    if (diff < 0) {
                        it.remove();
                        waitingForIdr = true;
                        framesDropped++;
                    }
                }

                if (haveLastFrameId && hdr.frameId != ((lastFrameId + 1L) & 0xFFFFFFFFL)) {
                    waitingForIdr = true;
                    framesDropped++;
                }
                lastFrameId = hdr.frameId;
                haveLastFrameId = true;

                frameOut.reset();
                for (int i = 0; i < entry.totalPackets; i++) {
                    frameOut.write(entry.parts[i], 0, entry.parts[i].length);
                }
                byte[] frameData = frameOut.toByteArray();
                int frameLen = frameData.length;

                String detected = StreamProtocol.detectMimeFromAnnexB(frameData, frameLen);
                synchronized (decoderLock) {
                    String candidateMime = detected != null ? detected : activeMime;

                    boolean isKey = (entry.flags & (StreamProtocol.FLAG_KEYFRAME | StreamProtocol.FLAG_IDR)) != 0
                            || StreamProtocol.containsIdrNal(frameData, frameLen, candidateMime);

                    // Tembel (lazy) baslatma & codec/cozunurluk degisimi:
                    // SPS+PPS (HEVC: VPS+SPS+PPS) iceren ilk gecerli IDR gelince MediaCodec'i sifirdan kur.
                    Surface surface = targetSurface;
                    if (isKey && candidateMime != null) {
                        byte[][] csd = StreamProtocol.extractCsdBuffers(frameData, frameLen, candidateMime);
                        if (csd != null) {
                            // Surface henuz hazir degilse son IDR karesini bellekte sakla!
                            if (surface == null || !surface.isValid()) {
                                pendingIdrData = Arrays.copyOf(frameData, frameLen);
                                pendingIdrMime = candidateMime;
                                pendingIdrCsd0 = csd[0];
                                pendingIdrCsd1 = csd[1];
                                pendingIdrPtsUs = entry.timestampUs;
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
                            framesDropped++;
                            continue;
                        }
                        waitingForIdr = false;
                        decoder.flush();
                    }

                    if (surface == null || !surface.isValid() || !decoder.isConfigured()) {
                        continue;
                    }

                    long t0 = System.nanoTime();
                    int rendered = decoder.decodeFrame(frameData, frameLen, entry.timestampUs, isKey);
                    if (rendered < 0) {
                        waitingForIdr = true;
                        lastCsd0 = null;
                        lastCsd1 = null;
                        decoder.release();
                    } else if (rendered > 0) {
                        double ms = (System.nanoTime() - t0) / 1_000_000.0;
                        decodeMsEma = decodeMsEma <= 0.0 ? ms : (decodeMsEma * 0.8 + ms * 0.2);
                        windowFrames += rendered;
                    }
                }
            }

            long elapsedNs = System.nanoTime() - statStartNs;
            if (elapsedNs >= 500_000_000L) {
                emitStats(elapsedNs, windowFrames, windowBytes,
                        decodeMsEma, activeMime, packetsReceived, framesDropped, discoveryReplies);
                statStartNs = System.nanoTime();
                windowFrames = 0;
                windowBytes = 0;
            }
        }

        decoder.release();
        if (socket != null) {
            socket.close();
            socket = null;
        }
    }

    private long maybeEmitStats(long statStartNs, long windowFrames, long windowBytes,
                                double decodeMsEma, String activeMime,
                                long packetsReceived, long framesDropped, long discoveryReplies) {
        long elapsedNs = System.nanoTime() - statStartNs;
        if (elapsedNs >= 500_000_000L) {
            emitStats(elapsedNs, windowFrames, windowBytes,
                    decodeMsEma, activeMime, packetsReceived, framesDropped, discoveryReplies);
            return System.nanoTime();
        }
        return statStartNs;
    }

    private void emitStats(long elapsedNs, long windowFrames, long windowBytes,
                           double decodeMsEma, String activeMime,
                           long packetsReceived, long framesDropped, long discoveryReplies) {
        if (statsListener == null || elapsedNs <= 0) {
            return;
        }
        double sec = elapsedNs / 1_000_000_000.0;
        double fps = windowFrames / sec;
        double mbps = (windowBytes * 8.0) / (sec * 1_000_000.0);
        String codecLabel = StreamProtocol.MIME_HEVC.equals(activeMime) ? "HEVC"
                : StreamProtocol.MIME_H264.equals(activeMime) ? "H.264" : "...";
        statsListener.onStats(new Stats(
                codecLabel,
                decoder.getWidth(),
                decoder.getHeight(),
                fps,
                decodeMsEma,
                mbps,
                packetsReceived,
                framesDropped,
                discoveryReplies
        ));
    }
}
