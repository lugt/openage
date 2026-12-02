# Copyright 2023-2023 the openage authors. See copying.md for legal info.

"""
tests for the games simulation.
"""

import argparse

from libcpp.string cimport string
from libcpp.vector cimport vector
from libopenage.util.path cimport Path as Path_cpp
from libopenage.pyinterface.pyobject cimport PyObj
from cpython.ref cimport PyObject
from libopenage.gamestate.demo.tests cimport (
    simulation_demo as simulation_demo_c,
    run_wallace_golden as run_wallace_golden_c,
)


def simulation_demo(list argv):
    """
    invokes the available simulation demos.
    """

    cmd = argparse.ArgumentParser(
        prog='... simulation_demo',
        description='Demo of the game simulation')
    cmd.add_argument("test_id", type=int, help="id of the demo to run.")
    cmd.add_argument("--asset-dir",
                         help="Use this as an additional asset directory.")
    cmd.add_argument("--cfg-dir",
                         help="Use this as an additional config directory.")

    args = cmd.parse_args(argv)

    from ..cvar.location import get_config_path
    from ..assets import get_asset_path
    from ..util.fslike.union import Union

    # create virtual file system for data paths
    root = Union().root

    # mount the assets folder union at "assets/"
    root["assets"].mount(get_asset_path(args.asset_dir))

    # mount the config folder at "cfg/"
    root["cfg"].mount(get_config_path(args.cfg_dir))

    cdef int simulation_test_id = args.test_id

    cdef Path_cpp root_cpp = Path_cpp(
        root.subpath,
        PyObj(<PyObject*>root.fsobj),
    )

    with nogil:
        simulation_demo_c(simulation_test_id, root_cpp)


def run_wallace_golden_case(str scenario_json, str asset_overlay, bint with_timings=False, bint with_ai_perf=False):
    """Run a tick-driven Wallace golden scenario and return canonical snapshot text."""
    from ..cvar.location import get_config_path
    from ..assets import get_asset_path
    from ..util.fslike.union import Union

    from ..util.fslike.directory import Directory

    root = Union().root
    root["assets"].mount(get_asset_path(None))
    if asset_overlay:
        root["assets"].mount(Directory(asset_overlay).root)
    root["cfg"].mount(get_config_path(None))

    cdef Path_cpp root_cpp = Path_cpp(
        root.subpath,
        PyObj(<PyObject*>root.fsobj),
    )
    cdef string json_cpp = scenario_json.encode("utf-8")
    cdef string out_cpp
    cdef string ai_perf_cpp
    cdef vector[double] timings
    with nogil:
        out_cpp = run_wallace_golden_c(root_cpp, json_cpp, timings, ai_perf_cpp)
    result = out_cpp.decode("utf-8")
    ai_perf = ai_perf_cpp.decode("utf-8")
    if with_timings and with_ai_perf:
        names = ("load", "commands", "events", "visibility", "economy", "snapshot")
        return result, dict(zip(names, timings, strict=True)), ai_perf
    if with_timings:
        names = ("load", "commands", "events", "visibility", "economy", "snapshot")
        return result, dict(zip(names, timings, strict=True))
    if with_ai_perf:
        return result, ai_perf
    return result
