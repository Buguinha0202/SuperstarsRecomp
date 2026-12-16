// nn::ldn (Local Wireless) over UDP LAN Broadcast / Direct Peer (NX_LDN_PORT, NX_LDN_PEER, NX_LDN_IP).
// Enables Switch Local Wireless multiplayer between PCs on the same LAN or virtual LAN (Radmin VPN / ZeroTier / Hamachi).
// Gameplay sockets continue over nn::socket (hle_net.cpp) using the real LAN IPv4 addresses exchanged here.
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <unordered_map>
#include "user_profiles.h"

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
#include "kernel.h"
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
    NetSync = 6,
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
    // CommonNetworkInfo (0x30, offsets 0x20..0x50)
    uint8_t bssid[6];               // +0x20
    uint8_t ssid_len;               // +0x26
    char ssid[33];                  // +0x27
    int16_t channel;                // +0x48
    int8_t link_level;              // +0x4A
    uint8_t network_type;           // +0x4B
    uint8_t reserved_common[4];     // +0x4C..+0x50
    // LdnNetworkInfo (0x430, offsets 0x50..0x480)
    uint8_t security_param[16];     // +0x50
    uint16_t security_mode;         // +0x60
    uint8_t accept_policy;          // +0x62
    uint8_t version;                // +0x63
    uint8_t reserved_ldn1[2];       // +0x64
    uint8_t node_count_max;         // +0x66
    uint8_t node_count;             // +0x67
    LdnNodeInfo nodes[8];           // +0x68..+0x268
    uint8_t reserved_ldn2[2];       // +0x268
    uint16_t advertise_data_size;   // +0x26A
    uint8_t advertise_data[384];    // +0x26C..+0x3EC
    uint8_t reserved_ldn3[140];     // +0x3EC..+0x478
    uint64_t challenge;             // +0x478..+0x480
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
    uint32_t room_gen = 0;  // bumped each time we host or join a room (ldn_lan_peers)
    SockFd ap_sock = kInvalidSock;
    std::atomic<bool> ap_running{false};
    std::thread ap_thread;
    std::atomic<bool> station_running{false};
    std::thread station_thread;

    void stop_ap_thread() {
        ap_running.store(false);
        if (ap_sock != kInvalidSock) {
            close_sock(ap_sock);
            ap_sock = kInvalidSock;
        }
        if (ap_thread.joinable()) ap_thread.join();
    }

    void stop_station_thread() {
        station_running.store(false);
        if (station_thread.joinable()) station_thread.join();
    }
};

LdnContext g_ldn;
std::shared_ptr<EventState> g_ldn_event = std::make_shared<EventState>();
std::mutex g_public_rooms_mu;
std::unordered_map<std::string, std::string> g_session_to_room_code;

std::string session_key(const uint8_t sid[16]) {
    return std::string(reinterpret_cast<const char*>(sid), 16);
}

bool is_private_online_mode() {
    return lobby::private_mode();
}

std::string active_player_name_ldn() {
    const std::string& n = profiles::current().name;
    return n.empty() ? std::string("Player") : n;
}

void signal_ldn_state_change() {
    g_ldn_event->signaled = true;
    notify_all();
}

void broadcast_lobby_net_sync(const LdnNetworkInfo& net) {
    if (!lobby::active()) return;
    LdnPacket sync{};
    sync.magic = kPacketMagic;
    sync.type = uint8_t(PacketType::NetSync);
    sync.net = net;
    lobby::send_ldn(0xFF, &sync, sizeof(sync));
}

void station_worker() {
    while (g_ldn.station_running.load() && lobby::active()) {
        uint8_t src_slot = 0;
        std::vector<uint8_t> ldata;
        if (!lobby::pop_ldn(src_slot, ldata, 100) || ldata.size() < sizeof(LdnPacket)) continue;
        LdnPacket lp{};
        std::memcpy(&lp, ldata.data(), sizeof(lp));
        if (lp.magic != kPacketMagic) continue;
        if (lp.type == uint8_t(PacketType::NetSync)) {
            std::lock_guard lk(g_ldn.mu);
            if (g_ldn.state != LdnState::StationConnected) continue;
            for (int i = 0; i < 8; ++i) {
                const bool was = g_ldn.net.nodes[i].is_connected != 0;
                const bool now = lp.net.nodes[i].is_connected != 0;
                if (!was && now) g_ldn.node_changes[i] = 1;
                else if (was && !now) g_ldn.node_changes[i] = 2;
            }
            g_ldn.net = lp.net;
            signal_ldn_state_change();
        } else if (lp.type == uint8_t(PacketType::Leave) && src_slot == 0) {
            bool closed = false;
            {
                std::lock_guard lk(g_ldn.mu);
                if (g_ldn.state == LdnState::StationConnected) {
                    for (int i = 0; i < 8; ++i) {
                        if (g_ldn.net.nodes[i].is_connected) {
                            g_ldn.net.nodes[i].is_connected = 0;
                            g_ldn.node_changes[i] = 2;
                        }
                    }
                    g_ldn.net.node_count = 0;
                    g_ldn.state = LdnState::Station;
                    g_ldn.host_ip = 0;
                    signal_ldn_state_change();
                    closed = true;
                }
            }
            if (closed) {
                log("ldn: host closed Online Lobby room");
                break;
            }
        }
    }
}

void ap_worker() {
    LdnPacket pkt{};
    auto handle_pkt = [&](const LdnPacket& in_pkt, uint32_t peer_ip, bool via_lobby, uint8_t lobby_src_slot,
                          const sockaddr_in& from, socklen_t from_len) {
        bool need_sync = false;
        LdnNetworkInfo sync_net{};
        {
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
                const uint32_t peer_ip_host = ntohl(peer_ip);
                int slot = -1;
                for (int i = 1; i < int(g_ldn.net.node_count_max) && i < 8; ++i) {
                    if (g_ldn.net.nodes[i].is_connected && g_ldn.net.nodes[i].ipv4_address == peer_ip_host) {
                        slot = i;
                        break;
                    }
                    if (!g_ldn.net.nodes[i].is_connected && slot < 0) slot = i;
                }
                if (slot > 0) {
                    LdnNodeInfo& node = g_ldn.net.nodes[slot];
                    const bool was = node.is_connected != 0;
                    std::memset(&node, 0, sizeof(node));
                    node.ipv4_address = peer_ip_host;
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
                    signal_ldn_state_change();
                    if (via_lobby) {
                        need_sync = true;
                        sync_net = g_ldn.net;
                    }
                    char ipbuf[32]{};
                    in_addr ia{};
                    ia.s_addr = peer_ip;
                    inet_ntop(AF_INET, &ia, ipbuf, sizeof(ipbuf));
                    log("ldn: %s player '%s' (%s) joined slot %d", via_lobby ? "Lobby" : "LAN", node.user_name, ipbuf, slot);
                }
            } else if (in_pkt.type == uint8_t(PacketType::Leave)) {
                const uint32_t peer_ip_host = ntohl(peer_ip);
                for (int i = 1; i < 8; ++i) {
                    if (g_ldn.net.nodes[i].is_connected && g_ldn.net.nodes[i].ipv4_address == peer_ip_host) {
                        g_ldn.net.nodes[i].is_connected = 0;
                        if (g_ldn.net.node_count > 1) g_ldn.net.node_count--;
                        g_ldn.node_changes[i] = 2;  // Disconnect
                        signal_ldn_state_change();
                        if (via_lobby) {
                            need_sync = true;
                            sync_net = g_ldn.net;
                        }
                        log("ldn: %s player slot %d disconnected", via_lobby ? "Lobby" : "LAN", i);
                        break;
                    }
                }
            }
        }
        if (need_sync) broadcast_lobby_net_sync(sync_net);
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
    g_ldn.stop_station_thread();
    {
        std::lock_guard lk(g_ldn.mu);
        g_ldn.state = LdnState::None;
    }
    if (lobby::active()) lobby::leave_room();
    signal_ldn_state_change();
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
    {
        std::lock_guard lk(g_ldn.mu);
        g_ldn.state = LdnState::Initialized;
        std::memset(g_ldn.node_changes, 0, sizeof(g_ldn.node_changes));
    }
    if (lobby::active() && lobby::status().is_host) {
        lobby::leave_room();
    }
    signal_ldn_state_change();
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
    if (g_ldn.net.channel == 0) g_ldn.net.channel = 6;
    g_ldn.net.link_level = 3;
    g_ldn.net.network_type = 2;  // LDN
    g_ldn.net.node_count = 1;
    // Populate non-zero session_id and security_param (16B each) for PIA.
    static uint32_t s_sess_seq = 1;
    const uint32_t seq = s_sess_seq++;
    for (int i = 0; i < 16; ++i) {
        g_ldn.net.session_id[i] = uint8_t(0xA0 + ((i + seq) & 0x3F));
        g_ldn.net.security_param[i] = uint8_t(0x50 + ((i * 7 + seq) & 0x3F));
    }
    LdnNodeInfo& host = g_ldn.net.nodes[0];
    host.ipv4_address = ntohl(g_ldn.local_ip);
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
        DWORD tv = 20;
        ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
        timeval tv{0, 20000};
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
            ++g_ldn.room_gen;
            if (!is_private_online_mode()) {
                std::string err;
                if (!lobby::active()) {
                    if (!lobby::create_room(host.user_name, false, int(g_ldn.net.node_count_max), err)) {
                        log("ldn: Online Lobby create_room failed (%s) — falling back to local LAN", err.c_str());
                    }
                }
                if (lobby::active()) {
                    g_ldn.local_ip = lobby::status().virtual_ip_be;
                    host.ipv4_address = ntohl(g_ldn.local_ip);
                    make_mac_from_ip(g_ldn.local_ip, g_ldn.net.bssid);
                    make_mac_from_ip(g_ldn.local_ip, host.mac_address);
                    lobby::publish_ldn_info(&g_ldn.net, sizeof(g_ldn.net));
                }
            }
            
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
    {
        std::lock_guard lk(g_ldn.mu);
        for (int i = 1; i < 8; ++i) {
            if (g_ldn.net.nodes[i].is_connected) {
                g_ldn.net.nodes[i].is_connected = 0;
                g_ldn.node_changes[i] = 2;  // Disconnect
            }
        }
        g_ldn.net.node_count = 0;
        g_ldn.state = LdnState::AccessPoint;
    }
    if (lobby::active() && lobby::status().is_host) {
        LdnPacket leave_pkt{};
        leave_pkt.magic = kPacketMagic;
        leave_pkt.type = uint8_t(PacketType::Leave);
        lobby::send_ldn(0xFF, &leave_pkt, sizeof(leave_pkt));
        lobby::leave_room();
    }
    signal_ldn_state_change();
    c.x[0] = 0;
}

void ldn_set_advertise_data(CPU& c) {
    // SetAdvertiseData(const void* data, size_t size)
    bool need_sync = false;
    LdnNetworkInfo sync_net{};
    {
        std::lock_guard lk(g_ldn.mu);
        const size_t n = std::min<size_t>(c.x[1], sizeof(g_ldn.net.advertise_data));
        g_ldn.net.advertise_data_size = uint16_t(n);
        if (c.x[0] && n) {
            for (size_t i = 0; i < n; ++i) g_ldn.net.advertise_data[i] = ld<uint8_t>(c.x[0] + i);
        }
        if (g_ldn.state == LdnState::AccessPointCreated && !is_private_online_mode() && lobby::active()) {
            need_sync = true;
            sync_net = g_ldn.net;
        }
    }
    if (need_sync) {
        lobby::publish_ldn_info(&sync_net, sizeof(sync_net));
        broadcast_lobby_net_sync(sync_net);
    }
    c.x[0] = 0;
}

void ldn_open_station(CPU& c) {
    std::lock_guard lk(g_ldn.mu);
    g_ldn.state = LdnState::Station;
    c.x[0] = 0;
}

void ldn_close_station(CPU& c) {
    g_ldn.stop_station_thread();
    {
        std::lock_guard lk(g_ldn.mu);
        g_ldn.state = LdnState::Initialized;
    }
    if (lobby::active() && !lobby::status().is_host) {
        lobby::leave_room();
    }
    signal_ldn_state_change();
    c.x[0] = 0;
}

void ldn_scan(CPU& c) {
    // Scan(NetworkInfo* outBuffer, int* outCount, int bufferCount, const ScanFilter& filter, int channel)
    const uint64_t out_buf = c.x[0];
    const uint64_t out_cnt_ptr = c.x[1];
    const int max_count = std::min<int>(int(c.x[2]), 24);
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

        std::vector<std::array<uint8_t, 16>> seen_sessions;
        auto is_dup_session = [&](const uint8_t sid[16]) {
            for (const auto& s0 : seen_sessions)
                if (std::memcmp(s0.data(), sid, 16) == 0) return true;
            std::array<uint8_t, 16> cur{};
            std::memcpy(cur.data(), sid, 16);
            seen_sessions.push_back(cur);
            return false;
        };

        // If connected to an Online Lobby room, query the room host (slot 0) via relay first.
        const bool private_mode = is_private_online_mode();

        // MODO PÚBLICO: busca todas as salas públicas direto do servidor padrão, mesmo sem ter criado/entrado em room antes
        if (!private_mode) {
            std::vector<std::pair<std::string, std::vector<uint8_t>>> pub_rooms;
            std::string scan_err;
            if (lobby::scan_public_ldn(pub_rooms, scan_err)) {
                std::lock_guard lk(g_public_rooms_mu);
                g_session_to_room_code.clear();
                for (const auto& [code, raw_net] : pub_rooms) {
                    if (found >= max_count || raw_net.size() < sizeof(LdnNetworkInfo)) continue;
                    LdnNetworkInfo net_item{};
                    std::memcpy(&net_item, raw_net.data(), sizeof(LdnNetworkInfo));
                    if (is_dup_session(net_item.session_id)) continue;
                    g_session_to_room_code[session_key(net_item.session_id)] = code;
                    net_item.nodes[0].ipv4_address = ntohl(lobby::slot_to_virtual_ip_be(0));
                    const uint8_t* raw = reinterpret_cast<const uint8_t*>(&net_item);
                    const uint64_t dst = out_buf + uint64_t(found) * sizeof(LdnNetworkInfo);
                    for (size_t i = 0; i < sizeof(LdnNetworkInfo); ++i) st<uint8_t>(dst + i, raw[i]);
                    ++found;
                }
            }
        }

        if (private_mode) {
            sockaddr_in bcast{};
            bcast.sin_family = AF_INET;
            bcast.sin_port = htons(ldn_port());
            bcast.sin_addr.s_addr = INADDR_BROADCAST;
            ::sendto(s, reinterpret_cast<const char*>(&req), sizeof(req), 0,
                     reinterpret_cast<sockaddr*>(&bcast), sizeof(bcast));

            uint32_t lip = 0;
            {
                std::lock_guard lk(g_ldn.mu);
                lip = g_ldn.local_ip;
            }
            if (lip != 0) {
                sockaddr_in sbcast{};
                sbcast.sin_family = AF_INET;
                sbcast.sin_port = htons(ldn_port());
                sbcast.sin_addr.s_addr = (lip & 0x00FFFFFFu) | 0xFF000000u;
                ::sendto(s, reinterpret_cast<const char*>(&req), sizeof(req), 0,
                         reinterpret_cast<sockaddr*>(&sbcast), sizeof(sbcast));
            }
            {
                sockaddr_in lo{};
                lo.sin_family = AF_INET;
                lo.sin_port = htons(ldn_port());
                inet_pton(AF_INET, "127.0.0.1", &lo.sin_addr);
                ::sendto(s, reinterpret_cast<const char*>(&req), sizeof(req), 0,
                         reinterpret_cast<sockaddr*>(&lo), sizeof(lo));
            }

            // No modo Privado, consulta também o IP customizado/VPN configurado (se houver).
            const std::string target_peer = lobby::direct_peer();
            if (!target_peer.empty()) {
                std::string peer_ip = target_peer;
                uint16_t peer_port = ldn_port();
                const auto colon = target_peer.rfind(':');
                if (colon != std::string::npos) {
                    peer_ip = target_peer.substr(0, colon);
                    const int pv = std::atoi(target_peer.substr(colon + 1).c_str());
                    if (pv > 0 && pv < 65536) peer_port = uint16_t(pv);
                }
                sockaddr_in ucast{};
                ucast.sin_family = AF_INET;
                ucast.sin_port = htons(peer_port);
                if (inet_pton(AF_INET, peer_ip.c_str(), &ucast.sin_addr) == 1) {
                    ::sendto(s, reinterpret_cast<const char*>(&req), sizeof(req), 0,
                             reinterpret_cast<sockaddr*>(&ucast), sizeof(ucast));
                }
            }
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(260);
        while (found < max_count && std::chrono::steady_clock::now() < deadline) {
            LdnPacket resp{};
            sockaddr_in from{};
            socklen_t from_len = sizeof(from);
            const int n = ::recvfrom(s, reinterpret_cast<char*>(&resp), sizeof(resp), 0,
                                     reinterpret_cast<sockaddr*>(&from), &from_len);
            if (n < int(sizeof(LdnPacket)) || resp.magic != kPacketMagic || resp.type != uint8_t(PacketType::ScanResp))
                continue;
            if (is_dup_session(resp.net.session_id)) continue;
            const uint32_t hip = from.sin_addr.s_addr;
            resp.net.nodes[0].ipv4_address = ntohl(hip);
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
    bool auto_joined_lobby = false;
    if (!is_private_online_mode()) {
        std::string room_code;
        {
            std::lock_guard lk(g_public_rooms_mu);
            auto it = g_session_to_room_code.find(session_key(target.session_id));
            if (it != g_session_to_room_code.end()) room_code = it->second;
        }
        if (!room_code.empty()) {
            const auto st = lobby::status();
            if (st.in_room && st.room_code != room_code) {
                lobby::leave_room();
            }
            if (!lobby::active()) {
                std::string err;
                if (!lobby::join_room(room_code, req.user_name[0] ? req.user_name : active_player_name_ldn(), err)) {
                    log("ldn: auto join_room('%s') failed: %s", room_code.c_str(), err.c_str());
                    c.x[0] = (32u << 9) | 203u;
                    return;
                }
                auto_joined_lobby = true;
            }
        }
    }
    g_ldn.stop_station_thread();
    const uint32_t target_ip_be = htonl(target.nodes[0].ipv4_address);
    uint8_t vslot = 0;
    if (lobby::active() && lobby::is_virtual_ip_be(target_ip_be, vslot)) {
        lobby::send_ldn(vslot, &req, sizeof(req));
        const auto start = std::chrono::steady_clock::now();
        bool resent = false;
        while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(2500)) {
            if (!resent && std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(1000)) {
                lobby::send_ldn(vslot, &req, sizeof(req));
                resent = true;
            }
            uint8_t src_slot = 0;
            std::vector<uint8_t> ldata;
            if (!lobby::pop_ldn(src_slot, ldata, 200) || ldata.size() < sizeof(LdnPacket)) continue;
            LdnPacket ack{};
            std::memcpy(&ack, ldata.data(), sizeof(ack));
            if (ack.magic == kPacketMagic && ack.type == uint8_t(PacketType::JoinAck)) {
                {
                    std::lock_guard lk(g_ldn.mu);
                    g_ldn.net = ack.net;
                    g_ldn.host_ip = target_ip_be;
                    g_ldn.local_ip = lobby::status().virtual_ip_be;
                    g_ldn.local_node_id = ack.node_id;
                    g_ldn.state = LdnState::StationConnected;
                    ++g_ldn.room_gen;
                }
                g_ldn.station_running.store(true);
                g_ldn.station_thread = std::thread(station_worker);
                log("ldn: connected to Online Lobby room as node %d", ack.node_id);
                c.x[0] = 0;
                return;
            }
        }
        log("ldn: Online Lobby connect timed out");
        if (auto_joined_lobby) lobby::leave_room();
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
    dst.sin_addr.s_addr = target_ip_be;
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
        ++g_ldn.room_gen;
        log("ldn: connected to LAN room as node %d", g_ldn.local_node_id);
        c.x[0] = 0;
        return;
    }
    log("ldn: LAN connect timed out");
    c.x[0] = (32u << 9) | 203u;
}

void ldn_disconnect(CPU& c) {
    g_ldn.stop_station_thread();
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
            if (!lobby::status().is_host) lobby::leave_room();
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
    signal_ldn_state_change();
    c.x[0] = 0;
}

void ldn_get_network_info_only(CPU& c) {
    std::lock_guard lk(g_ldn.mu);
    if (c.x[0]) {
        const uint8_t* raw = reinterpret_cast<const uint8_t*>(&g_ldn.net);
        for (size_t i = 0; i < sizeof(LdnNetworkInfo); ++i) st<uint8_t>(c.x[0] + i, raw[i]);
    }
    c.x[0] = 0;
}

void ldn_get_network_info_updates(CPU& c) {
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
    // nn::ldn::Ipv4Address and SubnetMask use host byte order: (a<<24)|(b<<16)|(c<<8)|d.
    if (c.x[0]) st<uint32_t>(c.x[0], ntohl(g_ldn.local_ip));
    if (c.x[1]) st<uint32_t>(c.x[1], 0xFFFFFF00u);  // 255.255.255.0
    c.x[0] = 0;
}

void ldn_get_security_parameter(CPU& c) {
    // GetSecurityParameter(SecurityParameter* outParam) — 32 bytes (16B data + 16B sessionId)
    std::lock_guard lk(g_ldn.mu);
    if (c.x[0]) {
        for (size_t i = 0; i < 16; ++i) {
            st<uint8_t>(c.x[0] + i, g_ldn.net.security_param[i]);
            st<uint8_t>(c.x[0] + 16 + i, g_ldn.net.session_id[i]);
        }
    }
    c.x[0] = 0;
}

void ldn_get_network_config(CPU& c) {
    // GetNetworkConfig(NetworkConfig* outConfig) — 32 bytes
    std::lock_guard lk(g_ldn.mu);
    if (c.x[0]) {
        uint8_t buf[32]{};
        std::memcpy(buf + 0, &g_ldn.net.local_comm_id, 8);
        std::memcpy(buf + 10, &g_ldn.net.scene_id, 2);
        std::memcpy(buf + 16, &g_ldn.net.channel, 2);
        buf[18] = g_ldn.net.node_count_max;
        std::memcpy(buf + 20, &g_ldn.net.nodes[0].local_comm_version, 2);
        for (size_t i = 0; i < 32; ++i) st<uint8_t>(c.x[0] + i, buf[i]);
    }
    c.x[0] = 0;
}

void ldn_attach_state_change_event(CPU& c) {
    // AttachStateChangeEvent(nn::os::SystemEventType* outEvent)
    const uint64_t ev = c.x[0];
    if (ev) {
        const uint64_t attach = find_symbol("_ZN2nn2os17AttachSystemEventEPNS0_15SystemEventTypeEjbjbNS0_14EventClearModeE");
        if (attach) {
            auto r = std::make_shared<KEvent>(), w = std::make_shared<KEvent>();
            r->state = w->state = g_ldn_event;
            const uint32_t hr = handle_add(r), hw = handle_add(w);
            uint64_t saved[8];
            for (int k = 0; k < 8; ++k) saved[k] = c.x[k];
            c.x[0] = ev;
            c.x[1] = hr;
            c.x[2] = 1;
            c.x[3] = hw;
            c.x[4] = 1;
            c.x[5] = 1;  // EventClearMode_AutoClear
            call(c, attach);
            for (int k = 0; k < 8; ++k) c.x[k] = saved[k];
        }
    }
    c.x[0] = 0;
}

void ldn_ok(CPU& c) { c.x[0] = 0; }
void ldn_nop(CPU&) {}

}  // namespace

bool ldn_is_active() {
    std::lock_guard lk(g_ldn.mu);
    return g_ldn.state != LdnState::None;
}

// Local Play players for hle_net.cpp's broadcast -> unicast (lan_unicast.h): our IP and the other connected nodes'
// IPs (network byte order), copied under g_ldn.mu so the caller sends without holding it, and room_gen, which changes
// whenever we host or join a room, so a new room never inherits the previous one's players. False outside a LAN room:
// no room, or the Online Lobby relay (its virtual 10.114.0.x addresses go through lobby:: and stay untouched).
// A LAN station's node list is the one from its JoinAck (NetSync only travels over the relay); lan_unicast.h learns
// later joiners from their packets. For node 0 a station uses the address its join actually reached.
bool ldn_lan_peers(uint32_t& self_be, std::vector<uint32_t>& peers_be, uint32_t& room_gen) {
    self_be = 0;
    room_gen = 0;
    peers_be.clear();
    if (lobby::active()) return false;
    std::lock_guard lk(g_ldn.mu);
    const bool station = g_ldn.state == LdnState::StationConnected;
    if (g_ldn.state != LdnState::AccessPointCreated && !station) return false;
    self_be = g_ldn.local_ip;
    room_gen = g_ldn.room_gen;
    for (int i = 0; i < 8; ++i) {
        const LdnNodeInfo& node = g_ldn.net.nodes[i];
        if (!node.is_connected || node.ipv4_address == 0) continue;
        const uint32_t ip_be = (station && i == 0 && g_ldn.host_ip != 0) ? g_ldn.host_ip : htonl(node.ipv4_address);
        if (ip_be != self_be) peers_be.push_back(ip_be);
    }
    return true;
}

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
NX_HLE("_ZN2nn3ldn14GetNetworkInfoEPNS0_11NetworkInfoE", ldn_get_network_info_only);
NX_HLE("_ZN2nn3ldn14GetNetworkInfoEPNS0_11NetworkInfoEPNS0_16NodeLatestUpdateEi", ldn_get_network_info_updates);
NX_HLE("_ZN2nn3ldn24GetNetworkInfoForMonitorEPNS0_11NetworkInfoE", ldn_get_network_info_only);
NX_HLE("_ZN2nn3ldn14GetIpv4AddressEPNS0_11Ipv4AddressEPNS0_10SubnetMaskE", ldn_get_ipv4);
NX_HLE("_ZN2nn3ldn24GetIpv4AddressForMonitorEPNS0_11Ipv4AddressEPNS0_10SubnetMaskE", ldn_get_ipv4);
NX_HLE("_ZN2nn3ldn19GetDisconnectReasonEv", ldn_ok);
NX_HLE("_ZN2nn3ldn20GetSecurityParameterEPNS0_17SecurityParameterE", ldn_get_security_parameter);
NX_HLE("_ZN2nn3ldn16GetNetworkConfigEPNS0_13NetworkConfigE", ldn_get_network_config);
NX_HLE("_ZN2nn3ldn22AttachStateChangeEventEPNS_2os15SystemEventTypeE", ldn_attach_state_change_event);
NX_HLE("_ZN2nn3ldn22SetStationAcceptPolicyENS0_12AcceptPolicyE", ldn_ok);
NX_HLE("_ZN2nn3ldn16SetOperationModeENS0_13OperationModeE", ldn_ok);
NX_HLE("_ZN2nn3ldn32SetWirelessControllerRestrictionENS0_29WirelessControllerRestrictionE", ldn_ok);
NX_HLE("_ZN2nn3ldn17ClearAcceptFilterEv", ldn_ok);
NX_HLE("_ZN2nn3ldn20AddAcceptFilterEntryENS0_10MacAddressE", ldn_ok);
NX_HLE("_ZN2nn3ldn20AddAcceptFilterEntryERKNS0_8NodeInfoE", ldn_ok);
NX_HLE("_ZN2nn3ldn6RejectENS0_11Ipv4AddressE", ldn_ok);

}  // namespace nx
