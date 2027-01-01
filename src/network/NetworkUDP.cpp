// ZeroCopyStream - NetworkUDP.cpp
// ---------------------------------------------------------------------------
// UDP kare parcalama/gonderme ve alici kesif modulu uygulamasi.
// ---------------------------------------------------------------------------
#include "network/NetworkUDP.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <thread>

namespace zcs::network {

// ---------------------------------------------------------------------------
// Winsock referans sayimi
// ---------------------------------------------------------------------------
namespace {

std::mutex& WinsockMutex() {
    static std::mutex mutex;
    return mutex;
}

int& WinsockRefCount() {
    static int ref_count = 0;
    return ref_count;
}

// IPv4 adresi (noktali metin veya hostname) network byte order'a cevirir.
bool ResolveIPv4(const std::string& address, uint32_t* out_ip_be, std::string* error_message) {
    if (address.empty()) {
        if (error_message != nullptr) {
            *error_message = "address is empty";
        }
        return false;
    }

    in_addr literal{};
    if (inet_pton(AF_INET, address.c_str(), &literal) == 1) {
        *out_ip_be = literal.s_addr;
        return true;
    }

    std::string wsa_error;
    if (!WinsockAcquire(&wsa_error)) {
        if (error_message != nullptr) {
            *error_message = wsa_error;
        }
        return false;
    }

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;

    addrinfo* result = nullptr;
    const int rc = getaddrinfo(address.c_str(), nullptr, &hints, &result);
    bool ok = false;
    if (rc == 0 && result != nullptr) {
        const auto* sin = reinterpret_cast<const sockaddr_in*>(result->ai_addr);
        if (sin != nullptr) {
            *out_ip_be = sin->sin_addr.s_addr;
            ok = true;
        }
        freeaddrinfo(result);
    }
    if (!ok && error_message != nullptr) {
        *error_message = "getaddrinfo failed for '" + address + "' (code " + std::to_string(rc) + ")";
    }
    WinsockRelease();
    return ok;
}

} // namespace

bool WinsockAcquire(std::string* error_message) {
    std::lock_guard<std::mutex> lock(WinsockMutex());
    if (WinsockRefCount() == 0) {
        WSADATA data{};
        const int rc = WSAStartup(MAKEWORD(2, 2), &data);
        if (rc != 0) {
            if (error_message != nullptr) {
                *error_message = "WSAStartup failed (code " + std::to_string(rc) + ")";
            }
            return false;
        }
    }
    ++WinsockRefCount();
    return true;
}

void WinsockRelease() {
    std::lock_guard<std::mutex> lock(WinsockMutex());
    if (WinsockRefCount() > 0) {
        --WinsockRefCount();
        if (WinsockRefCount() == 0) {
            WSACleanup();
        }
    }
}

// ===========================================================================
// NetworkUDP
// ===========================================================================

NetworkUDP::~NetworkUDP() {
    Shutdown();
}

bool NetworkUDP::Fail(const std::string& message, std::string* error_message) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_error_ = message;
    }
    if (error_message != nullptr) {
        *error_message = message;
    }
    return false;
}

bool NetworkUDP::Initialize(const std::string& target_address,
                            uint16_t target_port,
                            uint32_t max_payload_size,
                            std::string* error_message) {
    Shutdown();

    if (target_address.empty()) {
        return Fail("UDP target address is empty", error_message);
    }
    if (target_port == 0) {
        return Fail("UDP target port must be in range 1..65535", error_message);
    }

    uint32_t target_ip_be = 0;
    std::string resolve_error;
    if (!ResolveIPv4(target_address, &target_ip_be, &resolve_error)) {
        return Fail("Cannot resolve target '" + target_address + "': " + resolve_error, error_message);
    }

    std::string wsa_error;
    if (!WinsockAcquire(&wsa_error)) {
        return Fail(wsa_error, error_message);
    }

    const SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        const int code = WSAGetLastError();
        WinsockRelease();
        return Fail("UDP socket() failed (WSA error " + std::to_string(code) + ")", error_message);
    }

    constexpr int kSendBufferBytes = 2 * 1024 * 1024;
    int send_buffer = kSendBufferBytes;
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF,
               reinterpret_cast<const char*>(&send_buffer), sizeof(send_buffer));

    uint32_t chunk = max_payload_size;
    if (chunk == 0 || chunk > kMaxUdpPayload) {
        chunk = kMaxUdpPayload;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        socket_ = static_cast<std::uintptr_t>(sock);
        target_ip_be_ = target_ip_be;
        target_port_be_ = htons(target_port);
        target_address_ = target_address;
        target_port_ = target_port;
        max_payload_size_ = chunk;
        initialized_ = true;
        last_error_.clear();
    }
    return true;
}

void NetworkUDP::Shutdown() {
    std::uintptr_t handle = kInvalidSocket;
    bool close_socket = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (socket_ != kInvalidSocket) {
            handle = socket_;
            socket_ = kInvalidSocket;
            close_socket = true;
        }
        initialized_ = false;
    }
    if (close_socket) {
        closesocket(static_cast<SOCKET>(handle));
        WinsockRelease();
    }
}

bool NetworkUDP::IsInitialized() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return initialized_;
}

bool NetworkUDP::SetTarget(const std::string& address, uint16_t port, std::string* error_message) {
    if (address.empty()) {
        return Fail("Target address must not be empty", error_message);
    }
    if (port == 0) {
        return Fail("Target port must be in range 1..65535", error_message);
    }

    uint32_t ip_be = 0;
    std::string resolve_error;
    if (!ResolveIPv4(address, &ip_be, &resolve_error)) {
        return Fail("Cannot resolve target '" + address + "': " + resolve_error, error_message);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    target_address_ = address;
    target_port_ = port;
    target_ip_be_ = ip_be;
    target_port_be_ = htons(port);
    return true;
}

std::string NetworkUDP::TargetAddress() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return target_address_;
}

uint16_t NetworkUDP::TargetPort() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return target_port_;
}

uint32_t NetworkUDP::MaxPayloadSize() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return max_payload_size_;
}

std::string NetworkUDP::LastError() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_error_;
}

bool NetworkUDP::SendFrame(const uint8_t* data,
                           size_t size,
                           uint32_t frame_id,
                           uint64_t timestamp_us,
                           uint32_t flags,
                           SendSummary* out_summary,
                           std::string* error_message) {
    if (out_summary != nullptr) {
        *out_summary = SendSummary{};
    }
    if (data == nullptr || size == 0) {
        return Fail("SendFrame: empty frame data", error_message);
    }

    std::uintptr_t socket_handle = kInvalidSocket;
    uint32_t destination_ip_be = 0;
    uint16_t destination_port_be = 0;
    uint32_t chunk = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!initialized_ || socket_ == kInvalidSocket) {
            // Kilit serbest birakildiktan sonra Fail cagirmak icin asagida ele alinir.
            socket_handle = kInvalidSocket;
        } else {
            socket_handle = socket_;
            destination_ip_be = target_ip_be_;
            destination_port_be = target_port_be_;
            chunk = max_payload_size_;
        }
    }
    if (socket_handle == kInvalidSocket) {
        return Fail("SendFrame: UDP sender is not initialized", error_message);
    }
    if (chunk == 0 || chunk > kMaxUdpPayload) {
        chunk = kMaxUdpPayload;
    }

    const size_t total = (size + chunk - 1) / chunk;
    if (total > 0xFFFFu) {
        return Fail("SendFrame: frame is too large to fragment (" + std::to_string(total) +
                        " packets, max 65535)",
                    error_message);
    }

    sockaddr_in destination{};
    destination.sin_family = AF_INET;
    destination.sin_addr.s_addr = destination_ip_be;
    destination.sin_port = destination_port_be;

    uint8_t datagram[sizeof(PacketHeader) + kMaxUdpPayload];
    uint32_t sent_packets = 0;
    uint64_t sent_bytes = 0;
    const SOCKET sock = static_cast<SOCKET>(socket_handle);

    for (size_t i = 0; i < total; ++i) {
        const size_t offset = i * chunk;
        const size_t remaining = size - offset;
        const size_t payload = remaining < chunk ? remaining : chunk;

        PacketHeader header{};
        header.magic = kPacketMagic;
        header.frame_id = frame_id;
        header.packet_index = static_cast<uint16_t>(i);
        header.total_packets = static_cast<uint16_t>(total);
        header.flags = flags;
        header.timestamp_us = timestamp_us;

        std::memcpy(datagram, &header, sizeof(header));
        std::memcpy(datagram + sizeof(header), data + offset, payload);

        const int length = static_cast<int>(sizeof(header) + payload);
        const int sent = sendto(sock, reinterpret_cast<const char*>(datagram), length, 0,
                                reinterpret_cast<const sockaddr*>(&destination), sizeof(destination));
        if (sent == SOCKET_ERROR) {
            const int code = WSAGetLastError();
            if (out_summary != nullptr) {
                out_summary->packets = sent_packets;
                out_summary->bytes = sent_bytes;
            }
            return Fail("SendFrame: sendto failed on packet " + std::to_string(i) + "/" +
                            std::to_string(total) + " (WSA error " + std::to_string(code) + ")",
                        error_message);
        }
        ++sent_packets;
        sent_bytes += static_cast<uint64_t>(sent);

        // Wi-Fi paket patlamalarini (ozellikle IDR karelerinde) yumusatmak icin
        // her 8 pakette bir kisa pacing beklemesi uygula.
        if (total > 8 && (i + 1) < total && ((i + 1) % 8 == 0)) {
            const auto pace_until = std::chrono::steady_clock::now() + std::chrono::microseconds(150);
            while (std::chrono::steady_clock::now() < pace_until) {
                std::this_thread::yield();
            }
        }
    }

    if (out_summary != nullptr) {
        out_summary->packets = sent_packets;
        out_summary->bytes = sent_bytes;
    }
    return true;
}

// ===========================================================================
// DiscoveryService
// ===========================================================================

struct DiscoveryService::Shared {
    std::mutex mutex;
    std::map<std::string, DiscoveredPeer> peers;
    PeerCallback peer_callback;
    ErrorCallback error_callback;
    std::atomic<bool> stop_requested{false};
    uint16_t discovery_port = static_cast<uint16_t>(kDefaultDiscoveryPort);
    uint32_t interval_ms = 1000;
    std::string local_name;
};

DiscoveryService::DiscoveryService()
    : shared_(std::make_shared<Shared>()) {}

DiscoveryService::~DiscoveryService() {
    Stop();
}

bool DiscoveryService::Start(uint16_t discovery_port,
                             const std::string& local_name,
                             uint32_t interval_ms,
                             ErrorCallback on_error,
                             std::string* error_message) {
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
    if (running_) {
        return true;
    }

    if (discovery_port == 0) {
        discovery_port = static_cast<uint16_t>(kDefaultDiscoveryPort);
    }
    if (interval_ms == 0) {
        interval_ms = 1000;
    }

    std::string name = local_name;
    if (name.empty()) {
        char host[64] = {0};
        if (gethostname(host, static_cast<int>(sizeof(host) - 1)) == 0 && host[0] != '\0') {
            name = host;
        } else {
            name = "ZeroCopyStream";
        }
    }
    if (name.size() > 63) {
        name.resize(63);
    }

    std::string wsa_error;
    if (!WinsockAcquire(&wsa_error)) {
        if (error_message != nullptr) {
            *error_message = wsa_error;
        }
        return false;
    }

    const SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        const int code = WSAGetLastError();
        WinsockRelease();
        if (error_message != nullptr) {
            *error_message = "discovery socket() failed (WSA error " + std::to_string(code) + ")";
        }
        return false;
    }

    int enable = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST,
               reinterpret_cast<const char*>(&enable), sizeof(enable));

    // Non-blocking: select ile beslenen soketten bosaltma dongusu icin.
    u_long non_blocking = 1;
    ioctlsocket(sock, FIONBIO, &non_blocking);

    sockaddr_in bind_address{};
    bind_address.sin_family = AF_INET;
    bind_address.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_address.sin_port = 0; // Gecici (ephemeral) port
    if (bind(sock, reinterpret_cast<const sockaddr*>(&bind_address), sizeof(bind_address)) ==
        SOCKET_ERROR) {
        const int code = WSAGetLastError();
        closesocket(sock);
        WinsockRelease();
        if (error_message != nullptr) {
            *error_message = "discovery bind() failed (WSA error " + std::to_string(code) + ")";
        }
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        shared_->peers.clear();
        shared_->discovery_port = discovery_port;
        shared_->interval_ms = interval_ms;
        shared_->local_name = name;
        shared_->error_callback = std::move(on_error);
    }
    shared_->stop_requested.store(false, std::memory_order_release);

    try {
        thread_ = std::thread(&DiscoveryService::Loop, shared_, static_cast<std::uintptr_t>(sock));
    } catch (...) {
        closesocket(sock);
        WinsockRelease();
        if (error_message != nullptr) {
            *error_message = "failed to create discovery thread";
        }
        return false;
    }
    running_ = true;
    return true;
}

void DiscoveryService::Stop() {
    std::thread worker;
    {
        std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        if (!running_) {
            return;
        }
        shared_->stop_requested.store(true, std::memory_order_release);
        if (thread_.get_id() == std::this_thread::get_id()) {
            // Kesif thread'inin kendisinden cagrildi (ornek: peer callback):
            // join edilemez; soketi ve Winsock referansini thread kendisi
            // birakacak, namlusu kapanana kadar detach et.
            thread_.detach();
            running_ = false;
            return;
        }
        worker = std::move(thread_);
        running_ = false;
    }
    if (worker.joinable()) {
        worker.join();
    }
}

bool DiscoveryService::IsRunning() const {
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
    return running_;
}

std::vector<DiscoveredPeer> DiscoveryService::GetPeers() const {
    std::vector<DiscoveredPeer> result;
    std::lock_guard<std::mutex> lock(shared_->mutex);
    result.reserve(shared_->peers.size());
    for (const auto& entry : shared_->peers) {
        result.push_back(entry.second);
    }
    return result;
}

void DiscoveryService::SetPeerCallback(PeerCallback callback) {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    shared_->peer_callback = std::move(callback);
}

void DiscoveryService::Loop(std::shared_ptr<Shared> shared, std::uintptr_t socket_handle) {
    const SOCKET sock = static_cast<SOCKET>(socket_handle);

    uint16_t discovery_port = static_cast<uint16_t>(kDefaultDiscoveryPort);
    uint32_t interval_ms = 1000;
    std::string local_name;
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        discovery_port = shared->discovery_port;
        interval_ms = shared->interval_ms;
        local_name = shared->local_name;
    }

    DiscoveryMessage request{};
    request.magic = kDiscoveryMagic;
    request.type = kDiscoveryTypeRequest;
    request.protocol_version = kDiscoveryProtocolVersion;
    request.flags = 0;
    request.stream_port = 0;
    request.reserved = 0;
    std::snprintf(request.name, sizeof(request.name), "%s", local_name.c_str());

    std::vector<uint8_t> buffer(2048);
    using clock = std::chrono::steady_clock;
    auto next_request = clock::now();
    auto last_error_report = clock::now() - std::chrono::seconds(2);

    auto report_error = [&shared, &last_error_report](const std::string& message) {
        const auto now = clock::now();
        if (now - last_error_report < std::chrono::seconds(1)) {
            return;
        }
        last_error_report = now;
        ErrorCallback callback;
        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            callback = shared->error_callback;
        }
        if (callback) {
            callback(message);
        }
    };

    while (!shared->stop_requested.load(std::memory_order_acquire)) {
        const auto now = clock::now();
        if (now >= next_request) {
            sockaddr_in broadcast{};
            broadcast.sin_family = AF_INET;
            broadcast.sin_port = htons(discovery_port);
            broadcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);
            sendto(sock, reinterpret_cast<const char*>(&request), sizeof(request), 0,
                   reinterpret_cast<const sockaddr*>(&broadcast), sizeof(broadcast));

            // Broadcast bazi ortamlarda loopback'e donmeyebilir; ayni makinedeki
            // alicilar icin 127.0.0.1 adresine de ayrica gonder.
            sockaddr_in loopback{};
            loopback.sin_family = AF_INET;
            loopback.sin_port = htons(discovery_port);
            loopback.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            sendto(sock, reinterpret_cast<const char*>(&request), sizeof(request), 0,
                   reinterpret_cast<const sockaddr*>(&loopback), sizeof(loopback));

            next_request = now + std::chrono::milliseconds(interval_ms);
        }

        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(sock, &read_set);
        timeval timeout{};
        timeout.tv_sec = 0;
        timeout.tv_usec = 50 * 1000;
        const int ready = select(0, &read_set, nullptr, nullptr, &timeout);
        if (ready < 0) {
            if (shared->stop_requested.load(std::memory_order_acquire)) {
                break;
            }
            report_error("discovery select() failed (WSA error " +
                         std::to_string(WSAGetLastError()) + ")");
            continue;
        }
        if (ready == 0) {
            continue;
        }

        for (;;) {
            sockaddr_in from{};
            int from_length = sizeof(from);
            const int received =
                recvfrom(sock, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()),
                         0, reinterpret_cast<sockaddr*>(&from), &from_length);
            if (received == SOCKET_ERROR) {
                const int code = WSAGetLastError();
                if (code != WSAEWOULDBLOCK && code != WSAECONNRESET) {
                    report_error("discovery recvfrom() failed (WSA error " + std::to_string(code) + ")");
                }
                break;
            }
            if (received < static_cast<int>(sizeof(DiscoveryMessage))) {
                continue;
            }

            DiscoveryMessage message{};
            std::memcpy(&message, buffer.data(), sizeof(message));
            if (message.magic != kDiscoveryMagic || message.type != kDiscoveryTypeReply) {
                continue;
            }

            char address_text[INET_ADDRSTRLEN] = {0};
            if (inet_ntop(AF_INET, &from.sin_addr, address_text, sizeof(address_text)) == nullptr) {
                continue;
            }

            char peer_name[sizeof(message.name) + 1] = {0};
            std::memcpy(peer_name, message.name, sizeof(message.name));

            DiscoveredPeer peer;
            peer.name = peer_name;
            peer.address = address_text;
            peer.port = message.stream_port != 0 ? message.stream_port : ntohs(from.sin_port);
            peer.protocol_version = message.protocol_version;
            peer.capabilities = message.flags;
            if (peer.port == 0) {
                continue;
            }

            const std::string key = peer.address + ":" + std::to_string(peer.port);
            bool is_new = false;
            PeerCallback callback;
            {
                std::lock_guard<std::mutex> lock(shared->mutex);
                auto it = shared->peers.find(key);
                if (it == shared->peers.end()) {
                    shared->peers.emplace(key, peer);
                    is_new = true;
                    callback = shared->peer_callback;
                } else {
                    it->second = peer;
                }
            }
            if (is_new && callback) {
                callback(peer);
            }
        }
    }

    closesocket(sock);
    WinsockRelease();
}

} // namespace zcs::network
