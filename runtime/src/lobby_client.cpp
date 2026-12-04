// Online Lobby & UDP Relay Client (MPLB v1 protocol, matching tools/lobby_server.py).
// Provides public room browsing, 6-char room codes, LDN relay, and virtual 10.114.0.x UDP tunneling
// for Mario Party Superstars multiplayer without VPNs or port forwarding.
#include "lobby_client.h"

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
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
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

struct State {
    std::mutex mu;
    std::condition_variable ldn_cv;
    std::condition_variable rpc_cv;

    std::string srv_host = "77.113.253.141";
    uint16_t srv_port = kDefaultPort;
    bool srv_env_loaded = false;
    std::string direct_ip;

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
    std::atomic<bool> worker_run{false};
    std::thread worker;
    uint16_t next_seq = 1;

    // Pending RPC reply
    uint16_t rpc_expect_seq = 0;
    uint8_t rpc_reply_type = 0;
    uint8_t rpc_reply_flags = 0;
    std::vector<uint8_t> rpc_reply_body;
    bool rpc_ready = false;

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
    }

    void stop_worker() {
        worker_run.store(false);
        SockFd s = kBadSock;
        {
            std::lock_guard lk(mu);
            s = sock;
            sock = kBadSock;
        }
        close_sock(s);
        if (worker.joinable()) worker.join();
    }
};

State g_st;

void worker_loop() {
    std::vector<uint8_t> buf(65536);
    auto last_ka = std::chrono::steady_clock::now();
    while (g_st.worker_run.load()) {
        SockFd s = kBadSock;
        sockaddr_in srv{};
        bool send_ka = false;
        std::string code_copy;
        uint16_t ka_seq = 0;
        {
            std::lock_guard lk(g_st.mu);
            s = g_st.sock;
            srv = g_st.srv_addr;
            auto now = std::chrono::steady_clock::now();
            if (g_st.in_room && now - last_ka >= std::chrono::seconds(4)) {
                last_ka = now;
                send_ka = true;
                code_copy = g_st.room_code;
                ka_seq = g_st.next_seq++;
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
            if (q.size() >= 128) q.pop_front();
            q.push_back(std::move(item));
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

    {
        std::lock_guard lk(g_st.mu);
        g_st.sock = s;
        g_st.srv_addr = srv;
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

    // Send up to 2 attempts within 1.4s total for UDP reliability.
    for (int attempt = 0; attempt < 2; ++attempt) {
        ::sendto(s, reinterpret_cast<const char*>(pkt.data()), int(pkt.size()), 0,
                 reinterpret_cast<const sockaddr*>(&srv), sizeof(srv));
        std::unique_lock lk(g_st.mu);
        if (g_st.rpc_cv.wait_for(lk, std::chrono::milliseconds(700), [&] { return g_st.rpc_ready; })) {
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
    g_st.last_error.clear();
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
    }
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
    }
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
    st.last_error = g_st.last_error;
    return st;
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
    {
        std::lock_guard lk(g_st.mu);
        if (!g_st.in_room || g_st.sock == kBadSock) return false;
        s = g_st.sock;
        srv = g_st.srv_addr;
        seq = g_st.next_seq++;
    }
    std::vector<uint8_t> pkt(sizeof(Header) + 6 + len);
    Header h{kMagic, kUdpRelay, 0, seq};
    std::memcpy(pkt.data(), &h, sizeof(h));
    pkt[sizeof(h)] = dst_slot;
    pkt[sizeof(h) + 1] = 0;
    std::memcpy(pkt.data() + sizeof(h) + 2, &src_port_be, 2);
    std::memcpy(pkt.data() + sizeof(h) + 4, &dst_port_be, 2);
    if (len && data) std::memcpy(pkt.data() + sizeof(h) + 6, data, len);
    return ::sendto(s, reinterpret_cast<const char*>(pkt.data()), int(pkt.size()), 0,
                    reinterpret_cast<const sockaddr*>(&srv), sizeof(srv)) > 0;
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

}  // namespace nx::lobby
