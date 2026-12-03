// nn::ldn (Local Wireless) over UDP LAN Broadcast / Direct Peer (NX_LDN_PORT, NX_LDN_PEER, NX_LDN_IP).
// Enables Switch Local Wireless multiplayer between PCs on the same LAN or virtual LAN (Radmin VPN / ZeroTier / Hamachi).
// Gameplay sockets continue over nn::socket (hle_net.cpp) using the real LAN IPv4 addresses exchanged here.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using SockFd = SOCKET;
constexpr SockFd kInvalidSock = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using SockFd = int;
constexpr SockFd kInvalidSock = -1;
#endif

#include <nx/runtime.h>
#include "lobby_client.h"

namespace nx {

namespace {

constexpr uint16_t kDefaultLdnPort = 49152;
constexpr uint32_t kPacketMagic = 0x4E444C53u;  // "SLDN"

enum class LdnState : uint32_t {
    None = 0,
    Initialized = 1,
    AccessPoint = 2,
    AccessPointCreated = 3,
    Station = 4,
    StationConnected = 5,
    Error = 6,
};

enum class PacketType : uint8_t {
    ScanReq = 1,
    ScanResp = 2,
    JoinReq = 3,
    JoinAck = 4,
    Leave = 5,
};

#pragma pack(push, 1)
struct LdnNodeInfo {
    uint32_t ipv4_address;  // big-endian (network byte order) as nn::ldn::Ipv4Address
    uint8_t mac_address[6];
    int8_t node_id;
    uint8_t is_connected;
    char user_name[33];
    uint8_t reserved1;
    int16_t local_comm_version;
    uint8_t reserved2[16];
};
static_assert(sizeof(LdnNodeInfo) == 0x40);

struct LdnNetworkInfo {
    // NetworkId (0x20)
    uint64_t local_comm_id;
    uint8_t reserved_id1[2];
    uint16_t scene_id;
    uint8_t reserved_id2[4];
    uint8_t session_id[16];
    // CommonNetworkInfo (0x40)
    uint8_t bssid[6];
    uint8_t ssid_len;
    char ssid[33];
    int16_t channel;
    int8_t link_level;
    uint8_t network_type;
    uint8_t reserved_common[20];
    // LdnNetworkInfo (0x420)
    uint8_t security_param[32];
    uint16_t security_mode;
    uint8_t accept_policy;
    uint8_t version;
    uint8_t reserved_ldn1[2];
    uint8_t node_count_max;
    uint8_t node_count;
    LdnNodeInfo nodes[8];
    uint8_t reserved_ldn2[2];
    uint16_t advertise_data_size;
    uint8_t advertise_data[384];
    uint8_t reserved_ldn3[108];
    uint64_t challenge;
};
static_assert(sizeof(LdnNetworkInfo) == 0x480);

struct LdnPacket {
    uint32_t magic;
    uint8_t type;
    uint8_t node_id;
    uint16_t reserved;
    char user_name[33];
    uint8_t pad[3];
    LdnNetworkInfo net;
};
#pragma pack(pop)

void close_sock(SockFd s) {
    if (s == kInvalidSock) return;
#if defined(_WIN32)
    closesocket(s);
#else
    ::close(s);
#endif
}

uint16_t ldn_port() {
    if (const char* e = std::getenv("NX_LDN_PORT"); e && *e) {
        int p = std::atoi(e);
        if (p > 1024 && p < 65535) return uint16_t(p);
    }
    return kDefaultLdnPort;
}

void ensure_wsa() {
#if defined(_WIN32)
    static bool done = false;
    if (!done) {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        done = true;
    }
#endif
}

// Discover our primary LAN IPv4 address (network byte order) without sending any external traffic.
uint32_t detect_local_ipv4() {
    ensure_wsa();
    if (const char* e = std::getenv("NX_LDN_IP"); e && *e) {
        in_addr a{};
        if (inet_pton(AF_INET, e, &a) == 1) return a.s_addr;
    }
    SockFd s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s != kInvalidSock) {
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(53);
        inet_pton(AF_INET, "8.8.8.8", &dst.sin_addr);
        if (::connect(s, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) == 0) {
            sockaddr_in local{};
            socklen_t len = sizeof(local);
            if (::getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0 && local.sin_addr.s_addr != 0) {
                close_sock(s);
                return local.sin_addr.s_addr;
            }
        }
        close_sock(s);
    }
    in_addr lo{};
    inet_pton(AF_INET, "127.0.0.1", &lo);
    return lo.s_addr;
}

void make_mac_from_ip(uint32_t ip_be, uint8_t mac[6]) {
    mac[0] = 0x02;
    mac[1] = 0x4E;
    std::memcpy(mac + 2, &ip_be, 4);
}

struct LdnContext {
    std::mutex mu;
    LdnState state = LdnState::None;
    LdnNetworkInfo net{};
    uint8_t node_changes[8]{};
    uint32_t local_ip = 0;
    uint32_t host_ip = 0;
    int local_node_id = 0;
    SockFd ap_sock = kInvalidSock;
    std::atomic<bool> ap_running{false};
    std::thread ap_thread;

    void stop_ap_thread() {
        ap_running.store(false);
        if (ap_sock != kInvalidSock) {
            close_sock(ap_sock);
            ap_sock = kInvalidSock;
        }
        if (ap_thread.joinable()) ap_thread.join();
    }
};

LdnContext g_ldn;

void ap_worker() {
    LdnPacket pkt{};
    auto handle_pkt = [&](const LdnPacket& in_pkt, uint32_t peer_ip, bool via_lobby, uint8_t lobby_src_slot,
                          const sockaddr_in& from, socklen_t from_len) {
        std::lock_guard lk(g_ldn.mu);
        if (g_ldn.state != LdnState::AccessPointCreated) return;
        auto send_reply = [&](const LdnPacket& reply) {
            if (via_lobby) {
                lobby::send_ldn(lobby_src_slot, &reply, sizeof(reply));
            } else {
                ::sendto(g_ldn.ap_sock, reinterpret_cast<const char*>(&reply), sizeof(reply), 0,
                         reinterpret_cast<const sockaddr*>(&from), from_len);
            }
        };
        if (in_pkt.type == uint8_t(PacketType::ScanReq)) {
            LdnPacket resp{};
            resp.magic = kPacketMagic;
            resp.type = uint8_t(PacketType::ScanResp);
            resp.net = g_ldn.net;
            send_reply(resp);
        } else if (in_pkt.type == uint8_t(PacketType::JoinReq)) {
            int slot = -1;
            for (int i = 1; i < int(g_ldn.net.node_count_max) && i < 8; ++i) {
                if (g_ldn.net.nodes[i].is_connected && g_ldn.net.nodes[i].ipv4_address == peer_ip) {
                    slot = i;
                    break;
                }
                if (!g_ldn.net.nodes[i].is_connected && slot < 0) slot = i;
            }
            if (slot > 0) {
                LdnNodeInfo& node = g_ldn.net.nodes[slot];
                const bool was = node.is_connected != 0;
                std::memset(&node, 0, sizeof(node));
                node.ipv4_address = peer_ip;
                make_mac_from_ip(peer_ip, node.mac_address);
                node.node_id = int8_t(slot);
                node.is_connected = 1;
                std::strncpy(node.user_name, in_pkt.user_name, 32);
                node.local_comm_version = g_ldn.net.nodes[0].local_comm_version;
                if (!was) {
                    g_ldn.net.node_count++;
                    g_ldn.node_changes[slot] = 1;  // Connect
                }
                LdnPacket ack{};
                ack.magic = kPacketMagic;
                ack.type = uint8_t(PacketType::JoinAck);
                ack.node_id = uint8_t(slot);
                ack.net = g_ldn.net;
                send_reply(ack);
                char ipbuf[32]{};
                in_addr ia{};
                ia.s_addr = peer_ip;
                inet_ntop(AF_INET, &ia, ipbuf, sizeof(ipbuf));
                log("ldn: %s player '%s' (%s) joined slot %d", via_lobby ? "Lobby" : "LAN", node.user_name, ipbuf, slot);
            }
        } else if (in_pkt.type == uint8_t(PacketType::Leave)) {
            for (int i = 1; i < 8; ++i) {
                if (g_ldn.net.nodes[i].is_connected && g_ldn.net.nodes[i].ipv4_address == peer_ip) {
                    g_ldn.net.nodes[i].is_connected = 0;
                    if (g_ldn.net.node_count > 1) g_ldn.net.node_count--;
                    g_ldn.node_changes[i] = 2;  // Disconnect
                    log("ldn: %s player slot %d disconnected", via_lobby ? "Lobby" : "LAN", i);
                    break;
                }
            }
        }
    };

    while (g_ldn.ap_running.load()) {
        // Drain any LDN packets arriving via Online Lobby Relay first.
        if (lobby::active()) {
            uint8_t src_slot = 0;
            std::vector<uint8_t> ldata;
            while (lobby::pop_ldn(src_slot, ldata, 0)) {
                if (ldata.size() >= sizeof(LdnPacket)) {
                    LdnPacket lp{};
                    std::memcpy(&lp, ldata.data(), sizeof(lp));
                    if (lp.magic == kPacketMagic) {
                        sockaddr_in dummy{};
                        handle_pkt(lp, lobby::slot_to_virtual_ip_be(src_slot), true, src_slot, dummy, sizeof(dummy));
                    }
                }
            }
        }
        sockaddr_in from{};
        socklen_t from_len = sizeof(from);
        const int n = ::recvfrom(g_ldn.ap_sock, reinterpret_cast<char*>(&pkt), sizeof(pkt), 0,
                                 reinterpret_cast<sockaddr*>(&from), &from_len);
        if (n < 8 || pkt.magic != kPacketMagic) continue;
        handle_pkt(pkt, from.sin_addr.s_addr, false, 0, from, from_len);
    }
}

void ldn_initialize(CPU& c) {
    ensure_wsa();
    std::lock_guard lk(g_ldn.mu);
    if (lobby::active()) {
        g_ldn.local_ip = lobby::status().virtual_ip_be;
    } else {
        g_ldn.local_ip = detect_local_ipv4();
    }
    g_ldn.state = LdnState::Initialized;
    char ipbuf[32]{};
    in_addr a{};
    a.s_addr = g_ldn.local_ip;
    inet_ntop(AF_INET, &a, ipbuf, sizeof(ipbuf));
    log("ldn: initialized UDP LAN transport (local IP %s, port %u)", ipbuf, unsigned(ldn_port()));
    c.x[0] = 0;
}

void ldn_finalize(CPU& c) {
    g_ldn.stop_ap_thread();
    std::lock_guard lk(g_ldn.mu);
    g_ldn.state = LdnState::None;
    c.x[0] = 0;
}

void ldn_get_state(CPU& c) {
    std::lock_guard lk(g_ldn.mu);
    c.x[0] = uint32_t(g_ldn.state);
}

void ldn_open_ap(CPU& c) {
    std::lock_guard lk(g_ldn.mu);
    g_ldn.state = LdnState::AccessPoint;
    c.x[0] = 0;
}

void ldn_close_ap(CPU& c) {
    g_ldn.stop_ap_thread();
    std::lock_guard lk(g_ldn.mu);
    g_ldn.state = LdnState::Initialized;
    c.x[0] = 0;
}

void ldn_create_network(CPU& c) {
    // CreateNetwork(const NetworkConfig& cfg, const SecurityConfig& sec, const UserConfig& user)
    g_ldn.stop_ap_thread();
    ensure_wsa();
    std::lock_guard lk(g_ldn.mu);
    std::memset(&g_ldn.net, 0, sizeof(g_ldn.net));
    std::memset(g_ldn.node_changes, 0, sizeof(g_ldn.node_changes));
    if (c.x[0]) {
        g_ldn.net.local_comm_id = ld<uint64_t>(c.x[0]);
        g_ldn.net.scene_id = ld<uint16_t>(c.x[0] + 10);
        g_ldn.net.channel = ld<int16_t>(c.x[0] + 16);
        g_ldn.net.node_count_max = ld<uint8_t>(c.x[0] + 18);
        if (g_ldn.net.node_count_max == 0 || g_ldn.net.node_count_max > 8) g_ldn.net.node_count_max = 4;
    } else {
        g_ldn.net.node_count_max = 4;
    }
    if (c.x[1]) g_ldn.net.security_mode = ld<uint16_t>(c.x[1]);
    if (lobby::active()) {
        g_ldn.local_ip = lobby::status().virtual_ip_be;
    } else {
        g_ldn.local_ip = detect_local_ipv4();
    }
    make_mac_from_ip(g_ldn.local_ip, g_ldn.net.bssid);
    std::snprintf(g_ldn.net.ssid, sizeof(g_ldn.net.ssid), "SuperstarsLAN");
    g_ldn.net.ssid_len = uint8_t(std::strlen(g_ldn.net.ssid));
    g_ldn.net.link_level = 3;
    g_ldn.net.network_type = 2;  // LDN
    g_ldn.net.node_count = 1;
    LdnNodeInfo& host = g_ldn.net.nodes[0];
    host.ipv4_address = g_ldn.local_ip;
    make_mac_from_ip(g_ldn.local_ip, host.mac_address);
    host.node_id = 0;
    host.is_connected = 1;
    if (c.x[2]) {
        for (int i = 0; i < 32; ++i) {
            char ch = static_cast<char>(ld<uint8_t>(c.x[2] + i));
            host.user_name[i] = ch;
            if (!ch) break;
        }
    } else {
        std::strncpy(host.user_name, "Host", 32);
    }
    host.local_comm_version = c.x[0] ? ld<int16_t>(c.x[0] + 20) : 1;

    SockFd s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s != kInvalidSock) {
        int yes = 1;
        ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
        ::setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
#if defined(_WIN32)
        DWORD tv = 200;
        ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
        timeval tv{0, 200000};
        ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
        sockaddr_in bind_addr{};
        bind_addr.sin_family = AF_INET;
        bind_addr.sin_addr.s_addr = INADDR_ANY;
        bind_addr.sin_port = htons(ldn_port());
        if (::bind(s, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) == 0) {
            g_ldn.ap_sock = s;
            g_ldn.ap_running.store(true);
            g_ldn.ap_thread = std::thread(ap_worker);
            g_ldn.state = LdnState::AccessPointCreated;
            log("ldn: created LAN room '%s' (max %u players) on UDP port %u",
                host.user_name, unsigned(g_ldn.net.node_count_max), unsigned(ldn_port()));
            c.x[0] = 0;
            return;
        }
        close_sock(s);
    }
    log("ldn: failed to bind UDP port %u for LAN room", unsigned(ldn_port()));
    c.x[0] = (32u << 9) | 203u;
}

void ldn_destroy_network(CPU& c) {
    g_ldn.stop_ap_thread();
    std::lock_guard lk(g_ldn.mu);
    g_ldn.state = LdnState::AccessPoint;
    c.x[0] = 0;
}

void ldn_set_advertise_data(CPU& c) {
    // SetAdvertiseData(const void* data, size_t size)
    std::lock_guard lk(g_ldn.mu);
    const size_t n = std::min<size_t>(c.x[1], sizeof(g_ldn.net.advertise_data));
    g_ldn.net.advertise_data_size = uint16_t(n);
    if (c.x[0] && n) {
        for (size_t i = 0; i < n; ++i) g_ldn.net.advertise_data[i] = ld<uint8_t>(c.x[0] + i);
    }
    c.x[0] = 0;
}

void ldn_open_station(CPU& c) {
    std::lock_guard lk(g_ldn.mu);
    g_ldn.state = LdnState::Station;
    c.x[0] = 0;
}

void ldn_close_station(CPU& c) {
    std::lock_guard lk(g_ldn.mu);
    g_ldn.state = LdnState::Initialized;
    c.x[0] = 0;
}

void ldn_scan(CPU& c) {
    // Scan(NetworkInfo* outBuffer, int* outCount, int channel, const ScanFilter& filter, int bufferCount)
    const uint64_t out_buf = c.x[0];
    const uint64_t out_cnt_ptr = c.x[1];
    const int max_count = std::min<int>(int(c.x[4]), 24);
    int found = 0;
    ensure_wsa();
    SockFd s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s != kInvalidSock && out_buf && max_count > 0) {
        int yes = 1;
        ::setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
#if defined(_WIN32)
        DWORD tv = 250;
        ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
        timeval tv{0, 250000};
        ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
        LdnPacket req{};
        req.magic = kPacketMagic;
        req.type = uint8_t(PacketType::ScanReq);

        // If connected to an Online Lobby room, query the room host (slot 0) via relay first.
        if (lobby::active()) {
            lobby::send_ldn(0, &req, sizeof(req));
            uint8_t src_slot = 0;
            std::vector<uint8_t> ldata;
            if (lobby::pop_ldn(src_slot, ldata, 350) && ldata.size() >= sizeof(LdnPacket)) {
                LdnPacket resp{};
                std::memcpy(&resp, ldata.data(), sizeof(resp));
                if (resp.magic == kPacketMagic && resp.type == uint8_t(PacketType::ScanResp)) {
                    resp.net.nodes[0].ipv4_address = lobby::slot_to_virtual_ip_be(0);
                    const uint8_t* raw = reinterpret_cast<const uint8_t*>(&resp.net);
                    const uint64_t dst = out_buf + uint64_t(found) * sizeof(LdnNetworkInfo);
                    for (size_t i = 0; i < sizeof(LdnNetworkInfo); ++i) st<uint8_t>(dst + i, raw[i]);
                    ++found;
                }
            }
        }

        sockaddr_in bcast{};
        bcast.sin_family = AF_INET;
        bcast.sin_port = htons(ldn_port());
        bcast.sin_addr.s_addr = INADDR_BROADCAST;
        ::sendto(s, reinterpret_cast<const char*>(&req), sizeof(req), 0,
                 reinterpret_cast<sockaddr*>(&bcast), sizeof(bcast));

        const std::string direct_ip = lobby::direct_peer();
        if (!direct_ip.empty()) {
            sockaddr_in ucast{};
            ucast.sin_family = AF_INET;
            ucast.sin_port = htons(ldn_port());
            if (inet_pton(AF_INET, direct_ip.c_str(), &ucast.sin_addr) == 1) {
                ::sendto(s, reinterpret_cast<const char*>(&req), sizeof(req), 0,
                         reinterpret_cast<sockaddr*>(&ucast), sizeof(ucast));
            }
        }

        std::vector<uint32_t> seen_ips;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(260);
        while (found < max_count && std::chrono::steady_clock::now() < deadline) {
            LdnPacket resp{};
            sockaddr_in from{};
            socklen_t from_len = sizeof(from);
            const int n = ::recvfrom(s, reinterpret_cast<char*>(&resp), sizeof(resp), 0,
                                     reinterpret_cast<sockaddr*>(&from), &from_len);
            if (n < int(sizeof(LdnPacket)) || resp.magic != kPacketMagic || resp.type != uint8_t(PacketType::ScanResp))
                continue;
            const uint32_t hip = from.sin_addr.s_addr;
            bool dup = false;
            for (uint32_t ip : seen_ips)
                if (ip == hip) dup = true;
            if (dup) continue;
            seen_ips.push_back(hip);
            resp.net.nodes[0].ipv4_address = hip;
            const uint8_t* raw = reinterpret_cast<const uint8_t*>(&resp.net);
            const uint64_t dst = out_buf + uint64_t(found) * sizeof(LdnNetworkInfo);
            for (size_t i = 0; i < sizeof(LdnNetworkInfo); ++i) st<uint8_t>(dst + i, raw[i]);
            ++found;
        }
        close_sock(s);
    }
    if (out_cnt_ptr) st<int32_t>(out_cnt_ptr, found);
    if (found > 0) log("ldn: LAN scan found %d room(s)", found);
    c.x[0] = 0;
}

void ldn_connect(CPU& c) {
    // Connect(const NetworkInfo& info, const SecurityConfig& sec, const UserConfig& user, int version, ...)
    if (!c.x[0]) {
        c.x[0] = (32u << 9) | 203u;
        return;
    }
    LdnNetworkInfo target{};
    uint8_t* raw = reinterpret_cast<uint8_t*>(&target);
    for (size_t i = 0; i < sizeof(LdnNetworkInfo); ++i) raw[i] = ld<uint8_t>(c.x[0] + i);

    LdnPacket req{};
    req.magic = kPacketMagic;
    req.type = uint8_t(PacketType::JoinReq);
    if (c.x[2]) {
        for (int i = 0; i < 32; ++i) {
            char ch = static_cast<char>(ld<uint8_t>(c.x[2] + i));
            req.user_name[i] = ch;
            if (!ch) break;
        }
    } else {
        std::strncpy(req.user_name, "Player", 32);
    }

    uint8_t vslot = 0;
    if (lobby::active() && lobby::is_virtual_ip_be(target.nodes[0].ipv4_address, vslot)) {
        lobby::send_ldn(vslot, &req, sizeof(req));
        uint8_t src_slot = 0;
        std::vector<uint8_t> ldata;
        if (lobby::pop_ldn(src_slot, ldata, 1500) && ldata.size() >= sizeof(LdnPacket)) {
            LdnPacket ack{};
            std::memcpy(&ack, ldata.data(), sizeof(ack));
            if (ack.magic == kPacketMagic && ack.type == uint8_t(PacketType::JoinAck)) {
                std::lock_guard lk(g_ldn.mu);
                g_ldn.net = ack.net;
                g_ldn.host_ip = target.nodes[0].ipv4_address;
                g_ldn.local_ip = lobby::status().virtual_ip_be;
                g_ldn.local_node_id = ack.node_id;
                g_ldn.state = LdnState::StationConnected;
                log("ldn: connected to Online Lobby room as node %d", g_ldn.local_node_id);
                c.x[0] = 0;
                return;
            }
        }
        log("ldn: Online Lobby connect timed out");
        c.x[0] = (32u << 9) | 203u;
        return;
    }

    ensure_wsa();
    SockFd s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kInvalidSock) {
        c.x[0] = (32u << 9) | 203u;
        return;
    }
#if defined(_WIN32)
    DWORD tv = 1500;
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    timeval tv{1, 500000};
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(ldn_port());
    dst.sin_addr.s_addr = target.nodes[0].ipv4_address;
    ::sendto(s, reinterpret_cast<const char*>(&req), sizeof(req), 0, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));

    LdnPacket ack{};
    sockaddr_in from{};
    socklen_t from_len = sizeof(from);
    const int n = ::recvfrom(s, reinterpret_cast<char*>(&ack), sizeof(ack), 0,
                             reinterpret_cast<sockaddr*>(&from), &from_len);
    close_sock(s);

    if (n >= int(sizeof(LdnPacket)) && ack.magic == kPacketMagic && ack.type == uint8_t(PacketType::JoinAck)) {
        std::lock_guard lk(g_ldn.mu);
        g_ldn.net = ack.net;
        g_ldn.host_ip = dst.sin_addr.s_addr;
        g_ldn.local_node_id = ack.node_id;
        g_ldn.state = LdnState::StationConnected;
        log("ldn: connected to LAN room as node %d", g_ldn.local_node_id);
        c.x[0] = 0;
        return;
    }
    log("ldn: LAN connect timed out");
    c.x[0] = (32u << 9) | 203u;
}

void ldn_disconnect(CPU& c) {
    uint32_t hip = 0;
    {
        std::lock_guard lk(g_ldn.mu);
        hip = g_ldn.host_ip;
        g_ldn.host_ip = 0;
        if (g_ldn.state == LdnState::StationConnected) g_ldn.state = LdnState::Station;
    }
    if (hip) {
        LdnPacket pkt{};
        pkt.magic = kPacketMagic;
        pkt.type = uint8_t(PacketType::Leave);
        uint8_t vslot = 0;
        if (lobby::active() && lobby::is_virtual_ip_be(hip, vslot)) {
            lobby::send_ldn(vslot, &pkt, sizeof(pkt));
        } else {
            SockFd s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (s != kInvalidSock) {
                sockaddr_in dst{};
                dst.sin_family = AF_INET;
                dst.sin_port = htons(ldn_port());
                dst.sin_addr.s_addr = hip;
                ::sendto(s, reinterpret_cast<const char*>(&pkt), sizeof(pkt), 0,
                         reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
                close_sock(s);
            }
        }
    }
    c.x[0] = 0;
}

void ldn_get_network_info(CPU& c) {
    std::lock_guard lk(g_ldn.mu);
    if (c.x[0]) {
        const uint8_t* raw = reinterpret_cast<const uint8_t*>(&g_ldn.net);
        for (size_t i = 0; i < sizeof(LdnNetworkInfo); ++i) st<uint8_t>(c.x[0] + i, raw[i]);
    }
    if (c.x[1] && c.x[2]) {
        const int count = std::min<int>(int(c.x[2]), 8);
        for (int i = 0; i < count; ++i) {
            st<uint8_t>(c.x[1] + i * 8, g_ldn.node_changes[i]);
            g_ldn.node_changes[i] = 0;
        }
    }
    c.x[0] = 0;
}

void ldn_get_ipv4(CPU& c) {
    std::lock_guard lk(g_ldn.mu);
    if (lobby::active()) g_ldn.local_ip = lobby::status().virtual_ip_be;
    else if (!g_ldn.local_ip) g_ldn.local_ip = detect_local_ipv4();
    if (c.x[0]) st<uint32_t>(c.x[0], g_ldn.local_ip);
    if (c.x[1]) st<uint32_t>(c.x[1], 0x00FFFFFFu);  // 255.255.255.0
    c.x[0] = 0;
}

void ldn_ok(CPU& c) { c.x[0] = 0; }
void ldn_nop(CPU&) {}

}  // namespace

void ldn_ui_status(std::string& state, std::string& local_ip, uint16_t& port, int& players, int& max_players,
                   std::string& peer) {
    port = ldn_port();
    peer = lobby::direct_peer();
    std::lock_guard lk(g_ldn.mu);
    if (lobby::active()) g_ldn.local_ip = lobby::status().virtual_ip_be;
    else if (!g_ldn.local_ip) g_ldn.local_ip = detect_local_ipv4();
    char ipbuf[32]{};
    in_addr ia{};
    ia.s_addr = g_ldn.local_ip;
    if (inet_ntop(AF_INET, &ia, ipbuf, sizeof(ipbuf))) local_ip = ipbuf;
    else local_ip = "127.0.0.1";
    players = int(g_ldn.net.node_count);
    max_players = int(g_ldn.net.node_count_max);
    switch (g_ldn.state) {
        case LdnState::AccessPointCreated: state = "Hosting"; break;
        case LdnState::AccessPoint: state = "Opening room"; break;
        case LdnState::StationConnected: state = "Connected"; break;
        case LdnState::Station: state = "Scanning"; break;
        case LdnState::Initialized: state = "Ready"; break;
        case LdnState::Error: state = "Error"; break;
        default: state = "Idle"; break;
    }
}

NX_HLE("_ZN2nn3ldn10InitializeEv", ldn_initialize);
NX_HLE("_ZN2nn3ldn8FinalizeEv", ldn_finalize);
NX_HLE("_ZN2nn3ldn16InitializeSystemEv", ldn_initialize);
NX_HLE("_ZN2nn3ldn14FinalizeSystemEv", ldn_finalize);
NX_HLE("_ZN2nn3ldn17InitializeMonitorEv", ldn_initialize);
NX_HLE("_ZN2nn3ldn15FinalizeMonitorEv", ldn_finalize);
NX_HLE("_ZN2nn3ldn8GetStateEv", ldn_get_state);
NX_HLE("_ZN2nn3ldn18GetStateForMonitorEv", ldn_get_state);
NX_HLE("_ZN2nn3ldn15OpenAccessPointEv", ldn_open_ap);
NX_HLE("_ZN2nn3ldn16CloseAccessPointEv", ldn_close_ap);
NX_HLE("_ZN2nn3ldn13CreateNetworkERKNS0_13NetworkConfigERKNS0_14SecurityConfigERKNS0_10UserConfigE", ldn_create_network);
NX_HLE("_ZN2nn3ldn20CreateNetworkPrivateERKNS0_13NetworkConfigERKNS0_14SecurityConfigERKNS0_17SecurityParameterERKNS0_10UserConfigEiPKNS0_12AddressEntryE", ldn_create_network);
NX_HLE("_ZN2nn3ldn14DestroyNetworkEv", ldn_destroy_network);
NX_HLE("_ZN2nn3ldn16SetAdvertiseDataEPKvm", ldn_set_advertise_data);
NX_HLE("_ZN2nn3ldn11OpenStationEv", ldn_open_station);
NX_HLE("_ZN2nn3ldn12CloseStationEv", ldn_close_station);
NX_HLE("_ZN2nn3ldn4ScanEPNS0_11NetworkInfoEPiiRKNS0_10ScanFilterEi", ldn_scan);
NX_HLE("_ZN2nn3ldn11ScanPrivateEPNS0_11NetworkInfoEPiiRKNS0_10ScanFilterEi", ldn_scan);
NX_HLE("_ZN2nn3ldn7ConnectERKNS0_11NetworkInfoERKNS0_14SecurityConfigERKNS0_10UserConfigEi", ldn_connect);
NX_HLE("_ZN2nn3ldn7ConnectERKNS0_11NetworkInfoERKNS0_14SecurityConfigERKNS0_10UserConfigEiNS0_13ConnectOptionE", ldn_connect);
NX_HLE("_ZN2nn3ldn14ConnectPrivateERKNS0_13NetworkConfigERKNS0_14SecurityConfigERKNS0_17SecurityParameterERKNS0_10UserConfigEi", ldn_connect);
NX_HLE("_ZN2nn3ldn14ConnectPrivateERKNS0_13NetworkConfigERKNS0_14SecurityConfigERKNS0_17SecurityParameterERKNS0_10UserConfigEiNS0_13ConnectOptionE", ldn_connect);
NX_HLE("_ZN2nn3ldn10DisconnectEv", ldn_disconnect);
NX_HLE("_ZN2nn3ldn14GetNetworkInfoEPNS0_11NetworkInfoE", ldn_get_network_info);
NX_HLE("_ZN2nn3ldn14GetNetworkInfoEPNS0_11NetworkInfoEPNS0_16NodeLatestUpdateEi", ldn_get_network_info);
NX_HLE("_ZN2nn3ldn24GetNetworkInfoForMonitorEPNS0_11NetworkInfoE", ldn_get_network_info);
NX_HLE("_ZN2nn3ldn14GetIpv4AddressEPNS0_11Ipv4AddressEPNS0_10SubnetMaskE", ldn_get_ipv4);
NX_HLE("_ZN2nn3ldn24GetIpv4AddressForMonitorEPNS0_11Ipv4AddressEPNS0_10SubnetMaskE", ldn_get_ipv4);
NX_HLE("_ZN2nn3ldn19GetDisconnectReasonEv", ldn_ok);
NX_HLE("_ZN2nn3ldn22AttachStateChangeEventEPNS_2os15SystemEventTypeE", ldn_ok);
NX_HLE("_ZN2nn3ldn22SetStationAcceptPolicyENS0_12AcceptPolicyE", ldn_ok);
NX_HLE("_ZN2nn3ldn16SetOperationModeENS0_13OperationModeE", ldn_ok);
NX_HLE("_ZN2nn3ldn32SetWirelessControllerRestrictionENS0_29WirelessControllerRestrictionE", ldn_ok);
NX_HLE("_ZN2nn3ldn17ClearAcceptFilterEv", ldn_ok);
NX_HLE("_ZN2nn3ldn20AddAcceptFilterEntryENS0_10MacAddressE", ldn_ok);
NX_HLE("_ZN2nn3ldn20AddAcceptFilterEntryERKNS0_8NodeInfoE", ldn_ok);
NX_HLE("_ZN2nn3ldn6RejectENS0_11Ipv4AddressE", ldn_ok);

}  // namespace nx
