"""
ZeroCopyReceiver - Windows Python (tkinter) Canli Izleyici.

Bos bir tkinter penceresi acar, pencerenin Win32 HWND numarasini
ZeroCopyReceiver.dll icindeki ZCR_StartReceiver(hwnd, port) fonksiyonuna
verir ve canli ekran yayinini sifir gecikmeyle (D3D11VA + FlipDiscard)
dogrudan pencere icine cizdirir.

Kullanim:
  python apps/view_windows.py
  python apps/view_windows.py --dll build/ZeroCopyReceiver.dll --port 47810
"""

import argparse
import ctypes as C
import os
import sys
import tkinter as tk
from pathlib import Path

ZCR_OK = 0
ZCR_DEFAULT_PORT = 47810

CODEC_NAMES = {0: "AUTO", 1: "H.264", 2: "HEVC"}


class Stats(C.Structure):
    _fields_ = [
        ("struct_size", C.c_uint32),
        ("running", C.c_uint32),
        ("last_result", C.c_int32),
        ("codec", C.c_uint32),
        ("width", C.c_uint32),
        ("height", C.c_uint32),
        ("packets_received", C.c_uint64),
        ("packets_invalid", C.c_uint64),
        ("frames_assembled", C.c_uint64),
        ("frames_dropped", C.c_uint64),
        ("frames_decoded", C.c_uint64),
        ("frames_rendered", C.c_uint64),
        ("keyframes_received", C.c_uint64),
        ("discovery_requests", C.c_uint64),
        ("discovery_replies", C.c_uint64),
        ("decode_fps", C.c_double),
        ("decode_latency_ms", C.c_double),
        ("recv_bandwidth_mbps", C.c_double),
    ]


def load_receiver_dll(dll_path: Path):
    if hasattr(os, "add_dll_directory"):
        os.add_dll_directory(str(dll_path.resolve().parent))
        mingw_bin = Path(r"C:\mingw64\bin")
        if mingw_bin.exists():
            os.add_dll_directory(str(mingw_bin))
    try:
        lib = C.CDLL(str(dll_path.resolve()))
    except OSError as exc:
        print(f"[view_windows] DLL yuklenemedi '{dll_path}': {exc}", flush=True)
        raise SystemExit(2)

    lib.ZCR_GetApiVersion.restype = C.c_uint32
    lib.ZCR_GetVersionString.restype = C.c_char_p

    lib.ZCR_StartReceiver.argtypes = [C.c_void_p, C.c_uint16]
    lib.ZCR_StartReceiver.restype = C.c_int

    lib.ZCR_StopReceiver.argtypes = []
    lib.ZCR_StopReceiver.restype = C.c_int

    lib.ZCR_GetReceiverStats.argtypes = [C.POINTER(Stats)]
    lib.ZCR_GetReceiverStats.restype = C.c_int

    lib.ZCR_GetReceiverLastError.argtypes = [C.c_char_p, C.c_uint32]
    lib.ZCR_GetReceiverLastError.restype = C.c_int
    return lib


def get_last_error(lib) -> str:
    buf = C.create_string_buffer(256)
    lib.ZCR_GetReceiverLastError(buf, len(buf))
    return buf.value.decode("utf-8", errors="replace")


def main() -> int:
    default_dll = Path(__file__).resolve().parent.parent / "build" / "ZeroCopyReceiver.dll"
    parser = argparse.ArgumentParser(description="ZeroCopyReceiver Windows live viewer")
    parser.add_argument("--dll", default=str(default_dll), help="ZeroCopyReceiver.dll yolu")
    parser.add_argument("--port", type=int, default=ZCR_DEFAULT_PORT, help="UDP dinleme portu")
    parser.add_argument("--width", type=int, default=1280, help="Baslangic pencere genisligi")
    parser.add_argument("--height", type=int, default=720, help="Baslangic pencere yuksekligi")
    args = parser.parse_args()

    dll_path = Path(args.dll)
    if not dll_path.exists():
        print(f"[view_windows] DLL bulunamadi: {dll_path}", flush=True)
        return 2

    lib = load_receiver_dll(dll_path)
    version = lib.ZCR_GetVersionString().decode("utf-8", errors="replace")
    print(f"[view_windows] DLL: {dll_path}  api={lib.ZCR_GetApiVersion()}  version={version}",
          flush=True)

    root = tk.Tk()
    root.title(f"ZeroCopyReceiver - UDP :{args.port} (baslatiliyor...)")
    root.geometry(f"{args.width}x{args.height}")
    root.configure(bg="black")

    # D3D11 SwapChain'in baglanacagi ham cocuk pencere (tkinter Frame)
    video_frame = tk.Frame(root, bg="black")
    video_frame.pack(fill=tk.BOTH, expand=True)
    root.update_idletasks()
    root.update()

    hwnd = video_frame.winfo_id()
    print(f"[view_windows] HWND=0x{hwnd:X} port={args.port}", flush=True)

    rc = lib.ZCR_StartReceiver(C.c_void_p(hwnd), C.c_uint16(args.port))
    if rc != ZCR_OK:
        err = get_last_error(lib)
        print(f"[view_windows] ZCR_StartReceiver basarisiz ({rc}): {err}", flush=True)
        root.destroy()
        return 1

    last_printed_err = ""

    def update_status():
        nonlocal last_printed_err
        stats = Stats()
        if lib.ZCR_GetReceiverStats(C.byref(stats)) == ZCR_OK:
            codec = CODEC_NAMES.get(stats.codec, str(stats.codec))
            res = f"{stats.width}x{stats.height}" if stats.width and stats.height else "bekleniyor"
            root.title(
                f"ZeroCopyReceiver :{args.port} | {res} {codec} | "
                f"{stats.decode_fps:.1f} FPS | {stats.decode_latency_ms:.2f} ms | "
                f"{stats.recv_bandwidth_mbps:.1f} Mbps | pkt:{stats.packets_received} "
                f"drop:{stats.frames_dropped} disc:{stats.discovery_replies}"
            )
            if stats.last_result != 0:
                err = get_last_error(lib)
                if err and err != last_printed_err:
                    last_printed_err = err
                    print(f"[view_windows] uyari ({stats.last_result}): {err}", flush=True)
        root.after(500, update_status)

    def on_close():
        print("[view_windows] durduruluyor...", flush=True)
        lib.ZCR_StopReceiver()
        root.destroy()

    root.protocol("WM_DELETE_WINDOW", on_close)
    root.after(500, update_status)

    try:
        root.mainloop()
    except KeyboardInterrupt:
        on_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
