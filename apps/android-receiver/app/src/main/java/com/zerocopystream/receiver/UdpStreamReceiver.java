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
    private static final long FRAME_TIMEOUT_NS = 200_000_000L; // 200 ms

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

    private volatile boolean running;
    private volatile Surface targetSurface;
    private Thread workerThread;
    private DatagramSocket socket;

    public UdpStreamReceiver(int listenPort, String deviceName, StatsListener statsListener) {
        this.listenPort = listenPort > 0 ? listenPort : StreamProtocol.DEFAULT_PORT;
        this.deviceName = (deviceName != null && !deviceName.isEmpty())
                ? deviceName
                : (Build.MANUFACTURER + " " + Build.MODEL);
        this.statsListener = statsListener;
    }

    public void setSurface(Surface surface) {
        this.targetSurface = surface;
        if (surface == null) {
            decoder.release();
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
        boolean waitingForIdr = true;
        String activeMime = null;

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
                if (detected != null && !detected.equals(activeMime)) {
                    activeMime = detected;
                    decoder.release();
                }

                boolean isKey = (entry.flags & (StreamProtocol.FLAG_KEYFRAME | StreamProtocol.FLAG_IDR)) != 0
                        || StreamProtocol.containsIdrNal(frameData, frameLen, activeMime);

                if (waitingForIdr) {
                    if (!isKey || activeMime == null) {
                        framesDropped++;
                        continue;
                    }
                    waitingForIdr = false;
                    decoder.flush();
                }

                Surface surface = targetSurface;
                if (surface == null || !surface.isValid() || activeMime == null) {
                    continue;
                }
                if (!decoder.isConfigured()) {
                    if (!decoder.configure(activeMime, surface, 1920, 1080)) {
                        waitingForIdr = true;
                        continue;
                    }
                }

                long t0 = System.nanoTime();
                int rendered = decoder.decodeFrame(frameData, frameLen, entry.timestampUs, isKey);
                if (rendered < 0) {
                    waitingForIdr = true;
                    decoder.release();
                } else if (rendered > 0) {
                    double ms = (System.nanoTime() - t0) / 1_000_000.0;
                    decodeMsEma = decodeMsEma <= 0.0 ? ms : (decodeMsEma * 0.8 + ms * 0.2);
                    windowFrames += rendered;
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
