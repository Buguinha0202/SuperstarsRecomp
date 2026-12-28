#!/usr/bin/env python3
"""Incrementally fetch SuperstarsRecomp Discord reports and build a triage SUMMARY.md."""

from __future__ import annotations

import argparse
import collections
import datetime as dt
import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

DISCORD_API_BASE = "https://discord.com/api/v10"
USER_AGENT = "SuperstarsRecomp-ReportFetcher (1.0)"
MAX_ATTACHMENT_BYTES = 15 * 1024 * 1024
ALLOWED_EXTS = {".txt", ".log", ".json", ".md"}

RE_LOADED_NRO = re.compile(r"ro:\s+loaded\s+dynamic\s+NRO\s+(nro_[A-Za-z0-9_]+)")
RE_HANG_FRAME = re.compile(r"hang:\s+no\s+frame\b.*")
RE_HANG_RUNNING = re.compile(r"hang:\s+thread\s+\S+.*:\s+running\b")
RE_AT_LR = re.compile(r"^\s*at\s+lr\s+(.+)$")
RE_FRAME0 = re.compile(r"^\s*#0\s+(.+)$")
RE_DEVICE_LOST = re.compile(r"(VK_ERROR_DEVICE_LOST|device\s+lost|gpu\s+hang|GpuPhase[^\r\n]*)", re.IGNORECASE)
RE_FATAL = re.compile(r"FATAL:\s*(.+)")
RE_CRASH = re.compile(r"(Unhandled exception|EXCEPTION_[A-Z0-9_]+|SIGSEGV|SIGABRT|Assertion failed|Fatal error)", re.IGNORECASE)
RE_WIN_CRASH = re.compile(r"CRASH:\s+exception\s+([0-9a-f]+)\s+at\s+([^\s(]+)", re.IGNORECASE)
RE_SANITIZED_TAIL = re.compile(r"^---\s+Sanitized Log Tail\s+\((\d+)\s+lines", re.IGNORECASE)
RE_PLAYER_NOTE = re.compile(r"\*\*Player note:\*\*\s*(.+?)(?:\n\n|\*\*Reason:\*\*|$)", re.DOTALL)
RE_REASON = re.compile(r"\*\*Reason:\*\*\s*`([^`]*)`")


def repo_root() -> Path:
    return Path(__file__).resolve().parent.parent


def load_env_file(env_path: Path) -> None:
    if not env_path.is_file():
        return
    for raw_line in env_path.read_text(encoding="utf-8-sig", errors="replace").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, val = line.split("=", 1)
        key = key.strip()
        val = val.strip()
        if len(val) >= 2 and ((val[0] == '"' and val[-1] == '"') or (val[0] == "'" and val[-1] == "'")):
            val = val[1:-1]
        if key and val and key not in os.environ:
            os.environ[key] = val


def sanitize_filename(name: str, fallback: str = "attachment.bin") -> str:
    base = Path(name).name
    cleaned = re.sub(r"[^A-Za-z0-9._-]", "_", base).strip("._")
    return cleaned or fallback


def parse_timestamp(ts_str: str) -> tuple[str, str]:
    if not ts_str:
        return "00000000_000000", ""
    norm = ts_str.replace("Z", "+00:00")
    try:
        parsed = dt.datetime.fromisoformat(norm).astimezone(dt.timezone.utc)
        return parsed.strftime("%Y%m%d_%H%M%S"), parsed.strftime("%Y-%m-%d %H:%M:%S UTC")
    except ValueError:
        digits = re.sub(r"\D", "", ts_str)[:14]
        if len(digits) >= 8:
            return f"{digits[:8]}_{digits[8:].ljust(6, '0')}", ts_str
        return "00000000_000000", ts_str


def parse_version_tuple(ver_str: str) -> tuple[int, ...]:
    s = (ver_str or "").strip().lstrip("vV")
    nums = [int(m) for m in re.findall(r"\d+", s.split("-", 1)[0])]
    return tuple(nums)


def version_gte(ver_str: str, since_str: str) -> bool:
    v = parse_version_tuple(ver_str)
    s = parse_version_tuple(since_str)
    if not s:
        return True
    if not v:
        return False
    width = max(len(v), len(s))
    v_pad = v + (0,) * (width - len(v))
    s_pad = s + (0,) * (width - len(s))
    return v_pad >= s_pad


def discord_request(url: str, headers: dict[str, str], max_retries: int = 5) -> bytes:
    for attempt in range(max_retries):
        req = urllib.request.Request(url, headers=headers, method="GET")
        try:
            with urllib.request.urlopen(req, timeout=30) as resp:
                return resp.read()
        except urllib.error.HTTPError as exc:
            body = exc.read()
            if exc.code == 429:
                retry_after = 2.0
                hdr_ra = exc.headers.get("Retry-After")
                if hdr_ra:
                    try:
                        retry_after = float(hdr_ra)
                    except ValueError:
                        pass
                else:
                    try:
                        retry_after = float(json.loads(body.decode("utf-8", errors="replace")).get("retry_after", 2.0))
                    except Exception:
                        pass
                wait_s = max(0.5, min(retry_after + 0.25, 30.0))
                print(f"Rate limited by Discord (429); sleeping {wait_s:.2f}s...", file=sys.stderr)
                time.sleep(wait_s)
                continue
            if 500 <= exc.code < 600 and attempt + 1 < max_retries:
                time.sleep(1.5 * (attempt + 1))
                continue
            detail = body.decode("utf-8", errors="replace")[:300]
            raise RuntimeError(f"HTTP {exc.code} fetching {url.split('?', 1)[0]}: {detail}") from exc
        except urllib.error.URLError as exc:
            if attempt + 1 < max_retries:
                time.sleep(1.5 * (attempt + 1))
                continue
            raise RuntimeError(f"Network error: {exc.reason}") from exc
    raise RuntimeError(f"Failed after {max_retries} attempts.")


def extract_report_meta(msg: dict) -> dict:
    embeds = msg.get("embeds") or []
    embed = embeds[0] if embeds and isinstance(embeds[0], dict) else {}
    title = str(embed.get("title") or "").strip()
    description = str(embed.get("description") or "").strip()

    field_map: dict[str, str] = {}
    for fld in embed.get("fields") or []:
        if isinstance(fld, dict) and fld.get("name"):
            field_map[str(fld["name"]).strip()] = str(fld.get("value") or "").strip()

    report_type = "unknown"
    if title.startswith("[Crash]"):
        report_type = "crash"
    elif title.startswith("[Bug]"):
        report_type = "bug"

    player_note = ""
    m_note = RE_PLAYER_NOTE.search(description)
    if m_note:
        player_note = m_note.group(1).strip()

    reason = ""
    m_reason = RE_REASON.search(description)
    if m_reason:
        reason = m_reason.group(1).strip()
    elif description and not player_note:
        reason = description

    ts_slug, ts_utc = parse_timestamp(str(msg.get("timestamp") or ""))
    return {
        "message_id": str(msg.get("id") or ""),
        "timestamp": str(msg.get("timestamp") or ""),
        "timestamp_utc": ts_utc,
        "timestamp_slug": ts_slug,
        "report_id": field_map.get("Report ID", ""),
        "type": report_type,
        "title": title,
        "version": field_map.get("Version", ""),
        "os": field_map.get("OS", ""),
        "gpu": field_map.get("GPU", ""),
        "driver": field_map.get("Driver", ""),
        "active_nro": field_map.get("Active NRO", ""),
        "settings": field_map.get("Settings", ""),
        "recent_key_events": field_map.get("Recent Key Events", ""),
        "player_note": player_note,
        "reason": reason,
        "content": str(msg.get("content") or "").strip(),
        "description": description,
        "fields": field_map,
        "attachments": [
            {
                "id": str(att.get("id") or ""),
                "filename": str(att.get("filename") or ""),
                "size": int(att.get("size") or 0),
                "url": str(att.get("url") or ""),
            }
            for att in (msg.get("attachments") or [])
            if isinstance(att, dict)
        ],
    }


def fetch_messages(channel_id: str, token: str, after_id: str | None, max_messages: int) -> list[dict]:
    headers = {
        "Authorization": f"Bot {token}",
        "User-Agent": USER_AGENT,
        "Accept": "application/json",
    }
    collected: list[dict] = []
    cursor = after_id

    while len(collected) < max_messages:
        batch_limit = min(100, max_messages - len(collected))
        params = {"limit": str(batch_limit)}
        if after_id:
            params["after"] = cursor
        elif cursor:
            params["before"] = cursor

        url = f"{DISCORD_API_BASE}/channels/{urllib.parse.quote(channel_id)}/messages?{urllib.parse.urlencode(params)}"
        batch = json.loads(discord_request(url, headers).decode("utf-8", errors="replace"))
        if not isinstance(batch, list) or not batch:
            break

        collected.extend(batch)
        if len(batch) < batch_limit:
            break

        if after_id:
            cursor = str(max(int(m["id"]) for m in batch if "id" in m))
        else:
            cursor = str(min(int(m["id"]) for m in batch if "id" in m))
        time.sleep(0.25)

    return collected


def save_report(msg: dict, out_dir: Path) -> tuple[bool, int]:
    embeds = msg.get("embeds") or []
    attachments = msg.get("attachments") or []
    content = str(msg.get("content") or "").strip()
    if not embeds and not attachments and not content:
        return False, 0

    meta = extract_report_meta(msg)
    slug_id = sanitize_filename(meta["report_id"] or meta["message_id"], meta["message_id"] or "unknown")
    folder = out_dir / "reports" / f"{meta['timestamp_slug']}_{slug_id}"
    folder.mkdir(parents=True, exist_ok=True)

    meta_path = folder / "meta.json"
    is_new = not meta_path.exists()
    downloaded_files: list[str] = []
    downloaded_count = 0

    dl_headers = {"User-Agent": USER_AGENT}
    for att in meta["attachments"]:
        fname = sanitize_filename(att["filename"], f"{att['id'] or 'file'}.txt")
        ext = Path(fname).suffix.lower()
        size = att["size"]
        url = att["url"]
        if ext not in ALLOWED_EXTS or not url or size > MAX_ATTACHMENT_BYTES:
            continue
        dest = folder / fname
        if dest.exists() and (size <= 0 or dest.stat().st_size == size):
            downloaded_files.append(fname)
            continue
        try:
            data = discord_request(url, dl_headers)
            dest.write_bytes(data)
            downloaded_files.append(fname)
            downloaded_count += 1
        except Exception as exc:
            print(f"Warning: failed to download {fname} for {slug_id}: {exc}", file=sys.stderr)

    meta["local_files"] = sorted(set(downloaded_files))
    meta_path.write_text(json.dumps(meta, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    return is_new, downloaded_count


def analyze_report_dir(report_dir: Path, meta: dict) -> dict:
    last_nro = ""
    signatures: list[str] = []
    sig_seen: set[str] = set()
    hang_detail = ""
    device_lost_detail = ""
    crash_detail = ""

    def add_sig(name: str) -> None:
        if name not in sig_seen:
            sig_seen.add(name)
            signatures.append(name)

    def classify_fatal(msg: str) -> str:
        low = msg.lower()
        if low.startswith("host exception:"):
            return f"Host exception: {msg.split(':', 1)[1].strip()}"
        if "locale not supported" in low:
            return "Host exception: locale not supported"
        return f"Fatal: {msg[:80]}"

    reason_text = f"{meta.get('reason', '')} {meta.get('player_note', '')} {meta.get('title', '')}"
    if RE_DEVICE_LOST.search(reason_text):
        add_sig("VK_ERROR_DEVICE_LOST / GPU Hang")
    m_win_reason = RE_WIN_CRASH.search(reason_text)
    if m_win_reason:
        add_sig(f"Crash (exception {m_win_reason.group(1).lower()})")
        if not crash_detail:
            crash_detail = m_win_reason.group(0).strip()
    elif RE_CRASH.search(reason_text):
        add_sig("Crash / Exception")
    elif "host exception:" in str(meta.get("reason", "")).lower():
        add_sig(classify_fatal(str(meta.get("reason", "")).strip()))
        if not crash_detail:
            crash_detail = str(meta.get("reason", "")).strip()

    log_files = sorted(
        [p for p in report_dir.iterdir() if p.is_file() and p.suffix.lower() in {".log", ".txt"}],
        key=lambda p: p.name,
    )

    tail_line_count: int | None = None
    for log_path in log_files:
        in_hang_dump = False
        saw_running = False
        hang_lr = ""
        hang_f0 = ""
        try:
            with log_path.open("r", encoding="utf-8-sig", errors="replace") as fh:
                for line in fh:
                    m_tail = RE_SANITIZED_TAIL.match(line.strip())
                    if m_tail:
                        val = int(m_tail.group(1))
                        tail_line_count = val if tail_line_count is None else max(tail_line_count, val)
                        continue

                    m_nro = RE_LOADED_NRO.search(line)
                    if m_nro:
                        last_nro = m_nro.group(1)

                    m_dev = RE_DEVICE_LOST.search(line)
                    if m_dev:
                        add_sig("VK_ERROR_DEVICE_LOST / GPU Hang")
                        if not device_lost_detail:
                            device_lost_detail = m_dev.group(1).strip()

                    m_wcr = RE_WIN_CRASH.search(line)
                    if m_wcr:
                        add_sig(f"Crash (exception {m_wcr.group(1).lower()})")
                        if not crash_detail:
                            crash_detail = f"exception {m_wcr.group(1).lower()} at {m_wcr.group(2)}"

                    m_fat = RE_FATAL.search(line)
                    if m_fat:
                        fmsg = m_fat.group(1).strip()
                        add_sig(classify_fatal(fmsg))
                        if not crash_detail:
                            crash_detail = f"FATAL: {fmsg}"

                    m_cr = RE_CRASH.search(line)
                    if m_cr:
                        if not m_wcr:
                            add_sig("Crash / Exception")
                        if not crash_detail:
                            crash_detail = m_cr.group(1).strip()

                    if RE_HANG_FRAME.search(line):
                        add_sig("Guest Hang (no frame)")
                        in_hang_dump = True
                        saw_running = False
                        continue

                    if in_hang_dump:
                        if RE_HANG_RUNNING.search(line):
                            saw_running = True
                            continue
                        if saw_running:
                            m_lr = RE_AT_LR.match(line)
                            if m_lr and not hang_lr:
                                hang_lr = m_lr.group(1).strip()
                                continue
                            m_f0 = RE_FRAME0.match(line)
                            if m_f0 and not hang_f0:
                                hang_f0 = m_f0.group(1).strip()
                                saw_running = False
                                continue
                            saw_running = False
                        if line.startswith("hang: second sample"):
                            in_hang_dump = False
        except OSError:
            continue

        if hang_lr or hang_f0:
            combo = f"{hang_lr} -> {hang_f0}".strip(" ->")
            if "d1dcd4" in combo.lower() or "c7e130" in combo.lower() or "c7e0d0" in combo.lower():
                add_sig("Stale PhysX Spinlock (main_00C7E130)")
            if not hang_detail:
                hang_detail = combo

    if not signatures:
        if meta.get("reason") == "Unexpected termination" and tail_line_count is not None and tail_line_count <= 6:
            add_sig("Truncated boot log (Unexpected termination)")
        elif meta.get("type") == "crash":
            add_sig("Crash (see meta/log)")
        elif meta.get("type") == "bug":
            add_sig("Bug Report (manual)")
        else:
            add_sig("Other")

    nro = last_nro or meta.get("active_nro") or "Unknown"
    detail_parts = [p for p in (hang_detail, device_lost_detail, crash_detail, meta.get("reason", "")) if p]
    return {
        "dir": report_dir,
        "meta": meta,
        "nro": nro,
        "signatures": signatures,
        "detail": detail_parts[0] if detail_parts else "",
        "log_files": log_files,
    }


def esc_md(text: str, limit: int = 72) -> str:
    s = re.sub(r"[\r\n|]+", " ", str(text or "")).strip()
    if len(s) > limit:
        s = s[: limit - 3] + "..."
    return s or "-"


def build_summary(out_dir: Path, since_version: str | None) -> Path:
    reports_root = out_dir / "reports"
    items: list[dict] = []
    if reports_root.is_dir():
        for entry in sorted(reports_root.iterdir(), key=lambda p: p.name, reverse=True):
            meta_path = entry / "meta.json"
            if not entry.is_dir() or not meta_path.is_file():
                continue
            try:
                meta = json.loads(meta_path.read_text(encoding="utf-8-sig", errors="replace"))
            except Exception:
                continue
            if since_version and not version_gte(meta.get("version", ""), since_version):
                continue
            items.append(analyze_report_dir(entry, meta))

    by_version = collections.Counter(it["meta"].get("version") or "Unknown" for it in items)
    by_gpu = collections.Counter(it["meta"].get("gpu") or "Unknown" for it in items)
    by_sig = collections.Counter()
    for it in items:
        for sig in it["signatures"]:
            by_sig[sig] += 1

    lines: list[str] = [
        "# SuperstarsRecomp — Discord Reports Summary",
        "",
        f"- **Generated:** {dt.datetime.now(dt.timezone.utc).strftime('%Y-%m-%d %H:%M:%S UTC')}",
        f"- **Total reports:** {len(items)}" + (f" (filtered `>= {since_version}`)" if since_version else ""),
        "",
        "## Breakdown by Version",
    ]
    for k, v in by_version.most_common():
        lines.append(f"- **{k}:** {v}")
    if not by_version:
        lines.append("- *(none)*")

    lines += ["", "## Breakdown by GPU"]
    for k, v in by_gpu.most_common():
        lines.append(f"- **{k}:** {v}")
    if not by_gpu:
        lines.append("- *(none)*")

    lines += ["", "## Breakdown by Signature"]
    for k, v in by_sig.most_common():
        lines.append(f"- **{k}:** {v}")
    if not by_sig:
        lines.append("- *(none)*")

    lines += [
        "",
        "## Reports (Newest First)",
        "",
        "| Date (UTC) | ID | Ver | Type | GPU | NRO | Signatures | Detail / Note | Files |",
        "|---|---|---|---|---|---|---|---|---|",
    ]
    for it in items:
        m = it["meta"]
        rel_dir = it["dir"].relative_to(out_dir).as_posix()
        links = [f"[meta]({rel_dir}/meta.json)"]
        for lp in it["log_files"][:2]:
            links.append(f"[{lp.name}]({rel_dir}/{lp.name})")
        note_or_detail = m.get("player_note") or it["detail"]
        lines.append(
            f"| {esc_md(m.get('timestamp_utc') or m.get('timestamp_slug'), 24)} "
            f"| {esc_md(m.get('report_id') or m.get('message_id'), 18)} "
            f"| {esc_md(m.get('version'), 14)} "
            f"| {esc_md(m.get('type'), 10)} "
            f"| {esc_md(m.get('gpu'), 32)} "
            f"| `{esc_md(it['nro'], 24)}` "
            f"| {esc_md(', '.join(it['signatures']), 40)} "
            f"| {esc_md(note_or_detail, 64)} "
            f"| {' / '.join(links)} |"
        )

    summary_path = out_dir / "SUMMARY.md"
    out_dir.mkdir(parents=True, exist_ok=True)
    summary_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return summary_path


def main() -> int:
    root = repo_root()
    ap = argparse.ArgumentParser(description="Fetch SuperstarsRecomp reports from Discord and generate SUMMARY.md")
    ap.add_argument("--out", default=str(root / "private" / "discord_reports"), help="Output directory")
    ap.add_argument("--env", default=str(root / "private" / "discord_reports.env"), help="Env file with DISCORD_BOT_TOKEN and DISCORD_REPORTS_CHANNEL_ID")
    ap.add_argument("--all", action="store_true", help="Ignore saved cursor and fetch history up to --max")
    ap.add_argument("--max", type=int, default=500, help="Maximum messages to fetch (default: 500)")
    ap.add_argument("--summary-only", action="store_true", help="Rebuild SUMMARY.md from already downloaded reports without calling Discord")
    ap.add_argument("--since-version", default=None, help="Only include reports with version >= this version in SUMMARY.md")
    args = ap.parse_args()

    out_dir = Path(args.out).resolve()
    env_path = Path(args.env).resolve()

    if not args.summary_only:
        load_env_file(env_path)
        token = os.environ.get("DISCORD_BOT_TOKEN", "").strip()
        channel_id = os.environ.get("DISCORD_REPORTS_CHANNEL_ID", "").strip()
        if not token or not channel_id:
            print(
                "Missing DISCORD_BOT_TOKEN or DISCORD_REPORTS_CHANNEL_ID.\n"
                f"Fill in {env_path} (local only, gitignored) or set them in the environment.",
                file=sys.stderr,
            )
            return 2

        state_path = out_dir / "state.json"
        state: dict = {}
        if state_path.is_file():
            try:
                state = json.loads(state_path.read_text(encoding="utf-8-sig", errors="replace"))
            except Exception:
                state = {}

        after_id = None if args.all else (state.get("last_message_id") or None)
        messages = fetch_messages(channel_id, token, after_id=after_id, max_messages=max(1, args.max))

        new_reports = 0
        dl_files = 0
        highest_id = int(state["last_message_id"]) if state.get("last_message_id") else 0
        for msg in messages:
            if "id" in msg:
                highest_id = max(highest_id, int(msg["id"]))
            is_new, dl_count = save_report(msg, out_dir)
            if is_new:
                new_reports += 1
            dl_files += dl_count

        if highest_id > 0:
            state_out = {
                "channel_id": channel_id,
                "last_message_id": str(highest_id),
                "updated_at": dt.datetime.now(dt.timezone.utc).isoformat(),
            }
            out_dir.mkdir(parents=True, exist_ok=True)
            state_path.write_text(json.dumps(state_out, indent=2) + "\n", encoding="utf-8")

        print(f"Fetched {len(messages)} message(s); {new_reports} new report(s), {dl_files} attachment(s) downloaded.")

    summary_path = build_summary(out_dir, args.since_version)
    print(f"Summary written to {summary_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
