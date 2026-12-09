# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Collect frozen AoE II: DE parity baselines via AoE2Control Agent Bridge on Windows.

Runs a deterministic command script against a live DE match managed by AoE2Control,
captures command acceptance/rejection outcomes and periodic world observations,
and writes a versioned baseline JSON with a SHA-256 checksum for openage CI.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import time
import urllib.request
from pathlib import Path
from typing import Any


def _bridge_request(
    base_url: str, path: str, payload: dict[str, Any] | None = None, timeout: float = 10.0
) -> dict[str, Any]:
    url = f"{base_url.rstrip('/')}/{path.lstrip('/')}"
    data = json.dumps(payload).encode("utf-8") if payload is not None else None
    headers = {"Content-Type": "application/json"} if data is not None else {}
    req = urllib.request.Request(
        url, data=data, headers=headers, method="POST" if data is not None else "GET"
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


def _poll_until(
    base_url: str, target_ms: int, poll_interval_s: float, observations: list[dict[str, Any]]
) -> dict[str, Any]:
    while True:
        obs = _bridge_request(base_url, "/observation")
        observations.append(obs)
        if int(obs.get("game_time_ms", 0)) >= target_ms:
            return obs
        time.sleep(poll_interval_s)


def collect_baseline(
    bridge_url: str,
    script: dict[str, Any],
    poll_interval_s: float = 0.25,
) -> dict[str, Any]:
    """Execute a timed command script on AoE2Control Agent Bridge and collect observations."""
    info = _bridge_request(bridge_url, "/info")
    observations: list[dict[str, Any]] = []
    command_log: list[dict[str, Any]] = []

    commands = sorted(
        script.get("commands", []),
        key=lambda c: (float(c["at_s"]), int(c.get("seq", 0))),
    )
    end_s = float(script.get("end_s", max((float(c["at_s"]) for c in commands), default=0.0) + 10.0))

    for idx, cmd in enumerate(commands, start=1):
        target_ms = round(float(cmd["at_s"]) * 1000)
        before_obs = _poll_until(bridge_url, target_ms, poll_interval_s, observations)
        t0 = time.perf_counter()
        resp = _bridge_request(bridge_url, "/command", payload=cmd)
        rtt_ms = (time.perf_counter() - t0) * 1000.0
        after_obs = _bridge_request(bridge_url, "/observation")
        observations.append(after_obs)

        pid = str(cmd.get("player", 0))
        command_log.append(
            {
                "seq": int(cmd.get("seq", idx)),
                "at_s": float(before_obs.get("game_time_ms", target_ms)) / 1000.0,
                "player": int(cmd.get("player", 0)),
                "type": str(cmd["type"]),
                "status": resp.get("status", "unknown"),
                "accepted": bool(resp.get("accepted", resp.get("status") == "accepted")),
                "reason": resp.get("reason"),
                "created_case_id": cmd.get("result_case_id"),
                "created_entity_id": resp.get("created_entity_id"),
                "foundation_tiles": resp.get("foundation_tiles", []),
                "resources_before": before_obs.get("players", {}).get(pid, {}).get("resources"),
                "resources_after": after_obs.get("players", {}).get(pid, {}).get("resources"),
                "bridge_rtt_ms": round(rtt_ms, 3),
            }
        )

    _poll_until(bridge_url, round(end_s * 1000), poll_interval_s, observations)

    payload: dict[str, Any] = {
        "engine": "aoe2de",
        "metadata": {
            "bridge_url": bridge_url,
            "de_build": info.get("game_build", "unknown"),
            "scenario_name": script.get("name", "unnamed"),
            "poll_interval_s": poll_interval_s,
            "collected_at_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        },
        "commands": command_log,
        "observations": observations,
    }
    canonical = json.dumps(payload, sort_keys=True, separators=(",", ":")).encode("utf-8")
    payload["metadata"]["sha256"] = hashlib.sha256(canonical).hexdigest()
    return payload


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Collect AoE II: DE parity baseline via AoE2Control Agent Bridge."
    )
    parser.add_argument(
        "--bridge-url", default="http://127.0.0.1:8080", help="AoE2Control Agent Bridge HTTP URL."
    )
    parser.add_argument(
        "--script", required=True, type=Path, help="Path to timed parity command script JSON."
    )
    parser.add_argument("--output", required=True, type=Path, help="Output path for frozen DE baseline JSON.")
    parser.add_argument(
        "--poll-interval", type=float, default=0.25, help="Observation poll interval in seconds."
    )
    args = parser.parse_args(argv)

    script = json.loads(args.script.read_text(encoding="utf-8"))
    baseline = collect_baseline(args.bridge_url, script, poll_interval_s=args.poll_interval)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(baseline, sort_keys=True, indent=2) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
