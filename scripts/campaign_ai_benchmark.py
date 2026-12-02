# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Multi-campaign headless AI benchmark runner (10-20 minute missions)."""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import shutil
import subprocess
import sys
from collections import Counter
from dataclasses import dataclass
from pathlib import Path
from time import perf_counter


@dataclass(frozen=True)
class MissionBenchmarkSpec:
    """Configuration for one headless campaign AI benchmark run."""

    campaign_rel: str
    label: str
    duration_seconds: int
    workers_target: int
    army_target: int
    attacks: bool = False
    difficulty: str = "hard"
    population_limit: int = 200
    aow_benchmark: str = ""


DEFAULT_MISSIONS: tuple[MissionBenchmarkSpec, ...] = (
    MissionBenchmarkSpec(
        campaign_rel="cam0/0_Challenges_1",
        label="Art of War 1: Early Economy",
        duration_seconds=900,
        workers_target=25,
        army_target=10,
        attacks=False,
        aow_benchmark="AoW1 Silver/Gold (>=21 vils in ~8m / strong dark eco)",
    ),
    MissionBenchmarkSpec(
        campaign_rel="cam0/0_Challenges_2",
        label="Art of War 2: Fast Castle Age",
        duration_seconds=900,
        workers_target=25,
        army_target=12,
        attacks=False,
        aow_benchmark="AoW2 Silver/Gold (Castle Age eco + 800F/200G surplus)",
    ),
    MissionBenchmarkSpec(
        campaign_rel="cam0/0_Challenges_3",
        label="Art of War 3: Booming",
        duration_seconds=1200,
        workers_target=40,
        army_target=12,
        attacks=False,
        aow_benchmark="AoW3 Silver/Gold (40+ vils / strong boom within 20m)",
    ),
    MissionBenchmarkSpec(
        campaign_rel="cam0/0_Challenges_4",
        label="Art of War 4: Rushing the Enemy",
        duration_seconds=900,
        workers_target=20,
        army_target=20,
        attacks=True,
        aow_benchmark="AoW4 Silver/Gold (military buildings + 10+ army + raid)",
    ),
    MissionBenchmarkSpec(
        campaign_rel="cam1/1_Wallace_2",
        label="Wallace 2: Feeding the Army",
        duration_seconds=600,
        workers_target=15,
        army_target=10,
        attacks=False,
        aow_benchmark="Eco expansion + food/wood/gold gather",
    ),
    MissionBenchmarkSpec(
        campaign_rel="cam2/2_Joan_1",
        label="Joan of Arc 1",
        duration_seconds=600,
        workers_target=10,
        army_target=15,
        attacks=True,
        aow_benchmark="Hero survival + army combat / defense",
    ),
    MissionBenchmarkSpec(
        campaign_rel="cam3/3_Saladin_1",
        label="Saladin 1",
        duration_seconds=600,
        workers_target=15,
        army_target=20,
        attacks=True,
        aow_benchmark="Army engagement + eco/military balance",
    ),
    MissionBenchmarkSpec(
        campaign_rel="cam5/5_Barbarossa_1",
        label="Barbarossa 1",
        duration_seconds=600,
        workers_target=25,
        army_target=20,
        attacks=True,
        aow_benchmark="Multi-front defense + boom + military buildup",
    ),
)


def _classify_unit_type(fqon: str) -> str:
    """Classify an AI_UNIT type string into villager, building, or military."""
    lower = fqon.lower()
    if lower.endswith(".villager"):
        return "villager"
    building_markers = (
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
    if any(lower.endswith(marker) for marker in building_markers):
        return "building"
    return "military"


def _prepare_overlay(repo_root: Path, work_dir: Path, spec: MissionBenchmarkSpec) -> tuple[int, int]:
    """Create a symlinked asset overlay for one campaign mission and return (mission_id, player_id)."""
    mission_dir = repo_root / "assets" / "converted" / "campaigns" / spec.campaign_rel
    scenario_path = mission_dir / "scenario.json"
    if not scenario_path.is_file():
        raise FileNotFoundError(f"Missing scenario.json: {scenario_path}")

    scenario_data = json.loads(scenario_path.read_text(encoding="utf-8"))
    definition = scenario_data.get("ScenarioDefinition", {})
    orig = definition.get("original_scenario", {})
    mission_id = int(orig.get("mission", 1))

    players = orig.get("players", [])
    playable_ids = [int(p["player_id"]) for p in players if not p.get("is_gaia", False) and "player_id" in p]
    player_id = 0 if 0 in playable_ids else (playable_ids[0] if playable_ids else 0)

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

    return mission_id, player_id


def _parse_snapshot(snapshot: str, player_id: int) -> dict[str, object]:
    """Extract initial/final economy, population, unit counts, lifecycle, and AI order summary."""
    ticks: list[dict[str, object]] = []
    current_tick: dict[str, object] | None = None
    in_ops = False
    op_counts: Counter[str] = Counter()
    dropped = None

    for line in snapshot.splitlines():
        if line == "AI_OPERATIONS":
            in_ops = True
            continue
        if in_ops:
            if line.startswith("AI_PROFILE "):
                for token in line.split()[1:]:
                    if token.startswith("dropped="):
                        dropped = int(token.split("=", 1)[1])
            elif line.startswith("AI ms="):
                parts = line.split()
                if len(parts) > 5:
                    op_counts[parts[5]] += 1
            continue

        if line.startswith("=== TICK "):
            if current_tick is not None:
                ticks.append(current_tick)
            current_tick = {
                "header": line,
                "lifecycle": "UNKNOWN",
                "victory": 0,
                "defeat": 0,
                "econ": {},
                "counts": Counter(),
            }
        elif current_tick is not None:
            if line.startswith("mission: "):
                parts = [p.strip() for p in line.split("|")]
                current_tick["lifecycle"] = parts[0].split(":", 1)[1].strip()
                for part in parts[1:]:
                    if part.startswith("victory="):
                        current_tick["victory"] = int(part.split("=", 1)[1])
                    elif part.startswith("defeat="):
                        current_tick["defeat"] = int(part.split("=", 1)[1])
            elif line.startswith(f"AI_STATE player={player_id} "):
                econ: dict[str, str] = {}
                for token in line.split()[1:]:
                    if "=" in token:
                        k, v = token.split("=", 1)
                        econ[k] = v
                current_tick["econ"] = econ
            elif line.startswith("AI_UNIT "):
                for token in line.split()[1:]:
                    if token.startswith("type="):
                        utype = token.split("=", 1)[1]
                        counts = current_tick["counts"]
                        assert isinstance(counts, Counter)
                        counts[_classify_unit_type(utype)] += 1
                        break

    if current_tick is not None:
        ticks.append(current_tick)

    first = ticks[0] if ticks else {}
    last = ticks[-1] if ticks else {}
    return {
        "first": first,
        "last": last,
        "op_counts": dict(op_counts),
        "total_ops": sum(op_counts.values()),
        "dropped": dropped,
    }


def _evaluate_verdict(spec: MissionBenchmarkSpec, parsed: dict[str, object]) -> str:
    """Evaluate AI economy and military progression against Art of War style criteria."""
    first = parsed.get("first", {})
    last = parsed.get("last", {})
    assert isinstance(first, dict) and isinstance(last, dict)
    first_econ = first.get("econ", {})
    last_econ = last.get("econ", {})
    first_counts = first.get("counts", Counter())
    last_counts = last.get("counts", Counter())
    assert isinstance(first_econ, dict) and isinstance(last_econ, dict)
    assert isinstance(first_counts, Counter) and isinstance(last_counts, Counter)

    ops = parsed.get("op_counts", {})
    assert isinstance(ops, dict)

    if last.get("defeat", 0):
        return "DEFEAT"
    if last.get("victory", 0):
        return "VICTORY"

    def _int_res(econ: dict[str, str], key: str) -> int:
        return int(econ.get(key, "0"))

    start_res = sum(_int_res(first_econ, k) for k in ("wood", "food", "gold", "stone"))
    end_res = sum(_int_res(last_econ, k) for k in ("wood", "food", "gold", "stone"))
    start_pop = int(first_econ.get("pop", "0/0").split("/")[0])
    end_pop = int(last_econ.get("pop", "0/0").split("/")[0])

    vils = last_counts.get("villager", 0)
    mil = last_counts.get("military", 0)
    blds = last_counts.get("building", 0)
    start_blds = first_counts.get("building", 0)

    if spec.campaign_rel == "cam0/0_Challenges_1":
        if vils >= 21:
            return "GOLD-LIKE (21+ vils)"
        if vils >= 12 or end_pop > start_pop:
            return "PARTIAL ECO"
        return "STALLED ECO"

    if spec.campaign_rel == "cam0/0_Challenges_2":
        if vils >= 18 and _int_res(last_econ, "food") >= 800 and _int_res(last_econ, "gold") >= 200:
            return "CASTLE-READY ECO"
        if end_pop > start_pop or end_res > start_res:
            return "GROWING ECO"
        return "STALLED ECO"

    if spec.campaign_rel == "cam0/0_Challenges_3":
        if vils >= 35:
            return "STRONG BOOM (35+ vils)"
        if vils >= 20 or end_pop > start_pop:
            return "MODERATE BOOM"
        return "STALLED BOOM"

    if spec.attacks:
        if mil >= 10 and ops.get("ATTACK", 0) > 0:
            return "COMBAT ACTIVE"
        if ops.get("ATTACK", 0) > 0 or mil > first_counts.get("military", 0) or blds > start_blds:
            return "ARMY/COMBAT PARTIAL"
        if parsed.get("total_ops", 0) == 0:
            return "NO AI OPS"
        return "PASSIVE/STALLED"

    total_ops = parsed.get("total_ops", 0)
    assert isinstance(total_ops, int)
    if end_pop > start_pop or end_res > start_res or total_ops > 0:
        return "ACTIVE PROGRESSION"
    return "IDLE"


def _run_one_mission(
    repo_root: Path,
    executable: Path,
    work_root: Path,
    spec: MissionBenchmarkSpec,
    timeout_seconds: int,
) -> dict[str, object]:
    """Run one benchmark mission in a fresh headless worker subprocess."""
    slug = spec.campaign_rel.replace("/", "_")
    work_dir = work_root / slug
    if work_dir.exists():
        shutil.rmtree(work_dir)
    work_dir.mkdir(parents=True)

    started = perf_counter()
    try:
        mission_id, player_id = _prepare_overlay(repo_root, work_dir, spec)
    except Exception as exc:
        return {
            "spec": spec,
            "status": "SKIP/ERR",
            "error": str(exc),
            "wall_s": perf_counter() - started,
        }

    total_ticks = spec.duration_seconds
    snap_ticks = sorted({1, 60, 300, 600, 900, 1200} & set(range(1, total_ticks + 1)) | {total_ticks})
    case = {
        "mission": mission_id,
        "tick_seconds": 1.0,
        "total_ticks": total_ticks,
        "snapshot_ticks": snap_ticks,
        "track_instances": [],
        "commands": [],
        "ai": {
            "population_limit": spec.population_limit,
            "players": [
                {
                    "player": player_id,
                    "difficulty": spec.difficulty,
                    "seed": 1,
                    "workers": spec.workers_target,
                    "army": spec.army_target,
                    "attacks": spec.attacks,
                    "military_buildings": True,
                    "economy_buildings": True,
                    "max_orders": 10000,
                }
            ],
        },
    }
    case_path = work_dir / "case.json"
    result_path = work_dir / "result.json"
    log_path = work_dir / "worker.log"
    case_path.write_text(json.dumps(case), encoding="utf-8")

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
                timeout=timeout_seconds,
                check=False,
            )
    except subprocess.TimeoutExpired:
        return {
            "spec": spec,
            "status": "TIMEOUT",
            "error": f"Exceeded {timeout_seconds}s wall-clock limit",
            "wall_s": perf_counter() - started,
        }

    if proc.returncode != 0 or not result_path.is_file():
        tail = "\n".join(log_path.read_text(encoding="utf-8", errors="replace").splitlines()[-8:])
        return {
            "spec": spec,
            "status": f"EXIT({proc.returncode})",
            "error": tail,
            "wall_s": perf_counter() - started,
        }

    raw = json.loads(result_path.read_text(encoding="utf-8"))
    parsed = _parse_snapshot(raw["snapshot"], player_id)
    verdict = _evaluate_verdict(spec, parsed)
    return {
        "spec": spec,
        "status": "OK",
        "player_id": player_id,
        "mission_id": mission_id,
        "wall_s": perf_counter() - started,
        "stages": raw.get("stages", {}),
        "parsed": parsed,
        "verdict": verdict,
    }


def _format_econ(econ: dict[str, str]) -> str:
    if not econ:
        return "-"
    return (
        f"W:{econ.get('wood', '0')} F:{econ.get('food', '0')} "
        f"G:{econ.get('gold', '0')} S:{econ.get('stone', '0')}"
    )


def main(argv: list[str] | None = None) -> int:
    """Run the multi-campaign headless AI benchmark suite and print a Markdown report."""
    parser = argparse.ArgumentParser(description=main.__doc__)
    parser.add_argument("--jobs", type=int, default=2, help="parallel worker processes")
    parser.add_argument("--timeout", type=int, default=360, help="per-mission wall timeout in seconds")
    parser.add_argument(
        "--duration", type=int, default=0, help="override duration_seconds for matched missions"
    )
    parser.add_argument("--work-dir", type=Path, default=Path("/tmp/openage-agent/campaign_bench"))
    parser.add_argument("--filter", default="", help="only run missions containing this substring")
    args = parser.parse_args(argv)

    repo_root = Path(__file__).resolve().parents[1]
    executable = repo_root / "bin" / ("run.exe" if os.name == "nt" else "run")
    if not executable.exists():
        print(f"Missing build executable: {executable}", file=sys.stderr)
        return 2

    specs = [
        MissionBenchmarkSpec(
            campaign_rel=s.campaign_rel,
            label=s.label,
            duration_seconds=args.duration if args.duration > 0 else s.duration_seconds,
            workers_target=s.workers_target,
            army_target=s.army_target,
            attacks=s.attacks,
            difficulty=s.difficulty,
            population_limit=s.population_limit,
            aow_benchmark=s.aow_benchmark,
        )
        for s in DEFAULT_MISSIONS
        if not args.filter or args.filter in s.campaign_rel
    ]
    if not specs:
        print(f"No missions matched filter: {args.filter}", file=sys.stderr)
        return 2

    args.work_dir.mkdir(parents=True, exist_ok=True)
    results: list[dict[str, object]] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        futures = {
            pool.submit(_run_one_mission, repo_root, executable, args.work_dir, spec, args.timeout): spec
            for spec in specs
        }
        order = {spec.campaign_rel: idx for idx, spec in enumerate(specs)}
        for fut in concurrent.futures.as_completed(futures):
            res = fut.result()
            results.append(res)
            spec = res["spec"]
            assert isinstance(spec, MissionBenchmarkSpec)
            outcome = res.get("verdict", res.get("error", ""))
            mins = spec.duration_seconds // 60
            print(
                f"[{res['status']}] {spec.campaign_rel} ({mins}m) -> {outcome} [{res['wall_s']:.1f}s]",
                flush=True,
            )

    def _sort_key(res: dict[str, object]) -> int:
        spec = res["spec"]
        assert isinstance(spec, MissionBenchmarkSpec)
        return order[spec.campaign_rel]

    results.sort(key=_sort_key)

    print("\n## Campaign AI Benchmark Summary\n")
    print(
        "| Mission | Game Min | Wall (s) | Status | Start -> End Resources "
        "| Pop (Start->End) | Units End (Vil/Mil/Bld) | Orders | Verdict |"
    )
    print("| --- | ---: | ---: | --- | --- | --- | --- | --- | --- |")
    for res in results:
        spec = res["spec"]
        assert isinstance(spec, MissionBenchmarkSpec)
        mins = spec.duration_seconds // 60
        if res["status"] != "OK":
            err = str(res.get("error", "")).replace("\n", " ")[:120]
            print(
                f"| {spec.label} | {mins} | {res['wall_s']:.1f} | {res['status']} | - | - | - | - | {err} |"
            )
            continue
        parsed = res["parsed"]
        assert isinstance(parsed, dict)
        first = parsed["first"]
        last = parsed["last"]
        assert isinstance(first, dict) and isinstance(last, dict)
        first_econ = first.get("econ", {})
        last_econ = last.get("econ", {})
        last_counts = last.get("counts", Counter())
        op_counts = parsed.get("op_counts", {})
        assert isinstance(first_econ, dict) and isinstance(last_econ, dict)
        assert isinstance(last_counts, Counter) and isinstance(op_counts, dict)
        pop_str = f"{first_econ.get('pop', '?')} -> {last_econ.get('pop', '?')}"
        vil_cnt = last_counts.get("villager", 0)
        mil_cnt = last_counts.get("military", 0)
        bld_cnt = last_counts.get("building", 0)
        units_str = f"{vil_cnt}/{mil_cnt}/{bld_cnt}"
        ops_str = f"{parsed['total_ops']} ({', '.join(f'{k}:{v}' for k, v in sorted(op_counts.items()))})"
        print(
            f"| {spec.label} | {mins} | {res['wall_s']:.1f} | {res['status']} "
            f"| {_format_econ(first_econ)} -> {_format_econ(last_econ)} "
            f"| {pop_str} | {units_str} | {ops_str} | {res['verdict']} |"
        )

    failures = sum(1 for r in results if r["status"] != "OK")
    return 1 if failures > 0 else 0


if __name__ == "__main__":
    raise SystemExit(main())
