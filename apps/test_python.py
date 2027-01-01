"""
ZeroCopyStream - Python (ctypes) ornek / duman testi.

ZeroCopyStream.dll'i C-ABI uzerinden yukler, 127.0.0.1 uzerinde (varsayilan
olarak UDP 47810) bir akis baslatir, istatistikleri yazdirir ve istege bagli
olarak kesif (discovery) calistirir.

Kullanim:
  python apps/test_python.py --dll build/ZeroCopyStream.dll --seconds 5
  python apps/test_python.py --profile compat420 --codec h264 --discover
"""

import argparse
import ctypes as C
import sys
import time
from pathlib import Path

ZCS_OK = 0
ZCS_DEFAULT_PORT = 47810
ZCS_MAX_UDP_PAYLOAD = 1400

STATE_NAMES = {0: "IDLE", 1: "READY", 2: "STREAMING", 3: "STOPPING", 4: "ERROR"}
LOG_NAMES = {0: "TRACE", 1: "DEBUG", 2: "INFO", 3: "WARN", 4: "ERROR"}
PROFILES = {"lossless": 0, "compat420": 1}
CODECS = {"auto": 0, "h264": 1, "hevc": 2}
ENCODERS = {"auto": 0, "nvenc": 1, "amf": 2, "qsv": 3, "software": 4}


class Config(C.Structure):
    _fields_ = [
        ("struct_size", C.c_uint32),
        ("abi_version", C.c_uint32),
        ("profile", C.c_int),
        ("codec", C.c_int),
        ("encoder", C.c_int),
        ("monitor_index", C.c_int32),
        ("include_cursor", C.c_uint32),
        ("target_address", C.c_char * 64),
        ("target_port", C.c_uint16),
        ("discovery_port", C.c_uint16),
        ("fps", C.c_uint32),
        ("bitrate_kbps", C.c_uint32),
        ("max_payload_size", C.c_uint32),
        ("enable_discovery", C.c_uint32),
        ("reserved", C.c_uint32 * 8),
    ]


class Peer(C.Structure):
    _fields_ = [
        ("struct_size", C.c_uint32),
        ("capabilities", C.c_uint32),
        ("port", C.c_uint16),
        ("protocol_version", C.c_uint16),
        ("reserved", C.c_uint32),
        ("name", C.c_char * 64),
        ("address", C.c_char * 64),
    ]


class Stats(C.Structure):
    _fields_ = [
        ("struct_size", C.c_uint32),
        ("state", C.c_uint32),
        ("last_result", C.c_int32),
        ("reserved", C.c_uint32),
        ("uptime_ms", C.c_uint64),
        ("frames_captured", C.c_uint64),
        ("frames_encoded", C.c_uint64),
        ("frames_sent", C.c_uint64),
        ("frames_dropped", C.c_uint64),
        ("packets_sent", C.c_uint64),
        ("bytes_sent", C.c_uint64),
        ("keyframes_sent", C.c_uint64),
        ("capture_fps", C.c_double),
        ("encode_fps", C.c_double),
        ("encode_latency_ms", C.c_double),
        ("send_bandwidth_mbps", C.c_double),
    ]


LOG_CB = C.CFUNCTYPE(None, C.c_int, C.c_char_p, C.c_void_p)
ERROR_CB = C.CFUNCTYPE(None, C.c_int, C.c_char_p, C.c_void_p)
STATE_CB = C.CFUNCTYPE(None, C.c_int, C.c_int, C.c_void_p)
STATS_CB = C.CFUNCTYPE(None, C.POINTER(Stats), C.c_void_p)
PEER_CB = C.CFUNCTYPE(None, C.POINTER(Peer), C.c_void_p)


class Callbacks(C.Structure):
    _fields_ = [
        ("struct_size", C.c_uint32),
        ("user_data", C.c_void_p),
        ("on_log", LOG_CB),
        ("on_error", ERROR_CB),
        ("on_state_changed", STATE_CB),
        ("on_stats", STATS_CB),
        ("on_peer_discovered", PEER_CB),
    ]


def load_library(dll_path):
    try:
        lib = C.CDLL(str(dll_path))
    except OSError as exc:
        print("[python] failed to load DLL '%s': %s" % (dll_path, exc), flush=True)
        raise SystemExit(3)

    lib.ZCS_GetApiVersion.restype = C.c_uint32
    lib.ZCS_GetVersionString.restype = C.c_char_p
    lib.ZCS_InitDefaultConfig.argtypes = [C.POINTER(Config)]
    lib.ZCS_InitDefaultConfig.restype = C.c_int
    lib.ZCS_InitEngine.argtypes = [C.POINTER(Config), C.POINTER(Callbacks), C.POINTER(C.c_void_p)]
    lib.ZCS_InitEngine.restype = C.c_int
    lib.ZCS_DestroyEngine.argtypes = [C.c_void_p]
    lib.ZCS_DestroyEngine.restype = None
    lib.ZCS_StartStream.argtypes = [C.c_void_p]
    lib.ZCS_StartStream.restype = C.c_int
    lib.ZCS_StopStream.argtypes = [C.c_void_p]
    lib.ZCS_StopStream.restype = C.c_int
    lib.ZCS_SetProfile.argtypes = [C.c_void_p, C.c_int]
    lib.ZCS_SetProfile.restype = C.c_int
    lib.ZCS_SetTarget.argtypes = [C.c_void_p, C.c_char_p, C.c_uint16]
    lib.ZCS_SetTarget.restype = C.c_int
    lib.ZCS_RequestKeyFrame.argtypes = [C.c_void_p]
    lib.ZCS_RequestKeyFrame.restype = C.c_int
    lib.ZCS_GetStats.argtypes = [C.c_void_p, C.POINTER(Stats)]
    lib.ZCS_GetStats.restype = C.c_int
    lib.ZCS_GetLastError.argtypes = [C.c_void_p, C.c_char_p, C.c_uint32]
    lib.ZCS_GetLastError.restype = C.c_int
    lib.ZCS_StartDiscovery.argtypes = [C.c_void_p]
    lib.ZCS_StartDiscovery.restype = C.c_int
    lib.ZCS_StopDiscovery.argtypes = [C.c_void_p]
    lib.ZCS_StopDiscovery.restype = C.c_int
    lib.ZCS_GetDiscoveredPeers.argtypes = [C.c_void_p, C.POINTER(C.POINTER(Peer)), C.POINTER(C.c_uint32)]
    lib.ZCS_GetDiscoveredPeers.restype = C.c_int
    lib.ZCS_FreeBuffer.argtypes = [C.c_void_p]
    lib.ZCS_FreeBuffer.restype = None
    return lib


def decode(value):
    if value is None:
        return ""
    return value.decode("utf-8", errors="replace")


def print_stats(stats):
    print("[python] stats state=%s captured=%d encoded=%d sent=%d dropped=%d "
          "packets=%d bytes=%d keyframes=%d capture_fps=%.1f encode_fps=%.1f "
          "encode_ms=%.2f mbps=%.1f"
          % (STATE_NAMES.get(stats.state, str(stats.state)), stats.frames_captured,
             stats.frames_encoded, stats.frames_sent, stats.frames_dropped,
             stats.packets_sent, stats.bytes_sent, stats.keyframes_sent,
             stats.capture_fps, stats.encode_fps, stats.encode_latency_ms,
             stats.send_bandwidth_mbps), flush=True)


def main():
    default_dll = Path(__file__).resolve().parent.parent / "build" / "ZeroCopyStream.dll"
    parser = argparse.ArgumentParser(description="ZeroCopyStream Python ctypes smoke test")
    parser.add_argument("--dll", default=str(default_dll))
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=ZCS_DEFAULT_PORT)
    parser.add_argument("--discovery-port", type=int, default=0)
    parser.add_argument("--seconds", type=float, default=0.0,
                        help="duration in seconds (<= 0 means stream until Ctrl+C)")
    parser.add_argument("--fps", type=int, default=60)
    parser.add_argument("--profile", choices=sorted(PROFILES), default="lossless")
    parser.add_argument("--codec", choices=sorted(CODECS), default="auto")
    parser.add_argument("--encoder", choices=sorted(ENCODERS), default="auto")
    parser.add_argument("--bitrate", type=int, default=0)
    parser.add_argument("--monitor", type=int, default=0)
    parser.add_argument("--payload", type=int, default=ZCS_MAX_UDP_PAYLOAD)
    parser.add_argument("--discover", action="store_true",
                        help="also run UDP discovery and print peers")
    parser.add_argument("--no-keyframe-request", action="store_true")
    args = parser.parse_args()

    lib = load_library(args.dll)
    print("[python] DLL: %s  api=%d  version=%s"
          % (args.dll, lib.ZCS_GetApiVersion(), decode(lib.ZCS_GetVersionString())), flush=True)

    config = Config()
    if lib.ZCS_InitDefaultConfig(C.byref(config)) != ZCS_OK:
        print("[python] ZCS_InitDefaultConfig failed", flush=True)
        return 2
    config.profile = PROFILES[args.profile]
    config.codec = CODECS[args.codec]
    config.encoder = ENCODERS[args.encoder]
    config.monitor_index = args.monitor
    config.target_address = args.host.encode("ascii")
    config.target_port = args.port
    config.discovery_port = args.discovery_port
    config.fps = args.fps
    config.bitrate_kbps = args.bitrate
    config.max_payload_size = args.payload
    config.enable_discovery = 1 if args.discover else 0

    @LOG_CB
    def on_log(level, message, _user_data):
        print("[log:%s] %s" % (LOG_NAMES.get(level, str(level)), decode(message)), flush=True)

    @ERROR_CB
    def on_error(code, message, _user_data):
        print("[error:%d] %s" % (code, decode(message)), flush=True)

    @STATE_CB
    def on_state(old_state, new_state, _user_data):
        print("[state] %s -> %s" % (STATE_NAMES.get(old_state, old_state),
                                    STATE_NAMES.get(new_state, new_state)), flush=True)

    @STATS_CB
    def on_stats(stats_ptr, _user_data):
        print_stats(stats_ptr.contents)

    @PEER_CB
    def on_peer(peer_ptr, _user_data):
        peer = peer_ptr.contents
        print("[peer] name=%s address=%s port=%d caps=0x%X proto=%d"
              % (decode(peer.name), decode(peer.address), peer.port,
                 peer.capabilities, peer.protocol_version), flush=True)

    callbacks = Callbacks()
    callbacks.struct_size = C.sizeof(Callbacks)
    callbacks.user_data = None
    callbacks.on_log = on_log
    callbacks.on_error = on_error
    callbacks.on_state_changed = on_state
    callbacks.on_stats = on_stats
    callbacks.on_peer_discovered = on_peer

    engine = C.c_void_p()
    result = lib.ZCS_InitEngine(C.byref(config), C.byref(callbacks), C.byref(engine))
    if result != ZCS_OK:
        print("[python] ZCS_InitEngine failed: %d" % result, flush=True)
        return 2

    def last_error():
        buffer = C.create_string_buffer(256)
        lib.ZCS_GetLastError(engine, buffer, 256)
        return decode(buffer.value)

    if args.discover:
        result = lib.ZCS_StartDiscovery(engine)
        print("[python] ZCS_StartDiscovery -> %d" % result, flush=True)
        if result != ZCS_OK:
            print("[python] discovery error: %s" % last_error(), flush=True)

    result = lib.ZCS_StartStream(engine)
    if result != ZCS_OK:
        print("[python] ZCS_StartStream failed (%d): %s" % (result, last_error()), flush=True)
        if args.discover:
            lib.ZCS_StopDiscovery(engine)
        lib.ZCS_DestroyEngine(engine)
        return 1
    if args.seconds <= 0:
        print("[python] streaming to %s:%d until Ctrl+C" % (args.host, args.port), flush=True)
    else:
        print("[python] streaming to %s:%d for %.1fs" % (args.host, args.port, args.seconds), flush=True)

    started = time.monotonic()
    key_requested = False
    last_peer_poll = 0.0
    final_stats = Stats()
    try:
        while args.seconds <= 0 or (time.monotonic() - started < args.seconds):
            time.sleep(0.1)
            elapsed = time.monotonic() - started
            if (args.seconds > 0 and not key_requested and not args.no_keyframe_request
                    and elapsed >= args.seconds / 2.0):
                key_requested = True
                result = lib.ZCS_RequestKeyFrame(engine)
                print("[python] ZCS_RequestKeyFrame -> %d" % result, flush=True)
            if args.discover and elapsed - last_peer_poll >= 1.5:
                last_peer_poll = elapsed
                peers_ptr = C.POINTER(Peer)()
                count = C.c_uint32(0)
                if lib.ZCS_GetDiscoveredPeers(engine, C.byref(peers_ptr), C.byref(count)) == ZCS_OK:
                    names = []
                    for i in range(count.value):
                        peer = peers_ptr[i]
                        names.append("%s@%s:%d" % (decode(peer.name), decode(peer.address), peer.port))
                    if names:
                        print("[python] discovered peers: %s" % ", ".join(names), flush=True)
                    if peers_ptr:
                        lib.ZCS_FreeBuffer(peers_ptr)
    except KeyboardInterrupt:
        pass

    result = lib.ZCS_StopStream(engine)
    print("[python] ZCS_StopStream -> %d" % result, flush=True)
    if args.discover:
        lib.ZCS_StopDiscovery(engine)
    lib.ZCS_GetStats(engine, C.byref(final_stats))
    print("[python] final: ", end="")
    print_stats(final_stats)
    lib.ZCS_DestroyEngine(engine)

    ok = final_stats.frames_sent > 0
    print("[python] result: %s" % ("PASS" if ok else "FAIL"), flush=True)
    return 0 if ok else 1

input("enterbas")
if __name__ == "__main__":
    sys.exit(main())
