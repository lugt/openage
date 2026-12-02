# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Seeded map generation for the launcher's Standard Game."""

from itertools import permutations
from math import sin, tau
from pathlib import Path
from random import Random

from .ir import (
    EntityPlacement,
    MapDefinition,
    PlayerDefinition,
    ScenarioDefinition,
    TriggerCondition,
    TriggerDefinition,
    TriggerEffect,
    VictoryDefinition,
)
from .writer import write_mission_pack

TEMPLATES = {"开阔平原": "plains", "林间空地": "forest", "河道渡口": "river"}
SIZES = (96, 128, 160, 200, 240)
ABUNDANCE = {"稀少": 1, "标准": 2, "丰富": 3}
PLAYER_COUNTS = tuple(range(2, 9))
MAX_SEED = 2**31 - 1
STARTING_RESOURCES = {"food": 200, "wood": 200, "gold": 0, "stone": 0}
PACK_DIR = "openage_standard_game"
SCENARIO_FQON = f"{PACK_DIR}.mission_01.Mission"
GRASS = "de2_base.data.terrain.grass.grass.Grass"
WATER = "de2_base.data.terrain.water.water.Water"
SHALLOWS = "de2_base.data.terrain.shallows.shallows.Shallows"
ENTITY = "de2_base.data.game_entity.generic"

Tile = tuple[int, int]


def validate_settings(seed: int, size: int, abundance: str, players: int, template: str) -> None:
    """Reject settings outside the supported map generator ranges."""
    if not 0 <= seed <= MAX_SEED:
        raise ValueError(f"地图种子必须在 0-{MAX_SEED} 之间。")
    if size not in SIZES or abundance not in ABUNDANCE or players not in PLAYER_COUNTS:
        raise ValueError("请选择有效的地图尺寸、资源量和玩家数。")
    if template not in TEMPLATES:
        raise ValueError("请选择地图模板。")


def generate_map(seed: int, size: int, abundance: str, players: int, template: str) -> ScenarioDefinition:
    """Build terrain first, then place equal home resources and seeded neutral deposits."""
    validate_settings(seed, size, abundance, players, template)
    rng = Random(seed)
    density = ABUNDANCE[abundance]
    style = TEMPLATES[template]
    anchors = [(1, 0), (1, 1), (0, 1), (-1, 1), (-1, 0), (-1, -1), (0, -1), (1, -1)]
    phase = rng.randrange(len(anchors))
    radius = size * 5 // 16
    starts = [
        (size // 2 + radius * dx + rng.randint(-2, 2), size // 2 + radius * dy + rng.randint(-2, 2))
        for dx, dy in (anchors[(phase + i * len(anchors) // players) % len(anchors)] for i in range(players))
    ]

    terrain = [GRASS] * (size * size)
    if style == "river":
        # Protect both starting areas and the approaches to two crossings.
        # Placing the wider stretches independently leaves room for docks.
        river_x = size // 2 + rng.randint(-4, 4)
        crossings = (size // 2 - 9 + rng.randint(-2, 2), size // 2 + 9 + rng.randint(-2, 2))
        turn = rng.randrange(64)
        for y in range(size):
            center = river_x + round(4 * sin((turn + y) * tau / 64))
            ford = any(abs(y - crossing) <= 4 for crossing in crossings)
            for x in range(center - 4, center + 5):
                if all(max(abs(x - sx), abs(y - sy)) > 12 for sx, sy in starts):
                    terrain[y * size + x] = SHALLOWS if ford else WATER

    placements: list[EntityPlacement] = []
    occupied: set[Tile] = set()

    def place(kind: str, name: str, owner: int, tile: Tile, object_id: str = "") -> None:
        x, y = tile
        if tile in occupied:
            raise ValueError(f"Overlapping starting placement at {tile}")
        occupied.add(tile)
        placements.append(
            EntityPlacement(
                object_id or f"object_{len(placements)}",
                f"{ENTITY}.{kind}.{kind}.{name}",
                owner,
                (x + 0.5, y + 0.5),
            )
        )

    def is_grass(tile: Tile) -> bool:
        x, y = tile
        return 1 <= x < size - 1 and 1 <= y < size - 1 and terrain[y * size + x] == GRASS

    for pid, (sx, sy) in enumerate(starts):
        place("town_center", "TownCenter", pid, (sx, sy), f"town_center_{pid}")
        occupied.update((sx + x, sy + y) for y in range(-3, 4) for x in range(-3, 4))
        for dx in (-1, 0, 1):
            place("villager", "Villager", pid, (sx + dx, sy + 4))
        place("scout_cavalry", "ScoutCavalry", pid, (sx + 2, sy + 5))

        # Keep the resource groups on different sides of the starting base.
        turns = [(1, 0), (0, 1), (-1, 0), (0, -1)]
        rng.shuffle(turns)
        for (kind, name, count), (dx, dy) in zip(
            (
                ("oak_tree", "OakTree", 9 + 3 * density),
                ("berry_bush", "BerryBush", 3 + density),
                ("gold_mine", "GoldMine", 2 + density),
                ("stone_mine", "StoneMine", 1 + density),
            ),
            turns,
            strict=True,
        ):
            tiles = [
                (sx + depth * dx - offset * dy, sy + depth * dy + offset * dx)
                for depth in range(7, 13)
                for offset in range(-3, 4)
                if (depth + offset) % 2 == 0
            ]
            rng.shuffle(tiles)
            for tile in tiles[:count]:
                place(kind, name, players, tile)
        for dx, dy in ((-5, -3), (-5, -4), (-4, -5), (-3, -5)):
            place("sheep", "Sheep", players, (sx + dx, sy + dy))

    def away_from_starts(tile: Tile) -> bool:
        x, y = tile
        return all(max(abs(x - sx), abs(y - sy)) > 13 for sx, sy in starts)

    # Size controls the number of patches. The template controls the size
    # of each forest, while the abundance setting affects all deposits.
    for _ in range(size * size // 410):
        x, y = rng.randrange(3, size - 3), rng.randrange(3, size - 3)
        spread = 4 if style == "forest" else 2
        for dy in range(-spread, spread + 1):
            for dx in range(-spread, spread + 1):
                tile = x + dx, y + dy
                if (
                    rng.randrange(5) < density
                    and abs(dx) + abs(dy) <= spread + 1
                    and is_grass(tile)
                    and away_from_starts(tile)
                    and tile not in occupied
                ):
                    place("oak_tree", "OakTree", players, tile)

    for kind, name in (("gold_mine", "GoldMine"), ("stone_mine", "StoneMine"), ("berry_bush", "BerryBush")):
        for _ in range(density * size // 8):
            tile = rng.randrange(2, size - 2), rng.randrange(2, size - 2)
            if is_grass(tile) and away_from_starts(tile) and tile not in occupied:
                place(kind, name, players, tile)
    if style == "river":
        for y in range(3, size - 3, 3):
            for x in range(1, size - 1):
                if terrain[y * size + x] == WATER and rng.randrange(24) < density:
                    place("shore_fish", "Shorefish", players, (x, y))

    starting_bank = tuple(
        (f"de2_base.data.util.resource.types.{name.title()}", amount)
        for name, amount in STARTING_RESOURCES.items()
    )
    return ScenarioDefinition(
        id="standard_game",
        source="standard-game",
        source_file="",
        map=MapDefinition(size, size, terrain, [0] * (size * size)),
        players=[PlayerDefinition(i, f"Player {i + 1}", starting_bank) for i in range(players)]
        + [PlayerDefinition(players, "Gaia")],
        placements=placements,
        areas=[],
        triggers=[
            TriggerDefinition(
                "standard_game.defeat",
                True,
                False,
                0,
                (TriggerCondition("EntityDestroyed", target_scenario_object_id="town_center_0"),),
                (TriggerEffect("DeclareDefeat"),),
            ),
        ],
        victory=VictoryDefinition("defeat-enemy", tuple(f"town_center_{i}" for i in range(1, players))),
        diplomacy=tuple(
            (a, b, "neutral" if players in (a, b) else "enemy")
            for a, b in permutations(range(players + 1), 2)
        ),
        fog_of_war=True,
    )


def link_assets(source: Path, target: Path, *, excluded: tuple[str, ...]) -> None:
    """Link the immediate children of an asset directory into the session."""
    target.mkdir(parents=True, exist_ok=True)
    for path in source.iterdir():
        if path.name not in excluded:
            (target / path.name).symlink_to(path.resolve(), target_is_directory=path.is_dir())


def prepare_assets(base: Path, dest: Path, scenario: ScenarioDefinition) -> None:
    """Mount the selected assets alongside a private Mission Pack for this match."""
    converted = base / "converted"
    base_pack = converted / "de2_base"
    if not (base_pack / "modpack.toml").is_file():
        raise ValueError(f"标准游戏需要已转换的 de2_base 资源。当前资源路径为 {base}。")
    dest.mkdir()
    link_assets(base, dest, excluded=("converted",))

    terrain = base_pack / "data/terrain"
    road = terrain / "road/graphics"
    shallows = terrain / "shallows/graphics"
    road_files = tuple(road / f"texture_road.{ext}" for ext in ("terrain", "texture", "png"))
    use_road_graphic = (
        SHALLOWS in scenario.map.terrain_ids
        and not (shallows / "texture_shallows.terrain").is_file()
        and all(path.is_file() for path in road_files)
    )
    target_converted = dest / "converted"
    if use_road_graphic:
        # Keep the shallows definition and path costs. Only the media path
        # needs a fallback when the conversion omitted the ford graphic.
        source, target = converted, target_converted
        for component in ("de2_base", "data", "terrain", "shallows", "graphics"):
            skipped = (PACK_DIR, component) if source == converted else (component,)
            link_assets(source, target, excluded=skipped)
            source /= component
            target /= component
        if source.is_dir():
            link_assets(source, target, excluded=("texture_road.texture", "texture_road.png"))
        else:
            target.mkdir()
        for path in road_files:
            name = "texture_shallows.terrain" if path.suffix == ".terrain" else path.name
            (target / name).symlink_to(path.resolve())
    else:
        link_assets(converted, target_converted, excluded=(PACK_DIR,))
    write_mission_pack(
        scenario,
        target_converted / PACK_DIR,
        metadata={
            "scenario_kind": "Standard Game",
            "scenario_fqon": SCENARIO_FQON,
            "player_setup_fqon": "",
            "source_status": "GENERATED",
            "source_blocker": "",
            "is_imported_original": False,
        },
    )
