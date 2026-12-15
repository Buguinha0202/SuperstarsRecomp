#!/usr/bin/env python3
"""
SuperstarsRecomp Lobby Server Health & Stats Checker.

Usage:
    python tools/lobby_stats.py
    python tools/lobby_stats.py --host 127.0.0.1 --port 49153
    python tools/lobby_stats.py --json
"""

import argparse
import json
import socket
import struct
import sys
import time

MAGIC = 0x424C504D  # "MPLB"
HEADER_FMT = "<IBBH"
HEADER_SIZE = struct.calcsize(HEADER_FMT)

PKT_LIST_ROOMS = 0x04
PKT_ROOM_LIST = 0x84
PKT_STATS_REQ = 0x09
PKT_STATS_RESP = 0x89

DEFAULT_HOST = "77.113.253.141"
DEFAULT_PORT = 49153


def fmt_duration(seconds: int | None) -> str:
    if seconds is None:
        return "never"
    seconds = max(0, int(seconds))
    days, rem = divmod(seconds, 86400)
    hours, rem = divmod(rem, 3600)
    mins, secs = divmod(rem, 60)
    parts = []
    if days:
        parts.append(f"{days}d")
    if hours or days:
        parts.append(f"{hours}h")
    if mins or hours or days:
        parts.append(f"{mins}m")
    parts.append(f"{secs}s")
    return " ".join(parts)


def query_rooms(host: str, port: int, timeout: float) -> tuple[float | None, list[dict]]:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(timeout)
    try:
        seq = 1
        pkt = struct.pack(HEADER_FMT, MAGIC, PKT_LIST_ROOMS, 0, seq)
        t0 = time.perf_counter()
        sock.sendto(pkt, (host, port))
        data, _ = sock.recvfrom(4096)
        rtt_ms = (time.perf_counter() - t0) * 1000.0
        if len(data) < HEADER_SIZE + 1:
            return rtt_ms, []
        magic, ptype, _flags, _rseq = struct.unpack_from(HEADER_FMT, data, 0)
        if magic != MAGIC or ptype != PKT_ROOM_LIST:
            return rtt_ms, []
        count = data[HEADER_SIZE]
        rooms = []
        off = HEADER_SIZE + 1
        for _ in range(count):
            if off + 44 > len(data):
                break
            raw_code, raw_host, pc, mp, _pad = struct.unpack_from("<8s32sBBH", data, off)
            off += 44
            rooms.append({
                "code": raw_code.split(b"\x00", 1)[0].decode("utf-8", "replace"),
                "host": raw_host.split(b"\x00", 1)[0].decode("utf-8", "replace"),
                "players": pc,
                "max_players": mp,
            })
        return rtt_ms, rooms
    except socket.timeout:
        return None, []
    finally:
        sock.close()


def query_stats(host: str, port: int, timeout: float) -> tuple[float | None, dict | None]:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(timeout)
    try:
        seq = 2
        pkt = struct.pack(HEADER_FMT, MAGIC, PKT_STATS_REQ, 0, seq)
        t0 = time.perf_counter()
        sock.sendto(pkt, (host, port))
        data, _ = sock.recvfrom(4096)
        rtt_ms = (time.perf_counter() - t0) * 1000.0
        if len(data) < HEADER_SIZE:
            return rtt_ms, None
        magic, ptype, _flags, _rseq = struct.unpack_from(HEADER_FMT, data, 0)
        if magic != MAGIC or ptype != PKT_STATS_RESP:
            return rtt_ms, None
        payload = json.loads(data[HEADER_SIZE:].decode("utf-8", "replace"))
        if isinstance(payload, dict):
            return rtt_ms, payload
        return rtt_ms, None
    except (socket.timeout, ValueError, OSError):
        return None, None
    finally:
        sock.close()


def main() -> int:
    ap = argparse.ArgumentParser(description="Check SuperstarsRecomp Lobby Server health and stats")
    ap.add_argument("--host", default=DEFAULT_HOST, help=f"Lobby server host (default: {DEFAULT_HOST})")
    ap.add_argument("--port", type=int, default=DEFAULT_PORT, help=f"Lobby UDP port (default: {DEFAULT_PORT})")
    ap.add_argument("--timeout", type=float, default=2.5, help="UDP timeout in seconds (default: 2.5)")
    ap.add_argument("--json", action="store_true", help="Output raw JSON")
    args = ap.parse_args()

    rooms_rtt, rooms = query_rooms(args.host, args.port, args.timeout)
    stats_rtt, stats = query_stats(args.host, args.port, args.timeout)

    online = (rooms_rtt is not None) or (stats_rtt is not None)
    rtt_ms = stats_rtt if stats_rtt is not None else rooms_rtt

    if args.json:
        out = {
            "host": args.host,
            "port": args.port,
            "online": online,
            "rtt_ms": round(rtt_ms, 1) if rtt_ms is not None else None,
            "stats_supported": stats is not None,
            "stats": stats,
            "public_rooms": rooms,
        }
        print(json.dumps(out, indent=2))
        return 0 if online else 1

    if not online:
        print(f"OFFLINE: {args.host}:{args.port} did not respond within {args.timeout:.1f}s (UDP).")
        return 1

    print(f"Lobby Server: {args.host}:{args.port}")
    print(f"Status:       ONLINE (RTT {rtt_ms:.1f} ms)")

    if stats is None:
        print("Stats:        Not supported on remote server yet (update tools/lobby_server.py on the VPS).")
        print(f"Public rooms: {len(rooms)}")
    else:
        print(f"Uptime:       {fmt_duration(stats.get('uptime_sec'))}")
        print(
            f"Active now:   {stats.get('active_players', 0)} player(s) in "
            f"{stats.get('active_rooms_total', 0)} room(s) "
            f"({stats.get('active_rooms_public', 0)} public, {stats.get('active_rooms_private', 0)} private)"
        )
        print(
            f"Peaks:        {stats.get('peak_players', 0)} concurrent player(s), "
            f"{stats.get('peak_rooms', 0)} concurrent room(s)"
        )
        print(
            f"Totals:       {stats.get('total_rooms_created', 0)} room(s) created, "
            f"{stats.get('total_player_sessions', 0)} player session(s) "
            f"({stats.get('total_guest_joins', 0)} guest joins)"
        )
        print(f"Unique IPs:   {stats.get('unique_players_since_boot', 0)} (since boot, hashed in-memory)")
        print(f"Relay pkts:   {stats.get('relay_packets', 0)}")
        last_ago = stats.get("last_activity_sec_ago")
        print(f"Last active:  {fmt_duration(last_ago) + ' ago' if last_ago is not None else 'never'}")

    if rooms:
        print("\nPublic rooms open:")
        for r in rooms:
            print(f"  - [{r['code']}] {r['host']} ({r['players']}/{r['max_players']})")
    else:
        print("\nPublic rooms open: none")

    return 0


if __name__ == "__main__":
    sys.exit(main())
