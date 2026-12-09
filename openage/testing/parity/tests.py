# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Unit and live-simulation acceptance tests for the DE <-> openage parity framework."""

from __future__ import annotations

import copy
import json

from ..testing import TestError, assert_value
from .bridge_adapter import (
    analyze_replay_coverage,
    estimate_gather_metrics,
    normalize_aoe2control_trace,
)
from .comparator import compare_save_reload, compare_traces
from .env import OpenAgeEnv
from .schema import (
    Checkpoint,
    CommandOutcome,
    EntityState,
    ParityTrace,
    PlayerState,
    ToleranceConfig,
    compute_trace_sha256,
)


def comparator_unit() -> None:
    """Verify comparator first-divergence detection, observability gaps, and bridge adapters."""
    raw_de_log = {
        "engine": "aoe2de",
        "metadata": {"de_build": "101.103.0"},
        "commands": [
            {
                "seq": 1,
                "game_time_ms": 0,
                "player": 0,
                "type": "build",
                "status": "accepted",
                "created_case_id": "house_1",
                "created_entity_id": 5001,
                "foundation_tiles": [[7, 4], [7, 5], [8, 4], [8, 5]],
                "resources_before": {"Food": 200, "Wood": 200, "Stone": 100, "Gold": 100},
                "resources_after": {"Food": 200, "Wood": 175, "Stone": 100, "Gold": 100},
            },
            {
                "seq": 2,
                "game_time_ms": 1000,
                "player": 0,
                "type": "build",
                "status": "rejected",
                "reason": "blocked_tile",
                "foundation_tiles": [],
                "resources_before": {"Food": 200, "Wood": 175, "Stone": 100, "Gold": 100},
                "resources_after": {"Food": 200, "Wood": 175, "Stone": 100, "Gold": 100},
            },
        ],
        "observations": [
            {
                "game_time_ms": 2000,
                "players": {
                    "0": {
                        "resources": {"Food": 200, "Wood": 175, "Stone": 100, "Gold": 100},
                        "population": 1,
                        "population_capacity": 5,
                        "researched_techs": [],
                    }
                },
                "entities": [
                    {
                        "id": 1001,
                        "genie_id": 83,
                        "owner": 0,
                        "dead": False,
                        "x": 7.5,
                        "y": 5.5,
                        "hp": 25,
                        "carried_resource": "Wood",
                        "carried_amount": 4,
                    },
                    {
                        "id": 9999,
                        "genie_id": 349,
                        "owner": 0,
                        "dead": False,
                        "x": 15.5,
                        "y": 5.5,
                    },
                ],
            },
            {
                "game_time_ms": 12000,
                "players": {
                    "0": {
                        "resources": {"Food": 200, "Wood": 175, "Stone": 100, "Gold": 100},
                        "population": 1,
                        "population_capacity": 5,
                        "researched_techs": [],
                    }
                },
                "entities": [
                    {
                        "id": 1001,
                        "genie_id": 83,
                        "owner": 0,
                        "dead": False,
                        "x": 7.5,
                        "y": 5.5,
                        "hp": 25,
                        "carried_resource": "Wood",
                        "carried_amount": 8,
                    }
                ],
            },
            {
                "game_time_ms": 22000,
                "players": {
                    "0": {
                        "resources": {"Food": 200, "Wood": 185, "Stone": 100, "Gold": 100},
                        "population": 1,
                        "population_capacity": 5,
                        "researched_techs": [],
                    }
                },
                "entities": [
                    {
                        "id": 1001,
                        "genie_id": 83,
                        "owner": 0,
                        "dead": False,
                        "x": 5.0,
                        "y": 5.5,
                        "hp": 25,
                        "carried_resource": "Wood",
                        "carried_amount": 0,
                    }
                ],
            },
        ],
    }

    de_trace = normalize_aoe2control_trace(raw_de_log, {1001: "villager_1"})
    assert_value(de_trace.metadata["unmapped_de_entity_ids"], [9999])
    assert_value(len(compute_trace_sha256(de_trace)), 64)

    metrics = estimate_gather_metrics(de_trace, "villager_1", player_id="0", resource="Wood")
    assert_value(metrics["dropoffs"], 1)
    assert_value(metrics["total_delivered"], 10)
    assert_value(metrics["first_dropoff_s"], 22.0)

    # Identical candidate trace passes.
    cand_ok = ParityTrace.from_dict(copy.deepcopy(de_trace.to_dict()))
    cand_ok.engine = "openage"
    ok_report = compare_traces(de_trace, cand_ok)
    assert_value(ok_report.passed, True)

    # Shift house foundation by 1 tile -> first divergence must pinpoint foundation_tiles.
    cand_shifted = ParityTrace.from_dict(copy.deepcopy(de_trace.to_dict()))
    cand_shifted.engine = "openage"
    cand_shifted.command_results[0].foundation_tiles = [(8, 4), (8, 5), (9, 4), (9, 5)]
    shift_report = compare_traces(de_trace, cand_shifted)
    assert_value(shift_report.passed, False)
    assert shift_report.first_divergence is not None
    assert_value(shift_report.first_divergence.field, "foundation_tiles")
    assert_value(shift_report.first_divergence.command_seq, 1)

    # Unobserved field and unmapped entity are reported separately, never silently passed.
    cand_gaps = ParityTrace(
        engine="openage",
        command_results=[
            CommandOutcome(
                seq=1,
                at_s=0.0,
                player=0,
                type="build",
                accepted=True,
                foundation_tiles=[(7, 4), (7, 5), (8, 4), (8, 5)],
            ),
            CommandOutcome(seq=2, at_s=1.0, player=0, type="build", accepted=False),
        ],
        checkpoints=[
            Checkpoint(
                at_s=2.0,
                players={"0": PlayerState(resources={"Food": 200, "Wood": 175, "Stone": 100, "Gold": 100})},
                entities={
                    "villager_1": EntityState(
                        owner=0, dead=False, pos=(7.5, 5.5), hp=25, carried_resource="Wood", carried_amount=4
                    )
                },
            ),
            Checkpoint(
                at_s=12.0,
                players={"0": PlayerState(resources={"Food": 200, "Wood": 175, "Stone": 100, "Gold": 100})},
                entities={"extra_unit": EntityState(owner=0, dead=False, pos=(1.0, 1.0))},
            ),
            Checkpoint(
                at_s=22.0,
                players={"0": PlayerState(resources={"Food": 200, "Wood": 185, "Stone": 100, "Gold": 100})},
                entities={
                    "villager_1": EntityState(
                        owner=0, dead=False, pos=(5.0, 5.5), hp=25, carried_resource="Wood", carried_amount=0
                    )
                },
            ),
        ],
    )
    gap_report = compare_traces(de_trace, cand_gaps, tolerances=ToleranceConfig())
    assert_value(len(gap_report.unobserved) > 0, True)
    assert_value(len(gap_report.unmapped) > 0, True)

    # Replay coverage summary.
    coverage = analyze_replay_coverage(
        {
            "actions": [
                {"action_id": 0, "decoded": {"command": "order", "object_ids": None}},
                {"action_id": 102, "decoded": {"command": "build", "object_ids": [1]}},
                {"action_id": 255, "decoded": None},
            ]
        }
    )
    assert_value(coverage["total_actions"], 3)
    assert_value(coverage["decoded_actions"], 2)
    assert_value(coverage["missing_selection_by_command"], {"order": 1})
    assert_value(coverage["undecoded_by_action_id"], {255: 1})


def _canonical_villager_scenario() -> dict[str, object]:
    return {
        "modpacks": ["de2_base", "ww_mvp"],
        "tracked_players": [0],
        "sandbox_map": {"width": 24, "height": 16},
        "initial_resources": [{"player": 0, "Food": 200, "Wood": 200, "Stone": 100, "Gold": 100}],
        "entities": [
            {
                "case_id": "tc_1",
                "fqon": "de2_base.data.game_entity.generic.town_center.town_center.TownCenter",
                "owner": 0,
                "x": 4.5,
                "y": 5.5,
                "static": True,
            },
            {
                "case_id": "tree_1",
                "fqon": "de2_base.data.game_entity.generic.oak_tree.oak_tree.OakTree",
                "owner": 0,
                "x": 11.5,
                "y": 5.5,
                "static": True,
                "felled": True,
                "resource_remaining": 100,
            },
            {
                "case_id": "blocker_1",
                "fqon": "de2_base.data.game_entity.generic.lumber_camp.lumber_camp.LumberCamp",
                "owner": 0,
                "x": 10.0,
                "y": 10.0,
                "static": True,
            },
            {
                "case_id": "villager_1",
                "fqon": "de2_base.data.game_entity.generic.villager.villager.Villager",
                "owner": 0,
                "x": 8.5,
                "y": 5.5,
                "static": False,
            },
        ],
    }


def villager_parity_acceptance() -> None:
    """First acceptance case: build house, reject blocked build, chop wood x2, save/reload, RL env."""
    from ...gamestate.tests import run_parity_trace_case  # ty: ignore[unresolved-import]

    scenario = _canonical_villager_scenario()
    request = {
        "scenario": scenario,
        "commands": [
            {
                "seq": 1,
                "at_s": 0.0,
                "player": 0,
                "type": "build",
                "actor": "villager_1",
                "building": "House",
                "x": 8.0,
                "y": 3.0,
                "result_case_id": "house_1",
            },
            {
                "seq": 2,
                "at_s": 1.0,
                "player": 0,
                "type": "build",
                "actor": "villager_1",
                "building": "House",
                "x": 10.0,
                "y": 10.0,
                "result_case_id": "house_blocked",
            },
            {
                "seq": 3,
                "at_s": 35.0,
                "player": 0,
                "type": "gather",
                "actor": "villager_1",
                "target": "tree_1",
            },
        ],
        "checkpoint_times": [0.0, 1.0, 2.0, 35.0, 45.0, 55.0, 75.0, 95.0, 115.0, 140.0],
        "save_reload_at_s": 55.0,
    }

    trace = ParityTrace.from_json(run_parity_trace_case(json.dumps(request)))

    # 1. Valid house build accepted, deducts 25 wood, records foundation footprint tiles.
    build_ok = trace.command_results[0]
    assert_value(build_ok.accepted, True)
    assert_value(len(build_ok.foundation_tiles) > 0, True)
    assert build_ok.resources_before is not None and build_ok.resources_after is not None
    assert_value(build_ok.resources_before["Wood"] - build_ok.resources_after["Wood"], 25)

    # 2. Blocked house build rejected with zero resource deduction and no foundation tiles.
    build_blocked = trace.command_results[1]
    assert_value(build_blocked.accepted, False)
    assert_value(build_blocked.foundation_tiles, [])
    assert build_blocked.resources_before is not None and build_blocked.resources_after is not None
    assert_value(build_blocked.resources_before["Wood"], build_blocked.resources_after["Wood"])

    # 3. House completes by t=35s and raises population capacity by +5.
    ckpt_start = trace.checkpoints[0]
    ckpt_built = next(c for c in trace.checkpoints if abs(c.at_s - 35.0) < 1e-6)
    house_built = ckpt_built.entities["house_1"]
    assert_value(house_built.build_progress, 100)
    assert ckpt_start.players["0"].population_capacity is not None
    assert ckpt_built.players["0"].population_capacity is not None
    assert_value(
        ckpt_built.players["0"].population_capacity - ckpt_start.players["0"].population_capacity,
        5,
    )

    # 4. Gathering wood completes at least 2 drop-offs (+20 wood) by t=140s.
    ckpt_end = trace.checkpoints[-1]
    wood_after_build = ckpt_built.players["0"].resources["Wood"]
    wood_end = ckpt_end.players["0"].resources["Wood"]
    assert wood_after_build is not None and wood_end is not None
    assert_value(wood_end - wood_after_build >= 20, True)
    tree_end = ckpt_end.entities["tree_1"].resource_remaining
    assert tree_end is not None
    assert_value(tree_end <= 80, True)

    # 5. Mid-gather native .oasave save & reload matches uninterrupted run exactly.
    reload_report = compare_save_reload(trace)
    if not reload_report.passed:
        raise TestError(reload_report.summary())

    # 6. Negative baseline check: shift house build by 1 tile -> first divergence is foundation_tiles.
    synthetic_de = ParityTrace.from_dict(copy.deepcopy(trace.to_dict()))
    synthetic_de.engine = "aoe2de"
    synthetic_de.command_results[0].foundation_tiles = [
        (tx + 1, ty) for tx, ty in synthetic_de.command_results[0].foundation_tiles
    ]
    diff_report = compare_traces(synthetic_de, trace)
    assert_value(diff_report.passed, False)
    assert diff_report.first_divergence is not None
    assert_value(diff_report.first_divergence.field, "foundation_tiles")
    assert_value(diff_report.first_divergence.command_seq, 1)

    # 7. RL-ready OpenAgeEnv reset/step/save/load smoke check on the exact same scenario.
    with OpenAgeEnv() as env:
        obs0 = env.reset(scenario, seed=42)
        assert_value(obs0.players["0"].resources["Wood"], 200)
        obs1, outcomes1 = env.step(
            [
                {
                    "player": 0,
                    "type": "build",
                    "actor": "villager_1",
                    "building": "House",
                    "x": 8.0,
                    "y": 3.0,
                    "result_case_id": "house_1",
                }
            ],
            decision_interval_s=5.0,
        )
        assert_value(outcomes1[0].accepted, True)
        assert_value(obs1.players["0"].resources["Wood"], 175)
        saved = env.save_checkpoint()
        assert_value(len(saved) > 0, True)
        restored = env.load_checkpoint(saved)
        assert_value(restored.players["0"].resources["Wood"], 175)
