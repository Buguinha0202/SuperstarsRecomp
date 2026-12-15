#!/usr/bin/env python3
"""
SuperstarsRecomp Lobby & UDP Relay Server (MPLB v1)
Zero external dependencies (Python 3.9+ stdlib only).

Usage:
    python tools/lobby_server.py --host 0.0.0.0 --port 49153

What it does:
  - Public room browser & 6-char private/public room codes (up to 4 players/room)
  - Relays nn::ldn discovery/join packets (0x10 LDN_RELAY) inside each room
  - Relays gameplay UDP packets for virtual 10.114.0.1..4 addresses (0x11 UDP_RELAY)
    so players behind any NAT/CGNAT can play together without VPNs or port forwarding.
"""

import argparse
import hashlib
import json
import os
import random
import socket
import struct
import time

MAGIC = 0x424C504D  # "MPLB" (little-endian)

# Client -> Server
PKT_CREATE_ROOM = 0x01
PKT_JOIN_ROOM = 0x02
PKT_LEAVE_ROOM = 0x03
PKT_LIST_ROOMS = 0x04
PKT_KEEPALIVE = 0x05
PKT_SET_LDN_INFO = 0x06
PKT_SCAN_PUBLIC = 0x07
PKT_PEER_LAN = 0x08
PKT_STATS_REQ = 0x09
PKT_SCAN_PUBLIC_RESP = 0x87
PKT_PEER_LIST = 0x88

# Server -> Client
PKT_ROOM_JOINED = 0x81
PKT_ROOM_LIST = 0x84
PKT_KEEPALIVE_ACK = 0x85
PKT_STATS_RESP = 0x89

# Bidirectional Relay
PKT_LDN_RELAY = 0x10
PKT_UDP_RELAY = 0x11

# Safe alphabet (no 0/O/1/I ambiguity)
CODE_CHARS = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"
PEER_TIMEOUT_SEC = 20.0
MAX_PACKET_SIZE = 4096
MAX_ROOMS_PER_IP = 3
MAX_TOTAL_ROOMS = 256
HEADER_FMT = "<IBBH"
HEADER_SIZE = struct.calcsize(HEADER_FMT)  # 8 bytes


def clean_str(raw: bytes) -> str:
    return raw.split(b"\x00", 1)[0].decode("utf-8", errors="replace").strip()


def pack_str(text: str, size: int) -> bytes:
    b = text.encode("utf-8", errors="replace")[: size - 1]
    return b + b"\x00" * (size - len(b))


class Member:
    __slots__ = ("addr", "slot", "name", "last_seen", "lan_ip_be", "lan_port_be")

    def __init__(self, addr, slot: int, name: str, now: float):
        self.addr = addr
        self.slot = slot
        self.name = name
        self.last_seen = now
        self.lan_ip_be = 0
        self.lan_port_be = 0


class Room:
    __slots__ = ("code", "host_name", "is_private", "max_players", "members", "created_at", "ldn_info")

    def __init__(self, code: str, host_name: str, is_private: bool, max_players: int, now: float):
        self.code = code
        self.host_name = host_name
        self.is_private = is_private
        self.max_players = max(2, min(4, max_players))
        self.members: dict[int, Member] = {}  # slot (0..3) -> Member
        self.created_at = now
        self.ldn_info: bytes = b""

    def player_count(self) -> int:
        return len(self.members)

    def find_free_slot(self) -> int:
        for s in range(1, self.max_players):
            if s not in self.members:
                return s
        return -1


class LobbyServer:
    def __init__(self, host: str, port: int, verbose: bool = True, stats_file: str = ""):
        self.host = host
        self.port = port
        self.verbose = verbose
        self.stats_file = stats_file
        self.rooms: dict[str, Room] = {}
        self.addr_to_room: dict[tuple[str, int], tuple[str, int]] = {}  # addr -> (code, slot)
        self.boot_wall = time.time()
        self.boot_mono = time.monotonic()
        self._ip_salt = os.urandom(16)
        self._unique_ip_hashes: set[bytes] = set()
        self._stats_last_req: dict[str, float] = {}
        self._stats_dirty = False
        self._last_stats_save = self.boot_mono
        self.stats = {
            "first_started_at": int(self.boot_wall),
            "total_rooms_created": 0,
            "total_player_sessions": 0,
            "total_guest_joins": 0,
            "peak_rooms": 0,
            "peak_players": 0,
            "relay_packets": 0,
            "last_activity_at": 0,
        }
        self._load_stats()
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2 * 1024 * 1024)
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 2 * 1024 * 1024)
        except OSError:
            pass
        self.sock.bind((host, port))
        self.sock.settimeout(0.5)

    def _load_stats(self):
        if not self.stats_file or not os.path.isfile(self.stats_file):
            return
        try:
            with open(self.stats_file, "r", encoding="utf-8") as f:
                saved = json.load(f)
            if isinstance(saved, dict):
                for key in self.stats:
                    if isinstance(saved.get(key), (int, float)):
                        self.stats[key] = int(saved[key])
                self.log(
                    f"loaded stats from {self.stats_file} "
                    f"(rooms={self.stats['total_rooms_created']}, sessions={self.stats['total_player_sessions']})"
                )
        except Exception as exc:
            self.log(f"warning: failed to load stats file {self.stats_file}: {exc}")

    def _save_stats(self, force: bool = False):
        if not self.stats_file or (not self._stats_dirty and not force):
            return
        try:
            parent = os.path.dirname(os.path.abspath(self.stats_file))
            if parent:
                os.makedirs(parent, exist_ok=True)
            tmp = self.stats_file + ".tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump(self.stats, f, indent=2, sort_keys=True)
            os.replace(tmp, self.stats_file)
            self._stats_dirty = False
            self._last_stats_save = time.monotonic()
        except Exception as exc:
            self.log(f"warning: failed to save stats file {self.stats_file}: {exc}")

    def _record_activity(self, ip: str, created_room: bool = False, guest_join: bool = False):
        digest = hashlib.blake2b(self._ip_salt + ip.encode("utf-8", "replace"), digest_size=8).digest()
        self._unique_ip_hashes.add(digest)
        if created_room:
            self.stats["total_rooms_created"] += 1
            self.stats["total_player_sessions"] += 1
        elif guest_join:
            self.stats["total_guest_joins"] += 1
            self.stats["total_player_sessions"] += 1
        active_rooms = len(self.rooms)
        active_players = sum(r.player_count() for r in self.rooms.values())
        if active_rooms > self.stats["peak_rooms"]:
            self.stats["peak_rooms"] = active_rooms
        if active_players > self.stats["peak_players"]:
            self.stats["peak_players"] = active_players
        self.stats["last_activity_at"] = int(time.time())
        self._stats_dirty = True

    def build_stats_payload(self) -> bytes:
        now_wall = int(time.time())
        active_public = sum(1 for r in self.rooms.values() if not r.is_private)
        active_private = len(self.rooms) - active_public
        active_players = sum(r.player_count() for r in self.rooms.values())
        last_act = self.stats["last_activity_at"]
        payload = {
            "v": 1,
            "uptime_sec": int(time.monotonic() - self.boot_mono),
            "first_started_at": self.stats["first_started_at"],
            "active_rooms_public": active_public,
            "active_rooms_private": active_private,
            "active_rooms_total": len(self.rooms),
            "active_players": active_players,
            "peak_rooms": self.stats["peak_rooms"],
            "peak_players": self.stats["peak_players"],
            "total_rooms_created": self.stats["total_rooms_created"],
            "total_player_sessions": self.stats["total_player_sessions"],
            "total_guest_joins": self.stats["total_guest_joins"],
            "unique_players_since_boot": len(self._unique_ip_hashes),
            "relay_packets": self.stats["relay_packets"],
            "last_activity_at": last_act,
            "last_activity_sec_ago": (max(0, now_wall - last_act) if last_act > 0 else None),
        }
        return json.dumps(payload, separators=(",", ":")).encode("utf-8")

    def log(self, msg: str):
        if self.verbose:
            print(f"[lobby] {msg}", flush=True)

    def gen_code(self) -> str:
        for _ in range(100):
            code = "".join(random.choice(CODE_CHARS) for _ in range(6))
            if code not in self.rooms:
                return code
        return "".join(random.choice(CODE_CHARS) for _ in range(6))

    def remove_addr(self, addr):
        info = self.addr_to_room.pop(addr, None)
        if not info:
            return
        code, slot = info
        room = self.rooms.get(code)
        if not room:
            return
        member = room.members.pop(slot, None)
        if slot == 0:
            # Host left: close the room and detach remaining members
            for m in list(room.members.values()):
                self.addr_to_room.pop(m.addr, None)
            self.rooms.pop(code, None)
            self.log(f"room {code} closed (host left)")
        elif member:
            self.log(f"room {code}: '{member.name}' (slot {slot}) left ({room.player_count()}/{room.max_players})")
            self.broadcast_peer_list(room)

    def broadcast_peer_list(self, room: Room, only_addr=None):
        entries = []
        for s, m in room.members.items():
            try:
                pub_ip_bytes = socket.inet_aton(m.addr[0])
            except OSError:
                pub_ip_bytes = b"\x00\x00\x00\x00"
            entries.append(
                struct.pack("<B", s)
                + pub_ip_bytes
                + struct.pack("!H", m.addr[1])
                + struct.pack("<IH", m.lan_ip_be, m.lan_port_be)
            )
        body = struct.pack("<B", len(entries)) + b"".join(entries)
        hdr = struct.pack(HEADER_FMT, MAGIC, PKT_PEER_LIST, 0, 0)
        pkt = hdr + body
        if only_addr is not None:
            self.sock.sendto(pkt, only_addr)
        else:
            for m in room.members.values():
                self.sock.sendto(pkt, m.addr)

    def sweep_timeouts(self, now: float):
        stale = []
        for code, room in list(self.rooms.items()):
            for slot, m in list(room.members.items()):
                if now - m.last_seen > PEER_TIMEOUT_SEC:
                    stale.append(m.addr)
        for addr in stale:
            self.remove_addr(addr)
        # Clean up any empty or hostless rooms
        for code, room in list(self.rooms.items()):
            if not room.members or 0 not in room.members:
                for m in list(room.members.values()):
                    self.addr_to_room.pop(m.addr, None)
                self.rooms.pop(code, None)
                self.log(f"room {code} cleaned up (empty/inactive)")

    def send_room_joined(self, addr, seq: int, status: int, slot: int, code: str, count: int, max_p: int):
        body = struct.pack("<BB8sBB", status, slot, pack_str(code, 8), count, max_p)
        hdr = struct.pack(HEADER_FMT, MAGIC, PKT_ROOM_JOINED, 0, seq)
        self.sock.sendto(hdr + body, addr)

    def handle_packet(self, data: bytes, addr, now: float):
        if len(data) < HEADER_SIZE or len(data) > MAX_PACKET_SIZE:
            return
        magic, ptype, flags, seq = struct.unpack_from(HEADER_FMT, data, 0)
        if magic != MAGIC:
            return
        payload = data[HEADER_SIZE:]

        if ptype == PKT_CREATE_ROOM:
            if len(payload) < 33:
                return
            max_p = payload[0]
            host_name = clean_str(payload[1:33]) or "Host"
            is_priv = bool(flags & 1)
            self.remove_addr(addr)
            host_ip = addr[0]
            ip_rooms = sum(1 for r in self.rooms.values() if 0 in r.members and r.members[0].addr[0] == host_ip)
            if ip_rooms >= MAX_ROOMS_PER_IP or len(self.rooms) >= MAX_TOTAL_ROOMS:
                self.log(f"room creation rejected for {host_ip} (ip_rooms={ip_rooms}, total={len(self.rooms)})")
                self.send_room_joined(addr, seq, 3, 0, "", 0, 0)
                return
            code = self.gen_code()
            room = Room(code, host_name, is_priv, max_p, now)
            room.members[0] = Member(addr, 0, host_name, now)
            self.rooms[code] = room
            self.addr_to_room[addr] = (code, 0)
            self._record_activity(host_ip, created_room=True)
            self.log(f"room {code} created by '{host_name}' ({'private' if is_priv else 'public'}, max {room.max_players})")
            self.send_room_joined(addr, seq, 0, 0, code, 1, room.max_players)

        elif ptype == PKT_JOIN_ROOM:
            if len(payload) < 40:
                return
            code = clean_str(payload[0:8]).upper()
            player_name = clean_str(payload[8:40]) or "Player"
            room = self.rooms.get(code)
            if not room:
                self.send_room_joined(addr, seq, 1, 0, code, 0, 0)
                return
            # Re-joining from same address?
            existing = self.addr_to_room.get(addr)
            if existing and existing[0] == code:
                slot = existing[1]
                room.members[slot].last_seen = now
                room.members[slot].name = player_name
                self.send_room_joined(addr, seq, 0, slot, code, room.player_count(), room.max_players)
                return
            self.remove_addr(addr)
            slot = room.find_free_slot()
            if slot < 0:
                self.send_room_joined(addr, seq, 2, 0, code, room.player_count(), room.max_players)
                return
            room.members[slot] = Member(addr, slot, player_name, now)
            self.addr_to_room[addr] = (code, slot)
            self._record_activity(addr[0], guest_join=True)
            self.log(f"room {code}: '{player_name}' joined slot {slot} ({room.player_count()}/{room.max_players})")
            self.send_room_joined(addr, seq, 0, slot, code, room.player_count(), room.max_players)
            self.broadcast_peer_list(room)

        elif ptype == PKT_LEAVE_ROOM:
            self.remove_addr(addr)

        elif ptype == PKT_LIST_ROOMS:
            public_rooms = [r for r in self.rooms.values() if not r.is_private][:24]
            parts = [struct.pack("<B", len(public_rooms))]
            for r in public_rooms:
                parts.append(struct.pack("<8s32sBBH", pack_str(r.code, 8), pack_str(r.host_name, 32),
                                         r.player_count(), r.max_players, 0))
            hdr = struct.pack(HEADER_FMT, MAGIC, PKT_ROOM_LIST, 0, seq)
            self.sock.sendto(hdr + b"".join(parts), addr)

        elif ptype == PKT_SET_LDN_INFO:
            info = self.addr_to_room.get(addr)
            if not info or info[1] != 0 or len(payload) < 1152:
                return
            room = self.rooms.get(info[0])
            if not room:
                return
            room.members[0].last_seen = now
            room.ldn_info = payload[:1152]

        elif ptype == PKT_SCAN_PUBLIC:
            public_rooms = [r for r in self.rooms.values() if not r.is_private and len(r.ldn_info) == 1152][:24]
            for r in public_rooms:
                hdr = struct.pack(HEADER_FMT, MAGIC, PKT_SCAN_PUBLIC_RESP, 0, seq)
                body = pack_str(r.code, 8) + r.ldn_info
                self.sock.sendto(hdr + body, addr)

        elif ptype == PKT_PEER_LAN:
            info = self.addr_to_room.get(addr)
            if not info or len(payload) < 6:
                return
            room = self.rooms.get(info[0])
            if not room or info[1] not in room.members:
                return
            lan_ip_be, lan_port_be = struct.unpack_from("<IH", payload, 0)
            m = room.members[info[1]]
            m.last_seen = now
            m.lan_ip_be = lan_ip_be
            m.lan_port_be = lan_port_be
            self.broadcast_peer_list(room)

        elif ptype == PKT_KEEPALIVE:
            info = self.addr_to_room.get(addr)
            if not info or info[0] not in self.rooms:
                hdr = struct.pack(HEADER_FMT, MAGIC, PKT_KEEPALIVE_ACK, 1, seq)
                self.sock.sendto(hdr + struct.pack("<BB", 0, 0), addr)
                return
            room = self.rooms[info[0]]
            m = room.members.get(info[1])
            if m:
                m.last_seen = now
            hdr = struct.pack(HEADER_FMT, MAGIC, PKT_KEEPALIVE_ACK, 0, seq)
            self.sock.sendto(hdr + struct.pack("<BB", room.player_count(), room.max_players), addr)
            if len(room.members) > 1:
                self.broadcast_peer_list(room, only_addr=addr)

        elif ptype == PKT_STATS_REQ:
            ip = addr[0]
            last_req = self._stats_last_req.get(ip, 0.0)
            if now - last_req < 0.5:
                return
            self._stats_last_req[ip] = now
            if len(self._stats_last_req) > 1024:
                self._stats_last_req = {k: v for k, v in self._stats_last_req.items() if now - v < 60.0}
            hdr = struct.pack(HEADER_FMT, MAGIC, PKT_STATS_RESP, 0, seq)
            self.sock.sendto(hdr + self.build_stats_payload(), addr)

        elif ptype == PKT_LDN_RELAY:
            info = self.addr_to_room.get(addr)
            if not info or len(payload) < 2:
                return
            room = self.rooms.get(info[0])
            if not room:
                return
            src_slot = info[1]
            if src_slot in room.members:
                room.members[src_slot].last_seen = now
            dst_slot = payload[0]
            ldn_body = payload[2:]
            out = struct.pack(HEADER_FMT, MAGIC, PKT_LDN_RELAY, 0, seq) + struct.pack("<BB", dst_slot, src_slot) + ldn_body
            if dst_slot == 0xFF:
                for s, m in room.members.items():
                    if s != src_slot:
                        self.sock.sendto(out, m.addr)
                        self.stats["relay_packets"] += 1
                        self._stats_dirty = True
            elif dst_slot in room.members:
                self.sock.sendto(out, room.members[dst_slot].addr)
                self.stats["relay_packets"] += 1
                self._stats_dirty = True

        elif ptype == PKT_UDP_RELAY:
            info = self.addr_to_room.get(addr)
            if not info or len(payload) < 6:
                return
            room = self.rooms.get(info[0])
            if not room:
                return
            src_slot = info[1]
            if src_slot in room.members:
                room.members[src_slot].last_seen = now
            dst_slot = payload[0]
            ports_and_data = payload[2:]  # src_port(2) + dst_port(2) + datagram
            out = struct.pack(HEADER_FMT, MAGIC, PKT_UDP_RELAY, 0, seq) + struct.pack("<BB", dst_slot, src_slot) + ports_and_data
            if dst_slot == 0xFF:
                for s, m in room.members.items():
                    if s != src_slot:
                        self.sock.sendto(out, m.addr)
                        self.stats["relay_packets"] += 1
                        self._stats_dirty = True
            elif dst_slot in room.members:
                self.sock.sendto(out, room.members[dst_slot].addr)
                self.stats["relay_packets"] += 1
                self._stats_dirty = True

    def run(self):
        self.log(f"listening on {self.host}:{self.port} (UDP)")
        last_sweep = time.monotonic()
        try:
            while True:
                now = time.monotonic()
                if now - last_sweep >= 5.0:
                    self.sweep_timeouts(now)
                    last_sweep = now
                if self._stats_dirty and (now - self._last_stats_save) >= 30.0:
                    self._save_stats()
                try:
                    data, addr = self.sock.recvfrom(65535)
                except socket.timeout:
                    continue
                except OSError:
                    continue
                self.handle_packet(data, addr, now)
        except KeyboardInterrupt:
            self.log("shutting down")
        finally:
            self._save_stats(force=True)
            self.sock.close()


def main():
    p = argparse.ArgumentParser(description="SuperstarsRecomp Lobby & UDP Relay Server")
    p.add_argument("--host", default="0.0.0.0", help="Bind address (default: 0.0.0.0)")
    p.add_argument("--port", type=int, default=49153, help="UDP port (default: 49153)")
    p.add_argument("--stats-file", default="", help="Optional JSON file to persist cumulative lobby stats across restarts")
    p.add_argument("--quiet", action="store_true", help="Suppress room logs")
    args = p.parse_args()
    LobbyServer(args.host, args.port, verbose=not args.quiet, stats_file=args.stats_file).run()


if __name__ == "__main__":
    main()
