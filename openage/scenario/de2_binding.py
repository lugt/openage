# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Resolve DE snapshot references against converted OpenAge data."""

from __future__ import annotations

import re
import struct
from collections import Counter
from collections.abc import Sequence
from typing import Any, TypedDict

from ..convert.service.conversion.internal_name_lookups import get_de2_civ_names, get_de2_entity_names

SCENARIO_NAME = re.compile(rb"[\w -]{1,238}\.aoe2scenario", re.ASCII | re.IGNORECASE)


class ScenarioReference(TypedDict):
    """Identity and location of the embedded scenario name."""

    source_file: str
    offset: int


def scenario_reference(snapshot: bytes) -> ScenarioReference | None:
    """Read a unique length-prefixed embedded scenario reference."""
    matches = [
        (match.start(), match[0].decode("ascii"))
        for match in SCENARIO_NAME.finditer(snapshot)
        if match.start() >= 2 and struct.unpack_from("<H", snapshot, match.start() - 2)[0] == len(match[0])
    ]
    if len(matches) != 1:
        return None
    offset, name = matches[0]
    return {"source_file": name, "offset": offset}


def bind_world(
    players: list[dict],
    reference: ScenarioReference | None,
    manifest: dict | None,
    catalog: list[dict] | None,
    actions: Sequence[dict] = (),
) -> dict[str, Any]:
    """Resolve source seats, civilization names, and candidate entity definitions."""
    lookup = get_de2_entity_names()
    names = get_de2_civ_names()
    civilizations = {
        row["data_name"]: (index, names[index]) for index, row in enumerate(catalog or ()) if index in names
    }
    definitions = {}
    scenario_players = {}
    placements = {}
    player_map = {}
    scenario = None
    if manifest is not None:
        source = manifest["ScenarioDefinition"]
        original = source["original_scenario"]
        if reference is None or reference["source_file"] != source["source_file"]:
            raise ValueError("Original snapshot does not match the converted scenario filename")
        player_map = {int(seat): mapped for seat, mapped in original["player_map"].items()}
        scenario_players = {player["player_id"]: player for player in original["players"]}
        mapped_seats = [
            player_map[seat["id"]]
            for seat in players
            if seat["id"] in player_map and seat["id"] in scenario_players
        ]
        target_seats = {row["PlayerDefinition.player_id"] for row in source["players"]}
        if len(mapped_seats) != len(players) or len(set(mapped_seats)) != len(players):
            raise ValueError("Original player seats have missing or duplicate converted bindings")
        if set(mapped_seats) != target_seats:
            raise ValueError("Original player seats do not match the converted player setup")
        definitions = original["definitions"]
        for row in source["EntityPlacement"]:
            attributes = row["AttributeOverrides"]
            if "source_id" in attributes and "genie_id" in attributes:
                instance = attributes["source_id"]
                placements[instance] = None if instance in placements else row
        scenario = {
            "scenario_fqon": manifest["scenario_fqon"],
            "player_setup_fqon": manifest["player_setup_fqon"],
            "source_file": source["source_file"],
            "trigger_definition_count": len(original.get("triggers", [])),
        }

    candidate_ids = Counter(
        row["object_id"] for player in players for row in player.get("object_candidates", [])
    )
    counts: Counter[str] = Counter()
    unresolved: Counter[int] = Counter()

    def entity_definition(identifier: int) -> tuple[str | None, str]:
        if converted := definitions.get(str(identifier)):
            return converted["fqon"], "scenario"
        if identifier in (83, 293):
            return "de2_base.data.game_entity.generic.villager.villager.Villager", "converter"
        if (mapped := lookup.get(identifier)) and len(mapped) == 2:
            name, folder = mapped
            return f"de2_base.data.game_entity.generic.{folder}.{folder}.{name}", "converter"
        return None, "unresolved"

    for player in players:
        seat = player["id"]
        token = player["civilization_token"]
        if scenario is not None:
            player["openage_player_id"] = player_map[seat]
            player["scenario_civilization"] = scenario_players[seat]["civilization"] if seat else None
            player["scenario_civilization_matches"] = (
                token == player["scenario_civilization"] if token and seat else None
            )
        if token in civilizations and seat:
            index, (name, folder) = civilizations[token]
            player["civilization_id"] = index
            player["civilization_fqon"] = f"de2_base.data.civ.{folder}.{folder}.{name}"
        for row in player.get("object_candidates", []):
            identifier = row["genie_id"]
            fqon, origin = entity_definition(identifier)
            row["entity_fqon"] = fqon
            row["definition_binding"] = origin
            counts[origin] += 1
            if fqon is None:
                unresolved[identifier] += 1
            row.pop("scenario_object_id", None)
            placement = placements.get(row["object_id"]) if candidate_ids[row["object_id"]] == 1 else None
            if (
                placement is not None
                and placement["PlayerId"] == player.get("openage_player_id")
                and placement["AttributeOverrides"]["genie_id"] == identifier
            ):
                row["scenario_object_id"] = placement["ScenarioObjectId"]
    for action in actions:
        command = action.get("decoded")
        if command is not None:
            if "genie_id" in command:
                command["entity_fqon"], command["definition_binding"] = entity_definition(command["genie_id"])
            if scenario is not None:
                command["openage_player_id"] = player_map.get(command["player_id"])
    return {
        "scenario": scenario,
        "duplicate_candidate_ids": {
            instance: count for instance, count in sorted(candidate_ids.items()) if count > 1
        },
        "candidate_definition_counts": dict(sorted(counts.items())),
        "unresolved_genie_ids": dict(sorted(unresolved.items())),
    }


def trigger_evidence(snapshot: bytes, start: int, triggers: list[dict]) -> list[dict] | None:
    """Match a DE trigger table to its converted definitions and expose the raw state byte."""
    if not triggers:
        return []
    if not triggers[0]["name"]:
        return None
    rows = []
    for trigger in triggers:
        if not trigger["name"]:
            rows.append({"trigger_id": trigger["trigger_id"], "offset": None, "state_raw": None})
            continue
        name = trigger["name"].encode("utf-8") + b"\0"
        marker = struct.pack("<I", len(name)) + name
        name_at = snapshot.find(marker, start)
        if name_at == -1 or snapshot.find(marker, name_at + len(marker)) != -1:
            return None
        # The variable-length description sits between a 27-byte header and
        # the name. Require its length and trailing NUL to agree independently.
        descriptions = [
            field_at
            for field_at in range(max(start + 27, name_at - 4100), name_at - 4)
            if struct.unpack_from("<I", snapshot, field_at)[0] == name_at - field_at - 4
            and snapshot[name_at - 1] == 0
            and b"\0" not in snapshot[field_at + 4 : name_at - 1]
        ]
        if len(descriptions) != 1:
            return None
        header = descriptions[0] - 27
        if not rows and (header < 4 or struct.unpack_from("<I", snapshot, header - 4)[0] != len(triggers)):
            return None
        rows.append({"trigger_id": trigger["trigger_id"], "offset": header, "state_raw": snapshot[header]})
        start = name_at + len(marker)
    return rows
