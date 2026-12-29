// Online Lobby & UDP Relay Client (MPLB v1 protocol, matching tools/lobby_server.py).
// Provides public room browsing, 6-char room codes, LDN relay, and virtual 10.114.0.x UDP tunneling
// for Mario Party Superstars multiplayer without VPNs or port forwarding.
#include "lobby_client.h"
#include "lobby_routing.h"

#include <nx/runtime.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

#if defined(_WIN32)
#ifndef WIN32_LEAN_MEAN
#define WIN32_LEAN_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using SockFd = SOCKET;
constexpr SockFd kBadSock = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using SockFd = int;
constexpr SockFd kBadSock = -1;
#endif

namespace nx::lobby {

namespace {

constexpr uint32_t kMagic = 0x424C504Du;  // "MPLB"
constexpr uint16_t kDefaultPort = 49153;

enum : uint8_t {
    kCreateRoom = 0x01,
    kJoinRoom = 0x02,
    kLeaveRoom = 0x03,
    kListRooms = 0x04,
    kKeepalive = 0x05,
    kRoomJoined = 0x81,
    kRoomList = 0x84,
    kKeepaliveAck = 0x85,
    kLdnRelay = 0x10,
    kUdpRelay = 0x11,
    kP2pPing = 0x12,
    kP2pPong = 0x13,
    kSetLdnInfo = 0x06,
    kScanPublic = 0x07,
    kPeerLan = 0x08,
    kScanPublicResp = 0x87,
    kPeerList = 0x88,
};

#pragma pack(push, 1)
struct Header {
    uint32_t magic;
    uint8_t type;
    uint8_t flags;
    uint16_t seq;
};
#pragma pack(pop)
static_assert(sizeof(Header) == 8);

void close_sock(SockFd s) {
    if (s == kBadSock) return;
#if defined(_WIN32)
    closesocket(s);
#else
    ::close(s);
#endif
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

bool resolve_server(const std::string& host, uint16_t port, sockaddr_in& out) {
    ensure_wsa();
    std::memset(&out, 0, sizeof(out));
    out.sin_family = AF_INET;
    out.sin_port = htons(port);
    if (inet_pton(AF_INET, host.c_str(), &out.sin_addr) == 1) return true;
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    if (::getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) return false;
    out.sin_addr = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr;
    ::freeaddrinfo(res);
    return true;
}

struct LdnItem {
    uint8_t src_slot = 0;
    std::vector<uint8_t> data;
};

struct UdpItem {
    uint8_t src_slot = 0;
    uint16_t src_port_be = 0;
    std::vector<uint8_t> data;
};

struct PeerEndpoint {
    bool present = false;
    sockaddr_in pub_addr{};
    sockaddr_in lan_addr{};
    bool has_heard = false;
    sockaddr_in heard_addr{};
    bool direct_ok = false;
    bool logged_direct = false;
    sockaddr_in direct_addr{};
    std::chrono::steady_clock::time_point last_pong{};
    uint16_t last_ping_seq = 0;
    std::chrono::steady_clock::time_point last_ping_sent{};
    int rtt_ms = -1;
};

struct State {
    std::mutex mu;
    std::condition_variable ldn_cv;
    std::condition_variable rpc_cv;

    std::string srv_host = "77.113.253.141";
    uint16_t srv_port = kDefaultPort;
    bool srv_env_loaded = false;
    std::string direct_ip;
    bool private_mode = false;
    bool force_relay = false;

    bool in_room = false;
    bool is_host = false;
    bool is_private = false;
    int slot = 0;
    int players = 0;
    int max_players = 4;
    std::string room_code;
    std::string last_error;

    SockFd sock = kBadSock;
    sockaddr_in srv_addr{};
    SockFd wake_sock = kBadSock;
    sockaddr_in wake_addr{};
    uint32_t my_pub_ip_be = 0;
    PeerEndpoint peers[4]{};
    std::atomic<bool> worker_run{false};
    std::thread worker;
    uint16_t next_seq = 1;
    uint16_t ka_ping_seq = 0;
    std::chrono::steady_clock::time_point ka_ping_sent{};
    int relay_ping_ms = -1;
    std::atomic<bool> ping_probe_busy{false};
    std::atomic<uint64_t> ping_generation{0};
    std::chrono::steady_clock::time_point last_ping_probe{};

    // Pending RPC reply
    uint16_t rpc_expect_seq = 0;
    uint8_t rpc_reply_type = 0;
    uint8_t rpc_reply_flags = 0;
    std::vector<uint8_t> rpc_reply_body;
    bool rpc_ready = false;

    // PKT_SCAN_PUBLIC replies: one datagram per room, same seq.
    bool scan_collecting = false;
    uint16_t scan_seq = 0;
    std::vector<std::vector<uint8_t>> scan_bodies;

    std::deque<LdnItem> ldn_inbox;
    std::unordered_map<uint16_t, std::deque<UdpItem>> udp_inbox;  // keyed by dst_port_be

    void init_env_locked() {
        if (srv_env_loaded) return;
        srv_env_loaded = true;
        if (const char* e = std::getenv("NX_LOBBY_SERVER"); e && *e) {
            std::string s(e);
            auto colon = s.rfind(':');
            if (colon != std::string::npos) {
                srv_host = s.substr(0, colon);
                int p = std::atoi(s.substr(colon + 1).c_str());
                if (p > 0 && p < 65536) srv_port = uint16_t(p);
            } else {
                srv_host = s;
            }
        }
        if (const char* p = std::getenv("NX_LDN_PEER"); p && *p) direct_ip = p;
        if (const char* fr = std::getenv("NX_LOBBY_FORCE_RELAY"); routing::env_truthy(fr)) force_relay = true;
    }

    void stop_worker() {
        worker_run.store(false);
        SockFd s = kBadSock, w = kBadSock;
        {
            std::lock_guard lk(mu);
            s = sock;
            sock = kBadSock;
            w = wake_sock;
            wake_sock = kBadSock;
            for (auto& p : peers) p = PeerEndpoint{};
        }
        close_sock(s);
        close_sock(w);
        if (worker.joinable()) worker.join();
    }

    void signal_udp_wakeup_locked() {
        if (wake_sock != kBadSock) {
            const char b = '!';
            ::sendto(wake_sock, &b, 1, 0, reinterpret_cast<const sockaddr*>(&wake_addr), sizeof(wake_addr));
        }
    }
};

State g_st;

uint32_t detect_lan_ipv4_be() {
    SockFd s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kBadSock) return 0;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    inet_pton(AF_INET, "8.8.8.8", &dst.sin_addr);
    uint32_t ip = 0;
    if (::connect(s, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) == 0) {
        sockaddr_in loc{};
        socklen_t len = sizeof(loc);
        if (::getsockname(s, reinterpret_cast<sockaddr*>(&loc), &len) == 0) ip = loc.sin_addr.s_addr;
    }
    close_sock(s);
    return ip;
}

void send_lan_endpoint() {
    SockFd s = kBadSock;
    sockaddr_in srv{};
    uint16_t seq = 0;
    {
        std::lock_guard lk(g_st.mu);
        if (!g_st.in_room || g_st.sock == kBadSock) return;
        s = g_st.sock;
        srv = g_st.srv_addr;
        seq = g_st.next_seq++;
    }
    sockaddr_in loc{};
    socklen_t len = sizeof(loc);
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&loc), &len) != 0 || loc.sin_port == 0) return;
    const uint32_t lan_ip = detect_lan_ipv4_be();
    uint8_t pkt[sizeof(Header) + 6]{};
    Header h{kMagic, kPeerLan, 0, seq};
    std::memcpy(pkt, &h, sizeof(h));
    std::memcpy(pkt + sizeof(h), &lan_ip, 4);
    std::memcpy(pkt + sizeof(h) + 4, &loc.sin_port, 2);
    ::sendto(s, reinterpret_cast<const char*>(pkt), sizeof(pkt), 0,
             reinterpret_cast<const sockaddr*>(&srv), sizeof(srv));
}

void send_p2p_pings() {
    SockFd s = kBadSock;
    int my_slot = 0;
    uint32_t my_pub_ip = 0;
    uint16_t ping_seq = 0;
    PeerEndpoint snap[4]{};
    {
        std::lock_guard lk(g_st.mu);
        if (!g_st.in_room || g_st.sock == kBadSock || g_st.force_relay) return;
        s = g_st.sock;
        my_slot = g_st.slot;
        my_pub_ip = g_st.my_pub_ip_be;
        ping_seq = g_st.next_seq++;
        if (ping_seq == 0) ping_seq = g_st.next_seq++;
        const auto now = std::chrono::steady_clock::now();
        for (int i = 0; i < 4; ++i) {
            if (g_st.peers[i].direct_ok &&
                (now - g_st.peers[i].last_pong >= std::chrono::milliseconds(routing::kP2pExpireMs))) {
                g_st.peers[i].direct_ok = false;
                g_st.peers[i].rtt_ms = -1;
            }
            if (i != my_slot && g_st.peers[i].present) {
                g_st.peers[i].last_ping_seq = ping_seq;
                g_st.peers[i].last_ping_sent = now;
            }
            snap[i] = g_st.peers[i];
        }
    }
    uint8_t pkt[sizeof(Header) + 1]{};
    Header h{kMagic, kP2pPing, 0, ping_seq};
    std::memcpy(pkt, &h, sizeof(h));
    pkt[sizeof(h)] = uint8_t(my_slot);
    for (int i = 0; i < 4; ++i) {
        if (i == my_slot || !snap[i].present) continue;
        if (snap[i].direct_ok) {
            ::sendto(s, reinterpret_cast<const char*>(pkt), sizeof(pkt), 0,
                     reinterpret_cast<const sockaddr*>(&snap[i].direct_addr), sizeof(sockaddr_in));
            continue;
        }
        if (snap[i].pub_addr.sin_addr.s_addr != 0 && snap[i].pub_addr.sin_port != 0) {
            ::sendto(s, reinterpret_cast<const char*>(pkt), sizeof(pkt), 0,
                     reinterpret_cast<const sockaddr*>(&snap[i].pub_addr), sizeof(sockaddr_in));
        }
        if (snap[i].has_heard && snap[i].heard_addr.sin_addr.s_addr != 0 && snap[i].heard_addr.sin_port != 0 &&
            (snap[i].heard_addr.sin_addr.s_addr != snap[i].pub_addr.sin_addr.s_addr ||
             snap[i].heard_addr.sin_port != snap[i].pub_addr.sin_port)) {
            ::sendto(s, reinterpret_cast<const char*>(pkt), sizeof(pkt), 0,
                     reinterpret_cast<const sockaddr*>(&snap[i].heard_addr), sizeof(sockaddr_in));
        }
        if (snap[i].lan_addr.sin_port != 0) {
            if (snap[i].lan_addr.sin_addr.s_addr != 0) {
                ::sendto(s, reinterpret_cast<const char*>(pkt), sizeof(pkt), 0,
                         reinterpret_cast<const sockaddr*>(&snap[i].lan_addr), sizeof(sockaddr_in));
            }
            if (my_pub_ip != 0 && snap[i].pub_addr.sin_addr.s_addr == my_pub_ip) {
                sockaddr_in lo{};
                lo.sin_family = AF_INET;
                lo.sin_port = snap[i].lan_addr.sin_port;
                inet_pton(AF_INET, "127.0.0.1", &lo.sin_addr);
                ::sendto(s, reinterpret_cast<const char*>(pkt), sizeof(pkt), 0,
                         reinterpret_cast<const sockaddr*>(&lo), sizeof(lo));
            }
        }
    }
}

void worker_loop() {
    std::vector<uint8_t> buf(65536);
    auto last_ka = std::chrono::steady_clock::now();
    auto last_p2p = std::chrono::steady_clock::now();
    while (g_st.worker_run.load()) {
        SockFd s = kBadSock;
        sockaddr_in srv{};
        bool send_ka = false;
        bool do_p2p = false;
        std::string code_copy;
        uint16_t ka_seq = 0;
        {
            std::lock_guard lk(g_st.mu);
            s = g_st.sock;
            srv = g_st.srv_addr;
            auto now = std::chrono::steady_clock::now();
            if (g_st.in_room && now - last_ka >= std::chrono::seconds(3)) {
                last_ka = now;
                send_ka = true;
                code_copy = g_st.room_code;
                ka_seq = g_st.next_seq++;
                g_st.ka_ping_seq = ka_seq;
                g_st.ka_ping_sent = now;
            }
            if (g_st.in_room && !g_st.force_relay &&
                now - last_p2p >= std::chrono::milliseconds(routing::kP2pPingIntervalMs)) {
                last_p2p = now;
                do_p2p = true;
            }
        }
        if (s == kBadSock) break;
        if (send_ka) {
            uint8_t pkt[sizeof(Header) + 8]{};
            Header h{kMagic, kKeepalive, 0, ka_seq};
            std::memcpy(pkt, &h, sizeof(h));
            std::strncpy(reinterpret_cast<char*>(pkt + sizeof(h)), code_copy.c_str(), 7);
            ::sendto(s, reinterpret_cast<const char*>(pkt), sizeof(pkt), 0,
                     reinterpret_cast<const sockaddr*>(&srv), sizeof(srv));
        }
        if (do_p2p) send_p2p_pings();

        sockaddr_in from{};
        socklen_t from_len = sizeof(from);
        const int n = ::recvfrom(s, reinterpret_cast<char*>(buf.data()), int(buf.size()), 0,
                                 reinterpret_cast<sockaddr*>(&from), &from_len);
        if (n < int(sizeof(Header))) continue;
        Header h{};
        std::memcpy(&h, buf.data(), sizeof(h));
        if (h.magic != kMagic) continue;
        const uint8_t* body = buf.data() + sizeof(Header);
        const size_t body_len = size_t(n) - sizeof(Header);

        if (h.type == kLdnRelay && body_len >= 2) {
            LdnItem item;
            item.src_slot = body[1];
            item.data.assign(body + 2, body + body_len);
            {
                std::lock_guard lk(g_st.mu);
                if (g_st.ldn_inbox.size() >= 64) g_st.ldn_inbox.pop_front();
                g_st.ldn_inbox.push_back(std::move(item));
            }
            g_st.ldn_cv.notify_all();
        } else if (h.type == kUdpRelay && body_len >= 6) {
            UdpItem item;
            item.src_slot = body[1];
            uint16_t src_port_be = 0, dst_port_be = 0;
            std::memcpy(&src_port_be, body + 2, 2);
            std::memcpy(&dst_port_be, body + 4, 2);
            item.src_port_be = src_port_be;
            item.data.assign(body + 6, body + body_len);
            std::lock_guard lk(g_st.mu);
            auto& q = g_st.udp_inbox[dst_port_be];
            if (q.size() >= 512) q.pop_front();
            q.push_back(std::move(item));
            g_st.signal_udp_wakeup_locked();
        } else if (h.type == kP2pPing && body_len >= 1) {
            const uint8_t src_slot = body[0];
            uint8_t my_slot = 0;
            bool need_probe = false;
            {
                std::lock_guard lk(g_st.mu);
                my_slot = uint8_t(g_st.slot);
                if (g_st.in_room && src_slot < 4 && src_slot != my_slot) {
                    auto& pe = g_st.peers[src_slot];
                    pe.present = true;
                    pe.has_heard = true;
                    pe.heard_addr = from;
                    need_probe = !pe.direct_ok;
                }
            }
            uint8_t pong[sizeof(Header) + 1]{};
            Header ph{kMagic, kP2pPong, 0, h.seq};
            std::memcpy(pong, &ph, sizeof(ph));
            pong[sizeof(ph)] = my_slot;
            ::sendto(s, reinterpret_cast<const char*>(pong), sizeof(pong), 0,
                     reinterpret_cast<const sockaddr*>(&from), sizeof(from));
            if (need_probe) {
                uint8_t probe[sizeof(Header) + 1]{};
                Header qh{kMagic, kP2pPing, 0, 0};
                std::memcpy(probe, &qh, sizeof(qh));
                probe[sizeof(qh)] = my_slot;
                ::sendto(s, reinterpret_cast<const char*>(probe), sizeof(probe), 0,
                         reinterpret_cast<const sockaddr*>(&from), sizeof(from));
            }
        } else if (h.type == kP2pPong && body_len >= 1) {
            const uint8_t src_slot = body[0];
            bool log_new = false;
            {
                std::lock_guard lk(g_st.mu);
                if (g_st.in_room && !g_st.force_relay && src_slot < 4 && src_slot != uint8_t(g_st.slot)) {
                    auto& pe = g_st.peers[src_slot];
                    const auto now = std::chrono::steady_clock::now();
                    pe.present = true;
                    pe.direct_addr = from;
                    pe.direct_ok = true;
                    pe.last_pong = now;
                    if (h.seq != 0 && h.seq == pe.last_ping_seq && pe.last_ping_sent.time_since_epoch().count() != 0) {
                        const int ms = int(std::chrono::duration_cast<std::chrono::milliseconds>(
                                               now - pe.last_ping_sent)
                                               .count());
                        pe.rtt_ms = std::clamp(ms, 1, 9999);
                    }
                    if (!pe.logged_direct) {
                        pe.logged_direct = true;
                        log_new = true;
                    }
                }
            }
            if (log_new) {
                char ipbuf[32]{};
                inet_ntop(AF_INET, &from.sin_addr, ipbuf, sizeof(ipbuf));
                log("lobby: P2P direct link established with slot %u (%s:%u)", unsigned(src_slot), ipbuf,
                    unsigned(ntohs(from.sin_port)));
            }
        } else if (h.type == kPeerList && body_len >= 1) {
            const uint8_t cnt = body[0];
            bool seen[4]{};
            {
                std::lock_guard lk(g_st.mu);
                size_t off = 1;
                for (uint8_t i = 0; i < cnt && off + 13 <= body_len; ++i, off += 13) {
                    const uint8_t sl = body[off];
                    if (sl >= 4) continue;
                    seen[sl] = true;
                    uint32_t pub_ip = 0, lan_ip = 0;
                    uint16_t pub_port = 0, lan_port = 0;
                    std::memcpy(&pub_ip, body + off + 1, 4);
                    std::memcpy(&pub_port, body + off + 5, 2);
                    std::memcpy(&lan_ip, body + off + 7, 4);
                    std::memcpy(&lan_port, body + off + 11, 2);
                    if (sl == uint8_t(g_st.slot)) {
                        g_st.my_pub_ip_be = pub_ip;
                        continue;
                    }
                    auto& pe = g_st.peers[sl];
                    pe.present = true;
                    pe.pub_addr.sin_family = AF_INET;
                    pe.pub_addr.sin_addr.s_addr = pub_ip;
                    pe.pub_addr.sin_port = pub_port;
                    pe.lan_addr.sin_family = AF_INET;
                    pe.lan_addr.sin_addr.s_addr = lan_ip;
                    pe.lan_addr.sin_port = lan_port;
                }
                for (int sl = 0; sl < 4; ++sl) {
                    if (!seen[sl]) g_st.peers[sl] = PeerEndpoint{};
                }
            }
            send_p2p_pings();
        } else if (h.type == kKeepaliveAck && body_len >= 2) {
            std::lock_guard lk(g_st.mu);
            if (h.flags != 0) {
                g_st.in_room = false;
                g_st.room_code.clear();
                g_st.last_error = "Room closed by host.";
                log("lobby: disconnected (room closed by host)");
            } else {
                g_st.players = body[0];
                g_st.max_players = body[1];
                if (h.seq == g_st.ka_ping_seq && g_st.ka_ping_sent.time_since_epoch().count() != 0) {
                    const int rtt = int(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - g_st.ka_ping_sent).count());
                    g_st.relay_ping_ms = std::clamp(rtt, 1, 9999);
                }
            }
        } else if (h.type == kRoomJoined || h.type == kRoomList) {
            std::lock_guard lk(g_st.mu);
            if (g_st.rpc_expect_seq == h.seq) {
                g_st.rpc_reply_type = h.type;
                g_st.rpc_reply_flags = h.flags;
                g_st.rpc_reply_body.assign(body, body + body_len);
                g_st.rpc_ready = true;
                g_st.rpc_cv.notify_all();
            }
        } else if (h.type == kScanPublicResp && body_len >= 8) {
            std::lock_guard lk(g_st.mu);
            if (g_st.scan_collecting && g_st.scan_seq == h.seq) {
                g_st.scan_bodies.emplace_back(body, body + body_len);
            }
        }
    }
}

bool ensure_socket_started(std::string& out_error) {
    ensure_wsa();
    std::string host;
    uint16_t port = kDefaultPort;
    {
        std::lock_guard lk(g_st.mu);
        g_st.init_env_locked();
        if (g_st.sock != kBadSock && g_st.worker_run.load()) return true;
        host = g_st.srv_host;
        port = g_st.srv_port;
    }
    sockaddr_in srv{};
    if (!resolve_server(host, port, srv)) {
        out_error = "Could not resolve lobby server: " + host;
        return false;
    }
    SockFd s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kBadSock) {
        out_error = "Failed to open UDP socket.";
        return false;
    }
#if defined(_WIN32)
    DWORD tv = 150;
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    timeval tv{0, 150000};
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    int rcvbuf = 1024 * 1024;
    ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));

    SockFd ws = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in waddr{};
    if (ws != kBadSock) {
#if defined(_WIN32)
        u_long nb = 1;
        ioctlsocket(ws, FIONBIO, &nb);
#else
        int fl = fcntl(ws, F_GETFL, 0);
        if (fl >= 0) fcntl(ws, F_SETFL, fl | O_NONBLOCK);
#endif
        waddr.sin_family = AF_INET;
        waddr.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &waddr.sin_addr);
        if (::bind(ws, reinterpret_cast<const sockaddr*>(&waddr), sizeof(waddr)) == 0) {
            socklen_t wlen = sizeof(waddr);
            ::getsockname(ws, reinterpret_cast<sockaddr*>(&waddr), &wlen);
        } else {
            close_sock(ws);
            ws = kBadSock;
        }
    }

    {
        std::lock_guard lk(g_st.mu);
        g_st.sock = s;
        g_st.srv_addr = srv;
        g_st.wake_sock = ws;
        g_st.wake_addr = waddr;
        g_st.worker_run.store(true);
    }
    g_st.worker = std::thread(worker_loop);
    return true;
}

bool rpc_call(uint8_t type, uint8_t flags, const std::vector<uint8_t>& body, uint8_t expected_reply,
              std::vector<uint8_t>& out_reply, std::string& out_error) {
    if (!ensure_socket_started(out_error)) return false;

    uint16_t seq = 0;
    SockFd s = kBadSock;
    sockaddr_in srv{};
    {
        std::lock_guard lk(g_st.mu);
        seq = g_st.next_seq++;
        if (seq == 0) seq = g_st.next_seq++;
        g_st.rpc_expect_seq = seq;
        g_st.rpc_ready = false;
        g_st.rpc_reply_body.clear();
        s = g_st.sock;
        srv = g_st.srv_addr;
    }

    std::vector<uint8_t> pkt(sizeof(Header) + body.size());
    Header h{kMagic, type, flags, seq};
    std::memcpy(pkt.data(), &h, sizeof(h));
    if (!body.empty()) std::memcpy(pkt.data() + sizeof(h), body.data(), body.size());

    // Send up to 3 attempts within 3.0s total for UDP reliability.
    for (int attempt = 0; attempt < 3; ++attempt) {
        ::sendto(s, reinterpret_cast<const char*>(pkt.data()), int(pkt.size()), 0,
                 reinterpret_cast<const sockaddr*>(&srv), sizeof(srv));
        std::unique_lock lk(g_st.mu);
        if (g_st.rpc_cv.wait_for(lk, std::chrono::milliseconds(1000), [&] { return g_st.rpc_ready; })) {
            if (g_st.rpc_reply_type == expected_reply) {
                out_reply = std::move(g_st.rpc_reply_body);
                return true;
            }
            out_error = "Unexpected response from lobby server.";
            return false;
        }
    }
    out_error = "Lobby server did not respond (check server address/port).";
    return false;
}

}  // namespace

void set_server(const std::string& host, uint16_t port) {
    leave_room();
    g_st.stop_worker();
    std::lock_guard lk(g_st.mu);
    g_st.srv_env_loaded = true;
    g_st.srv_host = host.empty() ? "77.113.253.141" : host;
    g_st.srv_port = port ? port : kDefaultPort;
    g_st.ping_generation.fetch_add(1, std::memory_order_relaxed);
    g_st.relay_ping_ms = -1;
    g_st.last_ping_probe = {};
    g_st.last_error.clear();
}

void set_server_address(const std::string& addr) {
    auto trim = [](std::string s) {
        auto is_ws = [](char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
        size_t start = 0;
        while (start < s.size() && is_ws(s[start])) ++start;
        size_t end = s.size();
        while (end > start && is_ws(s[end - 1])) --end;
        return s.substr(start, end - start);
    };
    std::string s = trim(addr);
    if (s.empty()) {
        if (const char* e = std::getenv("NX_LOBBY_SERVER"); e && *e) {
            s = trim(e);
        }
    }
    if (s.empty()) {
        set_server("77.113.253.141", kDefaultPort);
        return;
    }
    std::string host = s;
    uint16_t port = kDefaultPort;
    const size_t colon = s.rfind(':');
    if (colon != std::string::npos && colon > 0 && colon + 1 < s.size()) {
        const std::string suffix = s.substr(colon + 1);
        bool all_digits = true;
        for (char ch : suffix) {
            if (ch < '0' || ch > '9') {
                all_digits = false;
                break;
            }
        }
        if (all_digits && suffix.size() <= 5) {
            const int p = std::atoi(suffix.c_str());
            if (p >= 1 && p <= 65535) {
                host = trim(s.substr(0, colon));
                port = uint16_t(p);
            }
        }
    }
    set_server(host, port);
}

std::string server_host() {
    std::lock_guard lk(g_st.mu);
    g_st.init_env_locked();
    return g_st.srv_host;
}

uint16_t server_port() {
    std::lock_guard lk(g_st.mu);
    g_st.init_env_locked();
    return g_st.srv_port;
}

void set_direct_peer(const std::string& ip) {
    std::lock_guard lk(g_st.mu);
    g_st.init_env_locked();
    g_st.direct_ip = ip;
}

std::string direct_peer() {
    std::lock_guard lk(g_st.mu);
    g_st.init_env_locked();
    return g_st.direct_ip;
}
void set_private_mode(bool enabled) {
    std::lock_guard lk(g_st.mu);
    g_st.private_mode = enabled;
}

bool private_mode() {
    std::lock_guard lk(g_st.mu);
    return g_st.private_mode;
}

void set_force_relay(bool enabled) {
    bool changed = false;
    {
        std::lock_guard lk(g_st.mu);
        if (g_st.force_relay != enabled) {
            g_st.force_relay = enabled;
            changed = true;
            if (enabled) {
                for (auto& pe : g_st.peers) {
                    pe.direct_ok = false;
                    pe.logged_direct = false;
                    pe.rtt_ms = -1;
                }
            }
        }
    }
    if (changed) {
        log(enabled ? "lobby: direct P2P disabled (Force Relay enabled)" : "lobby: direct P2P re-enabled");
    }
}

bool force_relay() {
    std::lock_guard lk(g_st.mu);
    g_st.init_env_locked();
    return g_st.force_relay;
}

bool create_room(const std::string& host_name, bool is_private, int max_players, std::string& out_error) {
    std::vector<uint8_t> body(33, 0);
    body[0] = uint8_t(std::clamp(max_players, 2, 4));
    std::strncpy(reinterpret_cast<char*>(body.data() + 1), host_name.empty() ? "Host" : host_name.c_str(), 31);

    std::vector<uint8_t> reply;
    if (!rpc_call(kCreateRoom, is_private ? 1 : 0, body, kRoomJoined, reply, out_error)) {
        std::lock_guard lk(g_st.mu);
        g_st.last_error = out_error;
        return false;
    }
    if (reply.size() < 12 || reply[0] != 0) {
        out_error = "Server refused room creation.";
        std::lock_guard lk(g_st.mu);
        g_st.last_error = out_error;
        return false;
    }
    char code_buf[9]{};
    std::memcpy(code_buf, reply.data() + 2, 8);
    {
        std::lock_guard lk(g_st.mu);
        g_st.in_room = true;
        g_st.is_host = true;
        g_st.is_private = is_private;
        g_st.slot = reply[1];
        g_st.room_code = code_buf;
        g_st.players = reply[10];
        g_st.max_players = reply[11];
        g_st.last_error.clear();
        g_st.ldn_inbox.clear();
        g_st.udp_inbox.clear();
        g_st.my_pub_ip_be = 0;
        for (auto& p : g_st.peers) p = PeerEndpoint{};
    }
    send_lan_endpoint();
    log("lobby: created %s room %s (slot 0, max %d players)", is_private ? "private" : "public", code_buf,
        int(reply[11]));
    return true;
}

bool join_room(const std::string& code, const std::string& player_name, std::string& out_error) {
    std::string clean;
    for (char ch : code) {
        if (std::isalnum(static_cast<unsigned char>(ch)))
            clean.push_back(char(std::toupper(static_cast<unsigned char>(ch))));
    }
    if (clean.empty()) {
        out_error = "Enter a room code first.";
        return false;
    }
    std::vector<uint8_t> body(40, 0);
    std::strncpy(reinterpret_cast<char*>(body.data()), clean.c_str(), 7);
    std::strncpy(reinterpret_cast<char*>(body.data() + 8), player_name.empty() ? "Player" : player_name.c_str(), 31);

    std::vector<uint8_t> reply;
    if (!rpc_call(kJoinRoom, 0, body, kRoomJoined, reply, out_error)) {
        std::lock_guard lk(g_st.mu);
        g_st.last_error = out_error;
        return false;
    }
    if (reply.size() < 12) {
        out_error = "Invalid server reply.";
        return false;
    }
    if (reply[0] == 1) {
        out_error = "Room code '" + clean + "' not found.";
        std::lock_guard lk(g_st.mu);
        g_st.last_error = out_error;
        return false;
    }
    if (reply[0] == 2) {
        out_error = "Room '" + clean + "' is full.";
        std::lock_guard lk(g_st.mu);
        g_st.last_error = out_error;
        return false;
    }
    if (reply[0] != 0) {
        out_error = "Could not join room.";
        return false;
    }
    char code_buf[9]{};
    std::memcpy(code_buf, reply.data() + 2, 8);
    {
        std::lock_guard lk(g_st.mu);
        g_st.in_room = true;
        g_st.is_host = (reply[1] == 0);
        g_st.is_private = false;
        g_st.slot = reply[1];
        g_st.room_code = code_buf;
        g_st.players = reply[10];
        g_st.max_players = reply[11];
        g_st.last_error.clear();
        g_st.ldn_inbox.clear();
        g_st.udp_inbox.clear();
        g_st.my_pub_ip_be = 0;
        for (auto& p : g_st.peers) p = PeerEndpoint{};
    }
    send_lan_endpoint();
    log("lobby: joined room %s (slot %d, %d/%d players)", code_buf, int(reply[1]), int(reply[10]), int(reply[11]));
    return true;
}

void leave_room() {
    SockFd s = kBadSock;
    sockaddr_in srv{};
    bool was_in = false;
    uint16_t seq = 0;
    {
        std::lock_guard lk(g_st.mu);
        was_in = g_st.in_room;
        s = g_st.sock;
        srv = g_st.srv_addr;
        seq = g_st.next_seq++;
        g_st.in_room = false;
        g_st.is_host = false;
        g_st.room_code.clear();
        g_st.players = 0;
        g_st.ldn_inbox.clear();
        g_st.udp_inbox.clear();
    }
    if (was_in && s != kBadSock) {
        Header h{kMagic, kLeaveRoom, 0, seq};
        ::sendto(s, reinterpret_cast<const char*>(&h), sizeof(h), 0,
                 reinterpret_cast<const sockaddr*>(&srv), sizeof(srv));
        log("lobby: left room");
    }
}

bool refresh_rooms(std::vector<RoomEntry>& out_rooms, std::string& out_error) {
    out_rooms.clear();
    std::vector<uint8_t> reply;
    if (!rpc_call(kListRooms, 0, {}, kRoomList, reply, out_error)) {
        std::lock_guard lk(g_st.mu);
        g_st.last_error = out_error;
        return false;
    }
    if (reply.empty()) return true;
    const uint8_t count = reply[0];
    size_t off = 1;
    for (uint8_t i = 0; i < count && off + 44 <= reply.size(); ++i) {
        RoomEntry e;
        char cbuf[9]{}, nbuf[33]{};
        std::memcpy(cbuf, reply.data() + off, 8);
        std::memcpy(nbuf, reply.data() + off + 8, 32);
        e.code = cbuf;
        e.host_name = nbuf;
        e.players = reply[off + 40];
        e.max_players = reply[off + 41];
        out_rooms.push_back(std::move(e));
        off += 44;
    }
    std::lock_guard lk(g_st.mu);
    g_st.last_error.clear();
    return true;
}

LobbyStatus status() {
    std::lock_guard lk(g_st.mu);
    g_st.init_env_locked();
    LobbyStatus st;
    st.in_room = g_st.in_room;
    st.is_host = g_st.is_host;
    st.is_private = g_st.is_private;
    st.slot = g_st.slot;
    st.players = g_st.players;
    st.max_players = g_st.max_players;
    st.virtual_ip_be = g_st.in_room ? slot_to_virtual_ip_be(g_st.slot) : 0;
    st.room_code = g_st.room_code;
    st.server_host = g_st.srv_host;
    st.server_port = g_st.srv_port;
    st.relay_ping_ms = g_st.relay_ping_ms;
    st.relay_ping_testing = g_st.ping_probe_busy.load(std::memory_order_relaxed);
    st.force_relay = g_st.force_relay;
    if (g_st.in_room) {
        const auto now = std::chrono::steady_clock::now();
        for (int i = 0; i < 4; ++i) {
            if (i == g_st.slot || !g_st.peers[i].present) continue;
            const auto& pe = g_st.peers[i];
            ++st.total_peer_count;
            const int64_t elapsed_ms =
                pe.last_pong.time_since_epoch().count() != 0
                    ? std::chrono::duration_cast<std::chrono::milliseconds>(now - pe.last_pong).count()
                    : -1;
            const bool is_direct = routing::decide_route(g_st.force_relay, pe.present, pe.direct_ok, elapsed_ms) !=
                                   routing::Route::RelayOnly;
            if (is_direct) ++st.direct_peer_count;
            st.peers[i].present = true;
            st.peers[i].direct_p2p = is_direct;
            st.peers[i].rtt_ms = is_direct ? pe.rtt_ms : -1;
        }
    }
    st.last_error = g_st.last_error;
    return st;
}

void probe_relay_ping(bool force) {
    std::string host;
    uint16_t port = kDefaultPort;
    uint64_t gen = 0;
    uint16_t seq = 0;
    {
        std::lock_guard lk(g_st.mu);
        g_st.init_env_locked();
        const auto now = std::chrono::steady_clock::now();
        if (!force && g_st.relay_ping_ms >= 0 && now - g_st.last_ping_probe < std::chrono::seconds(5)) return;
        bool expected = false;
        if (!g_st.ping_probe_busy.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
        host = g_st.srv_host;
        port = g_st.srv_port;
        gen = g_st.ping_generation.load(std::memory_order_relaxed);
        seq = g_st.next_seq++;
        g_st.last_ping_probe = now;
    }

    std::thread([host, port, gen, seq]() {
        int rtt = -2;
        sockaddr_in srv{};
        if (resolve_server(host, port, srv)) {
            SockFd s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (s != kBadSock) {
#if defined(_WIN32)
                DWORD tv = 1200;
                ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
                timeval tv{1, 200000};
                ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
                uint8_t pkt[sizeof(Header) + 8]{};
                Header h{kMagic, kKeepalive, 0, seq};
                std::memcpy(pkt, &h, sizeof(h));
                const auto t0 = std::chrono::steady_clock::now();
                if (::sendto(s, reinterpret_cast<const char*>(pkt), sizeof(pkt), 0,
                             reinterpret_cast<const sockaddr*>(&srv), sizeof(srv)) == int(sizeof(pkt))) {
                    uint8_t resp[256];
                    for (int attempt = 0; attempt < 4; ++attempt) {
                        sockaddr_in from{};
                        socklen_t flen = sizeof(from);
                        const int n = ::recvfrom(s, reinterpret_cast<char*>(resp), sizeof(resp), 0,
                                                 reinterpret_cast<sockaddr*>(&from), &flen);
                        if (n < int(sizeof(Header))) break;
                        Header rh{};
                        std::memcpy(&rh, resp, sizeof(rh));
                        if (rh.magic == kMagic && rh.type == kKeepaliveAck && rh.seq == seq) {
                            const int ms = int(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0).count());
                            rtt = std::clamp(ms, 1, 9999);
                            break;
                        }
                    }
                }
                close_sock(s);
            }
        }
        {
            std::lock_guard lk(g_st.mu);
            if (g_st.ping_generation.load(std::memory_order_relaxed) == gen) {
                g_st.relay_ping_ms = rtt;
            }
        }
        g_st.ping_probe_busy.store(false, std::memory_order_release);
    }).detach();
}

bool active() {
    std::lock_guard lk(g_st.mu);
    return g_st.in_room;
}

uint32_t slot_to_virtual_ip_be(int slot) {
    const uint8_t octets[4] = {10, 114, 0, uint8_t(1 + std::clamp(slot, 0, 7))};
    uint32_t ip = 0;
    std::memcpy(&ip, octets, 4);
    return ip;
}

bool is_virtual_ip_be(uint32_t ip_be, uint8_t& out_slot) {
    uint8_t o[4];
    std::memcpy(o, &ip_be, 4);
    if (o[0] != 10 || o[1] != 114 || o[2] != 0) return false;
    if (o[3] == 255) {
        out_slot = 0xFF;
        return true;
    }
    if (o[3] >= 1 && o[3] <= 8) {
        out_slot = uint8_t(o[3] - 1);
        return true;
    }
    return false;
}

bool send_ldn(uint8_t dst_slot, const void* data, size_t len) {
    SockFd s = kBadSock;
    sockaddr_in srv{};
    uint16_t seq = 0;
    {
        std::lock_guard lk(g_st.mu);
        if (!g_st.in_room || g_st.sock == kBadSock) return false;
        s = g_st.sock;
        srv = g_st.srv_addr;
        seq = g_st.next_seq++;
    }
    std::vector<uint8_t> pkt(sizeof(Header) + 2 + len);
    Header h{kMagic, kLdnRelay, 0, seq};
    std::memcpy(pkt.data(), &h, sizeof(h));
    pkt[sizeof(h)] = dst_slot;
    pkt[sizeof(h) + 1] = 0;
    if (len && data) std::memcpy(pkt.data() + sizeof(h) + 2, data, len);
    return ::sendto(s, reinterpret_cast<const char*>(pkt.data()), int(pkt.size()), 0,
                    reinterpret_cast<const sockaddr*>(&srv), sizeof(srv)) > 0;
}

bool pop_ldn(uint8_t& out_src_slot, std::vector<uint8_t>& out_data, int timeout_ms) {
    std::unique_lock lk(g_st.mu);
    if (g_st.ldn_inbox.empty() && timeout_ms > 0) {
        g_st.ldn_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return !g_st.ldn_inbox.empty(); });
    }
    if (g_st.ldn_inbox.empty()) return false;
    LdnItem item = std::move(g_st.ldn_inbox.front());
    g_st.ldn_inbox.pop_front();
    out_src_slot = item.src_slot;
    out_data = std::move(item.data);
    return true;
}

bool send_udp(uint8_t dst_slot, uint16_t src_port_be, uint16_t dst_port_be, const void* data, size_t len) {
    SockFd s = kBadSock;
    sockaddr_in srv{};
    uint16_t seq = 0;
    uint8_t my_slot = 0;
    bool use_direct_single = false;
    bool backup_relay_single = false;
    sockaddr_in direct_single{};
    std::vector<sockaddr_in> direct_bcast;
    bool need_relay_bcast = false;
    {
        std::lock_guard lk(g_st.mu);
        if (!g_st.in_room || g_st.sock == kBadSock) return false;
        s = g_st.sock;
        srv = g_st.srv_addr;
        seq = g_st.next_seq++;
        my_slot = uint8_t(g_st.slot);
        const auto now = std::chrono::steady_clock::now();
        auto route_for = [&](const PeerEndpoint& pe) {
            const int64_t elapsed_ms =
                pe.last_pong.time_since_epoch().count() != 0
                    ? std::chrono::duration_cast<std::chrono::milliseconds>(now - pe.last_pong).count()
                    : -1;
            return routing::decide_route(g_st.force_relay, pe.present, pe.direct_ok, elapsed_ms);
        };
        if (dst_slot < 4) {
            const auto r = route_for(g_st.peers[dst_slot]);
            if (r == routing::Route::DirectOnly || r == routing::Route::DirectWithRelayBackup) {
                use_direct_single = true;
                direct_single = g_st.peers[dst_slot].direct_addr;
                backup_relay_single = (r == routing::Route::DirectWithRelayBackup);
            }
        } else if (dst_slot == 0xFF) {
            for (int i = 0; i < 4; ++i) {
                if (i == my_slot || !g_st.peers[i].present) continue;
                const auto r = route_for(g_st.peers[i]);
                if (r == routing::Route::DirectOnly || r == routing::Route::DirectWithRelayBackup) {
                    direct_bcast.push_back(g_st.peers[i].direct_addr);
                    if (r == routing::Route::DirectWithRelayBackup) need_relay_bcast = true;
                } else {
                    need_relay_bcast = true;
                }
            }
            if (direct_bcast.empty()) need_relay_bcast = true;
        }
    }
    std::vector<uint8_t> pkt(sizeof(Header) + 6 + len);
    Header h{kMagic, kUdpRelay, 0, seq};
    std::memcpy(pkt.data(), &h, sizeof(h));
    pkt[sizeof(h)] = dst_slot;
    pkt[sizeof(h) + 1] = my_slot;
    std::memcpy(pkt.data() + sizeof(h) + 2, &src_port_be, 2);
    std::memcpy(pkt.data() + sizeof(h) + 4, &dst_port_be, 2);
    if (len && data) std::memcpy(pkt.data() + sizeof(h) + 6, data, len);
    if (use_direct_single) {
        const bool ok_dir = ::sendto(s, reinterpret_cast<const char*>(pkt.data()), int(pkt.size()), 0,
                                     reinterpret_cast<const sockaddr*>(&direct_single), sizeof(direct_single)) > 0;
        if (backup_relay_single) {
            const bool ok_rel = ::sendto(s, reinterpret_cast<const char*>(pkt.data()), int(pkt.size()), 0,
                                         reinterpret_cast<const sockaddr*>(&srv), sizeof(srv)) > 0;
            return ok_dir || ok_rel;
        }
        return ok_dir;
    }
    if (dst_slot == 0xFF && !direct_bcast.empty()) {
        bool ok = false;
        for (const auto& addr : direct_bcast) {
            if (::sendto(s, reinterpret_cast<const char*>(pkt.data()), int(pkt.size()), 0,
                         reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) > 0) ok = true;
        }
        if (need_relay_bcast) {
            if (::sendto(s, reinterpret_cast<const char*>(pkt.data()), int(pkt.size()), 0,
                         reinterpret_cast<const sockaddr*>(&srv), sizeof(srv)) > 0) ok = true;
        }
        return ok;
    }
    return ::sendto(s, reinterpret_cast<const char*>(pkt.data()), int(pkt.size()), 0,
                    reinterpret_cast<const sockaddr*>(&srv), sizeof(srv)) > 0;
}

intptr_t udp_wakeup_fd() {
    std::lock_guard lk(g_st.mu);
    return (g_st.wake_sock != kBadSock) ? intptr_t(g_st.wake_sock) : intptr_t(-1);
}

void drain_udp_wakeup() {
    SockFd ws = kBadSock;
    {
        std::lock_guard lk(g_st.mu);
        ws = g_st.wake_sock;
    }
    if (ws == kBadSock) return;
    char tmp[64];
    while (::recv(ws, tmp, sizeof(tmp), 0) > 0) {}
}

bool has_udp_for_port(uint16_t local_port_be) {
    std::lock_guard lk(g_st.mu);
    auto it = g_st.udp_inbox.find(local_port_be);
    return it != g_st.udp_inbox.end() && !it->second.empty();
}

bool pop_udp_for_port(uint16_t local_port_be, uint8_t& out_src_slot, uint16_t& out_src_port_be,
                      std::vector<uint8_t>& out_data) {
    std::lock_guard lk(g_st.mu);
    auto it = g_st.udp_inbox.find(local_port_be);
    if (it == g_st.udp_inbox.end() || it->second.empty()) return false;
    UdpItem item = std::move(it->second.front());
    it->second.pop_front();
    out_src_slot = item.src_slot;
    out_src_port_be = item.src_port_be;
    out_data = std::move(item.data);
    return true;
}

bool publish_ldn_info(const void* net_info_raw, size_t size) {
    if (!net_info_raw || size == 0) return false;
    SockFd s = kBadSock;
    sockaddr_in srv{};
    uint16_t seq = 0;
    {
        std::lock_guard lk(g_st.mu);
        if (!g_st.in_room || !g_st.is_host || g_st.sock == kBadSock) return false;
        s = g_st.sock;
        srv = g_st.srv_addr;
        seq = g_st.next_seq++;
    }
    std::vector<uint8_t> pkt(sizeof(Header) + size);
    Header h{kMagic, kSetLdnInfo, 0, seq};
    std::memcpy(pkt.data(), &h, sizeof(h));
    std::memcpy(pkt.data() + sizeof(h), net_info_raw, size);
    return ::sendto(s, reinterpret_cast<const char*>(pkt.data()), int(pkt.size()), 0,
                    reinterpret_cast<const sockaddr*>(&srv), sizeof(srv)) > 0;
}

bool scan_public_ldn(std::vector<std::pair<std::string, std::vector<uint8_t>>>& out_rooms,
                     std::string& out_error) {
    out_rooms.clear();
    if (!ensure_socket_started(out_error)) return false;

    uint16_t seq = 0;
    SockFd s = kBadSock;
    sockaddr_in srv{};
    {
        std::lock_guard lk(g_st.mu);
        seq = g_st.next_seq++;
        if (seq == 0) seq = g_st.next_seq++;
        s = g_st.sock;
        srv = g_st.srv_addr;
        g_st.scan_collecting = true;
        g_st.scan_seq = seq;
        g_st.scan_bodies.clear();
    }

    Header h{kMagic, kScanPublic, 0, seq};
    for (int attempt = 0; attempt < 2; ++attempt) {
        ::sendto(s, reinterpret_cast<const char*>(&h), sizeof(h), 0,
                 reinterpret_cast<const sockaddr*>(&srv), sizeof(srv));
        std::this_thread::sleep_for(std::chrono::milliseconds(160));
        std::lock_guard lk(g_st.mu);
        if (!g_st.scan_bodies.empty()) break;
    }

    std::lock_guard lk(g_st.mu);
    g_st.scan_collecting = false;
    for (const auto& b : g_st.scan_bodies) {
        if (b.size() <= 8) continue;
        size_t code_len = 0;
        while (code_len < 8 && b[code_len] != 0) ++code_len;
        std::string code(reinterpret_cast<const char*>(b.data()), code_len);
        std::vector<uint8_t> net_info(b.begin() + 8, b.end());
        out_rooms.emplace_back(std::move(code), std::move(net_info));
    }
    g_st.scan_bodies.clear();
    return true;
}

}  // namespace nx::lobby
