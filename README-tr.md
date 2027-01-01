# ZeroCopyStream

**Ultra düşük gecikmeli Windows ekran yayını motoru** — masaüstünü DXGI Desktop Duplication ile yakalar, D3D11VA donanım hızlandırma ile (NVENC / AMF / QSV) kodlar ve yerleşik keşif (discovery) ile UDP üzerinden akış yapar. Herkese açık arayüz saf bir C-ABI'dir (`stream_api.h`, `receiver_api.h`); C/C++, C#, Python, Go, Rust, Unity vb. dillerden çağrılabilir.

## Mimari

```
Gönderici (ZeroCopyStream.dll)          Alıcı (ZeroCopyReceiver.dll)
┌─────────────────────────────┐      ┌─────────────────────────────┐
│  CaptureDXGI (DXGI Dup)     │      │  NetworkUDP (UDP alıcı)     │
│   └─ sıfır-kopyalı BGRA     │      │   └─ parçalama/birleştirme  │
│                             │      │                             │
│  HardwareEncoder (FFmpeg)   │ ───▶ │  HardwareDecoder (FFmpeg)   │
│   ├─ NVENC (NVIDIA)         │      │   ├─ D3D11VA (NVDEC/AMF/QSV)│
│   ├─ AMF (AMD)              │      │   ├─ DXVA2 (yedek)          │
│   └─ QSV (Intel)            │      │   └─ swscale yedek          │
│                             │      │                             │
│  StreamEngine (orkestratör) │      │  D3D11Renderer (SwapChain)  │
│  NetworkUDP (gönder+keşif)  │      │   └─ FlipDiscard / HWND     │
│  AudioCaptureWASAPI (ops)   │      │  AudioPlayerWASAPI (ops)    │
└─────────────────────────────┘      └─────────────────────────────┘
```

### Temel Özellikler

| Özellik | Değer |
|---------|-------|
| Platform | Sadece Windows 10/11 (DXGI + D3D11) |
| Yakalama | DXGI Desktop Duplication (GPU-sıfır-kopyalı) |
| Kodlayıcı | FFmpeg D3D11VA — NVENC → AMF → QSV sırasıyla |
| Çözücü | FFmpeg D3D11VA → DXVA2 → swscale yedek |
| Taşıma | UDP, 24 bayt başlık, ≤1400 bayt yük (MTU-dostu) |
| Keşif | Broadcast + loopback (magic `0x5A435332`) |
| API | Saf C-ABI, `__cdecl`, ABI sürüm 1 |
| Profiller | `Lossless_PC` (YUV 4:4:4, QP=0) / `Compat_420` (4:2:0 CBR) |
| Kodlar | H.264 / HEVC (otomatik uzlaşı) |
| Ses | WASAPI loopback yakalama + Opus (FFmpeg/libopus) — opsiyonel |
| Gecikme | LAN üzerinde ~1–2 kare uçtan uca |

---

## Ön Koşullar

- **Windows 10/11** (DXGI Desktop Duplication WDDM 2.0+ gerektirir)
- **MinGW-w64** (g++ 16.1+), **CMake 3.24+**, **Ninja**
- **FFmpeg geliştirme paketi** (kodlayıcı/çözücü için):
  - FFmpeg 9.1 ile test edildi (`n9.1-latest-win64-gpl-shared`)
  - `ZCS_FFMPEG_ROOT` ortam değişkenini `include/` ve `lib/` içeren klasöre ayarlayın
  - Çalışma zamanı DLL'leri derlenen DLL'lerin yanına otomatik kopyalanır
  - **Ses** için FFmpeg yapısında `libopus` gerekir

---

## Derleme (Release)

```powershell
# 1. MinGW yolunun PATH'te olduğundan emin olun
$env:PATH = "C:\mingw64\bin;$env:PATH"

# 2. Yapılandırın (ZCS_FFMPEG_ROOT'u kendi FFmpeg dev paketinize göre ayarlayın)
cmake -S . -B build -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_CXX_COMPILER=C:/mingw64/bin/g++.exe `
  -DZCS_FFMPEG_ROOT="C:/path/to/ffmpeg-dev"

# 3. Derleyin
cmake --build build
```

### Derleme Seçenekleri

| Seçenek | Varsayılan | Açıklama |
|---------|------------|----------|
| `ZCS_ENABLE_ENCODER` | `ON` | FFmpeg tabanlı kodlayıcı modülünü bağlar |
| `ZCS_WARNINGS_AS_ERRORS` | `OFF` | Uyarıları hata olarak ele alır |

- **FFmpeg olmadan**: `-DZCS_ENABLE_ENCODER=OFF` geçin — çekirdek + yakalama + ağ yine derlenir; kodlayıcı/çözücü modülleri devre dışı kalır.
- Çıktı: `build/ZeroCopyStream.dll` ve `build/ZeroCopyReceiver.dll` (+ yanlarına kopyalanan FFmpeg çalışma zamanı DLL'leri).

---

## Testleri Çalıştırma

### Kodlayıcı Duman Testi (canlı Windows masaüstü oturumu + ekrana bağlı GPU gerektirir)

```powershell
cd build
ctest --output-on-failure
# veya doğrudan:
./test_encoder.exe --frames 10
```

- Test hedefi sadece FFmpeg bulunduğunda derlenir
- Argümanlar: `--frames N --fps N --kbps N --gop N --profile tv|lossless|both --codec h264|hevc --backend auto|nvenc|amf|qsv`

### Python Geri Döngü Testi (tam uçtan uca)

**Terminal 1 — Alıcı** (paketleri doğrular, kareleri birleştirir, keşif yanıtı verir):
```powershell
python tests/test_udp_receiver.py --port 47810 --duration 15
```

**Terminal 2 — Gönderici** (ctypes, 127.0.0.1'e akış yapar):
```powershell
python apps/test_python.py --dll build/ZeroCopyStream.dll --seconds 6 --discover
```

### Windows Canlı İzleyici (tkinter + D3D11 SwapChain)

```powershell
python apps/view_windows.py --dll build/ZeroCopyReceiver.dll --port 47810
```

### Android Alıcı (apps/android-receiver)
`SurfaceView` + MediaCodec / D3D11 ara birimi ile Gradle projesi (deneysel).

---

## C-ABI Hızlı Başlangıç (Gönderici)

```c
#include "stream_api.h"

int main() {
    zcs_config_t cfg = {0};
    ZCS_InitDefaultConfig(&cfg);
    cfg.target_address = "192.168.1.50";
    cfg.target_port    = 47810;
    cfg.profile        = ZCS_PROFILE_COMPAT_420; // Android TV / mobil
    cfg.codec          = ZCS_CODEC_HEVC;
    cfg.encoder        = ZCS_ENCODER_AUTO;       // NVENC → AMF → QSV
    cfg.fps            = 60;
    cfg.bitrate_kbps   = 60000;                  // 60 Mbps
    cfg.enable_discovery = 1;
    cfg.enable_audio   = 1;                      // opsiyonel WASAPI + Opus

    zcs_callbacks_t cb = {0};
    cb.struct_size = sizeof(cb);
    cb.on_log      = [](zcs_log_level_t lvl, const char* msg, void*) { /* ... */ };
    cb.on_error    = [](zcs_result_t code, const char* msg, void*) { /* ... */ };
    cb.on_state_changed = [](zcs_state_t old_s, zcs_state_t new_s, void*) { /* ... */ };
    cb.on_peer_discovered = [](const zcs_peer_info_t* p, void*) { /* ... */ };
    cb.on_stats    = [](const zcs_stats_t* s, void*) { /* periyodik istatistik */ };

    zcs_engine_t engine = NULL;
    if (ZCS_InitEngine(&cfg, &cb, &engine) != ZCS_OK) return 1;

    if (ZCS_StartStream(engine) != ZCS_OK) {
        char err[256]; ZCS_GetLastError(engine, err, sizeof(err));
        // hata işleme
    }

    // ... akış ...

    ZCS_StopStream(engine);
    ZCS_DestroyEngine(engine);
    return 0;
}
```

### Önemli ABI Kuralları

- Tüm struct'lar `struct_size` + `abi_version` ile başlar (ileri uyumluluk için)
- DLL tarafından ayrılan tamponlar `ZCS_FreeBuffer()` ile serbest bırakılmalıdır
- Callback'ler **motor kilitleri olmadan** tetiklenir — `DestroyEngine`/`StopStream` hariç callback içinden güvenle API çağrılabilir
- Çağrı kuralı: `__cdecl` (`ZCS_CALL`)

---

## C-ABI Fonksiyonları (Gönderici — `stream_api.h`)

| Fonksiyon | Amaç |
|-----------|------|
| `ZCS_GetApiVersion` / `ZCS_GetVersionString` | ABI sürümü & sürüm metni |
| `ZCS_InitDefaultConfig` | Yapılandırmayı güvenli varsayılanlarla doldurur |
| `ZCS_EnumerateMonitors` | Masaüstü monitörlerini listeler (iki aşamalı) |
| `ZCS_InitEngine` / `ZCS_DestroyEngine` | Motor oluşturma/yok etme |
| `ZCS_StartStream` / `ZCS_StopStream` | Yakala→kodla→gönder başlat/durdur |
| `ZCS_SetProfile` | Canlı profil değiştirme (encoder oturumu yeniden oluşturur) |
| `ZCS_SetTarget` | Hedef adres/portu canlı güncelleme |
| `ZCS_RequestKeyFrame` | Sonraki kareyi IDR yapmaya zorla |
| `ZCS_GetStats` | Sayaçlar ve oranlar anlık görüntüsü |
| `ZCS_GetLastError` | Son hata mesajı |
| `ZCS_StartDiscovery` / `ZCS_StopDiscovery` | UDP keşfini etkinleştir/devre dışı bırak |
| `ZCS_GetDiscoveredPeers` | Keşfedilen peer'leri al (DLL-tahsisli) |
| `ZCS_FreeBuffer` | DLL-tahsisli tamponları serbest bırak |
| `ZCS_GetAudioStats` | Ses yakalama istatistikleri |

---

## C-ABI Hızlı Başlangıç (Alıcı)

### Basit Tek Satır (tek global örnek)

```c
#include "receiver_api.h"

int main() {
    HWND hwnd = /* pencere tutamacınız */;
    ZCR_StartReceiver(hwnd, 47810);  // UDP :47810 portunda dinlemeye başlar
    // ... mesaj döngüsü ...
    ZCR_StopReceiver();
    return 0;
}
```

### Çoklu Örnek (tutamak tabanlı)

```c
zcr_config_t cfg = {0};
ZCR_InitDefaultConfig(&cfg);
cfg.hwnd = hwnd;
cfg.port = 47810;
cfg.codec = ZCR_CODEC_AUTO;
cfg.vsync = 0;              // 0 = V-Sync kapalı (en düşük gecikme)
cfg.enable_discovery = 1;   // gönderici keşfine yanıt ver
cfg.enable_audio = 1;       // opsiyonel Opus çalma
strcpy(cfg.name, "SalonTV");

zcr_receiver_t recv = NULL;
ZCR_CreateReceiver(&cfg, &recv);
ZCR_Start(recv);
// ...
ZCR_Stop(recv);
ZCR_DestroyReceiver(recv);
```

### C-ABI Fonksiyonları (Alıcı — `receiver_api.h`)

| Fonksiyon | Amaç |
|-----------|------|
| `ZCR_GetApiVersion` / `ZCR_GetVersionString` | ABI sürümü & sürüm metni |
| `ZCR_InitDefaultConfig` | Yapılandırmayı güvenli varsayılanlarla doldurur |
| `ZCR_StartReceiver` / `ZCR_StopReceiver` | Basit global örnek API |
| `ZCR_CreateReceiver` / `ZCR_DestroyReceiver` | Çoklu örnek tutamak API |
| `ZCR_Start` / `ZCR_Stop` | Yapılandırılmış örneği başlat/durdur |
| `ZCR_GetStats` | Sayaçlar ve oranlar anlık görüntüsü |
| `ZCR_GetLastError` | Son hata mesajı |
| `ZCR_GetReceiverStats` / `ZCR_GetReceiverLastError` | Global örnek varyantları |
| `ZCR_GetAudioStats` | Ses çalma istatistikleri |

---

## Ağ Protokolü

### Paket Başlığı (24 bayt, little-endian)
```
uint32_t magic;       // 0x5A435331 ('ZCS1')
uint32_t frame_id;    // monoton artan
uint16_t pkt_idx;     // 0 .. total-1
uint16_t total;       // kare başına parça sayısı
uint32_t flags;       // bit 0 = anahtar kare, bit 1 = IDR, bit 2 = ses, bit 3 = AAC
uint64_t ts_us;       // yakalama zaman damgası (mikrosaniye, motor başlangıcından itibaren)
```

### Keşif (76 bayt, magic `0x5A435332` / `0x5A435333`)
- **İstek**: type=1, gönderici portu, protokol sürümü, isim, yetenekler
- **Yanıt**: type=2, alıcı portu, protokol sürümü, isim, yetenekler
- `255.255.255.255:47810` broadcast + `127.0.0.1:47810` loopback adreslerine gönderilir
- Gönderici ve alıcı aynı makinede port çakışması olmadan çalışabilir (ephemeral port)

### Alıcı Birleştirme Mantığı
- `frame_id` bazında parçalar `map<uint32_t, PendingFrame>` ile toplanır
- Son parça hariç tüm parçalar eşit boyutta olmalı; son parça ≤ chunk boyutu
- Kare zaman aşımı: 200 ms → eksik kare atılır, sonraki IDR beklenir
- Kare sırası bozulması (gap) tespiti → sonraki IDR beklenir
- İlk kare IDR (anahtar kare) olmalıdır

---

## Kodlayıcı Profilleri

| Profil | Kullanım Alanı | Kroma | Bit Hızı Kontrolü | Önemli Ayarlar |
|--------|---------------|-------|-------------------|----------------|
| `ZCS_PROFILE_LOSSLESS_PC` | PC → PC (kayıpsız) | YUV 4:4:4 | CQP, QP=0 | `tune=lossless`, `LOW_DELAY`, B-kare yok, sadece NVENC gerçek 4:4:4 |
| `ZCS_PROFILE_COMPAT_420` | Android TV / Mobil | YUV 4:2:0 | CBR, HRD ~1 kare | `max_b_frames=0`, `LOW_DELAY`, varsayılan 60 Mbps |

- **AMF/QSV Kayıpsız**: QP=0 CQP 4:2:0'a düşer (4:4:4 girişi yok); `EncoderInfo.notes` içinde bildirilir
- **Canlı yeniden yapılandırma**: `ZCS_SetProfile` / `ZCS_SetTarget` / bit hızı değişiklikleri yeni bir encoder oturumu oluşturur ve bir sonraki kare sınırında takas eder (sonraki kare IDR zorlanır)
- **Başlangıç**: İlk 2 saniye boyunca her 500 ms'de bir IDR zorlar (4 IDR) — anında senkronizasyon için

---

## Çözücü Arka Uçları ve Render Yolları

| Arka Uç | Çıktı | Yol |
|---------|-------|-----|
| D3D11VA (NVDEC/AMF/QSV) | GPU NV12 texture array | Sıfır-kopyalı → `RenderTexture` (FlipDiscard) |
| DXVA2 | GPU yüzeyi | `av_hwframe_transfer_data` → `RenderTexture` |
| Yazılım (swscale) | CPU NV12 / BGRA | `RenderNV12Cpu` / `RenderBgraCpu` |

- Codec Annex-B NAL başlıklarından (SPS/PPS/VPS) otomatik tespit
- IDR tespiti paket içinde (H.264 tip 5, HEVC 19/20)
- Codec değişiminde çözücü otomatik yeniden başlatılır

---

## İş Parçacığı ve Kilit Sıralaması

### StreamEngine (Gönderici)
```
lifecycle_mutex → encode_mutex → mutex
```
- `callbacks` yapıcıdan sonra immutable — çağırma için kilit gerekmez
- Callback'ler **tüm kilitlerin dışında** çağrılır (callback API'ye geri çağrılırsa kilitlenme olmaz)
- Akış thread'i `THREAD_PRIORITY_TIME_CRITICAL` önceliğinde çalışır

### ReceiverEngine
- Ayrı thread'ler: ağ alım → çözme → render (SwapChain)
- Mümkün olduğunda kilitsiz; istatistikler `state_mutex_` ile korunur

---

## Ses (Opsiyonel, `ZCS_HAVE_AUDIO` / `ZCR_HAVE_AUDIO`)

| Taraf | Uygulama | Kodlar | Taşıma |
|-------|----------|--------|--------|
| Gönderici | `AudioCaptureWASAPI` (loopback) | Opus (FFmpeg/libopus) | `kFrameFlagAudio` bayraklı UDP paketleri |
| Alıcı | `AudioPlayerWASAPI` | Opus / AAC | Zaman damgalı kuyruk, ayrı thread |

- `config.enable_audio = 1` ile etkinleştirilir
- İstatistikler `ZCS_GetAudioStats` / `ZCR_GetAudioStats` ile

---

## Lisans

MIT Lisansı — bkz. [LICENSE](LICENSE).

---

## Proje Düzeni

```
include/
  stream_api.h          # Gönderici C-ABI (17 export)
  receiver_api.h        # Alıcı C-ABI (12 export)
src/
  api/stream_api.cpp    # C-ABI sarmalayıcı → StreamEngine
  core/StreamEngine.{h,cpp}  # Yakalama→kodla→gönder orkestrasyonu, durum makinesi, istatistik, keşif
  capture/CaptureDXGI.{h,cpp}  # DXGI Desktop Duplication
  encoder/HardwareEncoder.{h,cpp}  # FFmpeg D3D11VA kodla
  audio/AudioCaptureWASAPI.{h,cpp} # WASAPI loopback + Opus
  network/NetworkUDP.{h,cpp}  # UDP parçalama + keşif
  receiver/
    receiver_api.cpp    # Alıcı C-ABI sarmalayıcı
    ReceiverEngine.{h,cpp}
    HardwareDecoder.{h,cpp}
    D3D11Renderer.{h,cpp}
    AudioPlayerWASAPI.{h,cpp}
tests/
  test_encoder.cpp      # Kodlayıcı duman testi (ctest)
  test_udp_receiver.py  # UDP alıcı doğrulama
apps/
  test_python.py        # Gönderici ctypes geri döngü testi
  view_windows.py       # Windows tkinter + D3D11 canlı izleyici
  view_termux.py        # Termux/Android izleyici (deneysel)
  android-receiver/     # Gradle Android uygulaması
```