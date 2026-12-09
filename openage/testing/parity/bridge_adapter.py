# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Adapters for AoE2Control Agent Bridge logs and DE recorded-game coverage analysis."""

from __future__ import annotations

from collections import Counter
from typing import Any

from .schema import (
    DEFAULT_GENIE_TO_FQON,
    Checkpoint,
    CommandOutcome,
    EntityState,
    ParityTrace,
    PlayerState,
)


def normalize_aoe2control_trace(
    raw_log: dict[str, Any],
    entity_id_to_case_id: dict[int, str],
    genie_to_fqon: dict[int, str] | None = None,
) -> ParityTrace:
    """Convert an AoE2Control Agent Bridge capture log into a canonical ParityTrace.

    Unmapped DE entity IDs are omitted from Checkpoint.entities and recorded in
    metadata["unmapped_de_entity_ids"] so coverage gaps are never silently passed.
    """
    fqon_map = genie_to_fqon or DEFAULT_GENIE_TO_FQON
    unmapped_ids: set[int] = set()

    outcomes: list[CommandOutcome] = []
    for idx, entry in enumerate(raw_log.get("commands", []), start=1):
        status = str(entry.get("status", "rejected")).lower()
        accepted = bool(entry.get("accepted", status == "accepted"))
        at_s = float(entry["at_s"]) if "at_s" in entry else float(entry.get("game_time_ms", 0)) / 1000.0
        raw_tiles = entry.get("foundation_tiles", [])
        tiles = sorted((int(t[0]), int(t[1])) for t in raw_tiles)
        created_de_id = entry.get("created_entity_id")
        created_case_id = entry.get("created_case_id")
        if created_de_id is not None and created_case_id is not None:
            entity_id_to_case_id[int(created_de_id)] = str(created_case_id)
        outcomes.append(
            CommandOutcome(
                seq=int(entry.get("seq", idx)),
                at_s=at_s,
                player=int(entry.get("player", 0)),
                type=str(entry["type"]),
                accepted=accepted,
                reason=entry.get("reason") or (None if accepted else status),
                created_case_id=created_case_id,
                created_entity_id=None if created_de_id is None else int(created_de_id),
                foundation_tiles=tiles,
                resources_before=entry.get("resources_before"),
                resources_after=entry.get("resources_after"),
            )
        )

    checkpoints: list[Checkpoint] = []
    for obs in raw_log.get("observations", []):
        at_s = float(obs["at_s"]) if "at_s" in obs else float(obs.get("game_time_ms", 0)) / 1000.0
        players: dict[str, PlayerState] = {}
        for pid, pdata in obs.get("players", {}).items():
            res = pdata.get("resources", {})
            players[str(pid)] = PlayerState(
                resources={
                    "Food": None if res.get("Food") is None else int(res["Food"]),
                    "Wood": None if res.get("Wood") is None else int(res["Wood"]),
                    "Stone": None if res.get("Stone") is None else int(res["Stone"]),
                    "Gold": None if res.get("Gold") is None else int(res["Gold"]),
                },
                population=None if pdata.get("population") is None else int(pdata["population"]),
                population_capacity=(
                    None if pdata.get("population_capacity") is None else int(pdata["population_capacity"])
                ),
                researched_techs=(
                    None
                    if pdata.get("researched_techs") is None
                    else sorted(str(t) for t in pdata["researched_techs"])
                ),
            )

        entities: dict[str, EntityState] = {}
        for edata in obs.get("entities", []):
            de_id = int(edata["id"])
            case_id = edata.get("case_id") or entity_id_to_case_id.get(de_id)
            if case_id is None:
                unmapped_ids.add(de_id)
                continue
            genie_id = None if edata.get("genie_id") is None else int(edata["genie_id"])
            raw_pos = edata.get("pos")
            if raw_pos is None and "x" in edata and "y" in edata:
                raw_pos = [edata["x"], edata["y"]]
            raw_tiles = edata.get("footprint_tiles")
            entities[str(case_id)] = EntityState(
                entity_id=de_id,
                missing=bool(edata.get("missing", False)),
                genie_id=genie_id,
                definition=fqon_map.get(genie_id) if genie_id is not None else None,
                owner=None if edata.get("owner") is None else int(edata["owner"]),
                dead=None if edata.get("dead") is None else bool(edata["dead"]),
                pos=None if raw_pos is None else (float(raw_pos[0]), float(raw_pos[1])),
                hp=None if edata.get("hp") is None else int(edata["hp"]),
                max_hp=None if edata.get("max_hp") is None else int(edata["max_hp"]),
                carried_resource=edata.get("carried_resource"),
                # DE Agent Bridge floors carried_amount to an integer.
                carried_amount=None if edata.get("carried_amount") is None else int(edata["carried_amount"]),
                resource_remaining=(
                    None if edata.get("resource_remaining") is None else int(edata["resource_remaining"])
                ),
                build_progress=None if edata.get("build_progress") is None else int(edata["build_progress"]),
                builders_count=None if edata.get("builders_count") is None else int(edata["builders_count"]),
                footprint_tiles=(
                    None if raw_tiles is None else sorted((int(t[0]), int(t[1])) for t in raw_tiles)
                ),
            )

        checkpoints.append(Checkpoint(at_s=at_s, players=players, entities=entities))

    metadata = dict(raw_log.get("metadata", {}))
    metadata["unmapped_de_entity_ids"] = sorted(unmapped_ids)
    return ParityTrace(
        engine=str(raw_log.get("engine", "aoe2de")),
        command_results=outcomes,
        checkpoints=checkpoints,
        metadata=metadata,
    )


def estimate_gather_metrics(
    trace: ParityTrace,
    worker_case_id: str,
    player_id: str = "0",
    resource: str = "Wood",
) -> dict[str, float | int | None]:
    """Estimate active gather rate and net stockpile delivery rate across checkpoints.

    Separates active harvesting increments (while cargo rises without dropping off)
    from net stockpile deliveries (including walking and drop-off).
    """
    active_deltas: list[tuple[float, int]] = []
    dropoffs = 0
    first_dropoff_s: float | None = None
    prev_t: float | None = None
    prev_cargo: int | None = None
    prev_stock: int | None = None
    total_delivered = 0
    first_active_s: float | None = None
    last_dropoff_s: float | None = None

    for ckpt in trace.checkpoints:
        worker = ckpt.entities.get(worker_case_id)
        player = ckpt.players.get(player_id)
        cargo = worker.carried_amount if worker is not None else None
        stock = player.resources.get(resource) if player is not None else None

        if prev_t is not None and prev_cargo is not None and cargo is not None:
            dt = ckpt.at_s - prev_t
            if dt > 0 and cargo > prev_cargo:
                if first_active_s is None:
                    first_active_s = prev_t
                active_deltas.append((dt, cargo - prev_cargo))
        if prev_stock is not None and stock is not None and stock > prev_stock:
            delta_stock = stock - prev_stock
            if prev_cargo is not None and cargo is not None and cargo < prev_cargo:
                dropoffs += 1
                total_delivered += delta_stock
                if first_dropoff_s is None:
                    first_dropoff_s = ckpt.at_s
                last_dropoff_s = ckpt.at_s

        prev_t = ckpt.at_s
        prev_cargo = cargo
        prev_stock = stock

    active_time = sum(dt for dt, _ in active_deltas)
    active_amount = sum(amt for _, amt in active_deltas)
    active_rate = (active_amount / active_time) if active_time > 0 else None
    net_rate = (
        total_delivered / (last_dropoff_s - first_active_s)
        if first_active_s is not None and last_dropoff_s is not None and last_dropoff_s > first_active_s
        else None
    )
    return {
        "dropoffs": dropoffs,
        "total_delivered": total_delivered,
        "first_dropoff_s": first_dropoff_s,
        "active_gather_rate_per_s": active_rate,
        "net_delivery_rate_per_s": net_rate,
    }


def analyze_replay_coverage(inspect_output: dict[str, Any]) -> dict[str, Any]:
    """Summarize structured command decoding coverage from inspect-aoe2 --timeline output."""
    actions = inspect_output.get("actions", [])
    total = len(actions)
    decoded_count = 0
    by_command: Counter[str] = Counter()
    missing_selection: Counter[str] = Counter()
    undecoded_by_action_id: Counter[int] = Counter()

    for action in actions:
        decoded = action.get("decoded")
        if decoded is None:
            action_id = action.get("action_id")
            if action_id is not None:
                undecoded_by_action_id[int(action_id)] += 1
            continue
        decoded_count += 1
        cmd_name = str(decoded.get("command", "unknown"))
        by_command[cmd_name] += 1
        if decoded.get("object_ids") is None:
            missing_selection[cmd_name] += 1

    return {
        "total_actions": total,
        "decoded_actions": decoded_count,
        "decoded_ratio": (decoded_count / total) if total > 0 else 0.0,
        "by_command": dict(sorted(by_command.items())),
        "missing_selection_by_command": dict(sorted(missing_selection.items())),
        "undecoded_by_action_id": dict(sorted(undecoded_by_action_id.items())),
    }
