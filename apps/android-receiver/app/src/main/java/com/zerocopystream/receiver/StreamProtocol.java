package com.zerocopystream.receiver;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;

/**
 * ZeroCopyStream UDP protokol sabitleri ve paket ayristirma yardimcilari.
 *
 * PacketHeader (24 bayt, little-endian):
 *   magic (0x5A435331) | frame_id | packet_index | total_packets | flags | timestamp_us
 *
 * DiscoveryMessage (76 bayt, little-endian):
 *   magic (0x5A435332) | type (1=istek, 2=yanit) | protocol_version |
 *   flags | stream_port | reserved | name[64]
 */
public final class StreamProtocol {

    public static final int DEFAULT_PORT = 47810;
    public static final int MAX_UDP_PAYLOAD = 1400;

    public static final int PACKET_MAGIC = 0x5A435331;
    public static final int PACKET_HEADER_SIZE = 24;
    public static final int FLAG_KEYFRAME = 0x0001;
    public static final int FLAG_IDR = 0x0002;
    public static final int FLAG_AUDIO = 0x0004;
    public static final int FLAG_AUDIO_AAC = 0x0008;

    public static final int DISCOVERY_MAGIC = 0x5A435332;
    public static final int DISCOVERY_MSG_SIZE = 76;
    public static final byte DISCOVERY_TYPE_REQUEST = 1;
    public static final byte DISCOVERY_TYPE_REPLY = 2;
    public static final byte DISCOVERY_PROTOCOL_VERSION = 1;

    public static final short CAP_420 = 0x0001;
    public static final short CAP_HEVC = 0x0004;
    public static final short CAP_H264 = 0x0008;

    public static final String MIME_H264 = "video/avc";
    public static final String MIME_HEVC = "video/hevc";
    public static final String MIME_AAC = "audio/mp4a-latm";

    private StreamProtocol() {
    }

    public static final class PacketHeader {
        public int magic;
        public long frameId;       // unsigned 32-bit
        public int packetIndex;    // unsigned 16-bit
        public int totalPackets;   // unsigned 16-bit
        public int flags;
        public long timestampUs;
    }

    public static boolean parsePacketHeader(byte[] data, int length, PacketHeader out) {
        if (length < PACKET_HEADER_SIZE || out == null) {
            return false;
        }
        ByteBuffer buf = ByteBuffer.wrap(data, 0, PACKET_HEADER_SIZE).order(ByteOrder.LITTLE_ENDIAN);
        out.magic = buf.getInt();
        out.frameId = buf.getInt() & 0xFFFFFFFFL;
        out.packetIndex = buf.getShort() & 0xFFFF;
        out.totalPackets = buf.getShort() & 0xFFFF;
        out.flags = buf.getInt();
        out.timestampUs = buf.getLong();
        return out.magic == PACKET_MAGIC
                && out.totalPackets > 0
                && out.packetIndex < out.totalPackets;
    }

    /**
     * Gonderim icin 24 baytlik PacketHeader uretir (little-endian).
     */
    public static byte[] buildPacketHeader(long frameId, int packetIndex, int totalPackets,
                                           int flags, long timestampUs) {
        ByteBuffer buf = ByteBuffer.allocate(PACKET_HEADER_SIZE).order(ByteOrder.LITTLE_ENDIAN);
        buf.putInt(PACKET_MAGIC);
        buf.putInt((int) (frameId & 0xFFFFFFFFL));
        buf.putShort((short) (packetIndex & 0xFFFF));
        buf.putShort((short) (totalPackets & 0xFFFF));
        buf.putInt(flags);
        buf.putLong(timestampUs);
        return buf.array();
    }

    public static int readMagicLe(byte[] data, int length) {
        if (length < 4) {
            return 0;
        }
        return ByteBuffer.wrap(data, 0, 4).order(ByteOrder.LITTLE_ENDIAN).getInt();
    }

    public static boolean isDiscoveryRequest(byte[] data, int length) {
        if (length < DISCOVERY_MSG_SIZE) {
            return false;
        }
        ByteBuffer buf = ByteBuffer.wrap(data, 0, DISCOVERY_MSG_SIZE).order(ByteOrder.LITTLE_ENDIAN);
        int magic = buf.getInt();
        byte type = buf.get();
        return magic == DISCOVERY_MAGIC && type == DISCOVERY_TYPE_REQUEST;
    }

    public static byte[] buildDiscoveryReply(int streamPort, String name, short capabilities) {
        ByteBuffer buf = ByteBuffer.allocate(DISCOVERY_MSG_SIZE).order(ByteOrder.LITTLE_ENDIAN);
        buf.putInt(DISCOVERY_MAGIC);
        buf.put(DISCOVERY_TYPE_REPLY);
        buf.put(DISCOVERY_PROTOCOL_VERSION);
        buf.putShort(capabilities);
        buf.putShort((short) (streamPort & 0xFFFF));
        buf.putShort((short) 0); // reserved

        byte[] nameBytes = (name != null ? name : "AndroidReceiver").getBytes(StandardCharsets.UTF_8);
        int copyLen = Math.min(nameBytes.length, 63);
        buf.put(nameBytes, 0, copyLen);
        return buf.array();
    }

    /**
     * Annex-B NAL basliklarindan video MIME turunu ("video/avc" / "video/hevc")
     * tespit eder; bulunamazsa null dondurur.
     */
    public static String detectMimeFromAnnexB(byte[] data, int length) {
        boolean sawH264Sps = false;
        boolean sawH264Pps = false;
        boolean sawHevcVps = false;
        boolean sawHevcSps = false;

        int i = 0;
        while (i + 3 <= length) {
            int sc = 0;
            if (data[i] == 0 && data[i + 1] == 0) {
                if (data[i + 2] == 1) {
                    sc = 3;
                } else if (i + 4 <= length && data[i + 2] == 0 && data[i + 3] == 1) {
                    sc = 4;
                }
            }
            if (sc == 0) {
                i++;
                continue;
            }
            int pos = i + sc;
            if (pos < length) {
                int b = data[pos] & 0xFF;
                int h264Type = b & 0x1F;
                int hevcType = (b >> 1) & 0x3F;
                if (h264Type == 7) {
                    sawH264Sps = true;
                } else if (h264Type == 8) {
                    sawH264Pps = true;
                }
                if (hevcType == 32) {
                    sawHevcVps = true;
                } else if (hevcType == 33) {
                    sawHevcSps = true;
                }
            }
            i = pos + 1;
        }

        if (sawHevcVps && sawHevcSps) {
            return MIME_HEVC;
        }
        if (sawH264Sps && sawH264Pps) {
            return MIME_H264;
        }
        return null;
    }

    /**
     * Annex-B IDR karesinden codec yapilandirma tamponlarini (csd-0 / csd-1) cikarir.
     * H.264: csd-0 = SPS (start code dahil), csd-1 = PPS (start code dahil).
     * HEVC : csd-0 = VPS+SPS+PPS (start code dahil), csd-1 = null.
     * Eksikse null dondurur.
     */
    public static byte[][] extractCsdBuffers(byte[] data, int length, String mime) {
        if (data == null || length < 4 || mime == null) {
            return null;
        }
        java.io.ByteArrayOutputStream sps = new java.io.ByteArrayOutputStream();
        java.io.ByteArrayOutputStream pps = new java.io.ByteArrayOutputStream();
        java.io.ByteArrayOutputStream vps = new java.io.ByteArrayOutputStream();

        int i = 0;
        while (i + 3 <= length) {
            int sc = 0;
            if (data[i] == 0 && data[i + 1] == 0) {
                if (data[i + 2] == 1) {
                    sc = 3;
                } else if (i + 4 <= length && data[i + 2] == 0 && data[i + 3] == 1) {
                    sc = 4;
                }
            }
            if (sc == 0) {
                i++;
                continue;
            }
            int nalStart = i;
            int nalBody = i + sc;
            if (nalBody >= length) {
                break;
            }
            // Sonraki start code'u bul
            int next = nalBody + 1;
            while (next + 3 <= length) {
                if (data[next] == 0 && data[next + 1] == 0
                        && (data[next + 2] == 1
                        || (next + 4 <= length && data[next + 2] == 0 && data[next + 3] == 1))) {
                    break;
                }
                next++;
            }
            if (next + 3 > length) {
                next = length;
            }
            int nalLen = next - nalStart;
            int b = data[nalBody] & 0xFF;

            if (MIME_H264.equals(mime)) {
                int t = b & 0x1F;
                if (t == 7 && sps.size() == 0) {
                    sps.write(data, nalStart, nalLen);
                } else if (t == 8 && pps.size() == 0) {
                    pps.write(data, nalStart, nalLen);
                }
            } else if (MIME_HEVC.equals(mime)) {
                int t = (b >> 1) & 0x3F;
                if (t == 32 && vps.size() == 0) {
                    vps.write(data, nalStart, nalLen);
                } else if (t == 33 && sps.size() == 0) {
                    sps.write(data, nalStart, nalLen);
                } else if (t == 34 && pps.size() == 0) {
                    pps.write(data, nalStart, nalLen);
                }
            }
            i = next;
        }

        if (MIME_H264.equals(mime)) {
            if (sps.size() > 0 && pps.size() > 0) {
                return new byte[][]{sps.toByteArray(), pps.toByteArray()};
            }
            return null;
        }
        if (MIME_HEVC.equals(mime)) {
            if (vps.size() > 0 && sps.size() > 0 && pps.size() > 0) {
                java.io.ByteArrayOutputStream combined = new java.io.ByteArrayOutputStream(
                        vps.size() + sps.size() + pps.size());
                byte[] vb = vps.toByteArray();
                byte[] sb = sps.toByteArray();
                byte[] pb = pps.toByteArray();
                combined.write(vb, 0, vb.length);
                combined.write(sb, 0, sb.length);
                combined.write(pb, 0, pb.length);
                return new byte[][]{combined.toByteArray(), null};
            }
            return null;
        }
        return null;
    }

    public static boolean containsIdrNal(byte[] data, int length, String mime) {
        boolean checkH264 = mime == null || MIME_H264.equals(mime);
        boolean checkHevc = mime == null || MIME_HEVC.equals(mime);

        int i = 0;
        while (i + 3 <= length) {
            int sc = 0;
            if (data[i] == 0 && data[i + 1] == 0) {
                if (data[i + 2] == 1) {
                    sc = 3;
                } else if (i + 4 <= length && data[i + 2] == 0 && data[i + 3] == 1) {
                    sc = 4;
                }
            }
            if (sc == 0) {
                i++;
                continue;
            }
            int pos = i + sc;
            if (pos < length) {
                int b = data[pos] & 0xFF;
                if (checkH264 && (b & 0x1F) == 5) {
                    return true;
                }
                if (checkHevc) {
                    int t = (b >> 1) & 0x3F;
                    if (t == 19 || t == 20) {
                        return true;
                    }
                }
            }
            i = pos + 1;
        }
        return false;
    }
}
