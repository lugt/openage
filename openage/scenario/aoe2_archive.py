# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Inspect Definitive Edition saves and recorded-game command streams."""

import json
import sys
import zlib
from argparse import ArgumentParser, Namespace
from collections import Counter
from collections.abc import Callable
from math import isfinite
from pathlib import Path
from struct import Struct, unpack_from

SAVE_EXTENSIONS = {".aoe2spgame": "single_player", ".aoe2mpgame": "multiplayer"}
DE_SIGNATURE = b"VER 9.4\0"
MAX_SNAPSHOT_SIZE = 256 * 1024 * 1024
U32 = Struct("<I")


def _inflate(compressed: bytes) -> bytes:
    decoder = zlib.decompressobj(wbits=-15)
    try:
        snapshot = decoder.decompress(compressed, MAX_SNAPSHOT_SIZE + 1)
    except zlib.error as exc:
        raise ValueError(f"Invalid original Deflate stream: {exc}") from exc
    if len(snapshot) > MAX_SNAPSHOT_SIZE:
        raise ValueError("Original snapshot exceeds the decoded size limit")
    if not decoder.eof or decoder.unused_data:
        raise ValueError("Original snapshot is truncated or has trailing data")
    return snapshot


def _save_version(snapshot: bytes) -> float:
    if len(snapshot) < 12 or not snapshot.startswith(DE_SIGNATURE):
        raise ValueError("Expected a Definitive Edition snapshot")
    (version,) = unpack_from("<f", snapshot, 8)
    if version == -1 and len(snapshot) >= 16:
        (raw,) = U32.unpack_from(snapshot, 12)
        version = 37 if raw == 37 else raw / 65536
    if not isfinite(version) or version < 12.97:
        raise ValueError("Unsupported Definitive Edition save version")
    return round(version, 2)


class _ReplayBody:
    """Read operation boundaries without interpreting player commands."""

    def __init__(self, source: bytes, offset: int):
        self.source = source
        self.offset = offset

    def skip(self, length: int) -> int:
        """Advance over a framed field and return its start."""
        start = self.offset
        if start + length > len(self.source):
            raise ValueError(f"Truncated replay operation at byte {start}")
        self.offset += length
        return start

    def integer(self) -> int:
        """Consume one little-endian u32."""
        return U32.unpack_from(self.source, self.skip(U32.size))[0]

    def sync_increment(self) -> int:
        """Read the timestamp increment and advance past an optional checksum."""
        increment = self.integer()
        marker = self.integer()
        if marker != 0:
            self.offset -= U32.size
        else:
            # The checksum discriminator is the fourth word after the marker.
            start = self.skip(16)
            (is_extended,) = U32.unpack_from(self.source, start + 12)
            self.skip(340 if is_extended else 8)
        return increment


def _decode_command(action_id: int, payload: bytes) -> dict[str, object] | None:
    """Decode the recognized modern DE move and stop payloads."""
    if action_id not in (1, 3) or len(payload) < 7:
        return None
    player, size = unpack_from("<BH", payload)
    if size != len(payload) - 3:
        return None
    if action_id == 1:
        (count,) = U32.unpack_from(payload, 3)
        if len(payload) != 7 + 4 * count:
            return None
        return {"command": "stop", "player_id": player, "object_ids": unpack_from(f"<{count}I", payload, 7)}
    if len(payload) < 23:
        return None
    x, y, count = unpack_from("<ffh", payload, 7)
    if count < -1 or len(payload) != 23 + 4 * max(count, 0) or not (isfinite(x) and isfinite(y)):
        return None
    return {
        "command": "move",
        "player_id": player,
        "x": x,
        "y": y,
        "object_ids": unpack_from(f"<{count}I", payload, 23) if count >= 0 else None,
    }


def _read_replay(source: bytes, offset: int, version: float, timeline: bool) -> dict[str, object]:
    body = _ReplayBody(source, offset)
    meta = body.skip(32)
    if unpack_from("<II", source, meta) != (5, 500) or unpack_from("<II", source, meta + 24) != (0, 0):
        raise ValueError("Unsupported Definitive Edition replay log metadata")
    operation_offset = body.offset
    elapsed = 0
    operations: Counter[str] = Counter()
    action_ids: Counter[int] = Counter()
    actions: list[dict[str, object]] = []
    postgame_bytes = 0
    while body.offset < len(source):
        at = body.offset
        op = body.integer()
        if op == 1:
            length = body.integer()
            if length == 0:
                raise ValueError(f"Empty replay action at byte {at}")
            start = body.skip(length)
            action_id = source[start]
            sequence = body.integer()
            operations["action"] += 1
            action_ids[action_id] += 1
            if timeline:
                payload = source[start + 1 : start + length]
                action: dict[str, object] = {
                    "time_ms": elapsed,
                    "offset": at,
                    "id": action_id,
                    "sequence": sequence,
                    "payload_hex": payload.hex(),
                }
                command = _decode_command(action_id, payload) if version >= 67 else None
                if command is not None:
                    action["decoded"] = command
                actions.append(action)
        elif op == 2:
            elapsed += body.sync_increment()
            operations["sync"] += 1
        elif op == 3:
            body.skip(12)
            operations["camera"] += 1
        elif op == 4:
            body.skip(4)
            body.skip(body.integer())
            operations["chat"] += 1
        elif op == 6:
            operations["postgame"] += 1
            postgame_bytes = len(source) - body.offset
            break
        else:
            raise ValueError(f"Unsupported replay operation {op} at byte {at}")
    result: dict[str, object] = {
        "log_version": 5,
        "operations_offset": operation_offset,
        "duration_ms": elapsed,
        "operations": dict(sorted(operations.items())),
        "action_ids": dict(sorted(action_ids.items())),
        "postgame_bytes": postgame_bytes,
    }
    if timeline:
        result["actions"] = actions
    return result


def inspect_archive(
    source: bytes,
    suffix: str,
    *,
    timeline: bool = False,
    terrain: bool = False,
    map_size: tuple[int, int] | None = None,
    players: bool = False,
    objects: bool = False,
) -> dict[str, object]:
    """Read a DE file envelope and extract the supported import data."""
    if suffix in SAVE_EXTENSIONS:
        if timeline:
            raise ValueError("The action timeline requires an .aoe2record file")
        compressed = source
        kind = SAVE_EXTENSIONS[suffix]
        offset, end = 0, len(source)
    elif suffix == ".aoe2record":
        if len(source) < 8:
            raise ValueError("Truncated original replay header")
        end, next_chapter = unpack_from("<II", source)
        if end <= 8 or end >= len(source):
            raise ValueError("Invalid original replay snapshot length")
        if next_chapter:
            raise ValueError("Chaptered original replays are not supported")
        offset = 8
        compressed = source[offset:end]
        kind = "replay"
    else:
        raise ValueError("Expected a .aoe2spgame, .aoe2mpgame or .aoe2record file")

    snapshot = _inflate(compressed)
    version = _save_version(snapshot)
    result: dict[str, object] = {
        "kind": kind,
        "file_bytes": len(source),
        "save_version": version,
        "snapshot": {"offset": offset, "compressed_bytes": len(compressed), "decoded_bytes": len(snapshot)},
    }
    if kind == "replay":
        result["replay"] = _read_replay(source, end, version, timeline)
    if (players or objects) and (map_size is None or not 67 <= version < 69):
        raise ValueError(
            "Player extraction requires --map-size and a supported DE save version between 67 and 69"
        )
    if map_size is not None:
        from .de2_save_map import read_de2_players, read_de2_tiles

        if version < 62:
            raise ValueError("General terrain extraction requires DE save version 62 or later")
        tiles = read_de2_tiles(snapshot, *map_size)
        result["terrain"] = tiles
        if players or objects:
            result["players"] = read_de2_players(
                snapshot,
                tiles["dimensions_offset"],
                tiles["player_data_offset"],
                include_objects=objects,
            )
    elif terrain:
        from .de2_save_map import read_wallace_tiles

        result["terrain"] = read_wallace_tiles(snapshot)
    return result


def _entrypoint(args: Namespace, error: Callable[[str], None]) -> int:
    try:
        result = inspect_archive(
            args.archive.read_bytes(),
            args.archive.suffix.lower(),
            timeline=args.timeline,
            terrain=args.terrain,
            map_size=(args.map_size[0], args.map_size[1]) if args.map_size else None,
            players=args.players,
            objects=args.objects,
        )
        output = json.dumps(result, indent=2) + "\n"
        if args.output is None:
            sys.stdout.write(output)
        else:
            if args.archive.resolve() == args.output.resolve() or (
                args.output.exists() and args.archive.samefile(args.output)
            ):
                raise ValueError("The JSON output must differ from the original file")
            args.output.write_text(output, encoding="utf-8")
    except (OSError, ValueError) as exc:
        error(str(exc))
    return 0


def init_subparser(parser: ArgumentParser) -> None:
    """Register original archive inspection arguments."""
    parser.add_argument("archive", type=Path)
    parser.add_argument(
        "--timeline", action="store_true", help="Include raw replay actions in their original order."
    )
    parser.add_argument(
        "--terrain", action="store_true", help="Extract the tile grid from a supported Wallace save."
    )
    parser.add_argument(
        "--map-size",
        nargs=2,
        type=int,
        metavar=("WIDTH", "HEIGHT"),
        help="Extract terrain from a modern DE save or replay of the given map size.",
    )
    parser.add_argument(
        "--players", action="store_true", help="Include player seats, diplomacy and resource stocks."
    )
    parser.add_argument(
        "--objects",
        action="store_true",
        help="Include players and candidate object prefixes from their snapshot data.",
    )
    parser.add_argument("-o", "--output", type=Path, help="Write JSON to this file instead of stdout.")
    parser.set_defaults(entrypoint=_entrypoint)
