"""
ZeroCopyStream - UDP alici / dogrulama araci (Milestone 3 loopback testi).

Gorevler:
  - UDP portunu dinler; 24 baytlik paket basligini ("<IIHHIQ") ayristirir.
  - Parcalari frame_id bazinda birlestirir; tamamlanan kareleri dogrular
    (Annex-B baslangic kodu, IDR karesinde SPS/PPS ve IDR NAL'lari).
  - Kesif (discovery) isteklerine (magic 0x5A435332) alici yaniti dondurur.

Kullanim:
  python tests/test_udp_receiver.py --port 47810 --duration 15
"""

import argparse
import select
import socket
import struct
import sys
import time

PACKET_MAGIC = 0x5A435331
DISCOVERY_MAGIC = 0x5A435332
PACKET_HEADER = struct.Struct("<IIHHIQ")     # 24 bayt
DISCOVERY_MSG = struct.Struct("<IBBHHH64s")  # 76 bayt

FLAG_KEYFRAME = 0x1
FLAG_IDR = 0x2

CAP_420 = 0x0001
CAP_LOSSLESS = 0x0002
CAP_HEVC = 0x0004
CAP_H264 = 0x0008

START_CODE_3 = b"\x00\x00\x01"
START_CODE_4 = b"\x00\x00\x00\x01"


def iter_nals(data):
    """Annex-B akisindan NAL birimlerini (baslangic kodu haric) uretir."""
    starts = []
    i = 0
    n = len(data)
    while i + 3 <= n:
        if data[i] == 0 and data[i + 1] == 0:
            if data[i + 2] == 1:
                starts.append((i, 3))
                i += 3
                continue
            if i + 4 <= n and data[i + 2] == 0 and data[i + 3] == 1:
                starts.append((i, 4))
                i += 4
                continue
        i += 1
    for idx, (pos, sc) in enumerate(starts):
        end = starts[idx + 1][0] if idx + 1 < len(starts) else n
        nal = data[pos + sc:end]
        if nal:
            yield nal


def check_frame(data, flags):
    """Kareyi dogrular; (codec, ok, mesaj) dondurur."""
    if not (data.startswith(START_CODE_3) or data.startswith(START_CODE_4)):
        return "?", False, "frame does not start with an Annex-B start code"

    nals = list(iter_nals(data))
    if not nals:
        return "?", False, "frame contains no NAL units"

    h264_types = {nal[0] & 0x1F for nal in nals}
    hevc_types = {(nal[0] >> 1) & 0x3F for nal in nals}

    if 7 in h264_types and 8 in h264_types:
        codec = "h264"
    elif 32 in hevc_types and 33 in hevc_types:
        codec = "hevc"
    else:
        codec = "unknown"

    if flags & FLAG_IDR:
        if codec == "h264":
            if 5 not in h264_types:
                return codec, False, "H.264 IDR frame has no IDR NAL (type 5)"
            if 7 not in h264_types or 8 not in h264_types:
                return codec, False, "H.264 IDR frame has no SPS(7)/PPS(8)"
        elif codec == "hevc":
            if not (19 in hevc_types or 20 in hevc_types):
                return codec, False, "HEVC IDR frame has no IDR_W_RADL/IDR_N_LP NAL (19/20)"
            if not ({32, 33, 34} <= hevc_types):
                return codec, False, "HEVC IDR frame has no VPS(32)/SPS(33)/PPS(34)"
        else:
            return codec, False, "IDR frame has neither H.264 SPS/PPS nor HEVC VPS/SPS"
    return codec, True, ""


class Receiver:
    def __init__(self, port, name):
        self.port = port
        self.name = name
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        try:
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 * 1024 * 1024)
        except OSError:
            pass
        self.sock.bind(("", port))
        self.sock.setblocking(False)

        self.frames = {}
        self.packets = 0
        self.invalid_packets = 0
        self.frames_complete = 0
        self.keyframes = 0
        self.frame_bytes = 0
        self.discovery_requests = 0
        self.discovery_replies = 0
        self.codec = "?"
        self.errors = []
        self.frame_order = []
        self.first_peer = None

    def add_error(self, message):
        if len(self.errors) < 20:
            self.errors.append(message)

    def handle_discovery(self, data, addr):
        if len(data) < DISCOVERY_MSG.size:
            return
        magic, msg_type, proto, flags, stream_port, _res, raw_name = DISCOVERY_MSG.unpack_from(data)
        if magic != DISCOVERY_MAGIC:
            return
        if msg_type == 1:  # request
            self.discovery_requests += 1
            if self.first_peer is None:
                self.first_peer = "%s:%d" % (addr[0], addr[1])
            reply = (DISCOVERY_MAGIC, 2, 1, CAP_420 | CAP_LOSSLESS | CAP_H264,
                     self.port, 0, self.name.encode("utf-8")[:63])
            self.sock.sendto(DISCOVERY_MSG.pack(*reply), addr)
            self.discovery_replies += 1
        # Replies (type 2) from other receivers are ignored.

    def handle_packet(self, data):
        if len(data) < PACKET_HEADER.size:
            self.invalid_packets += 1
            self.add_error("short datagram (%d bytes)" % len(data))
            return
        magic, frame_id, pkt_index, total, flags, timestamp_us = PACKET_HEADER.unpack_from(data)
        if magic != PACKET_MAGIC:
            self.invalid_packets += 1
            self.add_error("bad packet magic 0x%08X" % magic)
            return
        chunk = data[PACKET_HEADER.size:]
        if total == 0 or pkt_index >= total:
            self.invalid_packets += 1
            self.add_error("bad packet index %d/%d (frame %d)" % (pkt_index, total, frame_id))
            return
        if not chunk or len(chunk) > 1400:
            self.invalid_packets += 1
            self.add_error("bad chunk size %d (frame %d)" % (len(chunk), frame_id))
            return

        self.packets += 1
        entry = self.frames.get(frame_id)
        if entry is None:
            entry = {"total": total, "parts": {}, "flags": flags, "ts": timestamp_us,
                     "chunk": len(chunk) if pkt_index < total - 1 else 0}
            self.frames[frame_id] = entry
        elif entry["total"] != total or entry["flags"] != flags:
            self.invalid_packets += 1
            self.add_error("inconsistent fragment metadata in frame %d" % frame_id)
            return
        # Yalnizca son parca tam parca boyutundan kucuk olabilir.
        if pkt_index < total - 1:
            if entry["chunk"] == 0:
                entry["chunk"] = len(chunk)
            if len(chunk) != entry["chunk"]:
                self.invalid_packets += 1
                self.add_error("non-final fragment size mismatch: %d != %d "
                               "(packet %d/%d frame %d)"
                               % (len(chunk), entry["chunk"], pkt_index, total, frame_id))
                return
        elif entry["chunk"] and len(chunk) > entry["chunk"]:
            self.invalid_packets += 1
            self.add_error("final fragment larger than chunk: %d > %d (frame %d)"
                           % (len(chunk), entry["chunk"], frame_id))
            return
        entry["parts"][pkt_index] = chunk
        if len(entry["parts"]) == total:
            del self.frames[frame_id]
            payload = b"".join(entry["parts"][i] for i in range(total))
            self.finish_frame(frame_id, payload, entry["flags"], entry["ts"])

    def finish_frame(self, frame_id, payload, flags, timestamp_us):
        self.frames_complete += 1
        self.frame_bytes += len(payload)
        if self.frame_order and frame_id != self.frame_order[-1] + 1:
            self.add_error("frame_id gap/out-of-order: %d after %d"
                           % (frame_id, self.frame_order[-1]))
        self.frame_order.append(frame_id)
        if flags & FLAG_KEYFRAME:
            self.keyframes += 1
        codec, ok, message = check_frame(payload, flags)
        if ok and codec != "unknown":
            self.codec = codec
        if not ok:
            self.add_error("frame %d: %s" % (frame_id, message))

    def poll(self, timeout=0.25):
        """En fazla timeout kadar bekler, ardindan kuyruktaki TUM datagramlari
        bosaltir (keyframe aninda olusan paket patlamalarinda kayip olmasin)."""
        readable, _, _ = select.select([self.sock], [], [], timeout)
        if not readable:
            return False
        processed = False
        while True:
            try:
                data, addr = self.sock.recvfrom(65535)
            except (BlockingIOError, OSError):
                break
            processed = True
            if len(data) >= 4:
                magic_le = struct.unpack_from("<I", data)[0]
                if magic_le == DISCOVERY_MAGIC:
                    self.handle_discovery(data, addr)
                    continue
                if magic_le == PACKET_MAGIC:
                    self.handle_packet(data)
                    continue
            self.invalid_packets += 1
            self.add_error("unknown datagram (%d bytes)" % len(data))
        return processed

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def main():
    parser = argparse.ArgumentParser(description="ZeroCopyStream UDP receiver / verifier")
    parser.add_argument("--port", type=int, default=47810)
    parser.add_argument("--duration", type=float, default=15.0)
    parser.add_argument("--name", default="TestReceiver")
    parser.add_argument("--min-frames", type=int, default=1)
    args = parser.parse_args()

    try:
        receiver = Receiver(args.port, args.name)
    except OSError as exc:
        print("[receiver] failed to bind UDP port %d: %s" % (args.port, exc), flush=True)
        return 3

    print("[receiver] listening on UDP 0.0.0.0:%d for %.1fs (discovery replies enabled)"
          % (args.port, args.duration), flush=True)

    started = time.monotonic()
    try:
        while time.monotonic() - started < args.duration:
            receiver.poll()
        # Kalan paketleri bosalt
        receiver.poll(0.05)
    except KeyboardInterrupt:
        pass
    finally:
        receiver.close()

    incomplete = len(receiver.frames)
    print("[receiver] packets=%d invalid_packets=%d frames=%d keyframes=%d "
          "frame_bytes=%d codec=%s discovery_requests=%d discovery_replies=%d "
          "incomplete_frames=%d errors=%d"
          % (receiver.packets, receiver.invalid_packets, receiver.frames_complete,
             receiver.keyframes, receiver.frame_bytes, receiver.codec,
             receiver.discovery_requests, receiver.discovery_replies,
             incomplete, len(receiver.errors)), flush=True)
    if receiver.first_peer:
        print("[receiver] first discovery request from %s" % receiver.first_peer, flush=True)
    for message in receiver.errors:
        print("[receiver] ERROR: %s" % message, flush=True)

    ok = (receiver.frames_complete >= args.min_frames and receiver.invalid_packets == 0
          and len(receiver.errors) == 0)
    print("[receiver] result: %s" % ("PASS" if ok else "FAIL"), flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
