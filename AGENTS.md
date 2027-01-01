w# ZeroCopyStream — Agent Guide

## Project Overview
Ultra-low-latency Windows screen streaming engine: DXGI Desktop Duplication → D3D11VA hardware encode (NVENC/AMF/QSV) → UDP fragmentation + discovery → C-ABI (`stream_api.h`, `receiver_api.h`) for C/C#/Python/Go/Unity.

**Milestones done**: M1 (capture + C-ABI), M2 (FFmpeg D3D11VA encoder), M3 (UDP sender, discovery, StreamEngine, Python tests), M4 (Receiver: decoder + D3D11 renderer).

---

## Build & Test Commands

### Prerequisites
- **Windows only** (DXGI + D3D11)
- MinGW-w64 (g++ 16.1+), CMake 3.24+, Ninja
- FFmpeg dev package (for encoder/decoder): `ZCS_FFMPEG_ROOT` pointing to folder with `include/` and `lib/`
  - Tested with FFmpeg 9.1 (n9.1-latest-win64-gpl-shared)
  - Runtime DLLs copied to build dir automatically

### Configure & Build (Release)
```powershell
$env:PATH = "C:\mingw64\bin;$env:PATH"
cmake -S . -B build -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_CXX_COMPILER=C:/mingw64/bin/g++.exe `
  -DZCS_FFMPEG_ROOT="C:/path/to/ffmpeg-dev"
cmake --build build
```
- `ZCS_ENABLE_ENCODER=OFF` to build without FFmpeg (core + capture + network only)
- Output: `build/ZeroCopyStream.dll` + `build/ZeroCopyReceiver.dll` (+ FFmpeg runtime DLLs copied alongside)

### Test
```powershell
# Encoder smoke test (needs FFmpeg + live desktop)
cd build
ctest --output-on-failure
# or directly:
./test_encoder.exe --frames 10
```
- Test target only built when FFmpeg found
- `--frames N --fps N --kbps N --gop N --profile tv|lossless|both --codec h264|hevc --backend auto|nvenc|amf|qsv`

### Python Loopback Test (M3)
```powershell
# Terminal 1: receiver (verifies packets, reassembles frames, replies to discovery)
python tests/test_udp_receiver.py --port 47810 --duration 15

# Terminal 2: sender (ctypes, streams to 127.0.0.1)
python apps/test_python.py --dll build/ZeroCopyStream.dll --seconds 6 --discover
```

### Windows Live Viewer
```powershell
# tkinter + D3D11 SwapChain viewer (uses ZeroCopyReceiver.dll)
python apps/view_windows.py --dll build/ZeroCopyReceiver.dll --port 47810
```

---

## Architecture & Module Boundaries

```
include/stream_api.h          # Sender C-ABI (17 exports, ABI v1)
include/receiver_api.h        # Receiver C-ABI (12 exports, ABI v1)
src/
  api/stream_api.cpp          # Thin C-ABI wrapper → delegates to StreamEngine
  core/StreamEngine.{h,cpp}   # Orchestrates capture→encode→send loop, state machine, stats, discovery
  capture/CaptureDXGI.{h,cpp} # DXGI Desktop Duplication (GPU-zero-copy frames)
  encoder/HardwareEncoder.{h,cpp}  # FFmpeg D3D11VA encode (NVENC→AMF→QSV fallback)
  network/NetworkUDP.{h,cpp}  # UDP fragmentation (24B header), broadcast+loopback discovery
  receiver/
    receiver_api.cpp          # Thin C-ABI wrapper → delegates to ReceiverEngine
    ReceiverEngine.{h,cpp}    # Orchestrates recv→decode→render loop
    HardwareDecoder.{h,cpp}   # FFmpeg D3D11VA decode (NVDEC/AMF/QSV + swscale fallback)
    D3D11Renderer.{h,cpp}     # D3D11 SwapChain FlipDiscard rendering to HWND
```

**Key invariants**:
- Encoder/Decoder sources compile **only when FFmpeg found** (guarded by `ZCS_HAVE_FFMPEG` / `ZCR_HAVE_FFMPEG`)
- `StreamEngine`/`ReceiverEngine` always compiled; encoder/decoder parts `#if defined(...)`
- Capture/Encoder/Decoder/Network/Renderer are independent "puzzle pieces" glued by Engines
- Public APIs are pure C (`stream_api.h`, `receiver_api.h`) — no C++ types cross the boundary
- Two shared libraries: `ZeroCopyStream.dll` (sender) and `ZeroCopyReceiver.dll` (receiver)

---

## Critical Conventions & Gotchas

### C-ABI Rules (from `stream_api.h` / `receiver_api.h`)
- All structs start with `struct_size` + `abi_version` for forward compatibility
- DLL-allocated buffers freed via `ZCS_FreeBuffer()` / `ZCR_FreeBuffer()` (uses `std::free`)
- Callbacks fire **without engine locks** — safe to call API from callbacks except `DestroyEngine`/`StopStream` / `ZCR_Stop`/`ZCR_DestroyReceiver`
- Calling convention: `__cdecl` (`ZCS_CALL` / `ZCR_CALL`)

### Encoder Behavior (M2)
- **Zero-copy**: BGRA D3D11VA frame pool + GPU `CopySubresourceRegion`
- **Backend order**: NVENC → AMF → QSV (auto); unsupported backends fail fast at `avcodec_open2`
- **No B-frames**: `max_b_frames=0`, `LOW_DELAY`, every packet emitted immediately
- **Annex-B**: In-band SPS/PPS (HEVC: VPS+SPS+PPS) on every IDR; extradata fallback
- **Profiles**:
  - `PcLossless` (`ZCS_PROFILE_LOSSLESS_PC`): NVENC `tune=lossless` + YUV444 (QP=0); AMF/QSV → QP=0 CQP 4:2:0 (no 4:4:4 input)
  - `TvCompatible` (`ZCS_PROFILE_COMPAT_420`): CBR 4:2:0, HRD buffer ~1 frame, default 60 Mbps
- **Live reconfig**: `UpdateBitrate`/`UpdateProfile` create new session → swap; old stream uninterrupted, next frame forced IDR

### Decoder Behavior (M4)
- **Backend order**: NVDEC → AMF → QSV (auto) + `swscale` software fallback
- **Zero-copy**: D3D11VA decode → GPU texture → D3D11Renderer (FlipDiscard)
- **Thread model**: Receive thread calls decoder; render thread consumes via SwapChain
- **Error resilience**: Concealment on decode errors, automatic reconfiguration on format change

### Network (M3)
- **Packet header** (24B, little-endian): `magic=0x5A435331 | frame_id | pkt_idx | total | flags | ts_us`
- **Fragmentation**: `max_payload_size ≤ 1400` (default 1400); datagram = header + chunk ≤ 1424
- **Discovery**: magic `0x5A435332`, type 1=request/2=reply, 76B, broadcast + loopback from ephemeral port
- **Receiver**: binds `0.0.0.0:47810`, replies to request source with caps/port/name

### Threading & Lock Order (StreamEngine)
```
lifecycle_mutex → encode_mutex → mutex
```
- `callbacks` immutable after ctor → no lock needed
- Callbacks invoked **outside all locks** (no deadlock if callback calls API)

### Threading (ReceiverEngine)
- Separate threads: network receive → decode → render (SwapChain)
- Lock-free queues between stages where possible

---

## Testing Quirks
- `test_encoder` requires **live Windows desktop session** (DXGI duplication)
- GPU must have display attached for capture (AMD 860M owns DISPLAY1; NVIDIA 5060 has no outputs on this machine)
- NVENC/QSV cannot use AMD capture device → fail cleanly at `OpenEncodeSessionEx`
- `ctest` runs `test_encoder --frames 10` (TvCompatible H.264 AMF)
- Python loopback test needs both terminals running simultaneously

---

## Common Tasks

### Add a new C-ABI function (Sender)
1. Declare in `include/stream_api.h` (with `ZCS_API`, `ZCS_CALL`)
2. Implement in `src/api/stream_api.cpp` (thin wrapper → `engine->core->Method()`)
3. Update `StreamEngine` if new core logic needed

### Add a new C-ABI function (Receiver)
1. Declare in `include/receiver_api.h` (with `ZCR_API`, `ZCR_CALL`)
2. Implement in `src/receiver/receiver_api.cpp` (thin wrapper → `engine->Method()`)
3. Update `ReceiverEngine` if new core logic needed

### Add encoder backend
1. Extend `HardwareEncoder::Backend` enum + `BackendName()`/`CodecName()`
2. Add `avcodec_find_encoder_by_name` logic in `HardwareEncoder.cpp::Initialize`
3. Backend-specific AVOptions in `SetupEncoderOptions()`

### Add decoder backend
1. Extend `HardwareDecoder::Backend` enum + `BackendName()`/`CodecName()`
2. Add `avcodec_find_decoder_by_name` logic in `HardwareDecoder.cpp::Initialize`
3. Backend-specific AVOptions in `SetupDecoderOptions()`

### Change packet format
- Update `PacketHeader` in `NetworkUDP.h` (keep `static_assert(sizeof==24)`)
- Update Python receiver `PACKET_HEADER = struct.Struct("<IIHHIQ")`
- Bump `ZCS_ABI_VERSION` / `ZCR_ABI_VERSION` if breaking

---

## Environment Variables
- `ZCS_FFMPEG_ROOT` — path to FFmpeg dev package (include/lib) — **required for encoder/decoder**
- `PATH` must include MinGW `bin` (`C:\mingw64\bin`) for g++/ninja

---

## References
- `stream_api.h` — authoritative Sender C-ABI spec (docs in comments)
- `receiver_api.h` — authoritative Receiver C-ABI spec (docs in comments)
- `CMakeLists.txt` — build config, conditional encoder/decoder, test setup
- `tests/test_encoder.cpp` — encoder validation patterns (NAL scan, IDR/SPS/PPS check)
- `tests/test_udp_receiver.py` — UDP receiver verification, discovery reply
- `apps/test_python.py` — sender ctypes loopback test
- `apps/view_windows.py` — Windows live viewer (tkinter + D3D11)
- `apps/view_termux.py` — Termux/Android viewer (experimental)