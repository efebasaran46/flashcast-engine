"""
ZeroCopyStream - Termux / Linux Hafif Alici (DLL gerektirmez).

Dogrudan UDP portunu dinler, 24 baytlik PacketHeader yapisiyla parcalanan
H.264/HEVC karelerini birlestirir (eksik paket olursa sonraki IDR karesini
bekler), 76 baytlik Discovery isteklerine otomatik yanit verir ve tam
Annex-B karelerini sifir gecikme parametreleriyle `ffplay` borusuna aktarir.

Gereksinim:
  - Python 3.8+
  - FFmpeg (`ffplay`) - Termux: `pkg install ffmpeg`  Linux: `apt install ffmpeg`

Kullanim:
  python3 apps/view_termux.py
  python3 apps/view_termux.py --port 47810 --codec h264 --name TermuxViewer
"""

import argparse
import select
import shutil
import socket
import struct
import subprocess
import sys
import time

PACKET_MAGIC = 0x5A435331
DISCOVERY_MAGIC = 0x5A435332
PACKET_HEADER = struct.Struct("<IIHHIQ")      # 24 bayt
DISCOVERY_MSG = struct.Struct("<IBBHHH64s")   # 76 bayt

FLAG_KEYFRAME = 0x1
FLAG_IDR = 0x2

CAP_420 = 0x0001
CAP_HEVC = 0x0004
CAP_H264 = 0x0008


def detect_codec(data: bytes) -> str:
    """Annex-B NAL basliklarindan h264/hevc tahmini yapar."""
    saw_h264_sps = saw_h264_pps = False
    saw_hevc_vps = saw_hevc_sps = False
    i = 0
    n = len(data)
    while i + 3 <= n:
        if data[i] == 0 and data[i + 1] == 0:
            if data[i + 2] == 1:
                sc = 3
            elif i + 4 <= n and data[i + 2] == 0 and data[i + 3] == 1:
                sc = 4
            else:
                i += 1
                continue
            pos = i + sc
            if pos < n:
                b = data[pos]
                ht = b & 0x1F
                et = (b >> 1) & 0x3F
                if ht == 7:
                    saw_h264_sps = True
                elif ht == 8:
                    saw_h264_pps = True
                if et == 32:
                    saw_hevc_vps = True
                elif et == 33:
                    saw_hevc_sps = True
            i = pos + 1
        else:
            i += 1
    if saw_hevc_vps and saw_hevc_sps:
        return "hevc"
    if saw_h264_sps and saw_h264_pps:
        return "h264"
    return ""


def has_idr_nal(data: bytes, codec: str) -> bool:
    """Kare icinde IDR NAL birimi var mi?"""
    i = 0
    n = len(data)
    while i + 3 <= n:
        if data[i] == 0 and data[i + 1] == 0:
            if data[i + 2] == 1:
                sc = 3
            elif i + 4 <= n and data[i + 2] == 0 and data[i + 3] == 1:
                sc = 4
            else:
                i += 1
                continue
            pos = i + sc
            if pos < n:
                b = data[pos]
                if codec in ("h264", "auto") and (b & 0x1F) == 5:
                    return True
                if codec in ("hevc", "auto") and ((b >> 1) & 0x3F) in (19, 20):
                    return True
            i = pos + 1
        else:
            i += 1
    return False


def start_ffplay(codec: str, ffplay_bin: str, window_title: str) -> subprocess.Popen:
    cmd = [
        ffplay_bin,
        "-loglevel", "warning",
        "-fflags", "nobuffer",
        "-flags", "low_delay",
        "-framedrop",
        "-strict", "experimental",
        "-probesize", "32",
        "-analyzeduration", "0",
        "-sync", "ext",
        "-window_title", window_title,
        "-f", codec,
        "-i", "pipe:0",
    ]
    print(f"[termux] ffplay baslatiliyor: {' '.join(cmd)}", file=sys.stderr, flush=True)
    return subprocess.Popen(cmd, stdin=subprocess.PIPE)


def main() -> int:
    parser = argparse.ArgumentParser(description="ZeroCopyStream Termux/Linux UDP viewer")
    parser.add_argument("--port", type=int, default=47810, help="UDP dinleme portu")
    parser.add_argument("--codec", choices=("auto", "h264", "hevc"), default="auto")
    parser.add_argument("--name", default=socket.gethostname()[:63] or "TermuxViewer")
    parser.add_argument("--ffplay", default="ffplay", help="ffplay calistirilabilir dosya yolu")
    parser.add_argument("--no-discovery", action="store_true", help="Discovery yanitini kapat")
    args = parser.parse_args()

    ffplay_bin = shutil.which(args.ffplay)
    if not ffplay_bin:
        print(f"[termux] HATA: '{args.ffplay}' bulunamadi. Termux: pkg install ffmpeg",
              file=sys.stderr, flush=True)
        return 2

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 * 1024 * 1024)
    except OSError:
        pass
    sock.bind(("0.0.0.0", args.port))
    sock.setblocking(False)

    print(f"[termux] UDP 0.0.0.0:{args.port} dinleniyor (codec={args.codec}, "
          f"discovery={'kapali' if args.no_discovery else 'acik'})",
          file=sys.stderr, flush=True)

    player = None
    active_codec = args.codec if args.codec != "auto" else ""
    pending = {}  # frame_id -> {total, flags, ts, first_seen, parts}
    last_frame_id = None
    waiting_for_idr = True

    packets = 0
    frames_out = 0
    frames_drop = 0
    disc_replies = 0
    window_bytes = 0
    window_frames = 0
    stat_time = time.monotonic()

    if active_codec:
        player = start_ffplay(active_codec, ffplay_bin, f"ZeroCopyStream :{args.port}")

    try:
        while True:
            readable, _, _ = select.select([sock], [], [], 0.05)
            now = time.monotonic()

            if readable:
                while True:
                    try:
                        data, addr = sock.recvfrom(65535)
                    except (BlockingIOError, OSError):
                        break

                    if len(data) < 4:
                        continue
                    window_bytes += len(data)
                    magic = struct.unpack_from("<I", data)[0]

                    # Discovery istegi -> 76 bayt yanit
                    if magic == DISCOVERY_MAGIC:
                        if not args.no_discovery and len(data) >= DISCOVERY_MSG.size:
                            _, msg_type, *_ = DISCOVERY_MSG.unpack_from(data)
                            if msg_type == 1:
                                reply = DISCOVERY_MSG.pack(
                                    DISCOVERY_MAGIC,
                                    2,  # reply
                                    1,  # protocol_version
                                    CAP_420 | CAP_H264 | CAP_HEVC,
                                    args.port,
                                    0,
                                    args.name.encode("utf-8")[:63],
                                )
                                sock.sendto(reply, addr)
                                disc_replies += 1
                        continue

                    if magic != PACKET_MAGIC or len(data) < PACKET_HEADER.size:
                        continue

                    _, frame_id, pkt_idx, total, flags, ts_us = PACKET_HEADER.unpack_from(data)
                    if total == 0 or pkt_idx >= total:
                        continue
                    chunk = data[PACKET_HEADER.size:]
                    if not chunk or len(chunk) > 1400:
                        continue
                    packets += 1

                    entry = pending.get(frame_id)
                    if entry is None:
                        entry = {
                            "total": total,
                            "flags": flags,
                            "ts": ts_us,
                            "first_seen": now,
                            "parts": {},
                        }
                        pending[frame_id] = entry
                    elif entry["total"] != total:
                        continue

                    entry["parts"][pkt_idx] = chunk
                    if len(entry["parts"]) == total:
                        payload = b"".join(entry["parts"][i] for i in range(total))
                        del pending[frame_id]

                        # Daha eski yarim kalan kareler varsa at (paket kaybi -> IDR bekle)
                        stale = [fid for fid in pending if ((fid - frame_id) & 0xFFFFFFFF) >= 0x80000000]
                        for fid in stale:
                            del pending[fid]
                            waiting_for_idr = True
                            frames_drop += 1

                        if last_frame_id is not None and frame_id != (last_frame_id + 1) & 0xFFFFFFFF:
                            waiting_for_idr = True
                            frames_drop += 1
                        last_frame_id = frame_id

                        if not active_codec:
                            detected = detect_codec(payload)
                            if detected:
                                active_codec = detected
                                player = start_ffplay(
                                    active_codec, ffplay_bin,
                                    f"ZeroCopyStream :{args.port} ({active_codec})"
                                )
                            else:
                                continue

                        is_key = bool(flags & (FLAG_KEYFRAME | FLAG_IDR)) or has_idr_nal(payload, active_codec)
                        if waiting_for_idr:
                            if not is_key:
                                frames_drop += 1
                                continue
                            waiting_for_idr = False

                        if player is not None and player.stdin is not None:
                            try:
                                player.stdin.write(payload)
                                player.stdin.flush()
                                frames_out += 1
                                window_frames += 1
                            except BrokenPipeError:
                                print("[termux] ffplay kapatildi, cikiliyor.", file=sys.stderr, flush=True)
                                return 0

            # Zaman asimina ugrayan yarim kareleri temizle
            expired = [fid for fid, e in pending.items() if now - e["first_seen"] > 0.2]
            for fid in expired:
                del pending[fid]
                waiting_for_idr = True
                frames_drop += 1

            # Periyodik durum satiri
            dt = now - stat_time
            if dt >= 2.0:
                fps = window_frames / dt
                mbps = (window_bytes * 8.0) / (dt * 1e6)
                print(f"[termux] codec={active_codec or '?'} fps={fps:.1f} mbps={mbps:.1f} "
                      f"pkt={packets} out={frames_out} drop={frames_drop} disc={disc_replies}",
                      file=sys.stderr, flush=True)
                stat_time = now
                window_bytes = 0
                window_frames = 0

    except KeyboardInterrupt:
        print("\n[termux] durduruluyor...", file=sys.stderr, flush=True)
    finally:
        sock.close()
        if player is not None:
            try:
                if player.stdin is not None:
                    player.stdin.close()
                player.terminate()
                player.wait(timeout=2)
            except Exception:
                pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
