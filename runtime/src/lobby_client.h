#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace nx::lobby {

struct RoomEntry {
    std::string code;
    std::string host_name;
    int players = 0;
    int max_players = 4;
};

struct PeerStatus {
    bool present = false;
    bool direct_p2p = false;
    int rtt_ms = -1;  // -1 unknown or via relay, >= 1 direct P2P RTT in ms
};

struct LobbyStatus {
    bool in_room = false;
    bool is_host = false;
    bool is_private = false;
    int slot = 0;
    int players = 0;
    int max_players = 4;
    uint32_t virtual_ip_be = 0;
    std::string room_code;
    std::string server_host;
    uint16_t server_port = 49153;
    int relay_ping_ms = -1;  // -1 unknown, -2 unreachable, >= 0 RTT in ms
    bool relay_ping_testing = false;
    bool force_relay = false;
    int direct_peer_count = 0;
    int total_peer_count = 0;
    PeerStatus peers[4]{};
    std::string last_error;
};

// Configure Lobby/Relay server address (also initialized from NX_LOBBY_SERVER=host[:port]).
void set_server(const std::string& host, uint16_t port);
void set_server_address(const std::string& addr);
std::string server_host();
uint16_t server_port();

// Runtime Direct IP override for LAN/VPN (replaces needing NX_LDN_PEER env var).
void set_direct_peer(const std::string& ip);
std::string direct_peer();
void set_private_mode(bool enabled);
bool private_mode();
void set_force_relay(bool enabled);
bool force_relay();

// Room lifecycle (blocking up to ~1.5s on UDP RPC; safe to call from UI/worker).
bool create_room(const std::string& host_name, bool is_private, int max_players, std::string& out_error);
bool join_room(const std::string& code, const std::string& player_name, std::string& out_error);
void leave_room();
bool refresh_rooms(std::vector<RoomEntry>& out_rooms, std::string& out_error);
bool publish_ldn_info(const void* net_info_raw, size_t size);
bool scan_public_ldn(std::vector<std::pair<std::string, std::vector<uint8_t>>>& out_rooms,
                     std::string& out_error);

LobbyStatus status();
bool active();
void probe_relay_ping(bool force = false);

// Virtual 10.114.0.x subnet helpers (network byte order).
uint32_t slot_to_virtual_ip_be(int slot);
bool is_virtual_ip_be(uint32_t ip_be, uint8_t& out_slot);

// LDN packet relay inside the active room (dst_slot: 0..3 or 0xFF broadcast).
bool send_ldn(uint8_t dst_slot, const void* data, size_t len);
bool pop_ldn(uint8_t& out_src_slot, std::vector<uint8_t>& out_data, int timeout_ms);

// Gameplay UDP datagram relay for 10.114.0.x addresses (ports in network byte order).
bool send_udp(uint8_t dst_slot, uint16_t src_port_be, uint16_t dst_port_be, const void* data, size_t len);
bool has_udp_for_port(uint16_t local_port_be);
bool pop_udp_for_port(uint16_t local_port_be, uint8_t& out_src_slot, uint16_t& out_src_port_be,
                      std::vector<uint8_t>& out_data);
// Non-blocking loopback socket signaled whenever a UDP datagram arrives in the lobby inbox.
intptr_t udp_wakeup_fd();
void drain_udp_wakeup();

}  // namespace nx::lobby
