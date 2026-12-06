# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Command-line client for the local multiplayer demonstration."""

import argparse
import socket
from struct import Struct
from typing import BinaryIO

from ..log import info

_FRAME = Struct(">I")
_JOIN = Struct(">HB")
_MOVE = Struct(">QQqq")
_VIEW = Struct(">HQqII")
_ENTITY = Struct(">QQI")
_POSITION = Struct(">qqqq")
_FACING = Struct(">qi")
_RESULT = Struct(">QB")
_VERSION = 1


def _read_frame(stream: BinaryIO) -> bytes:
    header = stream.read(_FRAME.size)
    if len(header) != _FRAME.size:
        raise EOFError("Multiplayer host closed the connection")
    (size,) = _FRAME.unpack(header)
    if not 0 < size <= 16 * 1024 * 1024:
        raise ValueError("Invalid multiplayer frame size")
    payload = stream.read(size)
    if len(payload) != size:
        raise EOFError("Incomplete multiplayer frame")
    return payload


def _send_frame(connection: socket.socket, payload: bytes) -> None:
    connection.sendall(_FRAME.pack(len(payload)) + payload)


def _read_view(payload: bytes) -> tuple[int, list[tuple[int, int, int]], list[tuple[int, bool]]]:
    version, revision, _, width, height = _VIEW.unpack_from(payload)
    if version != _VERSION:
        raise ValueError("Unsupported multiplayer protocol version")
    offset = _VIEW.size + width * height
    (count,) = _FRAME.unpack_from(payload, offset)
    offset += _FRAME.size
    entities = []
    for _ in range(count):
        entity, owner, positions = _ENTITY.unpack_from(payload, offset)
        offset += _ENTITY.size + positions * _POSITION.size
        (angles,) = _FRAME.unpack_from(payload, offset)
        offset += _FRAME.size + angles * _FACING.size
        entities.append((entity, owner, positions))
    (count,) = _FRAME.unpack_from(payload, offset)
    offset += _FRAME.size
    results = []
    for _ in range(count):
        sequence, accepted = _RESULT.unpack_from(payload, offset)
        offset += _RESULT.size
        results.append((sequence, bool(accepted)))
    if offset != len(payload):
        raise ValueError("Unexpected multiplayer snapshot size")
    return revision, entities, results


def client_demo(args: list[str]) -> None:
    """Join one seat, optionally move its first unit, and report received views."""
    parser = argparse.ArgumentParser(prog="multiplayer client")
    parser.add_argument("port", type=int)
    parser.add_argument("seat", type=int, choices=(0, 1))
    parser.add_argument("--move", type=int, nargs=2, metavar=("NE", "SE"))
    parser.add_argument("--views", type=int, default=20)
    options = parser.parse_args(args)
    with (
        socket.create_connection(("127.0.0.1", options.port), timeout=5) as connection,
        connection.makefile("rb") as stream,
    ):
        _send_frame(connection, _JOIN.pack(_VERSION, options.seat))
        for index in range(options.views):
            revision, entities, results = _read_view(_read_frame(stream))
            info(f"View {revision}: entities {entities}, move results {results}")
            if index == 0 and options.move is not None:
                actor = next(entity for entity, owner, _ in entities if owner == options.seat)
                ne, se = options.move
                _send_frame(connection, _MOVE.pack(1, actor, ne << 16, se << 16))
