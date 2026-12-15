# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Regression contracts for desktop launch routing and failure propagation."""

import importlib.util
import io
import json
import os
import shutil
import subprocess
import sys
import threading
from multiprocessing.spawn import get_executable
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import patch

from .testing import TestError, assert_raises, assert_value


def dump_save_outside_build() -> None:
    """Resolve the built package independently of the save file's directory."""
    from ..config import BUILD_BIN_DIR

    executable = Path(BUILD_BIN_DIR) / ("run.exe" if os.name == "nt" else "run")
    sample = b"OPENAGE_SAVE_V1|1|1|1|0|0|0\n"
    env = {key: value for key, value in os.environ.items() if key not in ("PYTHONPATH", "OPENAGE_BUILD_DIR")}
    with TemporaryDirectory() as path:
        (Path(path) / "quicksave.oasave").write_bytes(sample)
        result = subprocess.run(
            [str(executable), "dump-save", "quicksave.oasave"],
            cwd=path,
            env=env,
            capture_output=True,
            check=False,
        )
    if result.returncode != 0:
        raise TestError(result.stderr.decode("utf-8", errors="replace"))
    assert_value(result.stdout, sample)


def original_aoe2_archive() -> None:
    """Verify original save framing and replay action order with small binary fixtures."""
    import zlib
    from argparse import ArgumentParser
    from struct import pack

    from ..main.main import init_subparser
    from ..scenario.aoe2_archive import inspect_archive
    from ..scenario.de2_binding import bind_world, scenario_reference, trigger_evidence
    from ..scenario.de2_save_map import read_de2_players

    snapshot = b"VER 9.4\0" + pack("<fI", -1, 68 << 16)
    encoder = zlib.compressobj(wbits=-15)
    compressed = encoder.compress(snapshot) + encoder.flush()
    for suffix, kind in ((".aoe2spgame", "single_player"), (".aoe2mpgame", "multiplayer")):
        result = inspect_archive(compressed, suffix)
        assert_value(result["kind"], kind)
        assert_value(result["save_version"], 68.0)
        assert_value(
            inspect_archive(compressed, suffix, snapshot_range=(0, 8))["snapshot_range"],
            {
                "offset": 0,
                "hex": snapshot[:8].hex(),
            },
        )
        with assert_raises(ValueError):
            inspect_archive(compressed, suffix, snapshot_range=(len(snapshot), 1))
        assert_value(
            result["snapshot"],
            {
                "offset": 0,
                "compressed_bytes": len(compressed),
                "decoded_bytes": len(snapshot),
            },
        )
        with assert_raises(ValueError):
            inspect_archive(compressed + b"x", suffix)
        with assert_raises(ValueError):
            inspect_archive(compressed[:-1], suffix)

    parser = ArgumentParser()
    init_subparser(parser)
    with TemporaryDirectory(prefix="openage-original-save-") as directory:
        original = Path(directory) / "original save.AOE2SPGAME"
        original.write_bytes(compressed)
        args = parser.parse_args(["--load-save", str(original)])
        errors: list[str] = []
        args.entrypoint(args, errors.append)
        assert_value(len(errors), 1)
        assert_value("Detected Definitive Edition save 68.0" in errors[0], True)

    replay = pack("<II", 8 + len(compressed), 0) + compressed
    replay += pack("<8I", 5, 500, 1, 1, 1, 0, 0, 0)
    replay += pack("<II", 2, 17)
    move = pack("<BBH4xffh6xI", 3, 2, 24, 12.5, 19.75, 1, 4242)
    move_without_ids = pack("<BBH4xffh6x", 3, 2, 20, 14.5, 21.75, -1)
    stop = pack("<BBHII", 1, 2, 8, 1, 4242)
    build = pack("<BBHh2xffI12xI", 102, 2, 32, 1, 8.5, 9.5, 109, 4242)
    queue = pack("<BBHh4xhhh4xI", 129, 2, 20, 1, 109, 83, 2, 7773)
    for seq, action in enumerate((move, move_without_ids, stop, b"\xfe\x00", build, queue), 7):
        replay += pack("<II", 1, len(action)) + action + pack("<I", seq)
    result = inspect_archive(replay, ".aoe2record", timeline=True)
    replay_result = result["replay"]
    assert isinstance(replay_result, dict)
    assert_value(replay_result["duration_ms"], 17)
    actions = replay_result["actions"]
    assert_value(
        [(a["time_ms"], a["id"], a["sequence"]) for a in actions],
        [(17, 3, 7), (17, 3, 8), (17, 1, 9), (17, 254, 10), (17, 102, 11), (17, 129, 12)],
    )
    assert_value(
        actions[0]["decoded"],
        {
            "command": "move",
            "player_id": 2,
            "x": 12.5,
            "y": 19.75,
            "object_ids": (4242,),
        },
    )
    assert_value(
        actions[1]["decoded"], {"command": "move", "player_id": 2, "x": 14.5, "y": 21.75, "object_ids": None}
    )
    assert_value(actions[2]["decoded"], {"command": "stop", "player_id": 2, "object_ids": (4242,)})
    assert_value(actions[3]["payload_hex"], "00")
    assert_value("decoded" in actions[3], False)
    assert_value(
        actions[4]["decoded"],
        {
            "command": "build",
            "player_id": 2,
            "x": 8.5,
            "y": 9.5,
            "genie_id": 109,
            "object_ids": (4242,),
        },
    )
    assert_value(
        actions[5]["decoded"],
        {
            "command": "queue",
            "player_id": 2,
            "genie_id": 83,
            "genie_producer_id": 109,
            "amount": 2,
            "object_ids": (7773,),
        },
    )
    with assert_raises(ValueError):
        inspect_archive(replay[:-1], ".aoe2record")

    dimensions_offset = 64
    player_data_offset = 128
    player_data = bytearray(player_data_offset)
    player_data[dimensions_offset - 35 - 4 * 2] = 2
    for seat, (name, relations, food) in enumerate(((b"Gaia", (1, 4), 0.0), (b"Player", (0, 1), 123.5))):
        player_data += pack("<Bxxx2i5xH", 2, *relations, len(name) + 1)
        player_data += name + b"\x00\x00" + pack("<Ix4f", 4, food, 15, 20, 25)
        player_data += b"\x00" * 16
        token = b"CELTIC-CIV" if seat else b"GAIA"
        player_data += pack("<B8xi5x2sH", 11, -1, b"\x60\x0a", len(token)) + token
        player_data += b"\x0b\x00\x00\x00\x00\x00\x02\x00\x00"
        if seat == 0:
            player_data += pack("<BBHHIfIIBff", 60, seat, 746, 0, 0xFFFFFFFF, 1.0, 2, 42, 0, 3.5, 4.5)
        player_data += pack("<BBHHIfIIBff", 70, seat, 83, 0, 0xFFFFFFFF, 25.0, 0, seat + 5, 2, 9.5, 8.25)
        player_data += b"\xff" * 8 + b"\x01" + b"\x00" * 16 + b"\x0b"
    players = read_de2_players(
        bytes(player_data), dimensions_offset, player_data_offset, include_objects=True
    )
    assert_value(players[1]["name"], "Player")
    assert_value(players[1]["civilization_token"], "CELTIC-CIV")
    assert_value(players[1]["diplomacy"], [0, 1])
    assert_value(players[1]["resources"], {"food": 123.5, "wood": 15.0, "stone": 20.0, "gold": 25.0})
    first = players[0]["object_candidates"][0]
    assert_value((first["class"], first["object_id"]), (60, 42))
    assert_value(first["offset"], players[0]["object_scan"]["start_offset"])
    units = players[1]["object_candidates"]
    assert_value(len(units), 1)
    assert_value((units[0]["object_id"], units[0]["genie_id"], units[0]["hp"]), (6, 83, 25.0))
    assert_value((units[0]["x"], units[0]["y"]), (9.5, 8.25))

    scenario_name = b"1_Wallace_1.aoe2scenario"
    header = b"path/" + scenario_name + b"\0" + pack("<H", len(scenario_name)) + scenario_name
    reference = scenario_reference(header)
    assert_value(reference, {"source_file": scenario_name.decode(), "offset": 8 + len(scenario_name)})
    original = {
        "player_map": {"0": 1, "1": 0},
        "players": [{"player_id": 0, "civilization": "GAIA"}, {"player_id": 1, "civilization": "CELTIC-CIV"}],
        "definitions": {"83": {"fqon": "pack.Villager"}},
        "triggers": [{"trigger_id": 9, "name": "Intro"}],
    }
    manifest = {
        "scenario_fqon": "pack.Mission",
        "player_setup_fqon": "pack.Setup",
        "ScenarioDefinition": {
            "source_file": scenario_name.decode(),
            "original_scenario": original,
            "players": [{"PlayerDefinition.player_id": seat} for seat in range(2)],
            "EntityPlacement": [
                {
                    "AttributeOverrides": {"source_id": 6, "genie_id": 83},
                    "ScenarioObjectId": "object_6",
                    "PlayerId": 0,
                }
            ],
        },
    }
    binding = bind_world(
        players, reference, manifest, [{"data_name": ""}] * 13 + [{"data_name": "CELTIC-CIV"}]
    )
    assert_value(binding["scenario"]["scenario_fqon"], "pack.Mission")
    assert_value(players[1]["openage_player_id"], 0)
    assert_value(players[1]["civilization_fqon"], "de2_base.data.civ.celts.celts.Celts")
    assert_value((units[0]["entity_fqon"], units[0]["scenario_object_id"]), ("pack.Villager", "object_6"))
    players[0]["object_candidates"].append(dict(units[0]))
    ambiguous = bind_world(players, reference, manifest, None)
    assert_value(ambiguous["duplicate_candidate_ids"], {6: 2})
    assert_value("scenario_object_id" in units[0], False)
    players[0]["object_candidates"].pop()

    with assert_raises(ValueError):
        bind_world(players, None, manifest, None)
    trigger = pack("<IB26xI1xI", 1, 2, 1, 6) + b"Intro\0"
    assert_value(
        trigger_evidence(trigger, 0, original["triggers"]), [{"trigger_id": 9, "offset": 4, "state_raw": 2}]
    )
    assert_value(trigger_evidence(trigger[:-1], 0, original["triggers"]), None)


def standard_game_maps() -> None:
    """Check seeded repeatability, balanced starts and Mission Pack round-tripping."""
    from ..scenario import random_map
    from ..scenario.ir import MapDefinition

    generate = random_map.generate_builtin_map
    for template in random_map.TEMPLATES:
        for players in random_map.PLAYER_COUNTS:
            scenario = generate(5291, 96, "丰富", players, template)
            assert_value(len(scenario.players), players + 1)
            assert_value(len(scenario.victory.required_removals), players - 1)
            assert_value(len({obj.position for obj in scenario.placements}), len(scenario.placements))
            for player in scenario.players[:-1]:
                owned = [
                    obj.entity_definition_fqon.rsplit(".", 1)[-1]
                    for obj in scenario.placements
                    if obj.player_id == player.player_id
                ]
                units = ["ScoutCavalry", "TownCenter", "Villager", "Villager", "Villager"]
                assert_value(sorted(owned), units)
            for obj in scenario.placements:
                x, y = map(int, obj.position)
                assert_value(0 <= x < 96 and 0 <= y < 96, True)
                terrain = scenario.map.terrain_ids[y * 96 + x]
                fish = obj.entity_definition_fqon.endswith(".Shorefish")
                if fish:
                    assert_value(terrain, random_map.WATER)
                elif terrain not in random_map.LAND_TERRAINS:
                    raise TestError(
                        f"{template} ({players} players): "
                        f"{obj.entity_definition_fqon} at {(x, y)} on {terrain}"
                    )
            assert_value(random_map.SHALLOWS in scenario.map.terrain_ids, template == "河道渡口")
    same_seed = generate(13, 128, "标准", 4, "林间空地")
    assert_value(same_seed, generate(13, 128, "标准", 4, "林间空地"))
    assert_value(same_seed.placements != generate(14, 128, "标准", 4, "林间空地").placements, True)
    assert_value(len(same_seed.placements) > len(generate(13, 128, "稀少", 4, "林间空地").placements), True)
    # RMS-style maps include multi-tier elevation, huntables, relics, and birds.
    assert_value(1 <= max(same_seed.map.elevation) <= 2, True)
    for expected_suffix in (".Boar", ".Deer", ".Relic", ".Bird"):
        assert_value(
            any(obj.entity_definition_fqon.endswith(expected_suffix) for obj in same_seed.placements),
            True,
        )
    # Gold and stone mines must form contiguous clusters rather than isolated tiles.
    for suffix in (".GoldMine", ".StoneMine"):
        tiles = {
            (int(obj.position[0]), int(obj.position[1]))
            for obj in same_seed.placements
            if obj.entity_definition_fqon.endswith(suffix)
        }
        assert_value(len(tiles) > 0, True)
        for x, y in tiles:
            has_neighbor = any((x + dx, y + dy) in tiles for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1)))
            assert_value(has_neighbor, True)
    with assert_raises(ValueError):
        generate(-1, 96, "标准", 2, "开阔平原")
    with TemporaryDirectory() as directory:
        root = Path(directory)
        modpack = root / "base/converted/de2_base"
        modpack.mkdir(parents=True)
        (modpack / "modpack.toml").touch()
        overlay = root / "overlay"
        random_map.prepare_assets(root / "base", overlay, same_seed)
        output = overlay / "converted" / random_map.PACK_DIR / "scenario.json"
        payload = json.loads(output.read_text(encoding="utf-8"))
        assert_value(payload["scenario_fqon"], random_map.SCENARIO_FQON)
        assert_value(MapDefinition.from_dump(payload["ScenarioDefinition"]["MapDefinition"]), same_seed.map)
        assert_value((overlay / "converted/de2_base").resolve(), modpack.resolve())
        assert_value((root / "base/converted" / random_map.PACK_DIR).exists(), False)

        terrain = Path("data/terrain")
        road = modpack / terrain / "road/graphics"
        road.mkdir(parents=True)
        shallows = terrain / "shallows/graphics"
        (modpack / shallows.parent).mkdir()
        for extension in ("terrain", "texture", "png"):
            (road / f"texture_road.{extension}").touch()
        river_assets = root / "river"
        river = generate(5291, 96, "标准", 2, "河道渡口")
        random_map.prepare_assets(root / "base", river_assets, river)
        ford_graphic = river_assets / "converted/de2_base" / shallows / "texture_shallows.terrain"
        assert_value(ford_graphic.resolve(), (road / "texture_road.terrain").resolve())
        assert_value((modpack / shallows).exists(), False)


def converted_campaign_imports() -> None:
    """Activate a converted campaign with isolated Python module search paths."""
    from ..config import BUILD_SRC_DIR

    scripts = Path(BUILD_SRC_DIR) / "scripts"
    with TemporaryDirectory(prefix="openage-campaign-imports-") as directory:
        root = Path(directory) / "project"
        launcher = root / "scripts/campaign_launcher.py"
        catalog = root / "scripts/tech_tree/catalog.py"
        catalog.parent.mkdir(parents=True)
        shutil.copyfile(scripts / launcher.name, launcher)
        shutil.copyfile(scripts / "tech_tree/catalog.py", catalog)

        conversion = root / "assets/nyan/ww_mvp"
        conversion.mkdir(parents=True)
        (conversion / "modpack.toml").touch()
        (conversion / "original_scene.py").write_text(
            "from pathlib import Path\n"
            "import sys\n"
            "GAMEPLAY_METADATA_VERSION = 1\n"
            "original_scene = None\n"
            "def prepare_gameplay_graphics(*args):\n"
            "    repo = Path(__file__).resolve().parents[3]\n"
            "    assert sys.path.index(str(repo / 'bin')) < sys.path.index(str(repo))\n"
            "    from scripts.tech_tree.catalog import IconExporter\n",
            encoding="utf-8",
        )
        mission = root / "assets/converted/campaigns/demo/mission"
        mission.mkdir(parents=True)
        (mission / "scenario.json").write_text(
            '{"ScenarioDefinition": {"original_scenario": {"gameplay_metadata_version": 1, "players": []}}}',
            encoding="utf-8",
        )
        (mission / "mission_01.nyan").touch()

        activate = (
            "import runpy, sys; runpy.run_path(sys.argv[1])['activate_converted_mission']('demo', 'mission')"
        )
        result = subprocess.run(
            [os.fsdecode(get_executable()), "-I", "-c", activate, str(launcher)],
            cwd=directory,
            capture_output=True,
            text=True,
            check=False,
        )
        if result.returncode:
            raise TestError(result.stderr)
        active = root / "assets/converted/ww_mvp/campaign/william_wallace"
        assert_value((active / "scenario.json").is_file(), True)


def converted_campaign_selectable_definitions() -> None:
    """Resolve DLC lookups and generate selectable fallback units and buildings."""
    import gzip

    from ..config import BUILD_SRC_DIR

    ww_mvp = Path(BUILD_SRC_DIR) / "assets/nyan/ww_mvp"
    sys.path.insert(0, str(ww_mvp))
    try:
        spec = importlib.util.spec_from_file_location(
            "openage_original_scene_test", ww_mvp / "original_scene.py"
        )
        if spec is None or spec.loader is None:
            raise RuntimeError("Cannot load original_scene.py")
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
    finally:
        if sys.path and sys.path[0] == str(ww_mvp):
            sys.path.pop(0)

    with TemporaryDirectory(prefix="openage-selectable-defs-") as directory:
        root = Path(directory)
        original = root / "original"
        drs = original / "resources/_common/drs/graphics"
        drs.mkdir(parents=True)
        for name in ("karam", "thswd", "yurt", "flag", "carch", "arrow", "galley", "tiger", "rhino"):
            (drs / f"{name}.sld").write_bytes(b"SLD")

        catalog = root / "catalog"
        (catalog / "raw/civilizations").mkdir(parents=True)
        graphics = [
            {"id": 0, "file_name": "karam"},
            {"id": 1, "file_name": "thswd"},
            {"id": 2, "file_name": "yurt"},
            {"id": 3, "file_name": "flag"},
            {"id": 4, "file_name": "carch"},
            {"id": 5, "file_name": "arrow"},
            {"id": 6, "file_name": "galley"},
            {"id": 7, "file_name": "tiger"},
            {"id": 8, "file_name": "rhino"},
        ]
        (catalog / "raw/graphics.json.gz").write_bytes(gzip.compress(json.dumps(graphics).encode("utf-8")))

        units = [None] * 1300
        base_unit = {
            "name": "UNIT",
            "class_": 6,
            "type": 70,
            "line_of_sight": 4.0,
            "collision_size_x": 0.2,
            "collision_size_y": 0.2,
            "hit_points": 40,
            "speed": 0.9,
            "standing_graphic": [1, -1],
            "dying_graphic": 1,
            "dead_fish": {"walking_graphic": 1},
            "type_50": {"attack_graphic": 1, "displayed_attack": 9, "reload_time": 2.0},
            "selection_effect": 0,
            "resource_storages": [],
        }
        units[38] = {**base_unit, "class_": 4, "standing_graphic": [-1, -1], "speed": 0.0, "type_50": {}}
        units[65] = {**base_unit, "class_": 9, "standing_graphic": [-1, -1], "type_50": {}}
        units[74] = {**base_unit, "standing_graphic": [-1, -1]}
        units[77] = {**base_unit, "hit_points": 60, "speed": 0.96, "standing_graphic": [1, -1]}
        units[83] = {**base_unit, "class_": 4, "standing_graphic": [-1, -1], "type_50": {}}
        units[96] = {**base_unit, "class_": 11, "standing_graphic": [-1, -1], "type_50": {}}
        units[126] = {**base_unit, "class_": 10, "standing_graphic": [-1, -1], "type_50": {}}
        units[293] = {**base_unit, "class_": 4, "standing_graphic": [-1, -1], "type_50": {}}
        units[594] = {**base_unit, "class_": 58, "standing_graphic": [-1, -1], "type_50": {}}
        units[600] = {
            **base_unit,
            "type": 20,
            "class_": 30,
            "standing_graphic": [-1, -1],
            "selection_effect": 2,
        }
        units[705] = {**base_unit, "class_": 58, "standing_graphic": [-1, -1], "type_50": {}}
        units[713] = {
            **base_unit,
            "type": 80,
            "class_": 3,
            "hit_points": 500,
            "speed": 0.0,
            "line_of_sight": 6.0,
            "collision_size_x": 1.0,
            "collision_size_y": 1.0,
            "standing_graphic": [2, -1],
            "dying_graphic": 2,
            "type_50": {},
        }
        units[1123] = {**base_unit, "hit_points": 30, "standing_graphic": [0, -1]}
        units[1151] = {
            **base_unit,
            "type": 20,
            "class_": 30,
            "standing_graphic": [3, -1],
            "selection_effect": 2,
            "speed": 0.0,
            "type_50": {},
        }
        units[1291] = {
            **base_unit,
            "type": 70,
            "class_": 38,
            "standing_graphic": [-1, -1],
            "selection_effect": 2,
            "speed": 0.0,
            "type_50": {},
        }
        units[315] = {
            **base_unit,
            "name": "ARROW",
            "class_": 11,
            "speed": 7.0,
            "standing_graphic": [5, -1],
            "type_50": {},
        }
        units[24] = {
            **base_unit,
            "name": "CARCH",
            "class_": 0,
            "hit_points": 35,
            "speed": 0.96,
            "standing_graphic": [4, -1],
            "dying_graphic": 4,
            "dead_fish": {"walking_graphic": 4},
            "type_50": {
                "attack_graphic": 4,
                "displayed_attack": 5,
                "reload_time": 2.0,
                "max_range": 5.0,
                "min_range": 0.0,
                "projectile_unit_id": 315,
                "accuracy_percent": 85,
                "accuracy_dispersion": 0.3,
            },
        }
        units[21] = {
            **base_unit,
            "name": "GALLY",
            "class_": 22,
            "hit_points": 120,
            "speed": 1.43,
            "standing_graphic": [6, -1],
            "dying_graphic": 6,
            "dead_fish": {"walking_graphic": 6},
            "type_50": {
                "attack_graphic": 6,
                "displayed_attack": 6,
                "reload_time": 3.0,
                "max_range": 6.0,
                "min_range": 0.0,
                "projectile_unit_id": 315,
                "accuracy_percent": 100,
                "accuracy_dispersion": 0.0,
            },
        }
        units[1137] = {
            **base_unit,
            "name": "TIGER",
            "class_": 10,
            "hit_points": 25,
            "speed": 0.7,
            "standing_graphic": [7, -1],
            "dying_graphic": 7,
            "dead_fish": {"walking_graphic": 7},
            "type_50": {"attack_graphic": 7, "displayed_attack": 3, "reload_time": 2.0},
            "resource_storages": [],
        }
        units[1139] = {
            **base_unit,
            "name": "RHINO",
            "class_": 10,
            "hit_points": 75,
            "speed": 0.8,
            "standing_graphic": [8, -1],
            "dying_graphic": 8,
            "dead_fish": {"walking_graphic": 8},
            "resource_decay": 0.25,
            "resource_storages": [{"type": 0, "amount": 400}],
            "type_50": {},
        }
        (catalog / "raw/civilizations/00-gaia.json.gz").write_bytes(
            gzip.compress(json.dumps({"units": units}).encode("utf-8"))
        )

        de2_base = root / "de2_base"
        karam_dir = de2_base / "data/game_entity/generic/karambit_warrior"
        (karam_dir / "graphics").mkdir(parents=True)
        (karam_dir / "karambit_warrior.nyan").touch()
        (karam_dir / "graphics/idle_karambit_warrior.sprite").touch()

        dest = root / "dest"
        dest.mkdir()
        scene = {
            "units": [{"unit_const": gid} for gid in (21, 24, 77, 713, 1123, 1137, 1139, 1151, 1291)],
            "triggers": [],
        }
        with patch.object(
            module,
            "_sprite",
            side_effect=lambda _o, g, _m: f"./original_entity_graphics/graphic_{g['id']}.sprite",
        ):
            defs = module._definitions(scene, original, dest, catalog, de2_base_dir=de2_base)

        assert_value(
            defs["1123"]["fqon"],
            "de2_base.data.game_entity.generic.karambit_warrior.karambit_warrior.KarambitWarrior",
        )
        assert_value(module._wildlife_kind(units[1137]), "wolf")
        assert_value(module._wildlife_kind(units[1139]), "prey")
        nyan_text = (dest / "original_entities.nyan").read_text(encoding="utf-8")
        assert_value("Unit24(archer.Archer):" in nyan_text, True)
        assert_value("Unit24Projectile(archer_proj.Projectile0):" in nyan_text, True)
        assert_value("ShootProjectile.max_range = 5.0" in nyan_text, True)
        assert_value("ge_type.Archer" in nyan_text, True)
        assert_value("Unit21(galley.Galley):" in nyan_text, True)
        assert_value("ge_type.Warship" in nyan_text, True)
        assert_value("ge_type.AnimalPredator" in nyan_text, True)
        assert_value("ge_type.AnimalPrey" in nyan_text, True)
        assert_value("Unit77(militia.Militia):" in nyan_text, True)
        assert_value("militia.Militia.SelectableSelf" in nyan_text, True)
        assert_value("militia.Militia.SelectableOthers" in nyan_text, True)
        assert_value("Unit713(house.House):" in nyan_text, True)
        assert_value("house.House.Selectable" in nyan_text, True)
        assert_value("AttributeSetting.starting_value = 500.0" in nyan_text, True)
        unit1151_block = nyan_text.split("Unit1151(")[1].split("\nUnit")[0]
        assert_value("Selectable" in unit1151_block, False)
        unit1291_block = nyan_text.split("Unit1291(")[1].split("\nUnit")[0]
        assert_value("Selectable" in unit1291_block, False)


def launch_contracts() -> None:
    """Check argv boundaries, campaign forwarding and sequential failure behavior."""
    from ..config import BUILD_SRC_DIR

    source = Path(BUILD_SRC_DIR) / "scripts" / "launcher.py"
    spec = importlib.util.spec_from_file_location("openage_launcher_test", source)
    if spec is None or spec.loader is None:
        raise RuntimeError("Cannot load desktop launcher")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    try:
        spec.loader.exec_module(module)
        options = module.Options(source_dir="/original game/assets", output_dir="/converted assets")
        options.golden_jobs = 2
        options.golden_timings = True
        test_command = module.build_plan(options, "tests")[0]
        assert_value(test_command[test_command.index("--golden-jobs") + 1], "2")
        assert_value("--golden-timings" in test_command, True)
        converter = module.build_plan(options, "convert")[-1]
        assert_value("--force" in converter and "--no-prompts" in converter, True)
        assert_value(converter[converter.index("--source-dir") + 1], str(Path(options.source_dir).resolve()))
        assert_value(converter[converter.index("--output-dir") + 1], str(Path(options.output_dir).resolve()))
        assert_value(module.GAME_MODES[options.game_mode], "marching")
        standard = module.Options(game_mode=module.STANDARD_GAME, standard_players=3)
        opponents = module.build_ai_config(standard)["players"]
        assert_value([ai["player"] for ai in opponents], [1, 2])
        assert_value([ai["strategy"] for ai in opponents], ["hd_3_6_ai", "hd_3_6_ai"])
        standard.ai = {
            "standard": {
                "players": {
                    "1": {"enabled": False},
                    "2": {"enabled": True, "strategy": "hd_reference", "difficulty": "hard"},
                    "7": {"enabled": True, "strategy": "hd_3_5_ai", "difficulty": "easy"},
                }
            }
        }
        assert_value(
            module.build_ai_config(standard)["players"],
            [{"player": 2, "strategy": "hd_reference", "difficulty": "hard"}],
        )
        overlay = Path("/private generated map/assets")
        command = module.build_plan(standard, "game", Path("ai.json"), overlay)[-1]
        assert_value(command[command.index("--asset-dir") + 1], str(overlay.resolve()))
        assert_value(command[command.index("--scenario-fqon") + 1], module.random_map.SCENARIO_FQON)
        assert_value(command[command.index("--modpacks") + 1], "de2_base")
        save = Path("/checkpoint folder/game.oasave")
        resumed = module.build_plan(standard, "game", checkpoint=(save, 2))[-1]
        assert_value(resumed[resumed.index("--load-save") + 1], str(save))
        assert_value(resumed[resumed.index("--save-player") + 1], "2")
        options.ignore_user_input = True
        campaign = module.build_plan(options, "game")[-1]
        assert_value("--ignore-user-input" in campaign, True)
        assert_value(campaign[campaign.index("--game-args") + 1], "--window-size")
        assert_value(module.build_ai_config(options), None)
        with TemporaryDirectory(prefix="openage-launcher-ai-") as temporary:
            root = Path(temporary)
            pack = root / "assets/converted/campaigns/cam1/mission1/scenario.json"
            pack.parent.mkdir(parents=True)
            mission = root / "AI mission tasks.json"
            mission.write_text('{"tasks":[]}', encoding="utf-8")
            pack.write_text(
                json.dumps(
                    {
                        "ScenarioDefinition": {
                            "MapDefinition": {"width": 120, "height": 80},
                            "VictoryDefinition": {"kind": "original-triggers"},
                            "fog_of_war": True,
                            "share_allied_vision": False,
                            "original_scenario": {
                                "players": [
                                    {"player_id": 0, "runtime_id": 2},
                                    {
                                        "player_id": 2,
                                        "runtime_id": 1,
                                        "civilization": "FRANKISH-CIV",
                                        "food": 250,
                                    },
                                ],
                            },
                            "players": [
                                {
                                    "PlayerDefinition.player_id": player,
                                    "PlayerDefinition.name": name,
                                    "PlayerDefinition.starting_resources": [["resource.Wood", 500]],
                                }
                                for player, name in enumerate(("Human", "English", "Gaia", "Ally"))
                            ],
                            "EntityPlacement": [
                                {
                                    "PlayerId": 1,
                                    "ScenarioObjectId": "guard",
                                    "entity_definition_fqon": "units.Militia",
                                },
                            ],
                        },
                    }
                ),
                encoding="utf-8",
            )
            profile = {
                "enabled": True,
                "strategy": "hd_reference",
                "difficulty": "hard",
                "workers": 42,
                "attacks": False,
                "protected_instances": ["guard"],
                "mission_file": str(mission),
            }
            options.ai["campaign/cam1/mission1"] = {
                "population_limit": 150,
                "players": {
                    "1": profile,
                    "3": {"enabled": True, "strategy": "hd_3_6_ai", "difficulty": "easy"},
                },
            }
            options.campaign_category = "Campaign"
            options.campaign_id = "cam1"
            options.mission_id = "mission1"
            with patch.object(module, "ROOT", root):
                scene = module.load_ai_scene(options)
                assert_value(scene.slots, {0: "Human", 1: "English", 3: "Ally"})
                assert_value(scene.map_size, (120, 80))
                assert_value(
                    (scene.victory, scene.fog, scene.allied_vision), ("original-triggers", True, False)
                )
                assert_value(scene.civilizations, {1: "Frankish"})
                assert_value(scene.starting_resources[1], {"food": 250})
                assert_value(scene.starting_resources[3], {"wood": 500})
                choices = module.game_choices(
                    {
                        "categories": [{"id": "category", "title": "Campaign"}],
                        "campaigns": [
                            {
                                "id": "cam1",
                                "title": "Campaign Name",
                                "category": "category",
                                "missions": [
                                    {"id": "mission1", "title": "First", "status": "converted"},
                                    {"id": "mission2", "title": "Second", "status": "unsupported"},
                                ],
                            }
                        ],
                    }
                )
                assert_value(
                    choices["Campaign Name · First"],
                    {
                        "campaign_category": "Campaign",
                        "campaign_id": "cam1",
                        "mission_id": "mission1",
                    },
                )
                assert_value("Campaign Name · Second" in choices, False)
                config = module.build_ai_config(options)
                assert_value(
                    config,
                    {
                        "population_limit": 150,
                        "players": [
                            {
                                "player": 1,
                                "strategy": "hd_reference",
                                "difficulty": "hard",
                                "workers": 42,
                                "attacks": False,
                                "protected_instances": ["guard"],
                                "mission": {"tasks": []},
                            },
                            {"player": 3, "strategy": "hd_3_6_ai", "difficulty": "easy"},
                        ],
                    },
                )
                config_path = root / "generated AI.json"
                command = module.build_plan(options, "game", config_path)[-1]
                assert_value(command[command.index("--ai-config") + 1], str(config_path))
                assert_value(command.index("--game-args") < command.index("--ai-config"), True)
                settings_path = root / "settings.json"
                settings_path.write_text(json.dumps({"ai": options.ai}), encoding="utf-8")
                assert_value(module.load_options(settings_path).ai, options.ai)
                profile["protected_instances"] = ["missing"]
                with assert_raises(ValueError):
                    module.build_ai_config(options)
                options.mission_id = "mission2"
                assert_value(module.build_ai_config(options), None)
            options.campaign_category = module.BUILTIN_CATEGORY
            options.campaign_id = options.mission_id = ""
            command = module.build_plan(options, "game", config_path)[-1]
            assert_value(command[command.index("--ai-config") + 1], str(config_path))
            assert_value(command.index("--game-args") < command.index("--ai-config"), True)
        from ..__main__ import main as cli_main

        with patch("openage.main.main.main", return_value=0) as launch_game:
            assert_value(
                cli_main(["main", "--scenario", "--window-size", "1280", "720", "--ignore-user-input"]), 0
            )
            assert_value(launch_game.call_args.args[0].window_size, [1280, 720])
            assert_value(launch_game.call_args.args[0].scenario, True)
            assert_value(launch_game.call_args.args[0].ignore_user_input, True)
        options.headless = True
        with assert_raises(ValueError):
            module.build_plan(options, "game")
        options.suite = module.TEST_SUITES[0]
        combined = module.build_plan(options, "tests")
        assert_value("--run-all-tests" in combined[0], True)
        assert_value(combined[-1][-1], "--regression")
        options.suite = module.TEST_SUITES[6]
        options.verbose = True
        demo = module.build_plan(options, "tests")[-1]
        assert_value("--verbose" in demo[demo.index("--demo") + 1 :], False)
        campaign_spec = importlib.util.spec_from_file_location(
            "openage_campaign_test", source.parent / "campaign_launcher.py"
        )
        if campaign_spec is None or campaign_spec.loader is None:
            raise RuntimeError("Cannot load campaign launcher")
        campaign_module = importlib.util.module_from_spec(campaign_spec)
        campaign_spec.loader.exec_module(campaign_module)
        original_root = Path("/original game/AgeOfEmpires2Data")
        common = original_root / "resources" / "_common"
        with (
            patch.object(
                campaign_module,
                "locate_original",
                return_value=(
                    None,
                    common / "terrain/textures/2x",
                    common / "particles",
                ),
            ),
            patch.object(Path, "is_file", return_value=True),
            patch.object(Path, "is_dir", return_value=True),
            patch.object(campaign_module, "prepare_campaign") as install,
            patch.object(campaign_module.subprocess, "call", return_value=0),
        ):
            campaign_module.run_mode("marching")
            install_args = install.call_args.args[0]
            install_root = install_args[install_args.index("--original-scenario") + 2]
            assert_value(install_root, original_root)
        with TemporaryDirectory(prefix="openage-campaign-cache-") as temporary:
            project = Path(temporary)
            templates = project / "assets/nyan/ww_mvp"
            templates.mkdir(parents=True)
            template = templates / "install.sh"
            template.write_text("initial installer", encoding="utf-8")
            utility = project / "openage/util/export_cache.py"
            utility.parent.mkdir(parents=True)
            utility.write_text("cache version", encoding="utf-8")
            icon_exporter = project / "scripts/tech_tree/catalog.py"
            icon_exporter.parent.mkdir(parents=True)
            icon_exporter.write_text("icon exporter version", encoding="utf-8")
            scenario_output = project / "assets/converted/ww_mvp/scenario.json"

            def install_campaign(*_args, **_kwargs):
                scenario_output.parent.mkdir(parents=True, exist_ok=True)
                scenario_output.write_text("prepared campaign", encoding="utf-8")

            with (
                patch.object(campaign_module, "ROOT", project),
                patch.object(campaign_module, "INSTALLER", template),
                patch.object(campaign_module.subprocess, "run", side_effect=install_campaign) as prepare,
            ):
                campaign_module.prepare_campaign(["--marching"])
                campaign_module.prepare_campaign(["--marching"])
                assert_value(prepare.call_count, 1)
                os.utime(template, ns=(0, 0))
                with patch.object(
                    campaign_module, "file_digest", wraps=campaign_module.file_digest
                ) as digest:
                    campaign_module.prepare_campaign(["--marching"])
                    calls = digest.call_count
                    assert_value(calls > 0, True)
                    campaign_module.prepare_campaign(["--marching"])
                    assert_value(digest.call_count, calls)
                assert_value(prepare.call_count, 1)
                template.write_text("updated installer version", encoding="utf-8")
                campaign_module.prepare_campaign(["--marching"])
                assert_value(prepare.call_count, 2)
                scenario_output.write_text("damaged", encoding="utf-8")
                campaign_module.prepare_campaign(["--marching"])
                assert_value(prepare.call_count, 3)
                campaign_module.prepare_campaign(["--feeding"])
                assert_value(prepare.call_count, 4)
        process = SimpleNamespace(
            stdout=io.BytesIO(b"first command failed\n"),
            stdin=io.BytesIO(),
            wait=lambda: 7,
            poll=lambda: 7,
        )
        output = []
        with patch.object(module.subprocess, "Popen", return_value=process) as spawn:
            result = module.run_plan(
                [["first"], ["never-run"]], output.append, threading.Event(), lambda _: None
            )
            assert_value(result, 7)
            assert_value(spawn.call_count, 1)
            assert_value("first command failed\n" in output, True)
    finally:
        sys.modules.pop(spec.name, None)


def parallel_golden_contracts() -> None:
    """Parallel cases preserve comparison order and terminate siblings on the first mismatch."""
    import json

    from . import snapshot, wallace_golden
    from .testing import TestError

    with TemporaryDirectory(prefix="openage-golden-contract-") as temporary:
        root = Path(temporary)
        cases = [root / "a.json", root / "b.json"]
        for case in cases:
            case.write_text(json.dumps({"mission": 1, "total_ticks": 5}), encoding="utf-8")
            case.with_suffix(".golden").write_text(case.stem + "\n", encoding="utf-8")
        processes = []
        mismatch = False
        require_refill = False

        class Worker:
            def __init__(self, command, stdout, stderr):
                self.done = False
                self.terminated = False
                self.position = len(processes)
                case = Path(command[-3])
                result = {
                    "snapshot": "wrong\n" if mismatch else case.stem + "\n",
                    "stages": {},
                    "wall_seconds": 0.0,
                }
                Path(command[-1]).write_text(json.dumps(result), encoding="utf-8")
                processes.append(self)

            def poll(self):
                if require_refill and self.position == 0 and len(processes) < 3:
                    return None
                if mismatch and self.position == 1 and not self.done:
                    return None
                self.done = True
                return 0

            def wait(self, timeout=None):
                if require_refill and self.position == 0 and len(processes) < 3:
                    raise TestError("An idle worker slot was not refilled behind the slow first case")
                self.done = True
                return 0

            def terminate(self):
                self.terminated = True
                self.done = True

            def kill(self):
                raise AssertionError("A terminated worker must be reaped without another kill")

        with (
            patch.object(wallace_golden, "_freeze_campaign"),
            patch.object(wallace_golden.subprocess, "Popen", Worker),
            patch.object(snapshot, "UPDATE_GOLDEN", False),
        ):
            for jobs in (1, 2):
                work = root / f"jobs-{jobs}"
                work.mkdir()
                wallace_golden._run_cases(cases, jobs, False, work)
            processes.clear()
            mismatch = True
            work = root / "mismatch"
            work.mkdir()
            try:
                wallace_golden._run_cases(cases, 2, False, work)
            except snapshot.SnapshotMismatchError as error:
                assert_value(str(error).startswith("a: line 1, Tick 5"), True)
                assert_value("Expected:" in str(error) and "Actual:" in str(error), True)
            else:
                raise TestError("Expected the first golden mismatch to stop the batch")
            assert_value(len(processes), 2)
            assert_value(processes[1].terminated, True)
            mismatch = False
            require_refill = True
            processes.clear()
            third = root / "c.json"
            third.write_text(json.dumps({"mission": 1, "total_ticks": 5}), encoding="utf-8")
            third.with_suffix(".golden").write_text("c\n", encoding="utf-8")
            work = root / "refill"
            work.mkdir()
            wallace_golden._run_cases([*cases, third], 2, False, work)
            assert_value(len(processes), 3)

        source = root / "source"
        scene = source / "ww_mvp/campaign/william_wallace/scenario.json"
        scene.parent.mkdir(parents=True)
        scene.write_text(
            json.dumps(
                {
                    "ScenarioDefinition": {
                        "source_file": "1_Wallace_1.aoe2scenario",
                        "original_scenario": {"mission": 1},
                    }
                }
            ),
            encoding="utf-8",
        )
        definition = source / "unit.nyan"
        definition.write_bytes(b"original")
        (source / "unused.png").write_bytes(b"media is not needed by the headless loader")

        class Assets:
            def __getitem__(self, _key):
                return self

            def resolve_native_path(self):
                return str(source)

        with patch("openage.assets.get_asset_path", return_value=Assets()):
            frozen = root / "frozen"
            wallace_golden._freeze_campaign(frozen, 1)
            definition.write_bytes(b"changed by converter")
            assert_value((frozen / "converted/unit.nyan").read_bytes(), b"original")
            assert_value((frozen / "converted/unused.png").exists(), False)
            with assert_raises(TestError):
                wallace_golden._freeze_campaign(root / "wrong-mission", 2)
