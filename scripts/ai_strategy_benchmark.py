# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Headless 4-strategy AI benchmark and AI-vs-AI comparison suite."""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import shutil
import statistics
import subprocess
import sys
from collections import Counter
from dataclasses import dataclass
from pathlib import Path
from time import perf_counter
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from openage.scenario import random_map  # noqa: E402 - script runs directly from repo root

STRATEGIES: tuple[str, ...] = ("baseline", "hd_reference", "hd_3_5_ai", "hd_3_6_ai")
PHASES: tuple[str, ...] = (
    "sync_world",
    "observe",
    "threat_mission",
    "strategy_escrow",
    "economy_gather",
    "build",
    "military",
    "submit",
)
BUILDING_MARKERS: tuple[str, ...] = (
    ".towncenter",
    ".house",
    ".barracks",
    ".archeryrange",
    ".stable",
    ".mill",
    ".lumbercamp",
    ".miningcamp",
    ".blacksmith",
    ".market",
    ".monastery",
    ".university",
    ".siegeworkshop",
    ".castle",
    ".outpost",
    ".watchtower",
    ".guardtower",
    ".keep",
    ".dock",
    ".farm",
    ".wall",
    ".gate",
    ".wonder",
)


@dataclass(frozen=True)
class BenchmarkJob:
    """Single headless benchmark invocation specification."""

    suite: str
    case_id: str
    label: str
    mode: str  # "campaign" or "standard"
    campaign_rel: str
    scenario_config: dict[str, Any]
    primary_strategy: str
    players: tuple[tuple[int, str], ...]
    standard_players: int = 2
    standard_size: int = 96
    standard_seed: int = 42


def _classify_unit_type(fqon: str) -> str:
    lower = fqon.lower()
    if lower.endswith(".villager"):
        return "villager"
    if any(lower.endswith(marker) for marker in BUILDING_MARKERS):
        return "building"
    return "military"


def _prepare_campaign_overlay(repo_root: Path, work_dir: Path, campaign_rel: str) -> None:
    mission_dir = repo_root / "assets" / "converted" / "campaigns" / campaign_rel
    if not (mission_dir / "scenario.json").is_file():
        raise FileNotFoundError(f"Missing scenario.json: {mission_dir / 'scenario.json'}")
    conv_dir = work_dir / "assets" / "converted"
    conv_dir.mkdir(parents=True, exist_ok=True)
    repo_conv = (repo_root / "assets" / "converted").resolve()
    os.symlink(repo_conv / "engine", conv_dir / "engine")
    os.symlink(repo_conv / "de2_base", conv_dir / "de2_base")
    ww_dir = conv_dir / "ww_mvp"
    ww_dir.mkdir()
    for item in (repo_conv / "ww_mvp").iterdir():
        if item.name != "campaign":
            os.symlink(item, ww_dir / item.name)
    (ww_dir / "campaign").mkdir()
    os.symlink(mission_dir.resolve(), ww_dir / "campaign" / "william_wallace")


def _prepare_standard_overlay(
    repo_root: Path,
    work_dir: Path,
    players: int,
    size: int,
    seed: int,
) -> None:
    scenario = random_map.generate_map(seed, size, "标准", players, "开阔平原")
    random_map.prepare_assets(repo_root / "assets", work_dir / "assets", scenario)


def _wallace1_mission_plan() -> dict[str, Any]:
    return {
        "tasks": [
            {
                "id": "flag1",
                "kind": "move_to_area",
                "area": [52, 29, 55, 45],
                "allow_economy": False,
                "allow_scouting": False,
                "engage_en_route": True,
                "complete_when_trigger": "original.3",
            },
            {
                "id": "flag2",
                "kind": "move_to_area",
                "area": [61, 31, 64, 42],
                "allow_economy": False,
                "allow_scouting": False,
                "engage_en_route": True,
                "complete_when_trigger": "original.5",
            },
            {
                "id": "flag3",
                "kind": "move_to_area",
                "area": [58, 48, 69, 51],
                "allow_economy": False,
                "allow_scouting": False,
                "engage_en_route": True,
                "complete_when_trigger": "original.11",
            },
            {
                "id": "flag4",
                "kind": "move_to_area",
                "area": [42, 59, 71, 65],
                "allow_economy": False,
                "allow_scouting": False,
                "engage_en_route": True,
                "complete_when_trigger": "original.6",
            },
            {
                "id": "flag5",
                "kind": "move_to_area",
                "area": [70, 67, 77, 77],
                "allow_economy": False,
                "allow_scouting": False,
                "engage_en_route": True,
                "complete_when_trigger": "original.12",
            },
            {
                "id": "outpost_approach",
                "kind": "move_to_area",
                "area": [84, 57, 91, 63],
                "allow_economy": False,
                "allow_scouting": False,
                "engage_en_route": True,
                "complete_when_trigger": "original.7",
            },
            {
                "id": "destroy_outpost",
                "kind": "destroy_target",
                "targets": ["object_13430"],
                "area": [88, 49, 97, 58],
                "allow_economy": False,
                "allow_scouting": False,
                "complete_when_trigger": "original.13",
            },
            {
                "id": "home",
                "kind": "move_to_area",
                "area": [88, 21, 104, 37],
                "allow_economy": False,
                "allow_scouting": False,
                "engage_en_route": True,
                "complete_when_trigger": "original.16",
            },
            {
                "id": "defeat_english",
                "kind": "destroy_target",
                "area": [82, 16, 112, 45],
                "allow_economy": False,
                "allow_scouting": False,
                "complete_when_trigger": "original.8",
            },
        ]
    }


def _build_jobs(repo_root: Path, suite: str, skirmish_ticks: int) -> list[BenchmarkJob]:
    jobs: list[BenchmarkJob] = []

    if suite in ("all", "golden"):
        golden_specs = (
            ("ai_m1_01_scout", "cam1/1_Wallace_1", "Golden M1 Scout"),
            ("ai_m1_02_easy", "cam1/1_Wallace_1", "Golden M1 Easy"),
            ("ai_m2_01_economy", "cam1/1_Wallace_2", "Golden M2 Economy"),
        )
        for name, campaign_rel, label in golden_specs:
            base = json.loads((repo_root / "tests" / "golden" / "wallace" / f"{name}.json").read_text())
            for strategy in STRATEGIES:
                cfg = json.loads(json.dumps(base))
                cfg["ai"]["players"][0]["strategy"] = strategy
                if strategy != "baseline":
                    cfg.pop("ai_expect", None)
                pid = int(cfg["ai"]["players"][0]["player"])
                jobs.append(
                    BenchmarkJob(
                        suite="golden",
                        case_id=f"{name}__{strategy}",
                        label=label,
                        mode="campaign",
                        campaign_rel=campaign_rel,
                        scenario_config=cfg,
                        primary_strategy=strategy,
                        players=((pid, strategy),),
                    )
                )

    if suite in ("all", "campaign"):
        for strategy in STRATEGIES:
            w1_cfg = {
                "mission": 1,
                "tick_seconds": 1.0,
                "total_ticks": 320,
                "snapshot_ticks": list(range(20, 321, 20)),
                "track_instances": [],
                "commands": [],
                "ai": {
                    "population_limit": 200,
                    "players": [
                        {
                            "player": 0,
                            "strategy": strategy,
                            "difficulty": "moderate",
                            "seed": 7,
                            "attacks": True,
                            "scouting": False,
                            "economy_buildings": False,
                            "military_buildings": False,
                            "mission": _wallace1_mission_plan(),
                        }
                    ],
                },
            }
            jobs.append(
                BenchmarkJob(
                    suite="campaign",
                    case_id=f"wallace1__{strategy}",
                    label="Wallace 1 (Military Mission)",
                    mode="campaign",
                    campaign_rel="cam1/1_Wallace_1",
                    scenario_config=w1_cfg,
                    primary_strategy=strategy,
                    players=((0, strategy),),
                )
            )

            w2_cfg = {
                "mission": 2,
                "tick_seconds": 1.0,
                "total_ticks": 420,
                "snapshot_ticks": list(range(20, 421, 20)),
                "track_instances": [],
                "commands": [],
                "ai": {
                    "population_limit": 75,
                    "players": [
                        {
                            "player": 0,
                            "strategy": strategy,
                            "difficulty": "moderate",
                            "seed": 7,
                            "attacks": False,
                            "economy_buildings": False,
                            "military_buildings": False,
                            "mission": {
                                "tasks": [
                                    {
                                        "id": "gather_supplies",
                                        "kind": "collect_resources",
                                        "resources": {"food": 50, "wood": 50, "gold": 50},
                                        "allow_economy": False,
                                        "allow_scouting": True,
                                    }
                                ]
                            },
                        }
                    ],
                },
            }
            jobs.append(
                BenchmarkJob(
                    suite="campaign",
                    case_id=f"wallace2__{strategy}",
                    label="Wallace 2 (Economy Mission)",
                    mode="campaign",
                    campaign_rel="cam1/1_Wallace_2",
                    scenario_config=w2_cfg,
                    primary_strategy=strategy,
                    players=((0, strategy),),
                )
            )

            w3_cfg = {
                "mission": 3,
                "tick_seconds": 1.0,
                "total_ticks": 280,
                "snapshot_ticks": list(range(20, 281, 20)),
                "track_instances": [],
                "commands": [],
                "ai": {
                    "population_limit": 75,
                    "players": [
                        {
                            "player": 0,
                            "strategy": strategy,
                            "difficulty": "moderate",
                            "seed": 7,
                            "attacks": False,
                            "scouting": False,
                            "economy_buildings": True,
                            "military_buildings": True,
                            "mission": {
                                "tasks": [
                                    {
                                        "id": "build_barracks",
                                        "kind": "build_structures",
                                        "subject_suffix": ".Barracks",
                                        "count": 1,
                                        "allow_economy": True,
                                        "allow_scouting": False,
                                    },
                                    {
                                        "id": "train_militia",
                                        "kind": "train_units",
                                        "subject_suffix": ".Militia",
                                        "count": 4,
                                        "allow_economy": True,
                                        "allow_scouting": False,
                                    },
                                ]
                            },
                        }
                    ],
                },
            }
            jobs.append(
                BenchmarkJob(
                    suite="campaign",
                    case_id=f"wallace3__{strategy}",
                    label="Wallace 3 (Build+Train Mission)",
                    mode="campaign",
                    campaign_rel="cam1/1_Wallace_3",
                    scenario_config=w3_cfg,
                    primary_strategy=strategy,
                    players=((0, strategy),),
                )
            )

    if suite in ("all", "stress"):
        stress_specs = (
            ("aow1_economy", "cam0/0_Challenges_1", "AoW 1 Early Economy", 240, 25, 10, False),
            ("aow4_rush", "cam0/0_Challenges_4", "AoW 4 Rushing Enemy", 240, 20, 20, True),
        )
        for cid, rel, label, ticks, workers, army, attacks in stress_specs:
            for strategy in STRATEGIES:
                cfg = {
                    "mission": int(rel.rsplit("_", 1)[1]),
                    "tick_seconds": 1.0,
                    "total_ticks": ticks,
                    "snapshot_ticks": [1, 60, 120, 180, ticks],
                    "track_instances": [],
                    "commands": [],
                    "ai": {
                        "population_limit": 200,
                        "players": [
                            {
                                "player": 0,
                                "strategy": strategy,
                                "difficulty": "hard",
                                "seed": 1,
                                "workers": workers,
                                "army": army,
                                "attacks": attacks,
                                "military_buildings": True,
                                "economy_buildings": True,
                                "max_orders": 10000,
                            }
                        ],
                    },
                }
                jobs.append(
                    BenchmarkJob(
                        suite="stress",
                        case_id=f"{cid}__{strategy}",
                        label=label,
                        mode="campaign",
                        campaign_rel=rel,
                        scenario_config=cfg,
                        primary_strategy=strategy,
                        players=((0, strategy),),
                    )
                )

    if suite in ("all", "skirmish"):
        snap_ticks = sorted(
            {1, 60, 120, 180, 240, 300, 360, skirmish_ticks} & set(range(1, skirmish_ticks + 1))
        )
        for idx_a, strat_a in enumerate(STRATEGIES):
            for idx_b, strat_b in enumerate(STRATEGIES):
                if idx_a >= idx_b:
                    continue
                pairings = ((strat_a, strat_b), (strat_b, strat_a))
                for seat_idx, (p0_strat, p1_strat) in enumerate(pairings, start=1):
                    cfg = {
                        "scenario_fqon": random_map.SCENARIO_FQON,
                        "player_setup_fqon": "",
                        "modpacks": ["de2_base"],
                        "tick_seconds": 1.0,
                        "total_ticks": skirmish_ticks,
                        "snapshot_ticks": snap_ticks,
                        "track_instances": [],
                        "commands": [],
                        "ai": {
                            "population_limit": 75,
                            "players": [
                                {
                                    "player": 0,
                                    "strategy": p0_strat,
                                    "difficulty": "hard",
                                    "seed": 101,
                                    "attacks": True,
                                    "military_buildings": True,
                                    "economy_buildings": True,
                                    "max_orders": 10000,
                                },
                                {
                                    "player": 1,
                                    "strategy": p1_strat,
                                    "difficulty": "hard",
                                    "seed": 102,
                                    "attacks": True,
                                    "military_buildings": True,
                                    "economy_buildings": True,
                                    "max_orders": 10000,
                                },
                            ],
                        },
                    }
                    jobs.append(
                        BenchmarkJob(
                            suite="skirmish",
                            case_id=f"1v1_{p0_strat}_vs_{p1_strat}_s{seat_idx}",
                            label=f"1v1 {p0_strat} (P0) vs {p1_strat} (P1)",
                            mode="standard",
                            campaign_rel="",
                            scenario_config=cfg,
                            primary_strategy=p0_strat,
                            players=((0, p0_strat), (1, p1_strat)),
                            standard_players=2,
                            standard_size=96,
                            standard_seed=42,
                        )
                    )

        ffa_ticks = min(skirmish_ticks, 300)
        ffa_snaps = sorted({1, 60, 120, 180, 240, ffa_ticks} & set(range(1, ffa_ticks + 1)))
        ffa_cfg = {
            "scenario_fqon": random_map.SCENARIO_FQON,
            "player_setup_fqon": "",
            "modpacks": ["de2_base"],
            "tick_seconds": 1.0,
            "total_ticks": ffa_ticks,
            "snapshot_ticks": ffa_snaps,
            "track_instances": [],
            "commands": [],
            "ai": {
                "population_limit": 75,
                "players": [
                    {
                        "player": pid,
                        "strategy": strat,
                        "difficulty": "hard",
                        "seed": 200 + pid,
                        "attacks": True,
                        "military_buildings": True,
                        "economy_buildings": True,
                        "max_orders": 10000,
                    }
                    for pid, strat in enumerate(STRATEGIES)
                ],
            },
        }
        jobs.append(
            BenchmarkJob(
                suite="skirmish",
                case_id="ffa_4way_all_strategies",
                label="4-Way FFA (96x96/128x128)",
                mode="standard",
                campaign_rel="",
                scenario_config=ffa_cfg,
                primary_strategy="multi",
                players=tuple((pid, strat) for pid, strat in enumerate(STRATEGIES)),
                standard_players=4,
                standard_size=128,
                standard_seed=42,
            )
        )

    return jobs


def _parse_snapshot(snapshot: str) -> dict[str, Any]:
    ticks: list[dict[str, Any]] = []
    current_tick: dict[str, Any] | None = None
    current_player: int | None = None
    in_ops = False
    op_counts_by_player: dict[int, Counter[str]] = {}
    profiles: dict[int, dict[str, int]] = {}
    victory_tick: int | None = None
    defeat_tick: int | None = None

    for line in snapshot.splitlines():
        if line == "AI_OPERATIONS":
            in_ops = True
            current_player = None
            continue
        if in_ops:
            if line.startswith("AI_PROFILE "):
                fields = dict(tok.split("=", 1) for tok in line.split()[1:] if "=" in tok)
                pid = int(fields["player"])
                profiles[pid] = {
                    "dropped": int(fields.get("dropped", "0")),
                    "apm": int(fields.get("apm", "0")),
                    "aps": int(fields.get("aps", "0")),
                }
            elif line.startswith("AI ms="):
                parts = line.split()
                pid = None
                for tok in parts[1:]:
                    if tok.startswith("player="):
                        pid = int(tok.split("=", 1)[1])
                        break
                if pid is not None and len(parts) > 5:
                    op_counts_by_player.setdefault(pid, Counter())[parts[5]] += 1
            continue

        if line.startswith("=== TICK "):
            if current_tick is not None:
                ticks.append(current_tick)
            tick_num = int(line.split()[2])
            current_tick = {
                "tick": tick_num,
                "lifecycle": "UNKNOWN",
                "victory": 0,
                "defeat": 0,
                "players": {},
            }
            current_player = None
        elif current_tick is not None:
            if line.startswith("mission: "):
                parts = [p.strip() for p in line.split("|")]
                current_tick["lifecycle"] = parts[0].split(":", 1)[1].strip()
                for part in parts[1:]:
                    if part.startswith("victory="):
                        v = int(part.split("=", 1)[1])
                        current_tick["victory"] = v
                        if v == 1 and victory_tick is None:
                            victory_tick = int(current_tick["tick"])
                    elif part.startswith("defeat="):
                        d = int(part.split("=", 1)[1])
                        current_tick["defeat"] = d
                        if d == 1 and defeat_tick is None:
                            defeat_tick = int(current_tick["tick"])
            elif line.startswith("AI_STATE "):
                fields = dict(tok.split("=", 1) for tok in line.split()[1:] if "=" in tok)
                pid = int(fields["player"])
                current_player = pid
                pop_cur, pop_cap = (int(x) for x in fields["pop"].split("/", 1))
                current_tick["players"][pid] = {
                    "wood": int(fields["wood"]),
                    "food": int(fields["food"]),
                    "gold": int(fields["gold"]),
                    "stone": int(fields["stone"]),
                    "pop": pop_cur,
                    "pop_cap": pop_cap,
                    "villager": 0,
                    "military": 0,
                    "building": 0,
                    "town_centers": 0,
                    "total_hp": 0,
                }
            elif line.startswith("AI_UNIT ") and current_player is not None:
                fields = dict(tok.split("=", 1) for tok in line.split()[1:] if "=" in tok)
                pstate = current_tick["players"][current_player]
                utype = fields["type"]
                hp = max(0, int(fields.get("hp", "0")))
                kind = _classify_unit_type(utype)
                pstate[kind] += 1
                if utype.lower().endswith(".towncenter"):
                    pstate["town_centers"] += 1
                pstate["total_hp"] += hp

    if current_tick is not None:
        ticks.append(current_tick)

    return {
        "first": ticks[0] if ticks else {},
        "last": ticks[-1] if ticks else {},
        "victory_tick": victory_tick,
        "defeat_tick": defeat_tick,
        "op_counts_by_player": {pid: dict(cnt) for pid, cnt in op_counts_by_player.items()},
        "profiles": profiles,
    }


def _run_job(
    repo_root: Path,
    executable: Path,
    work_root: Path,
    job: BenchmarkJob,
    timeout_s: int,
) -> dict[str, Any]:
    work_dir = work_root / job.suite / job.case_id
    if work_dir.exists():
        shutil.rmtree(work_dir)
    work_dir.mkdir(parents=True)

    started = perf_counter()
    try:
        if job.mode == "campaign":
            _prepare_campaign_overlay(repo_root, work_dir, job.campaign_rel)
        else:
            _prepare_standard_overlay(
                repo_root, work_dir, job.standard_players, job.standard_size, job.standard_seed
            )
    except Exception as exc:
        return {
            "suite": job.suite,
            "case_id": job.case_id,
            "label": job.label,
            "primary_strategy": job.primary_strategy,
            "players": list(job.players),
            "status": "PREP_ERR",
            "error": str(exc),
            "wall_s": perf_counter() - started,
        }

    case_path = work_dir / "case.json"
    result_path = work_dir / "result.json"
    log_path = work_dir / "worker.log"
    case_path.write_text(json.dumps(job.scenario_config), encoding="utf-8")

    try:
        with log_path.open("wb") as log_file:
            proc = subprocess.run(
                [
                    str(executable),
                    "test",
                    "-qq",
                    "--demo",
                    "testing.wallace_golden.case_worker",
                    str(case_path),
                    str(work_dir / "assets"),
                    str(result_path),
                ],
                cwd=str(repo_root),
                stdout=log_file,
                stderr=subprocess.STDOUT,
                timeout=timeout_s,
                check=False,
            )
    except subprocess.TimeoutExpired:
        return {
            "suite": job.suite,
            "case_id": job.case_id,
            "label": job.label,
            "primary_strategy": job.primary_strategy,
            "players": list(job.players),
            "status": "TIMEOUT",
            "error": f"Exceeded {timeout_s}s",
            "wall_s": perf_counter() - started,
        }

    if proc.returncode != 0 or not result_path.is_file():
        tail = "\n".join(log_path.read_text(encoding="utf-8", errors="replace").splitlines()[-10:])
        return {
            "suite": job.suite,
            "case_id": job.case_id,
            "label": job.label,
            "primary_strategy": job.primary_strategy,
            "players": list(job.players),
            "status": f"EXIT({proc.returncode})",
            "error": tail,
            "wall_s": perf_counter() - started,
        }

    raw = json.loads(result_path.read_text(encoding="utf-8"))
    parsed = _parse_snapshot(raw["snapshot"])
    return {
        "suite": job.suite,
        "case_id": job.case_id,
        "label": job.label,
        "primary_strategy": job.primary_strategy,
        "players": list(job.players),
        "status": "OK",
        "wall_s": perf_counter() - started,
        "worker_wall_s": raw.get("wall_seconds", 0.0),
        "stages": raw.get("stages", {}),
        "parsed": parsed,
        "ai_perf": raw.get("ai_perf") or {"players": []},
    }


def _player_score(pstate: dict[str, Any]) -> int:
    res = pstate["wood"] + pstate["food"] + pstate["gold"] + pstate["stone"]
    return (
        pstate["villager"] * 100
        + pstate["military"] * 160
        + pstate["building"] * 140
        + pstate["town_centers"] * 400
        + res // 5
        + pstate["total_hp"] // 25
    )


def _print_reports(results: list[dict[str, Any]]) -> None:
    single = [r for r in results if r["status"] == "OK" and r["suite"] in ("golden", "campaign", "stress")]
    if single:
        print("\n### Single-AI & Campaign Results\n")
        print(
            "| Suite | Case | Strategy | Outcome | WinTick | Pop | Vil/Mil/Bld | W/F/G/S | Ops (Att) "
            "| Calls | Total ms | Avg us | Max us | Rej/Acc |"
        )
        print("| --- | --- | --- | --- | ---: | ---: | --- | --- | --- | ---: | ---: | ---: | ---: | --- |")
        for r in single:
            pid = r["players"][0][0]
            last = r["parsed"]["last"]
            players_map = last.get("players", {})
            pstate = players_map.get(pid, players_map.get(str(pid), {}))
            op_by_player = r["parsed"]["op_counts_by_player"]
            ops_map = op_by_player.get(pid, op_by_player.get(str(pid), {}))
            total_ops = sum(ops_map.values())
            att_ops = ops_map.get("ATTACK", 0)
            if last.get("victory"):
                outcome = "VICTORY"
            elif last.get("defeat"):
                outcome = "DEFEAT"
            else:
                outcome = last.get("lifecycle", "?")
            wt = r["parsed"].get("victory_tick")
            wt_s = str(wt) if wt is not None else "-"
            perfs = [p for p in r["ai_perf"].get("players", []) if p["player"] == pid]
            pf = perfs[0] if perfs else {}
            calls = pf.get("invoke_calls", 0)
            tot_us = pf.get("total_us", 0)
            avg_us = tot_us / calls if calls else 0.0
            max_us = pf.get("max_us", 0)
            rej = pf.get("dispatches_rejected", 0)
            acc = pf.get("dispatches_accepted", 0)
            res_str = (
                f"{pstate.get('wood', 0)}/{pstate.get('food', 0)}/"
                f"{pstate.get('gold', 0)}/{pstate.get('stone', 0)}"
            )
            print(
                f"| {r['suite']} | {r['label']} | `{r['primary_strategy']}` | {outcome} | {wt_s} "
                f"| {pstate.get('pop', 0)}/{pstate.get('pop_cap', 0)} "
                f"| {pstate.get('villager', 0)}/{pstate.get('military', 0)}/{pstate.get('building', 0)} "
                f"| {res_str} | {total_ops} ({att_ops}) | {calls} | {tot_us / 1000.0:.2f} "
                f"| {avg_us:.1f} | {max_us} | {rej}/{acc} |"
            )

    skirmish_1v1 = [r for r in results if r["status"] == "OK" and r["case_id"].startswith("1v1_")]
    if skirmish_1v1:
        print("\n### 1v1 AI-vs-AI Head-to-Head Results\n")
        print(
            "| Match | P0 (`strategy`) | P1 (`strategy`) | P0 Vil/Mil/Bld (Pop, HP, Att) "
            "| P1 Vil/Mil/Bld (Pop, HP, Att) | P0 vs P1 Score | Edge |"
        )
        print("| --- | --- | --- | --- | --- | --- | --- |")
        edge_wins: Counter[str] = Counter()
        edge_losses: Counter[str] = Counter()
        score_diffs: dict[str, list[int]] = {s: [] for s in STRATEGIES}
        for r in skirmish_1v1:
            p0_id, p0_strat = r["players"][0]
            p1_id, p1_strat = r["players"][1]
            p_map = r["parsed"]["last"].get("players", {})
            s0 = p_map.get(p0_id, p_map.get(str(p0_id), {}))
            s1 = p_map.get(p1_id, p_map.get(str(p1_id), {}))
            op_by_player = r["parsed"]["op_counts_by_player"]
            op0 = op_by_player.get(p0_id, op_by_player.get(str(p0_id), {})).get("ATTACK", 0)
            op1 = op_by_player.get(p1_id, op_by_player.get(str(p1_id), {})).get("ATTACK", 0)
            sc0 = _player_score(s0) if s0 else 0
            sc1 = _player_score(s1) if s1 else 0
            score_diffs[p0_strat].append(sc0 - sc1)
            score_diffs[p1_strat].append(sc1 - sc0)
            if sc0 > sc1:
                edge = f"{p0_strat} (+{sc0 - sc1})"
                edge_wins[p0_strat] += 1
                edge_losses[p1_strat] += 1
            elif sc1 > sc0:
                edge = f"{p1_strat} (+{sc1 - sc0})"
                edge_wins[p1_strat] += 1
                edge_losses[p0_strat] += 1
            else:
                edge = "TIE"
            p0_desc = (
                f"{s0.get('villager', 0)}/{s0.get('military', 0)}/{s0.get('building', 0)} "
                f"({s0.get('pop', 0)}/{s0.get('pop_cap', 0)}, {s0.get('total_hp', 0)}, {op0})"
            )
            p1_desc = (
                f"{s1.get('villager', 0)}/{s1.get('military', 0)}/{s1.get('building', 0)} "
                f"({s1.get('pop', 0)}/{s1.get('pop_cap', 0)}, {s1.get('total_hp', 0)}, {op1})"
            )
            print(
                f"| {r['case_id']} | `{p0_strat}` | `{p1_strat}` | {p0_desc} "
                f"| {p1_desc} | {sc0} vs {sc1} | {edge} |"
            )

        print("\n#### 1v1 Aggregate Standing\n")
        print("| Strategy | Wins | Losses | Avg Score Diff |")
        print("| --- | ---: | ---: | ---: |")
        for strat in STRATEGIES:
            diffs = score_diffs[strat]
            avg_diff = statistics.mean(diffs) if diffs else 0.0
            print(f"| `{strat}` | {edge_wins[strat]} | {edge_losses[strat]} | {avg_diff:+.1f} |")

    ffa = [r for r in results if r["status"] == "OK" and r["case_id"] == "ffa_4way_all_strategies"]
    if ffa:
        r = ffa[0]
        print(f"\n### 4-Way FFA Results (wall={r['wall_s']:.1f}s)\n")
        print(
            "| Player | Strategy | Pop | Vil/Mil/Bld | W/F/G/S | Total HP | Ops (Att) | Score | Avg us/call |"
        )
        print("| ---: | --- | ---: | --- | --- | ---: | --- | ---: | ---: |")
        p_map = r["parsed"]["last"].get("players", {})
        op_by_player = r["parsed"]["op_counts_by_player"]
        perf_by_p = {p["player"]: p for p in r["ai_perf"].get("players", [])}
        for pid, strat in r["players"]:
            st = p_map.get(pid, p_map.get(str(pid), {}))
            ops = op_by_player.get(pid, op_by_player.get(str(pid), {}))
            pf = perf_by_p.get(pid, {})
            calls = pf.get("invoke_calls", 0)
            avg_us = pf.get("total_us", 0) / calls if calls else 0.0
            print(
                f"| {pid} | `{strat}` | {st.get('pop', 0)}/{st.get('pop_cap', 0)} "
                f"| {st.get('villager', 0)}/{st.get('military', 0)}/{st.get('building', 0)} "
                f"| {st.get('wood', 0)}/{st.get('food', 0)}/{st.get('gold', 0)}/{st.get('stone', 0)} "
                f"| {st.get('total_hp', 0)} | {sum(ops.values())} ({ops.get('ATTACK', 0)}) "
                f"| {_player_score(st) if st else 0} | {avg_us:.1f} |"
            )

    print("\n### Aggregated CPU Overhead & Cache Efficiency (All OK Runs)\n")
    print(
        "| Strategy | Samples | Calls | Total ms | Avg us/call | Peak max us | Vis Hit% | Econ Hit% "
        "| Acc | Rej (Rej%) | Top Reject Reason |"
    )
    print("| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- |")
    phase_totals: dict[str, Counter[str]] = {s: Counter() for s in STRATEGIES}
    phase_max_p95: dict[str, dict[str, int]] = {s: dict.fromkeys(PHASES, 0) for s in STRATEGIES}
    for strat in STRATEGIES:
        rows = [
            p
            for r in results
            if r["status"] == "OK"
            for p in r["ai_perf"].get("players", [])
            if p.get("strategy") == strat
        ]
        if not rows:
            continue
        calls = sum(p["invoke_calls"] for p in rows)
        tot_us = sum(p["total_us"] for p in rows)
        peak_us = max(p["max_us"] for p in rows)
        vh = sum(p["visibility_hits"] for p in rows)
        vm = sum(p["visibility_misses"] for p in rows)
        eh = sum(p["economy_hits"] for p in rows)
        em = sum(p["economy_misses"] for p in rows)
        acc = sum(p["dispatches_accepted"] for p in rows)
        rej = sum(p["dispatches_rejected"] for p in rows)
        rej_reasons: Counter[str] = Counter()
        for p in rows:
            for k, v in p.get("rejected_by_reason", {}).items():
                rej_reasons[k] += v
            for ph in PHASES:
                pdata = p.get("phases", {}).get(ph, {})
                phase_totals[strat][ph] += pdata.get("total_us", 0)
                phase_max_p95[strat][ph] = max(phase_max_p95[strat][ph], pdata.get("p95_us", 0))
        vis_pct = 100.0 * vh / (vh + vm) if (vh + vm) else 100.0
        econ_pct = 100.0 * eh / (eh + em) if (eh + em) else 100.0
        rej_pct = 100.0 * rej / (acc + rej) if (acc + rej) else 0.0
        top_rej = ", ".join(f"{k}:{v}" for k, v in rej_reasons.most_common(2)) or "-"
        avg_call = tot_us / calls if calls else 0.0
        print(
            f"| `{strat}` | {len(rows)} | {calls} | {tot_us / 1000.0:.2f} | {avg_call:.1f} "
            f"| {peak_us} | {vis_pct:.1f}% | {econ_pct:.1f}% | {acc} | {rej} ({rej_pct:.1f}%) | {top_rej} |"
        )

    print("\n### 8-Phase CPU Share (%) & Peak p95 (us)\n")
    header = "| Strategy | " + " | ".join(ph for ph in PHASES) + " |"
    sep = "| --- | " + " | ".join("---:" for _ in PHASES) + " |"
    print(header)
    print(sep)
    for strat in STRATEGIES:
        tot = sum(phase_totals[strat].values())
        if not tot:
            continue
        cells = [
            f"{100.0 * phase_totals[strat][ph] / tot:.1f}% ({phase_max_p95[strat][ph]}us)" for ph in PHASES
        ]
        print(f"| `{strat}` | " + " | ".join(cells) + " |")


def main(argv: list[str] | None = None) -> int:
    """Run the 4-strategy AI benchmark suite and output Markdown + optional JSON."""
    parser = argparse.ArgumentParser(description=main.__doc__)
    parser.add_argument("--suite", choices=("all", "golden", "campaign", "stress", "skirmish"), default="all")
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--timeout", type=int, default=300)
    parser.add_argument("--skirmish-ticks", type=int, default=480)
    parser.add_argument("--filter", default="")
    parser.add_argument("--work-dir", type=Path, default=Path("/tmp/openage-agent/m2_bench"))
    parser.add_argument("--out-json", type=Path, default=None)
    args = parser.parse_args(argv)

    executable = REPO_ROOT / "bin" / ("run.exe" if os.name == "nt" else "run")
    if not executable.exists():
        print(f"Missing build executable: {executable}", file=sys.stderr)
        return 2

    jobs = _build_jobs(REPO_ROOT, args.suite, args.skirmish_ticks)
    if args.filter:
        jobs = [j for j in jobs if args.filter in j.case_id or args.filter in j.label]
    if not jobs:
        print("No benchmark jobs matched.", file=sys.stderr)
        return 2

    args.work_dir.mkdir(parents=True, exist_ok=True)
    results: list[dict[str, Any]] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        future_map = {
            pool.submit(_run_job, REPO_ROOT, executable, args.work_dir, job, args.timeout): idx
            for idx, job in enumerate(jobs)
        }
        ordered: dict[int, dict[str, Any]] = {}
        for fut in concurrent.futures.as_completed(future_map):
            idx = future_map[fut]
            res = fut.result()
            ordered[idx] = res
            print(f"[{res['status']}] {res['suite']}/{res['case_id']} ({res['wall_s']:.1f}s)", flush=True)
        results = [ordered[i] for i in range(len(jobs))]

    if args.out_json is not None:
        args.out_json.parent.mkdir(parents=True, exist_ok=True)
        args.out_json.write_text(json.dumps(results, indent=2), encoding="utf-8")

    _print_reports(results)
    failures = [r for r in results if r["status"] != "OK"]
    if failures:
        print("\n### Failures\n", file=sys.stderr)
        for fail in failures:
            err = fail.get("error", "")
            print(f"- {fail['suite']}/{fail['case_id']}: {fail['status']} {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
