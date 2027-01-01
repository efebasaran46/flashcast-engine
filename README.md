# ZeroCopyStream

**Ultra-low-latency Windows screen streaming engine** — captures the desktop via DXGI Desktop Duplication, encodes with D3D11VA hardware acceleration (NVENC / AMF / QSV), and streams over UDP with built-in discovery. The public interface is a pure C-ABI (`stream_api.h`, `receiver_api.h`) callable from C/C++, C#, Python, Go, Rust, Unity, etc.

## Architecture

```
Sender (ZeroCopyStream.dll)          Receiver (ZeroCopyReceiver.dll)
┌─────────────────────────────┐      ┌─────────────────────────────┐
│  CaptureDXGI (DXGI Dup)     │      │  NetworkUDP (UDP recv)      │
│   └─ zero-copy BGRA frames  │      │   └─ fragmentation reassemble│
│                             │      │                             │
│  HardwareEncoder (FFmpeg)   │ ───▶ │  HardwareDecoder (FFmpeg)   │
│   ├─ NVENC (NVIDIA)         │      │   ├─ D3D11VA (NVDEC/AMF/QSV)│
│   ├─ AMF (AMD)              │      │   └─ swscale fallback       │
│   └─ QSV (Intel)            │      │                             │
│                             │      │  D3D11Renderer (SwapChain)  │
│  StreamEngine (orchestrator)│      │   └─ FlipDiscard / HWND     │
│  NetworkUDP (sender + disc) │      │  ReceiverEngine (orchestrator)
└─────────────────────────────┘      └─────────────────────────────┘
```

### Key Properties

| Property | Value |
|----------|-------|
| Platform | Windows 10/11 only (DXGI + D3D11) |
| Capture | DXGI Desktop Duplication (GPU-zero-copy) |
| Encoder | FFmpeg D3D11VA — NVENC → AMF → QSV fallback |
| Decoder | FFmpeg D3D11VA — NVDEC / AMF / QSV + swscale fallback |
| Transport | UDP, 24-byte header, ≤1400 byte payload (MTU-friendly) |
| Discovery | Broadcast + loopback (magic `0x5A435332`) |
| API | Pure C-ABI, `__cdecl`, ABI version 1 |
| Profiles | `Lossless_PC` (YUV 4:4:4, QP=0) / `Compat_420` (4:2:0 CBR) |
| Codecs | H.264 / HEVC (auto-negotiated) |
| Latency | ~1–2 frames end-to-end on LAN |

---

## Prerequisites

- **Windows 10/11** (DXGI Desktop Duplication requires WDDM 2.0+)
- **MinGW-w64** (g++ 16.1+), **CMake 3.24+**, **Ninja**
- **FFmpeg dev package** (for encoder/decoder):
  - Tested with FFmpeg 9.1 (`n9.1-latest-win64-gpl-shared`)
  - Set `ZCS_FFMPEG_ROOT` to the folder containing `include/` and `lib/`
  - Runtime DLLs are copied next to the built DLLs automatically

---

## Build (Release)

```powershell
# 1. Ensure MinGW is on PATH
$env:PATH = "C:\mingw64\bin;$env:PATH"

# 2. Configure (adjust ZCS_FFMPEG_ROOT to your FFmpeg dev package)
cmake -S . -B build -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_CXX_COMPILER=C:/mingw64/bin/g++.exe `
  -DZCS_FFMPEG_ROOT="C:/path/to/ffmpeg-dev"

# 3. Build
cmake --build build
```

### Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `ZCS_ENABLE_ENCODER` | `ON` | Link the FFmpeg-based encoder module |
| `ZCS_WARNINGS_AS_ERRORS` | `OFF` | Treat warnings as errors |

- **Without FFmpeg**: pass `-DZCS_ENABLE_ENCODER=OFF` — core + capture + network still build; encoder/decoder modules are disabled.
- Output: `build/ZeroCopyStream.dll` and `build/ZeroCopyReceiver.dll` (+ FFmpeg runtime DLLs copied alongside).

---

## Run Tests

### Encoder Smoke Test (requires live Windows desktop session + GPU with display attached)

```powershell
cd build
ctest --output-on-failure
# or directly:
./test_encoder.exe --frames 10
```

- Test target only built when FFmpeg is found
- Arguments: `--frames N --fps N --kbps N --gop N --profile tv|lossless|both --codec h264|hevc --backend auto|nvenc|amf|qsv`

### Python Loopback Test (full end-to-end)

**Terminal 1 — Receiver** (verifies packets, reassembles frames, replies to discovery):
```powershell
python tests/test_udp_receiver.py --port 47810 --duration 15
```

**Terminal 2 — Sender** (ctypes, streams to 127.0.0.1):
```powershell
python apps/test_python.py --dll build/ZeroCopyStream.dll --seconds 6 --discover
```

### Windows Live Viewer (tkinter + D3D11 SwapChain)

```powershell
python apps/view_windows.py --dll build/ZeroCopyReceiver.dll --port 47810
```

### Android Receiver (apps/android-receiver)
Gradle project with a `SurfaceView` + MediaCodec / D3D11 interop (experimental).

---

## C-ABI Quick Start (Sender)

```c
#include "stream_api.h"

int main() {
    zcs_config_t cfg = {0};
    ZCS_InitDefaultConfig(&cfg);
    cfg.target_address = "192.168.1.50";
    cfg.target_port    = 47810;
    cfg.profile        = ZCS_PROFILE_COMPAT_420; // Android TV / mobile
    cfg.codec          = ZCS_CODEC_HEVC;
    cfg.encoder        = ZCS_ENCODER_AUTO;       // NVENC → AMF → QSV
    cfg.fps            = 60;
    cfg.bitrate_kbps   = 60000;                  // 60 Mbps
    cfg.enable_discovery = 1;

    zcs_callbacks_t cb = {0};
    cb.struct_size = sizeof(cb);
    cb.on_log      = [](zcs_log_level_t lvl, const char* msg, void*) { /* ... */ };
    cb.on_error    = [](zcs_result_t code, const char* msg, void*) { /* ... */ };
    cb.on_state_changed = [](zcs_state_t old_s, zcs_state_t new_s, void*) { /* ... */ };
    cb.on_peer_discovered = [](const zcs_peer_info_t* p, void*) { /* ... */ };

    zcs_engine_t engine = NULL;
    if (ZCS_InitEngine(&cfg, &cb, &engine) != ZCS_OK) return 1;

    if (ZCS_StartStream(engine) != ZCS_OK) {
        char err[256]; ZCS_GetLastError(engine, err, sizeof(err));
        // handle error
    }

    // ... streaming ...

    ZCS_StopStream(engine);
    ZCS_DestroyEngine(engine);
    return 0;
}
```

### Key ABI Rules

- All structs start with `struct_size` + `abi_version` for forward compatibility
- DLL-allocated buffers must be freed with `ZCS_FreeBuffer()`
- Callbacks fire **without engine locks** — safe to call API from callbacks except `DestroyEngine`/`StopStream`
- Calling convention: `__cdecl` (`ZCS_CALL`)

---

## C-ABI Quick Start (Receiver)

### Simple One-liner (single global instance)

```c
#include "receiver_api.h"

int main() {
    HWND hwnd = /* your window handle */;
    ZCR_StartReceiver(hwnd, 47810);  // starts listening on UDP :47810
    // ... message loop ...
    ZCR_StopReceiver();
    return 0;
}
```

### Multi-instance (handle-based)

```c
zcr_config_t cfg = {0};
ZCR_InitDefaultConfig(&cfg);
cfg.hwnd = hwnd;
cfg.port = 47810;
cfg.codec = ZCR_CODEC_AUTO;
cfg.vsync = 0;              // 0 = V-Sync off (lowest latency)
cfg.enable_discovery = 1;   // reply to sender discovery
strcpy(cfg.name, "LivingRoomTV");

zcr_receiver_t recv = NULL;
ZCR_CreateReceiver(&cfg, &recv);
ZCR_Start(recv);
// ...
ZCR_Stop(recv);
ZCR_DestroyReceiver(recv);
```

---

## Network Protocol

### Packet Header (24 bytes, little-endian)
```
uint32_t magic;       // 0x5A435331 ('ZCS1')
uint32_t frame_id;    // monotonically increasing
uint16_t pkt_idx;     // 0 .. total-1
uint16_t total;       // fragments per frame
uint32_t flags;       // bit 0 = keyframe (IDR), bit 1 = last fragment
uint64_t ts_us;       // capture timestamp (microseconds since engine start)
```

### Discovery (76 bytes, magic `0x5A435332` / `0x5A435333`)
- **Request**: type=1, sender port, protocol version, name, capabilities
- **Reply**: type=2, receiver port, protocol version, name, capabilities
- Broadcast to `255.255.255.255:47810` + loopback `127.0.0.1:47810`

---

## Encoder Profiles

| Profile | Use Case | Chroma | Bitrate Control | Key Settings |
|---------|----------|--------|-----------------|--------------|
| `ZCS_PROFILE_LOSSLESS_PC` | PC → PC (lossless) | YUV 4:4:4 | CQP, QP=0 | `tune=lossless`, `LOW_DELAY`, no B-frames |
| `ZCS_PROFILE_COMPAT_420` | Android TV / Mobile | YUV 4:2:0 | CBR, HRD ~1 frame | `max_b_frames=0`, `LOW_DELAY`, default 60 Mbps |

- **Live reconfig**: `ZCS_SetProfile` / `ZCS_SetTarget` / bitrate changes create a new encoder session and swap at the next frame boundary (next frame forced IDR).

---

## Threading & Lock Order (StreamEngine)

```
lifecycle_mutex → encode_mutex → mutex
```

- `callbacks` immutable after construction — no lock needed for invocation
- Callbacks invoked **outside all locks** (no deadlock if callback calls back into API)

---

## License

MIT License — see [LICENSE](LICENSE).

---

## Project Layout

```
include/
  stream_api.h          # Sender C-ABI (17 exports)
  receiver_api.h        # Receiver C-ABI (12 exports)
src/
  api/stream_api.cpp    # C-ABI wrapper → StreamEngine
  core/StreamEngine.{h,cpp}  # Orchestrates capture→encode→send, state machine, stats, discovery
  capture/CaptureDXGI.{h,cpp}  # DXGI Desktop Duplication
  encoder/HardwareEncoder.{h,cpp}  # FFmpeg D3D11VA encode
  network/NetworkUDP.{h,cpp}  # UDP fragmentation + discovery
  receiver/
    receiver_api.cpp    # Receiver C-ABI wrapper
    ReceiverEngine.{h,cpp}
    HardwareDecoder.{h,cpp}
    D3D11Renderer.{h,cpp}
tests/
  test_encoder.cpp      # Encoder smoke test (ctest)
  test_udp_receiver.py  # UDP receiver verification
apps/
  test_python.py        # Sender ctypes loopback test
  view_windows.py       # Windows tkinter + D3D11 live viewer
  view_termux.py        # Termux/Android viewer (experimental)
  android-receiver/     # Gradle Android app
```