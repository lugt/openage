# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Expose the native save inspector to the command line."""

from libcpp.string cimport string

from libopenage.gamestate.save_load cimport dump_save as dump_save_cpp
from libopenage.gamestate.save_load cimport pack_save as pack_save_cpp


def dump_save(bytes snapshot):
    """Return a section-by-section text dump of a binary save."""
    cdef string text = dump_save_cpp(snapshot)
    return text.decode("utf-8")


def pack_save(bytes records):
    """Encode normalized records for the native save loader."""
    return pack_save_cpp(records)
