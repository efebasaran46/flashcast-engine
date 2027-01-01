// ZeroCopyStream - NetworkUDP.h
// ---------------------------------------------------------------------------
// UDP uzerinden kare parcalama/gonderme ve alici kesif modulu.
//
// Paket bicimi (little-endian, 24 bayt baslik + en fazla 1400 bayt veri):
//   magic (0x5A435331) | frame_id | packet_index | total_packets | flags |
//   timestamp_us (mikrosaniye)
// Her kare parca boyutundan (max_payload_size) kucuk/esit parcalara bolunur.
//
// Kesif protokolu (UDP broadcast + loopback, 76 bayt):
//   magic (0x5A435332) | type (1=istek, 2=yanit) | protocol_version |
//   flags (ZCS_PEER_CAP_* bit maskesi) | stream_port | reserved | name[64]
// Istekler gondericinin gecici (ephemeral) portundan cikar; alicilar yaniti
// istegin kaynak adresine gonderir. Boylece ayni makinede gonderici ve alici
// ayni anda calisabilir (port cakismasi olmaz).
// ---------------------------------------------------------------------------
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace zcs::network {

constexpr uint32_t kPacketMagic = 0x5A435331u;
constexpr uint32_t kFrameFlagKeyframe = 0x0001u;
constexpr uint32_t kFrameFlagIdr = 0x0002u;
constexpr uint32_t kFrameFlagAudio = 0x0004u;
constexpr uint32_t kFrameFlagAudioAac = 0x0008u;

// MTU dostu ust sinir (baslik + veri <= 1424 bayt).
constexpr uint32_t kMaxUdpPayload = 1400u;
constexpr uint32_t kDefaultDiscoveryPort = 47810u;

#pragma pack(push, 1)
struct PacketHeader {
    uint32_t magic;
    uint32_t frame_id;
    uint16_t packet_index;
    uint16_t total_packets;
    uint32_t flags;
    uint64_t timestamp_us;
};
#pragma pack(pop)
static_assert(sizeof(PacketHeader) == 24, "PacketHeader must be exactly 24 bytes");

constexpr uint32_t kDiscoveryMagic = 0x5A435332u;
constexpr uint8_t kDiscoveryTypeRequest = 1;
constexpr uint8_t kDiscoveryTypeReply = 2;
constexpr uint8_t kDiscoveryProtocolVersion = 1;

#pragma pack(push, 1)
struct DiscoveryMessage {
    uint32_t magic;
    uint8_t type;
    uint8_t protocol_version;
    uint16_t flags;
    uint16_t stream_port;
    uint16_t reserved;
    char name[64];
};
#pragma pack(pop)
static_assert(sizeof(DiscoveryMessage) == 76, "DiscoveryMessage must be exactly 76 bytes");

// Tek bir SendFrame cagrisinin ozeti.
//   packets : gonderilen UDP datagram sayisi
//   bytes   : gonderilen toplam UDP yuku (basliklar dahil)
struct SendSummary {
    uint32_t packets = 0;
    uint64_t bytes = 0;
};

// Surec genelinde referans sayilimli Winsock baslatma. Iki modul de
// (NetworkUDP, DiscoveryService) ayni sayaci kullanir.
bool WinsockAcquire(std::string* error_message = nullptr);
void WinsockRelease();

// ---------------------------------------------------------------------------
// NetworkUDP: kare parcalayici/gonderici
//   - Initialize / Shutdown / SendFrame; SetTarget akis sirasinda da guvenli.
//   - SendFrame yalnizca gonderim thread'inden cagrilmalidir (sozlesme);
//     SetTarget baska bir thread'den cagrilabilir.
// ---------------------------------------------------------------------------
class NetworkUDP final {
public:
    NetworkUDP() = default;
    ~NetworkUDP();

    NetworkUDP(const NetworkUDP&) = delete;
    NetworkUDP& operator=(const NetworkUDP&) = delete;

    // Hedef adresini (IPv4 veya hostname) cozer, UDP soketi olusturur.
    // max_payload_size: 0 veya > 1400 ise 1400 kullanilir.
    bool Initialize(const std::string& target_address,
                    uint16_t target_port,
                    uint32_t max_payload_size,
                    std::string* error_message = nullptr);

    void Shutdown();
    bool IsInitialized() const;

    // Hedefi gunceller. Initialize oncesinde de cagrilabilir (adres saklanir,
    // sonraki Initialize cozumlemeyi tekrar yapar).
    bool SetTarget(const std::string& address,
                   uint16_t port,
                   std::string* error_message = nullptr);

    std::string TargetAddress() const;
    uint16_t TargetPort() const;

    // Kareyi parcalayip gonderir. Basarisizlikta out_summary o ana kadar
    // gonderilen parcalari raporlar.
    bool SendFrame(const uint8_t* data,
                   size_t size,
                   uint32_t frame_id,
                   uint64_t timestamp_us,
                   uint32_t flags,
                   SendSummary* out_summary = nullptr,
                   std::string* error_message = nullptr);

    uint32_t MaxPayloadSize() const;
    std::string LastError() const;

private:
    static constexpr std::uintptr_t kInvalidSocket = ~std::uintptr_t{0};

    bool Fail(const std::string& message, std::string* error_message);

    mutable std::mutex mutex_;
    std::uintptr_t socket_ = kInvalidSocket;
    uint32_t target_ip_be_ = 0;      // network byte order
    uint16_t target_port_be_ = 0;    // network byte order
    std::string target_address_;
    uint16_t target_port_ = 0;
    uint32_t max_payload_size_ = kMaxUdpPayload;
    bool initialized_ = false;
    std::string last_error_;
};

// ---------------------------------------------------------------------------
// Kesif ile bulunan alici cihaz.
// ---------------------------------------------------------------------------
struct DiscoveredPeer {
    std::string name;
    std::string address;            // IPv4 metin karsiligi
    uint16_t port = 0;
    uint8_t protocol_version = 0;
    uint16_t capabilities = 0;      // ZCS_PEER_CAP_* bit maskesi
};

// ---------------------------------------------------------------------------
// DiscoveryService: periyodik broadcast/loopback kesif istekleri gonderir,
// gelen yanitlari toplar. Callback'ler kesif thread'inden, kilit TUTULMADAN
// cagrilir; callback icinden Stop() cagrilabilir (thread kendini ayirir).
// ---------------------------------------------------------------------------
class DiscoveryService final {
public:
    using PeerCallback = std::function<void(const DiscoveredPeer&)>;
    using ErrorCallback = std::function<void(const std::string&)>;

    DiscoveryService();
    ~DiscoveryService();

    DiscoveryService(const DiscoveryService&) = delete;
    DiscoveryService& operator=(const DiscoveryService&) = delete;

    // Zaten calisiyorsa true doner (idempotent).
    // local_name bos ise makine adi (gethostname) kullanilir.
    bool Start(uint16_t discovery_port,
               const std::string& local_name,
               uint32_t interval_ms,
               ErrorCallback on_error = {},
               std::string* error_message = nullptr);

    // Calismiyorsa guvenli. Kesif thread'inin kendisinden cagrilirsa thread
    // detach edilir ve en kisa surede kendi kendine cikar.
    void Stop();

    bool IsRunning() const;
    std::vector<DiscoveredPeer> GetPeers() const;
    void SetPeerCallback(PeerCallback callback);

private:
    struct Shared;

    static void Loop(std::shared_ptr<Shared> shared, std::uintptr_t socket_handle);

    std::shared_ptr<Shared> shared_;
    std::thread thread_;
    mutable std::mutex lifecycle_mutex_;
    bool running_ = false;
};

} // namespace zcs::network
