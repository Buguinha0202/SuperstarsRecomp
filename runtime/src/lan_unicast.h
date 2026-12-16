#pragma once
// Local Play broadcast -> unicast decisions for nn::socket::SendTo (hle_net.cpp), without sockets so that
// tests/lan_unicast_test.cpp can drive them.
//
// Why: in Local Play the game sends its per-frame sync packets to the subnet broadcast address. Wi-Fi access points
// buffer broadcast frames for power-saving clients and release them in bursts (measured between two PCs: p99
// inter-arrival 281 ms for broadcast vs 56 ms for unicast at 60 packets/s). The game waits for every player's packet
// each frame, so it runs slowly while still rendering 60 fps. Sending the same datagram as a unicast to each player
// avoids the access point's broadcast buffering.
//
// Self-healing, so unicast never becomes the reason a game stalls:
// - no players known (no Local Play room, or a room with only us) -> the broadcast goes out as before;
// - the real broadcast is still sent every kBroadcastEveryMs, so a player whose IP changed, or one our node list
//   doesn't know (a LAN station only receives the node list once, in its JoinAck), still hears us;
// - every source on our subnet heard on the game's sockets becomes a target too (learned; dropped after kLearnedTtlMs
//   of silence), so a later joiner or a changed IP is unicast to as soon as it is heard;
// - a player not heard on any of the game's sockets for kSilentAfterMs makes every packet go out as a broadcast as
//   well, until it is heard again or kGiveUpAfterMs has passed (then it is likely gone and only the periodic broadcast
//   remains, so a departed player the node list still holds does not bring the slow path back for the session).
//
// A silent network drop (Wi-Fi off, cable pulled) is not detected as a leave: the LDN layer has no heartbeat and a
// player leaves only with an explicit Leave packet (hle_ldn.cpp). This file does not change that; while a room
// player is silent it only adds the broadcast fallback above, and unicasts keep going to its last known IP so it
// resumes at once if it comes back on the same address.
//
// All IPv4 addresses are in network byte order (as in sockaddr_in); times are milliseconds on a monotonic clock.
#include <cstdint>
#include <vector>

namespace nx::lan {

constexpr int64_t kBroadcastEveryMs = 1000;  // the real broadcast still goes out at least this often per socket
constexpr int64_t kSilentAfterMs = 500;      // a player not heard for this long: broadcast every packet as well
constexpr int64_t kGiveUpAfterMs = 10000;    // ... until this long, then periodic broadcast only
constexpr int64_t kLearnedTtlMs = 10000;     // a source heard on the socket but not in the room is kept this long

// 255.255.255.255, or the directed broadcast of local_be's subnet (mask_be, e.g. 255.255.255.0 as the LDN layer
// reports to the game). Byte order does not matter for the bit tests as long as all three use the same one.
inline bool is_broadcast(uint32_t dst_be, uint32_t local_be, uint32_t mask_be) {
    if (dst_be == 0xFFFFFFFFu) return true;
    if (local_be == 0 || mask_be == 0 || mask_be == 0xFFFFFFFFu) return false;
    return (dst_be & mask_be) == (local_be & mask_be) && (dst_be | mask_be) == 0xFFFFFFFFu;
}

// 0.0.0.0 and 127/8 are never players (the loopback copy of our own broadcast or the self copy below).
inline bool is_usable_peer(uint32_t ip_be, uint32_t self_be) {
    const uint8_t first = reinterpret_cast<const uint8_t*>(&ip_be)[0];  // network order: first octet first
    return ip_be != 0 && ip_be != 0xFFFFFFFFu && ip_be != self_be && first != 127;
}

struct Peer {
    uint32_t ip_be = 0;
    int64_t last_heard_ms = 0;  // when first targeted counts as heard, so a new player gets kSilentAfterMs of grace
    bool in_room = false;       // in the LDN node list at the latest plan (kept while listed)
    bool was_listed = false;    // has been in the node list: dropped as soon as it leaves it (a Leave), not learned
};

// Players of the session. Hearing is tracked across all of the game's sockets: a player heard on any of them has a
// working link, and the game may well receive on a different socket than it broadcasts from.
struct Tracker {
    std::vector<Peer> peers;
    bool was_silent = false;  // a player was silent at the previous plan (for logging transitions only)
};

// Per guest socket that broadcasts: when its real broadcast last went out.
struct SocketTimer {
    int64_t last_broadcast_ms = 0;
    bool broadcast_sent = false;  // last_broadcast_ms is valid
};

struct Plan {
    std::vector<uint32_t> unicast_be;  // empty: send the broadcast exactly as the game asked, nothing else
    bool broadcast = true;             // also send the real broadcast
    int silent = 0;                    // players currently silent (kSilentAfterMs..kGiveUpAfterMs)
    bool silent_changed = false;       // silent went 0 -> >0 or back since the previous plan
};

// A datagram arrived on one of the game's sockets from src_be. A sender not known yet is learned only from our own
// subnet (mask_be): those are the hosts the broadcast reaches anyway, and a server the game talks to over the
// internet must not start receiving copies of Local Play traffic.
inline void note_heard(Tracker& st, uint32_t src_be, uint32_t self_be, uint32_t mask_be, int64_t now_ms) {
    if (!is_usable_peer(src_be, self_be)) return;
    for (Peer& p : st.peers) {
        if (p.ip_be == src_be) {
            p.last_heard_ms = now_ms;
            return;
        }
    }
    if (self_be != 0 && (src_be & mask_be) == (self_be & mask_be)) st.peers.push_back(Peer{src_be, now_ms, false, false});
}

// The game sends a broadcast on the socket with timer `sock`. room_be: the room's connected players (ours is
// skipped); self_be: our IP.
inline Plan plan_broadcast(Tracker& st, SocketTimer& sock, const std::vector<uint32_t>& room_be, uint32_t self_be,
                           int64_t now_ms) {
    for (Peer& p : st.peers) p.in_room = false;
    for (uint32_t ip : room_be) {
        if (!is_usable_peer(ip, self_be)) continue;
        bool found = false;
        for (Peer& p : st.peers) {
            if (p.ip_be == ip) {
                p.in_room = p.was_listed = found = true;
                break;
            }
        }
        if (!found) st.peers.push_back(Peer{ip, now_ms, true, true});
    }
    std::vector<Peer> kept;
    kept.reserve(st.peers.size());
    for (const Peer& p : st.peers) {
        if (p.in_room || (!p.was_listed && now_ms - p.last_heard_ms <= kLearnedTtlMs)) kept.push_back(p);
    }
    st.peers.swap(kept);

    Plan plan;
    if (st.peers.empty()) {
        st.was_silent = false;
        return plan;  // nobody to unicast to: plain broadcast
    }
    for (const Peer& p : st.peers) {
        plan.unicast_be.push_back(p.ip_be);
        const int64_t quiet = now_ms - p.last_heard_ms;
        if (quiet > kSilentAfterMs && quiet <= kGiveUpAfterMs) ++plan.silent;
    }
    const bool periodic = !sock.broadcast_sent || now_ms - sock.last_broadcast_ms >= kBroadcastEveryMs;
    plan.broadcast = periodic || plan.silent > 0;
    if (plan.broadcast) {
        sock.last_broadcast_ms = now_ms;
        sock.broadcast_sent = true;
    } else if (self_be != 0) {
        // A broadcast is also delivered to the sender; when the real one is not sent, a copy to ourselves keeps that.
        plan.unicast_be.push_back(self_be);
    }
    plan.silent_changed = (plan.silent > 0) != st.was_silent;
    st.was_silent = plan.silent > 0;
    return plan;
}

}  // namespace nx::lan
