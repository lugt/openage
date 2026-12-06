# Copyright 2015-2023 the openage authors. See copying.md for legal info.
"""
Some file handling utilities
"""

from __future__ import annotations

import os
import typing
from typing import Union

if typing.TYPE_CHECKING:
    from openage.util.filelike.abstract import FileLikeObject


def read_guaranteed(fileobj: FileLikeObject, size: int) -> bytes:
    """
    As regular fileobj.read(size), but raises EOFError if fewer bytes
    than requested are returned.
    """
    if size < 0:
        raise ValueError(f"Exact read size must be non-negative, got {size}")

    remaining = size
    result = []

    while remaining:
        data = fileobj.read(remaining)
        if not data:
            raise EOFError(f"Read {size - remaining} of {size} requested bytes")

        remaining -= len(data)
        result.append(data)

    return b"".join(result)


def require_file_range(file_size: int, offset: int, size: int, description: str) -> None:
    """Reject a byte range outside a file or section of known size."""
    if offset < 0 or size < 0 or offset > file_size or size > file_size - offset:
        raise SyntaxError(
            f"{description}: offset {offset} and length {size} exceed file bounds [0, {file_size}]"
        )


def read_nullterminated_string(fileobj: FileLikeObject, maxlen: int = 255) -> bytes:
    """
    Reads bytes until a null terminator is reached.
    """
    result = bytearray()

    while True:
        char = ord(read_guaranteed(fileobj, 1))

        if char == 0:
            break

        result.append(char)

        if len(result) > maxlen:
            raise SyntaxError("Null-terminated string too long.")

    return bytes(result)


def which(filename: str) -> Union[str, None]:
    """
    Like the which (1) tool to get the full path of a command
    by looking at the PATH environment variable.
    """

    def is_executable(fpath: str) -> bool:
        """
        Test if the given file exists and has an executable bit.
        """
        return os.path.isfile(fpath) and os.access(fpath, os.X_OK)

    fpath = os.path.split(filename)[0]
    if fpath:
        if is_executable(filename):
            return filename
    else:
        for path in os.environ["PATH"].split(os.pathsep):
            path = path.strip('"')
            exe_file = os.path.join(path, filename)
            if is_executable(exe_file):
                return exe_file

    return None
