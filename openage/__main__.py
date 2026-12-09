# Copyright 2015-2026 the openage authors. See copying.md for legal info.
#
# pylint: disable=too-many-statements
"""
Behold: The central entry point for all of openage.

This module mostly does argparsing.
Subparsers are initialized by their respective modules.
"""

import argparse
import multiprocessing
import os
import sys
from pathlib import Path

from .log import ENV_VERBOSITY, set_loglevel, verbosity_to_level


def print_version():
    """
    The default version printer, unfortunately, inserts newlines.
    This is the easiest way around.
    """
    import platform

    from . import LONGVERSION

    print(LONGVERSION)

    print()
    print("== Platform ==")
    print(f"System        {platform.system()} {platform.release()}")
    print(f"Version       {platform.version()}")
    print(f"Architecture  {platform.machine()}")
    print(f"Python impl   {platform.python_implementation()} {platform.python_version()}")
    print(f"Executable    {sys.executable}")
    print(f"openage path  {os.path.dirname(os.path.realpath(__file__))}")
    libc_lib, libc_ver = platform.libc_ver()
    if libc_lib:
        print(f"libc (probe)  {libc_lib} {libc_ver}")

    print()
    print("== C++ ==")
    try:
        from .versions.versions import get_version_numbers
    except ImportError:
        print("(unavailable; openage.versions Cython module not built)")
    else:
        version_numbers = get_version_numbers()
        for key in version_numbers:
            print(key.decode("utf8") + " " + version_numbers[key].decode("utf8"))
    sys.exit(0)


def add_dll_search_paths(dll_paths: list[str]):
    """
    This function adds DLL search paths.
    """
    from .util.dll import DllDirectoryManager

    manager = DllDirectoryManager(dll_paths)

    return manager


def _validate_nyan_entry(args, _error) -> int:
    """Subcommand entry for `openage validate-nyan`."""
    from .validate_nyan.main import validate_nyan
    return validate_nyan(
        args.modpacks,
        json_path=args.json_path,
        continue_on_error=args.continue_on_error,
        strict=args.strict,
    )


def _read_save_text(args) -> str:
    """Read a historical text save or decode a binary openage save."""
    snapshot = args.save.read_bytes()
    if snapshot.startswith((b"OPENAGE_SAVE_V1|", b"OPENAGE_SAVE_V2|")):
        return snapshot.decode("utf-8")

    from .cppinterface.exctranslate import CPPException
    from .cppinterface.setup import setup

    try:
        # The native module is generated from Cython at build time.
        from .gamestate.save_dump import dump_save  # ty: ignore[unresolved-import]
    except ImportError as exc:
        raise ValueError("Rebuild openage to enable the binary save viewer.") from exc

    setup(args)
    try:
        return dump_save(snapshot)
    except CPPException as exc:
        raise ValueError(str(exc)) from exc


def _dump_save_entry(args, error) -> int:
    """Print an openage save as readable records."""
    try:
        text = _read_save_text(args)
        if args.output is None:
            sys.stdout.buffer.write(text.encode("utf-8"))
        else:
            if args.save.resolve() == args.output.resolve() or (
                args.output.exists() and args.save.samefile(args.output)
            ):
                error("the text output must differ from the source save")
            args.output.write_text(text, encoding="utf-8")
    except (OSError, ValueError, RuntimeError) as exc:
        error(str(exc))
    return 0


def _pack_save_entry(args: argparse.Namespace, error) -> int:
    """Build a binary save from a converter's normalized records."""
    from .cppinterface.exctranslate import CPPException
    from .cppinterface.setup import setup

    try:
        from .gamestate.save_dump import pack_save  # ty: ignore[unresolved-import]
    except ImportError:
        error("Rebuild openage to enable normalized save import.")
        return 1

    setup(args)
    try:
        snapshot = pack_save(args.records.read_bytes())
        output = args.output.open("xb")
        try:
            with output:
                output.write(snapshot)
        except OSError:
            args.output.unlink(missing_ok=True)
            raise
    except (CPPException, OSError) as exc:
        error(str(exc))
        return 1
    return 0


def main(argv=None):
    """Top-level argparsing; invokes subparser for all submodules."""
    cli = argparse.ArgumentParser("openage", description=("free age of empires II engine clone"))

    if sys.platform == "win32":
        from .util.dll import default_paths

        cli.add_argument(
            "--add-dll-search-path",
            action="append",
            dest="dll_paths",
            # use path of current openage executable as default
            default=default_paths(),
            help="(Windows only) provide additional DLL search path",
        )

    cli.add_argument(
        "--version", "-V", action="store_true", dest="print_version", help="print version info and exit"
    )

    # shared arguments for all subcommands
    global_cli = argparse.ArgumentParser(add_help=False)
    global_cli.add_argument(
        "--verbose", "-v", action="count", default=ENV_VERBOSITY, help="increase verbosity"
    )
    global_cli.add_argument("--quiet", "-q", action="count", default=0, help="decrease verbosity")
    global_cli.add_argument(
        "--trap-exceptions",
        action="store_true",
        help=(
            "upon throwing an exception a debug break is "
            "triggered. this will crash openage if no "
            "debugger is present"
        ),
    )

    devmodes = global_cli.add_mutually_exclusive_group()
    devmodes.add_argument("--devmode", action="store_true", help="force-enable development mode")
    devmodes.add_argument("--no-devmode", action="store_true", help="force-disable development mode")
    global_cli.add_argument(
        "--assert-flags",
        action="append",
        default=[],
        metavar="SPEC",
        help="configure runtime debug assertion flags, overrides, and parameters "
             "(e.g. 'all,-renderer', 'none,+pathfinding+movement,pathfinding.max_expansions=4096')",
    )

    # shared directory arguments for most subcommands
    cfg_cli = argparse.ArgumentParser(add_help=False)

    cfg_cli.add_argument("--asset-dir", help="Use this as an additional asset directory.")
    cfg_cli.add_argument("--cfg-dir", help="Use this as an additional config directory.")

    subparsers = cli.add_subparsers(dest="subcommand")

    # enable reimports for "init_subparser"
    # pylint: disable=reimported

    from .main.main import init_subparser

    main_cli = subparsers.add_parser("main", parents=[global_cli, cfg_cli])
    init_subparser(main_cli)

    from .game.main import init_subparser

    init_subparser(subparsers.add_parser("game", parents=[global_cli, cfg_cli]))

    from .testing.main import init_subparser

    init_subparser(subparsers.add_parser("test", parents=[global_cli, cfg_cli]))

    from .convert.main import init_subparser

    init_subparser(subparsers.add_parser("convert", parents=[global_cli]))

    from .convert.tool.singlefile import init_subparser

    init_subparser(subparsers.add_parser("convert-file", parents=[global_cli]))

    from .convert.tool.api_export import init_subparser

    init_subparser(subparsers.add_parser("convert-export-api", parents=[global_cli]))

    from .codegen.main import init_subparser

    init_subparser(subparsers.add_parser("codegen", parents=[global_cli]))

    save_cli = subparsers.add_parser("dump-save", parents=[global_cli], help="Print an openage save as text.")
    save_cli.add_argument("save", type=Path, help="Openage .oasave file to inspect.")
    save_cli.add_argument("-o", "--output", type=Path, help="Write text to this file instead of stdout.")
    save_cli.set_defaults(entrypoint=_dump_save_entry)

    pack_cli = subparsers.add_parser(
        "pack-save",
        parents=[global_cli],
        help="Build a native save from normalized V2 records.",
    )
    pack_cli.add_argument("records", type=Path, help="Normalized V2 records in dump-save text format.")
    pack_cli.add_argument("-o", "--output", type=Path, required=True, help="New .oasave file.")
    pack_cli.set_defaults(entrypoint=_pack_save_entry)

    from .scenario.aoe2_archive import init_subparser

    init_subparser(
        subparsers.add_parser(
            "inspect-aoe2",
            parents=[global_cli],
            help="Inspect original Definitive Edition saves and replays.",
        )
    )

    # Sprint A / Task 2: validate-nyan subcommand.
    validate_nyan = subparsers.add_parser(
        "validate-nyan",
        parents=[global_cli],
        help="Static-validate .nyan modpack(s) without launching the engine.",
    )
    validate_nyan.add_argument("--modpacks", action="append", required=True,
                              help="Path to a modpack directory (repeatable).")
    validate_nyan.add_argument("--json", dest="json_path", default=None,
                              help="Write a JSON report to this path.")
    validate_nyan.add_argument("--continue-on-error", dest="continue_on_error",
                              action="store_true", default=True)
    validate_nyan.add_argument("--strict", action="store_true", default=False)
    validate_nyan.set_defaults(entrypoint=_validate_nyan_entry)

    args, remaining_args = cli.parse_known_args(argv)

    dll_manager = None
    if sys.platform == "win32":
        dll_manager = add_dll_search_paths(args.dll_paths)
        dll_manager.add_directories()

    if args.print_version:
        print_version()

    if not args.subcommand:
        # the user didn't specify a subcommand. default to 'main'.
        args = main_cli.parse_args(remaining_args)

    args.dll_manager = dll_manager

    # process the shared args
    set_loglevel(verbosity_to_level(args.verbose - args.quiet))

    try:
        from . import config

        if args.no_devmode:
            config.DEVMODE = False
        if args.devmode:
            config.DEVMODE = True
            from . import cython_check

            cython_check.this_is_true()
    except ImportError:
        cli.error(
            "code was not yet generated. "
            "Did you run the command from the build directory (bin/)?\n"
            "See doc/building.md for more information."
        )

    if "asset_dir" in args and args.asset_dir:
        if not os.path.exists(args.asset_dir):
            cli.error("asset directory does not exist: " + args.asset_dir)

    # call the entry point for the subcommand.
    return args.entrypoint(args, cli.error)


if __name__ == "__main__":
    # Required for Windows executables (and apparently macOS too)
    # https://docs.python.org/3/library/multiprocessing.html#multiprocessing.freeze_support
    # https://pyinstaller.org/en/latest/common-issues-and-pitfalls.html#multi-processing
    multiprocessing.freeze_support()

    # openage is complicated and multithreaded; better not use fork.
    multiprocessing.set_start_method("spawn")

    from .exception_guard.main import install_terminate_handler, run_with_exception_guard

    install_terminate_handler()
    sys.exit(run_with_exception_guard(main))
