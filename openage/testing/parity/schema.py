# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Unified trace schema, serialization, and Genie/nyan mappings for DE <-> openage parity."""

from __future__ import annotations

import hashlib
import json
from dataclasses import dataclass, field
from typing import Any

# Verified Genie unit/building ID -> openage nyan FQON mapping for core mechanism cases.
DEFAULT_GENIE_TO_FQON: dict[int, str] = {
    70: "de2_base.data.game_entity.generic.house.house.House",
    83: "de2_base.data.game_entity.generic.villager.villager.Villager",
    109: "de2_base.data.game_entity.generic.town_center.town_center.TownCenter",
    293: "de2_base.data.game_entity.generic.villager.villager.Villager",
    349: "de2_base.data.game_entity.generic.oak_tree.oak_tree.OakTree",
    562: "de2_base.data.game_entity.generic.lumber_camp.lumber_camp.LumberCamp",
}

DEFAULT_RESOURCE_NAMES: tuple[str, ...] = ("Food", "Wood", "Stone", "Gold")


@dataclass(frozen=True)
class ToleranceConfig:
    """Per-field tolerances separating exact discrete checks from bounded continuous checks."""

    time_s: float = 0.25
    position_tiles: float = 0.25
    resource_stockpile: int = 0
    carried_amount: int = 1
    resource_remaining: int = 1
    build_progress: int = 5
    hp: int = 0


@dataclass
class CommandOutcome:
    """Unified command request/acceptance record emitted by DE bridge or openage."""

    seq: int
    at_s: float
    player: int
    type: str
    accepted: bool
    reason: str | None = None
    created_case_id: str | None = None
    created_entity_id: int | None = None
    foundation_tiles: list[tuple[int, int]] = field(default_factory=list)
    resources_before: dict[str, int] | None = None
    resources_after: dict[str, int] | None = None

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> CommandOutcome:
        tiles = [(int(t[0]), int(t[1])) for t in data.get("foundation_tiles", [])]
        return cls(
            seq=int(data.get("seq", 0)),
            at_s=float(data["at_s"]),
            player=int(data.get("player", 0)),
            type=str(data["type"]),
            accepted=bool(data["accepted"]),
            reason=data.get("reason"),
            created_case_id=data.get("created_case_id"),
            created_entity_id=data.get("created_entity_id"),
            foundation_tiles=sorted(tiles),
            resources_before=dict(data["resources_before"])
            if data.get("resources_before") is not None
            else None,
            resources_after=dict(data["resources_after"])
            if data.get("resources_after") is not None
            else None,
        )

    def to_dict(self) -> dict[str, Any]:
        return {
            "seq": self.seq,
            "at_s": self.at_s,
            "player": self.player,
            "type": self.type,
            "accepted": self.accepted,
            "reason": self.reason,
            "created_case_id": self.created_case_id,
            "created_entity_id": self.created_entity_id,
            "foundation_tiles": [list(t) for t in self.foundation_tiles],
            "resources_before": self.resources_before,
            "resources_after": self.resources_after,
        }


@dataclass
class PlayerState:
    """Observable player-level state at a checkpoint."""

    resources: dict[str, int | None] = field(default_factory=dict)
    population: int | None = None
    population_capacity: int | None = None
    researched_techs: list[str] | None = None

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> PlayerState:
        techs = data.get("researched_techs")
        return cls(
            resources={k: (None if v is None else int(v)) for k, v in data.get("resources", {}).items()},
            population=None if data.get("population") is None else int(data["population"]),
            population_capacity=(
                None if data.get("population_capacity") is None else int(data["population_capacity"])
            ),
            researched_techs=None if techs is None else sorted(str(t) for t in techs),
        )

    def to_dict(self) -> dict[str, Any]:
        return {
            "resources": self.resources,
            "population": self.population,
            "population_capacity": self.population_capacity,
            "researched_techs": self.researched_techs,
        }


@dataclass
class EntityState:
    """Observable entity-level state keyed by stable scenario case_id."""

    entity_id: int | None = None
    missing: bool = False
    genie_id: int | None = None
    definition: str | None = None
    owner: int | None = None
    dead: bool | None = None
    pos: tuple[float, float] | None = None
    hp: int | None = None
    max_hp: int | None = None
    carried_resource: str | None = None
    carried_amount: int | None = None
    resource_remaining: int | None = None
    build_progress: int | None = None
    builders_count: int | None = None
    footprint_tiles: list[tuple[int, int]] | None = None

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> EntityState:
        raw_pos = data.get("pos")
        raw_tiles = data.get("footprint_tiles")
        return cls(
            entity_id=None if data.get("entity_id") is None else int(data["entity_id"]),
            missing=bool(data.get("missing", False)),
            genie_id=None if data.get("genie_id") is None else int(data["genie_id"]),
            definition=data.get("definition"),
            owner=None if data.get("owner") is None else int(data["owner"]),
            dead=None if data.get("dead") is None else bool(data["dead"]),
            pos=None if raw_pos is None else (float(raw_pos[0]), float(raw_pos[1])),
            hp=None if data.get("hp") is None else int(data["hp"]),
            max_hp=None if data.get("max_hp") is None else int(data["max_hp"]),
            carried_resource=data.get("carried_resource"),
            carried_amount=None if data.get("carried_amount") is None else int(data["carried_amount"]),
            resource_remaining=None
            if data.get("resource_remaining") is None
            else int(data["resource_remaining"]),
            build_progress=None if data.get("build_progress") is None else int(data["build_progress"]),
            builders_count=None if data.get("builders_count") is None else int(data["builders_count"]),
            footprint_tiles=(
                None if raw_tiles is None else sorted((int(t[0]), int(t[1])) for t in raw_tiles)
            ),
        )

    def to_dict(self) -> dict[str, Any]:
        return {
            "entity_id": self.entity_id,
            "missing": self.missing,
            "genie_id": self.genie_id,
            "definition": self.definition,
            "owner": self.owner,
            "dead": self.dead,
            "pos": list(self.pos) if self.pos is not None else None,
            "hp": self.hp,
            "max_hp": self.max_hp,
            "carried_resource": self.carried_resource,
            "carried_amount": self.carried_amount,
            "resource_remaining": self.resource_remaining,
            "build_progress": self.build_progress,
            "builders_count": self.builders_count,
            "footprint_tiles": [list(t) for t in self.footprint_tiles]
            if self.footprint_tiles is not None
            else None,
        }


@dataclass
class Checkpoint:
    """Unified simulation state snapshot at logical time at_s."""

    at_s: float
    players: dict[str, PlayerState] = field(default_factory=dict)
    entities: dict[str, EntityState] = field(default_factory=dict)

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> Checkpoint:
        return cls(
            at_s=float(data["at_s"]),
            players={str(k): PlayerState.from_dict(v) for k, v in data.get("players", {}).items()},
            entities={str(k): EntityState.from_dict(v) for k, v in data.get("entities", {}).items()},
        )

    def to_dict(self) -> dict[str, Any]:
        return {
            "at_s": self.at_s,
            "players": {k: v.to_dict() for k, v in sorted(self.players.items())},
            "entities": {k: v.to_dict() for k, v in sorted(self.entities.items())},
        }


@dataclass
class ParityTrace:
    """Complete command-outcome and checkpoint trace from DE or openage."""

    engine: str
    command_results: list[CommandOutcome] = field(default_factory=list)
    checkpoints: list[Checkpoint] = field(default_factory=list)
    metadata: dict[str, Any] = field(default_factory=dict)
    save_reload_at_s: float | None = None
    reloaded_command_results: list[CommandOutcome] = field(default_factory=list)
    reloaded_checkpoints: list[Checkpoint] = field(default_factory=list)

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> ParityTrace:
        return cls(
            engine=str(data.get("engine", "unknown")),
            command_results=[CommandOutcome.from_dict(c) for c in data.get("command_results", [])],
            checkpoints=[Checkpoint.from_dict(c) for c in data.get("checkpoints", [])],
            metadata=dict(data.get("metadata", {})),
            save_reload_at_s=(
                None if data.get("save_reload_at_s") is None else float(data["save_reload_at_s"])
            ),
            reloaded_command_results=[
                CommandOutcome.from_dict(c) for c in data.get("reloaded_command_results", [])
            ],
            reloaded_checkpoints=[Checkpoint.from_dict(c) for c in data.get("reloaded_checkpoints", [])],
        )

    @classmethod
    def from_json(cls, payload: str) -> ParityTrace:
        return cls.from_dict(json.loads(payload))

    def to_dict(self) -> dict[str, Any]:
        out: dict[str, Any] = {
            "engine": self.engine,
            "metadata": self.metadata,
            "command_results": [c.to_dict() for c in self.command_results],
            "checkpoints": [c.to_dict() for c in self.checkpoints],
        }
        if self.save_reload_at_s is not None:
            out["save_reload_at_s"] = self.save_reload_at_s
            out["reloaded_command_results"] = [c.to_dict() for c in self.reloaded_command_results]
            out["reloaded_checkpoints"] = [c.to_dict() for c in self.reloaded_checkpoints]
        return out

    def to_json(self) -> str:
        return json.dumps(self.to_dict(), sort_keys=True, indent=2)


def compute_trace_sha256(trace: ParityTrace) -> str:
    """Compute a deterministic SHA-256 checksum over canonical trace JSON."""
    canonical = json.dumps(trace.to_dict(), sort_keys=True, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(canonical).hexdigest()
