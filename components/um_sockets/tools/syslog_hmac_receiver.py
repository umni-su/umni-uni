#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
# SPDX-License-Identifier: AGPL-3.0-only

"""Minimal UMNI syslog HMAC receiver/verifier.

Usage:
  python syslog_hmac_receiver.py --port 514 --token SECRET --host umni-4803a0

If --token is omitted, plain syslog is accepted.
If --token is provided, only valid signed syslog envelopes are accepted.
"""

from __future__ import annotations

import argparse
import hashlib
import hmac
import json
import socket
import time
from typing import Any


MAX_SKEW_MS = 120_000


def canonical_json(value: Any) -> str:
    if value is None:
        return "null"
    if value is True:
        return "true"
    if value is False:
        return "false"
    if isinstance(value, (int, float)) and not isinstance(value, bool):
        # Match JSON number formatting closely enough for typical payloads.
        # For protocol fields, ts is string and v is small int.
        return json.dumps(value, separators=(",", ":"), ensure_ascii=False)
    if isinstance(value, str):
        return json.dumps(value, separators=(",", ":"), ensure_ascii=False)
    if isinstance(value, list):
        return "[" + ",".join(canonical_json(v) for v in value) + "]"
    if isinstance(value, dict):
        keys = sorted(value.keys())
        return "{" + ",".join(
            json.dumps(k, separators=(",", ":"), ensure_ascii=False) + ":" + canonical_json(value[k])
            for k in keys
        ) + "}"
    raise TypeError(f"unsupported type: {type(value)!r}")


def parse_syslog(packet: str) -> tuple[str, str, Any] | None:
    # <14>hostname tag: {...}
    try:
        close = packet.index(">")
        rest = packet[close + 1 :]
        host, tail = rest.split(" ", 1)
        tag, data = tail.split(": ", 1)
        return host.strip(), tag.strip(), json.loads(data)
    except Exception:
        return None


def is_signed_envelope(data: Any) -> bool:
    return isinstance(data, dict) and "sig" in data and "alg" in data and "v" in data


def verify_signed(data: dict[str, Any], token: str, replay: dict[str, int]) -> dict[str, Any]:
    if data.get("v") != 1 or data.get("alg") != "HS256" or data.get("ctx") != "umni.syslog.v1":
        raise ValueError("unsupported envelope")
    ts_raw = data.get("ts")
    ts = int(ts_raw) if isinstance(ts_raw, (str, int)) else None
    nonce = data.get("nonce")
    device = data.get("device")
    event = data.get("event")
    sig_hex = data.get("sig")
    if not all(isinstance(x, str) and x for x in [nonce, device, event, sig_hex]) or ts is None:
        raise ValueError("missing fields")

    now_ms = int(time.time() * 1000)
    if ts + MAX_SKEW_MS < now_ms or ts > now_ms + MAX_SKEW_MS:
        raise ValueError("timestamp outside window")

    expired = [k for k, seen_ts in replay.items() if now_ms - seen_ts > MAX_SKEW_MS * 2]
    for k in expired:
        replay.pop(k, None)
    replay_key = f"{device}:{nonce}"
    if replay_key in replay:
        raise ValueError("replay")

    unsigned = dict(data)
    unsigned.pop("sig", None)
    canonical = canonical_json(unsigned).encode("utf-8")
    expected = hmac.new(token.encode("utf-8"), canonical, hashlib.sha256).hexdigest()
    if not hmac.compare_digest(expected, sig_hex):
        raise ValueError("bad signature")

    replay[replay_key] = ts
    return {"device": device, "event": event, "data": data.get("data"), "ts": ts, "nonce": nonce}


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=514)
    ap.add_argument("--token", default="", help="Webserver token; when set, signed syslog required")
    ap.add_argument("--host", default="", help="Optional hostname filter")
    args = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("0.0.0.0", args.port))
    print(f"listening udp/{args.port}")

    replay: dict[str, int] = {}
    while True:
        pkt, addr = sock.recvfrom(65535)
        parsed = parse_syslog(pkt.decode("utf-8", errors="replace"))
        if not parsed:
            continue
        hostname, tag, data = parsed
        if args.host and hostname != args.host:
            continue

        try:
            if is_signed_envelope(data):
                if not args.token:
                    print(f"DROP signed-but-no-token {hostname} {tag}")
                    continue
                verified = verify_signed(data, args.token, replay)
                print(f"OK signed {hostname} {verified['event']} verified=True data={verified['data']}")

            else:
                if args.token:
                    print(f"DROP unsigned-while-token-configured {hostname} {tag}")
                    continue
                print(f"OK plain {hostname} {tag} data={data}")
        except Exception as e:
            print(f"DROP {hostname} {tag}: {e}")


if __name__ == "__main__":
    main()
