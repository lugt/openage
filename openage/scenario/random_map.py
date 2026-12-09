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

    def away_from_starts(tile: Tile) -> bool:
        x, y = tile
        return all(max(abs(x - sx), abs(y - sy)) > 13 for sx, sy in starts)

    def grow_cluster(anchor: Tile, count: int, *, require_away: bool = False) -> list[Tile]:
        """Grow a compact 4-connected cluster of free grass tiles from anchor."""
        if not is_grass(anchor) or anchor in occupied or (require_away and not away_from_starts(anchor)):
            return []
        cluster: list[Tile] = [anchor]
        chosen: set[Tile] = {anchor}
        ax, ay = anchor
        while len(cluster) < count:
            candidates: list[Tile] = []
            for cx, cy in cluster:
                for nx, ny in ((cx + 1, cy), (cx - 1, cy), (cx, cy + 1), (cx, cy - 1)):
                    cand = (nx, ny)
                    if (
                        cand not in chosen
                        and cand not in occupied
                        and is_grass(cand)
                        and (not require_away or away_from_starts(cand))
                    ):
                        candidates.append(cand)
            if not candidates:
                break
            # Prefer tiles close to the anchor so piles stay compact rather than stringy.
            min_dist = min((x - ax) ** 2 + (y - ay) ** 2 for x, y in candidates)
            near = [c for c in candidates if (c[0] - ax) ** 2 + (c[1] - ay) ** 2 <= min_dist + 1]
            nxt = rng.choice(near)
            cluster.append(nxt)
            chosen.add(nxt)
        return cluster

    for pid, (sx, sy) in enumerate(starts):
        place("town_center", "TownCenter", pid, (sx, sy), f"town_center_{pid}")
        occupied.update((sx + x, sy + y) for y in range(-3, 4) for x in range(-3, 4))
        for dx in (-1, 0, 1):
            place("villager", "Villager", pid, (sx + dx, sy + 4))
        place("scout_cavalry", "ScoutCavalry", pid, (sx + 2, sy + 5))

        # Place starting sheep first so resource clusters never overlap them.
        for dx, dy in ((-5, -3), (-5, -4), (-4, -5), (-3, -5)):
            place("sheep", "Sheep", players, (sx + dx, sy + dy))

        # Keep each starting resource group as a compact cluster on its own side of the base.
        turns = [(1, 0), (0, 1), (-1, 0), (0, -1)]
        rng.shuffle(turns)
        for (kind, name, count, depth), (dx, dy) in zip(
            (
                ("oak_tree", "OakTree", 9 + 3 * density, 10),
                ("berry_bush", "BerryBush", 4 + density, 8),
                ("gold_mine", "GoldMine", 4 + density, 9),
                ("stone_mine", "StoneMine", 3 + density, 9),
            ),
            turns,
            strict=True,
        ):
            offset = rng.randint(-1, 1)
            anchor = (sx + depth * dx - offset * dy, sy + depth * dy + offset * dx)
            cluster = grow_cluster(anchor, count)
            for tile in cluster:
                place(kind, name, players, tile)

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

    def has_free_margin(tile: Tile) -> bool:
        x, y = tile
        return all((x + dx, y + dy) not in occupied for dy in (-1, 0, 1) for dx in (-1, 0, 1))

    for kind, name, cluster_size, divisor in (
        ("gold_mine", "GoldMine", 4, 32),
        ("stone_mine", "StoneMine", 4, 36),
        ("berry_bush", "BerryBush", 5, 40),
    ):
        piles = max(2, density * size // divisor)
        for _ in range(piles):
            for _attempt in range(24):
                anchor = rng.randrange(3, size - 3), rng.randrange(3, size - 3)
                if not has_free_margin(anchor):
                    continue
                cluster = grow_cluster(anchor, cluster_size, require_away=True)
                if len(cluster) == cluster_size:
                    for tile in cluster:
                        place(kind, name, players, tile)
                    break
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
