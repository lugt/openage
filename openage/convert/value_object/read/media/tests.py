# Copyright 2026 the openage authors. See copying.md for legal info.

"""Boundary checks with in-memory media files."""

from io import BytesIO
from struct import pack

from openage.cabextract.cab import CABFile
from openage.convert.value_object.init.game_version import GameEdition, GameVersion
from openage.convert.value_object.read.genie_structure import GenieStructure
from openage.convert.value_object.read.member_access import SKIP
from openage.convert.value_object.read.read_members import SubdataMember
from openage.convert.value_object.read.value_members import StorageType
from openage.testing.testing import assert_raises, assert_value
from openage.util.filelike.stream import PythonStream
from openage.util.files import read_guaranteed

from .drs import COPYRIGHT_ENSEMBLE, DRS
from .pefile import PEFile
from .peresource import StringLiteral


def input_bounds() -> None:
    """Read valid records and reject truncated or inconsistent ranges."""
    game_version = GameVersion(GameEdition("Test", "AOC", "yes", [], [], {}, {}, []))

    drs_header = pack("<40s4s12sii", COPYRIGHT_ENSEMBLE, b"1.00", b"tribe", 1, 88)
    drs_table = pack("<4sii", b" pls", 76, 1)
    drs_entry = pack("<iii", 7, 88, 1)
    drs_data = drs_header + drs_table + drs_entry + b"x"
    assert_value(list(DRS(PythonStream(BytesIO(drs_data)), game_version).read_tables()), [("7.slp", 88, 1)])
    with assert_raises(SyntaxError):
        DRS(PythonStream(BytesIO(drs_data[:-1])), game_version)

    dos = pack("<2s58xI", b"MZ", 64)
    coff = pack("<4sHHIIIHH", b"PE\0\0", 332, 1, 0, 0, 0, 224, 0)
    optional = pack("<H222x", 267)
    section = pack("<8sIIII12xI", b".rsrc", 16, 4096, 16, 352, 0)
    resource_data = bytes(16)
    pe_data = dos + coff + optional + section + resource_data
    pe = PEFile(PythonStream(BytesIO(pe_data)))
    assert_value(dict(pe.resources().strings), {})
    with assert_raises(SyntaxError):
        PEFile(PythonStream(BytesIO(pe_data[:-1])))

    assert_value(StringLiteral.readall(PythonStream(BytesIO(b"\1\0x\0"))).value, "x")
    with assert_raises(EOFError):
        StringLiteral.readall(PythonStream(BytesIO(b"\2\0x\0")))
    with assert_raises(ValueError):
        read_guaranteed(PythonStream(BytesIO(b"x")), -1)

    cab_data = pack("<4sIIIIIBBHHHHH", b"MSCF", 0, 36, 0, 36, 0, 3, 1, 0, 0, 0, 0, 0)
    cab = CABFile(PythonStream(BytesIO(b"prefix" + cab_data)), offset=6)
    assert_value(list(cab.root.list()), [])
    with assert_raises(EOFError):
        CABFile(PythonStream(BytesIO(cab_data[:-1])))

    field = ((None, SKIP, "value", StorageType.INT_MEMBER, "uint16_t"),)
    assert_value(GenieStructure().read(b"\0\0", 0, game_version, members=field), (2, []))
    with assert_raises(SyntaxError):
        GenieStructure().read(b"\0", 0, game_version, members=field)
    with assert_raises(SyntaxError):
        GenieStructure().read(b"\0\0", -1, game_version, members=field)

    subdata = SubdataMember(GenieStructure, 1, offset_to=("offsets", bool))
    members = ((None, SKIP, "records", StorageType.ARRAY_CONTAINER, subdata),)
    with assert_raises(SyntaxError):
        GenieStructure(offsets=()).read(b"", 0, game_version, members=members)


def slp_input_bounds() -> None:
    """A complete one-pixel frame parses and a shorter copy reports EOF."""
    from .slp import SLP

    header = pack("<4si24s", b"2.0N", 1, b"")
    frame = pack("<IIIIiiii", 68, 64, 0, 0, 1, 1, 0, 0)
    row = pack("<HHI", 0, 0, 72) + b"\x04\x07\x0f"
    data = header + frame + row
    assert_value(len(SLP(data).get_frames()), 1)
    with assert_raises(IndexError):
        SLP(data[:-1])
