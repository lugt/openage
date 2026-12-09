# Copyright 2026 the openage authors. See copying.md for legal info.

"""Read terrain and player blocks from modern DE2 snapshots."""

import json
import re
import struct
import zlib
from argparse import ArgumentParser
from math import isfinite
from pathlib import Path
from struct import pack, unpack_from

SCENARIO_NAME = b"1_Wallace_1.aoe2scenario"
MAP_SIZE = 120
TILE_SIZE = 10
PLAYER_END = re.compile(rb"\xff{8}.\x00{16}\x0b", re.DOTALL)
OBJECT_LIST = re.compile(rb"\x0b\x00.\x00\x00\x00\x02\x00\x00", re.DOTALL)
OBJECT_PREFIX = struct.Struct("<BxH6xf4xIBff")
CIVILIZATION_TOKEN = re.compile(rb"GAIA|[A-Z][A-Z0-9_-]*-CIV")


def _object_candidates(data: bytes, seat: int, start: int, end: int) -> tuple[int, list[dict]]:
    """Find identifiable object prefixes in a bounded modern DE player block."""
    objects = OBJECT_LIST.search(data, start, end)
    if objects is None:
        raise ValueError(f"Cannot locate original objects for seat {seat}")
    signature = re.compile(
        rb"[\x0a\x14\x1e\x3c\x46\x50]" + re.escape(bytes((seat,))) + rb"(?!\xff\xff|\x00\x00).{4}\xff{4}",
        re.DOTALL,
    )
    rows = []
    for match in signature.finditer(data, objects.end(), end):
        offset = match.start()
        if offset + OBJECT_PREFIX.size > end:
            break
        kind, definition, hp, instance, status, x, y = OBJECT_PREFIX.unpack_from(data, offset)
        if not all(isfinite(value) for value in (hp, x, y)):
            continue
        rows.append(
            {
                "offset": offset,
                "class": kind,
                "genie_id": definition,
                "object_id": instance,
                "hp": hp,
                "status": status,
                "x": x,
                "y": y,
            }
        )
    return objects.end(), rows


def read_wallace_map(compressed: bytes) -> dict:
    """Read the original tile grid without replacing unknown terrain IDs."""
    return read_wallace_tiles(zlib.decompress(compressed, -15))


def read_wallace_tiles(data: bytes) -> dict:
    """Extract the terrain from a decoded DE2 Mission 1 snapshot."""
    if (
        not data.startswith(b"VER 9.4\0")
        or int.from_bytes(data[12:16], "little") != 68 << 16
        or SCENARIO_NAME not in data
    ):
        raise ValueError("Expected a VERSION 68 William Wallace Mission 1 save")
    return {"scenario": SCENARIO_NAME.decode("ascii"), **read_de2_tiles(data, MAP_SIZE, MAP_SIZE)}


def read_de2_tiles(data: bytes, width: int, height: int) -> dict:
    """Read the terrain section used by DE save versions 62 and later."""
    if not (1 <= width <= 1024 and 1 <= height <= 1024):
        raise ValueError("Original map dimensions are outside the supported range")
    # The save map follows variable-sized game and player metadata. Match its
    # dimensions, walk the zone records, and confirm the repeated dimensions
    # after the tiles and obstruction tables.
    dimensions = pack("<II", width, height)
    tile_count = width * height
    matches = []
    offset = data.find(dimensions)
    while offset != -1:
        try:
            (zone_count,) = unpack_from("<I", data, offset + 8)
            if 0 < zone_count <= 32:
                cursor = offset + 12
                for _ in range(zone_count):
                    cursor += 2048 + tile_count * 2
                    (floats,) = unpack_from("<I", data, cursor)
                    cursor += 8 + floats * 4

                tile_start = cursor + 2
                tile_end = tile_start + tile_count * TILE_SIZE
                (table_count,) = unpack_from("<I", data, tile_end)
                cursor = tile_end + 8 + table_count * 4
                if table_count <= 32:
                    for _ in range(table_count):
                        (entries,) = unpack_from("<I", data, cursor)
                        cursor += 4 + entries * 8
                    if data[cursor : cursor + 8] == dimensions and data[tile_start - 2] <= 1:
                        terrain = data[tile_start:tile_end:TILE_SIZE]
                        elevations = data[tile_start + 3 : tile_end : TILE_SIZE]
                        (restore_ms,) = unpack_from("<I", data, cursor + 8 + tile_count * 8)
                        if len(terrain) == tile_count and max(elevations) < 32:
                            matches.append(
                                (terrain, elevations, restore_ms, offset, cursor + 12 + tile_count * 8)
                            )
        except (IndexError, struct.error):
            pass
        offset = data.find(dimensions, offset + len(dimensions))

    if len(matches) != 1:
        raise ValueError(f"Expected one {width}x{height} map section, found {len(matches)}")
    terrain, elevations, restore_ms, dimensions_offset, players_offset = matches[0]
    return {
        "width": width,
        "height": height,
        "restore_time_ms": restore_ms,
        "dimensions_offset": dimensions_offset,
        "player_data_offset": players_offset,
        "terrain_ids": list(terrain),
        "elevation": list(elevations),
    }


def read_de2_players(
    data: bytes, dimensions_offset: int, player_data_offset: int, *, include_objects: bool = False
) -> list[dict]:
    """Read modern DE player identities and basic resource stocks."""
    # The player count is repeated in the metadata before the terrain.
    counts = [
        n
        for n in range(2, 10)
        if dimensions_offset >= 35 + 4 * n and data[dimensions_offset - 35 - 4 * n] == n
    ]
    if len(counts) != 1:
        raise ValueError("Cannot identify a unique original player count")
    count = counts[0]
    gaia = data.find(b"\x05\x00Gaia\0", player_data_offset, player_data_offset + 4096)
    offset = gaia - 7 - 5 * count
    if gaia == -1 or offset < player_data_offset:
        raise ValueError("Cannot locate the original Gaia player block")

    players = []
    try:
        for seat in range(count):
            player_type, *diplomacy, name_size = unpack_from(f"<Bx{count}x{count}i5xH", data, offset)
            name_start = offset + 9 + 5 * count
            name_end = name_start + name_size
            if not 1 <= name_size <= 256 or data[name_end - 1] != 0 or diplomacy[seat] != 1:
                raise ValueError(f"Invalid original player block for seat {seat}")
            name = data[name_start : name_end - 1].decode("utf-8")
            (resource_count,) = unpack_from("<I", data, name_end + 1)
            resources_at = name_end + 6
            # The first four values are float32 stocks in Genie resource-ID order.
            stocks = unpack_from("<4f", data, resources_at)
            if not 4 <= resource_count <= 4096 or not all(isfinite(value) and value >= 0 for value in stocks):
                raise ValueError(f"Invalid original resource table for seat {seat}")
            player = {
                "id": seat,
                "name": name,
                "type": player_type,
                "diplomacy": diplomacy,
                "resources": dict(zip(("food", "wood", "stone", "gold"), stocks, strict=True)),
            }
            resource_end = resources_at + resource_count * 8
            player["civilization_token"] = _civilization_token(data, resource_end)
            if seat + 1 < count or include_objects:
                end = PLAYER_END.search(data, resource_end)
                if end is None:
                    raise ValueError(f"Missing original player block boundary after seat {seat}")
                if include_objects:
                    start, rows = _object_candidates(data, seat, resource_end, end.start())
                    player["object_candidates"] = rows
                    player["object_scan"] = {
                        "start_offset": start,
                        "end_offset_exclusive": end.start(),
                        "first_candidate_offset": rows[0]["offset"] if rows else None,
                    }
                offset = end.end()
            players.append(player)
    except (IndexError, struct.error) as exc:
        raise ValueError("Truncated original player data") from exc
    return players


def _civilization_token(data: bytes, offset: int) -> str | None:
    """Find the tagged DAT civilization name after the variable player coordinates."""
    if offset + 13 > len(data) or data[offset] != 11:
        return None
    (coordinate_count,) = unpack_from("<i", data, offset + 9)
    if not -1 <= coordinate_count <= 1024:
        return None
    start = offset + 18 + max(coordinate_count, 0) * 8
    if data[start : start + 2] != b"\x60\x0a" or start + 4 > len(data):
        return None
    (size,) = unpack_from("<H", data, start + 2)
    token = data[start + 4 : start + 4 + size]
    if len(token) == size and CIVILIZATION_TOKEN.fullmatch(token):
        return token.decode("ascii")
    return None


def main() -> None:
    """Write the original tile grid as JSON."""
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        result = read_wallace_map(args.source.read_bytes())
    except (ValueError, zlib.error) as exc:
        parser.error(str(exc))
    args.output.write_text(json.dumps(result) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
