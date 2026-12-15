# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Seeded RMS-style map generation for the launcher's Standard Game."""

from collections import deque
from itertools import permutations
from math import cos, hypot, sin, tau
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
ROAD = "de2_base.data.terrain.road.road.Road"
WATER = "de2_base.data.terrain.water.water.Water"
SHALLOWS = "de2_base.data.terrain.shallows.shallows.Shallows"
LAND_TERRAINS = frozenset({GRASS, ROAD})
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
    """Generate a seeded standard-game map."""
    return generate_builtin_map(seed, size, abundance, players, template)


def generate_builtin_map(
    seed: int,
    size: int,
    abundance: str,
    players: int,
    template: str,
) -> ScenarioDefinition:
    """Generate a seeded standard-game map using the built-in template."""
    validate_settings(seed, size, abundance, players, template)
    rng = Random(seed)
    density = ABUNDANCE[abundance]
    style = TEMPLATES[template]

    # 1. <LAND_GENERATION>: distribute player bases around a ring with angular jitter.
    phase = rng.uniform(0.0, tau)
    base_radius = size * 0.31
    margin = 16
    starts: list[Tile] = []
    for i in range(players):
        angle = phase + i * tau / players + rng.uniform(-0.14, 0.14)
        rad = base_radius + rng.uniform(-2.0, 2.0)
        sx = max(margin, min(size - margin - 1, round(size / 2 + rad * cos(angle))))
        sy = max(margin, min(size - margin - 1, round(size / 2 + rad * sin(angle))))
        starts.append((sx, sy))

    terrain = [GRASS] * (size * size)
    elevation = [0] * (size * size)

    if style == "river":
        # Carve a meandering river with two ford crossings while keeping starting areas dry.
        river_x = size // 2 + rng.randint(-4, 4)
        crossings = (size // 2 - 9 + rng.randint(-2, 2), size // 2 + 9 + rng.randint(-2, 2))
        turn = rng.randrange(64)
        for y in range(size):
            center = river_x + round(4 * sin((turn + y) * tau / 64))
            ford = any(abs(y - crossing) <= 4 for crossing in crossings)
            for x in range(center - 4, center + 5):
                if 0 <= x < size and all(max(abs(x - sx), abs(y - sy)) > 13 for sx, sy in starts):
                    terrain[y * size + x] = SHALLOWS if ford else WATER
            if ford:
                for side in (center - 6, center - 5, center + 5, center + 6):
                    if 1 <= side < size - 1 and terrain[y * size + side] == GRASS:
                        if all(max(abs(side - sx), abs(y - sy)) > 13 for sx, sy in starts):
                            terrain[y * size + side] = ROAD

    def in_bounds(tile: Tile) -> bool:
        x, y = tile
        return 1 <= x < size - 1 and 1 <= y < size - 1

    def is_land(tile: Tile) -> bool:
        x, y = tile
        return in_bounds(tile) and terrain[y * size + x] in LAND_TERRAINS

    def is_grass(tile: Tile) -> bool:
        x, y = tile
        return in_bounds(tile) and terrain[y * size + x] == GRASS

    def away_from_starts(tile: Tile, min_chebyshev: int = 14) -> bool:
        x, y = tile
        return all(max(abs(x - sx), abs(y - sy)) > min_chebyshev for sx, sy in starts)

    def near_water(tile: Tile, pad: int = 2) -> bool:
        x, y = tile
        for dy in range(-pad, pad + 1):
            ny = y + dy
            if not 0 <= ny < size:
                continue
            row = ny * size
            for dx in range(-pad, pad + 1):
                nx = x + dx
                if 0 <= nx < size and terrain[row + nx] in (WATER, SHALLOWS):
                    return True
        return False

    # 2. <ELEVATION_GENERATION>: smooth 2-tier hills outside starting flats and water.
    hill_count = max(3, size * size // 1100)
    for _ in range(hill_count):
        hx, hy = rng.randrange(8, size - 8), rng.randrange(8, size - 8)
        if not away_from_starts((hx, hy), 16) or near_water((hx, hy), 4):
            continue
        r1 = rng.randint(4, 7)
        r2 = max(2, r1 - 3)
        for dy in range(-r1, r1 + 1):
            for dx in range(-r1, r1 + 1):
                tile = (hx + dx, hy + dy)
                if not in_bounds(tile) or not away_from_starts(tile, 13) or near_water(tile, 2):
                    continue
                dist = hypot(dx, dy)
                idx = tile[1] * size + tile[0]
                if dist <= r2:
                    elevation[idx] = max(elevation[idx], 2)
                elif dist <= r1:
                    elevation[idx] = max(elevation[idx], 1)

    placements: list[EntityPlacement] = []
    occupied: set[Tile] = set()
    # Keep track of group centers so player resources respect min_distance_group_placement.
    group_centers: list[Tile] = []

    def place(kind: str, name: str, owner: int, tile: Tile, object_id: str = "") -> None:
        x, y = tile
        if tile in occupied:
            raise ValueError(f"Overlapping placement at {tile}")
        occupied.add(tile)
        placements.append(
            EntityPlacement(
                object_id or f"object_{len(placements)}",
                f"{ENTITY}.{kind}.{kind}.{name}",
                owner,
                (x + 0.5, y + 0.5),
            )
        )

    def grow_cluster(
        anchor: Tile,
        count: int,
        *,
        require_away: bool = False,
        min_start_dist: int = 14,
        forbidden: set[Tile] | None = None,
        compactness: int = 1,
    ) -> list[Tile]:
        """Grow a compact 4-connected cluster of free grass tiles from anchor."""
        if (
            not is_grass(anchor)
            or anchor in occupied
            or (forbidden and anchor in forbidden)
            or (require_away and not away_from_starts(anchor, min_start_dist))
        ):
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
                        and (not forbidden or cand not in forbidden)
                        and is_grass(cand)
                        and (not require_away or away_from_starts(cand, min_start_dist))
                    ):
                        candidates.append(cand)
            if not candidates:
                break
            min_dist = min((x - ax) ** 2 + (y - ay) ** 2 for x, y in candidates)
            near = [c for c in candidates if (c[0] - ax) ** 2 + (c[1] - ay) ** 2 <= min_dist + compactness]
            nxt = rng.choice(near)
            cluster.append(nxt)
            chosen.add(nxt)
        return cluster

    def has_free_margin(tile: Tile, pad: int = 1) -> bool:
        x, y = tile
        return all((x + dx, y + dy) not in occupied for dy in range(-pad, pad + 1) for dx in range(-pad, pad + 1))

    # 3. <OBJECTS_GENERATION> (Player Cores + Distance Rings, AoE2 Arabia-style).
    # First reserve every player's starting core so later rings never collide with another base.
    for pid, (sx, sy) in enumerate(starts):
        place("town_center", "TownCenter", pid, (sx, sy), f"town_center_{pid}")
        occupied.update((sx + x, sy + y) for y in range(-3, 4) for x in range(-3, 4))
        for dx in (-1, 0, 1):
            place("villager", "Villager", pid, (sx + dx, sy + 4))
        place("scout_cavalry", "ScoutCavalry", pid, (sx + 2, sy + 5))

    def place_ring_group(
        sx: int,
        sy: int,
        kind: str,
        name: str,
        count: int,
        min_r: float,
        max_r: float,
        *,
        min_sep: float = 5.0,
        margin_pad: int = 1,
        compactness: int = 1,
        attempts: int = 64,
    ) -> bool:
        """Place a clustered group in an annular ring around (sx, sy) with group separation."""
        for relax in (0, 1, 2):
            sep = max(2.0, min_sep - relax * 1.5)
            pad = max(0, margin_pad - relax)
            r_lo = max(5.0, min_r - relax * 1.0)
            r_hi = max_r + relax * 2.5
            for _ in range(attempts):
                angle = rng.uniform(0.0, tau)
                dist = rng.uniform(r_lo, r_hi)
                ax = round(sx + dist * cos(angle))
                ay = round(sy + dist * sin(angle))
                anchor = (ax, ay)
                if not is_grass(anchor) or anchor in occupied:
                    continue
                if any(hypot(ax - gx, ay - gy) < sep for gx, gy in group_centers):
                    continue
                if pad > 0 and not has_free_margin(anchor, pad):
                    continue
                cluster = grow_cluster(anchor, count, compactness=compactness)
                if len(cluster) == count:
                    for tile in cluster:
                        place(kind, name, players, tile)
                    group_centers.append(anchor)
                    return True
        return False

    for sx, sy in starts:
        # Straggler trees right next to the Town Center (distance 4-5).
        stragglers = [
            (sx + dx, sy + dy)
            for dy in range(-5, 6)
            for dx in range(-5, 6)
            if 4.0 <= hypot(dx, dy) <= 5.2 and is_grass((sx + dx, sy + dy)) and (sx + dx, sy + dy) not in occupied
        ]
        rng.shuffle(stragglers)
        placed_stragglers: list[Tile] = []
        for tile in stragglers:
            if all(hypot(tile[0] - px, tile[1] - py) >= 2.5 for px, py in placed_stragglers):
                place("oak_tree", "OakTree", players, tile)
                placed_stragglers.append(tile)
                if len(placed_stragglers) == 3:
                    break

        # Near sheep (4) within immediate scouting distance, plus 2x2 far sheep.
        place_ring_group(sx, sy, "sheep", "Sheep", 4, 6.0, 8.5, min_sep=4.0, margin_pad=0)
        place_ring_group(sx, sy, "sheep", "Sheep", 2, 12.0, 17.5, min_sep=5.0, margin_pad=0)
        place_ring_group(sx, sy, "sheep", "Sheep", 2, 13.0, 19.0, min_sep=5.0, margin_pad=0)

        # Berry patch (5/6/7 bushes).
        place_ring_group(sx, sy, "berry_bush", "BerryBush", 4 + density, 8.0, 11.5, min_sep=5.5)

        # Two boars on distinct sides and one herd of deer.
        place_ring_group(sx, sy, "boar", "Boar", 1, 11.5, 16.0, min_sep=6.0, margin_pad=0)
        place_ring_group(sx, sy, "boar", "Boar", 1, 12.0, 17.0, min_sep=7.0, margin_pad=0)
        place_ring_group(sx, sy, "deer", "Deer", 3 + (1 if density >= 2 else 0), 13.0, 18.5, min_sep=5.5, margin_pad=0)

        # Main gold (6/7/8) + secondary gold (3/4/5).
        place_ring_group(sx, sy, "gold_mine", "GoldMine", 5 + density, 9.5, 13.5, min_sep=6.0)
        place_ring_group(sx, sy, "gold_mine", "GoldMine", 2 + density, 14.5, 20.0, min_sep=6.0)

        # Main stone (4/5/6) + secondary stone (3/4/5).
        place_ring_group(sx, sy, "stone_mine", "StoneMine", 3 + density, 10.5, 15.0, min_sep=6.0)
        place_ring_group(sx, sy, "stone_mine", "StoneMine", 2 + density, 15.5, 21.5, min_sep=6.0)

        # Safe home woodline on an open side of the base.
        place_ring_group(
            sx,
            sy,
            "oak_tree",
            "OakTree",
            12 + 4 * density,
            10.5,
            15.0,
            min_sep=6.0,
            margin_pad=1,
            compactness=3,
        )

    # 4. <TERRAIN_GENERATION>: dense organic woodlines with guaranteed 3-tile corridors between patches.
    forest_buffer: set[Tile] = set()
    for tx, ty in list(occupied):
        for dy in range(-2, 3):
            for dx in range(-2, 3):
                forest_buffer.add((tx + dx, ty + dy))

    if style == "forest":
        forest_patches = max(8, size * size // 420)
        patch_lo, patch_hi = 28 + 6 * density, 48 + 8 * density
    else:
        forest_patches = max(6, size * size // 560)
        patch_lo, patch_hi = 16 + 4 * density, 28 + 6 * density

    for _ in range(forest_patches):
        for _attempt in range(20):
            anchor = rng.randrange(4, size - 4), rng.randrange(4, size - 4)
            if anchor in forest_buffer or not is_grass(anchor) or not away_from_starts(anchor, 15):
                continue
            target_size = rng.randint(patch_lo, patch_hi)
            # Grow a dense organic woodline via randomized frontier expansion.
            woodline: list[Tile] = [anchor]
            wood_set: set[Tile] = {anchor}
            frontier: deque[Tile] = deque([anchor])
            while len(woodline) < target_size and frontier:
                cx, cy = frontier.popleft()
                neighbors = [(cx + 1, cy), (cx - 1, cy), (cx, cy + 1), (cx, cy - 1)]
                rng.shuffle(neighbors)
                for cand in neighbors:
                    if len(woodline) >= target_size:
                        break
                    if (
                        cand not in wood_set
                        and cand not in occupied
                        and cand not in forest_buffer
                        and is_grass(cand)
                        and away_from_starts(cand, 14)
                    ):
                        woodline.append(cand)
                        wood_set.add(cand)
                        frontier.append(cand)
            if len(woodline) >= 10:
                for tile in woodline:
                    place("oak_tree", "OakTree", players, tile)
                    # Reserve a 3-tile passable gap around every woodline.
                    for dy in range(-3, 4):
                        for dx in range(-3, 4):
                            forest_buffer.add((tile[0] + dx, tile[1] + dy))
                break

    # 5. Neutral deposits: relics, gold/stone piles, berry patches, ambient birds, and river fish.
    relic_spots: list[Tile] = []
    min_relic_sep = max(14.0, size / 5.5)
    for _ in range(5):
        for _attempt in range(60):
            tile = rng.randrange(6, size - 6), rng.randrange(6, size - 6)
            if (
                is_grass(tile)
                and tile not in occupied
                and away_from_starts(tile, 18)
                and has_free_margin(tile, 1)
                and all(hypot(tile[0] - rx, tile[1] - ry) >= min_relic_sep for rx, ry in relic_spots)
            ):
                place("relic", "Relic", players, tile)
                relic_spots.append(tile)
                break

    for kind, name, cluster_size, divisor in (
        ("gold_mine", "GoldMine", 4, 34),
        ("stone_mine", "StoneMine", 4, 38),
        ("berry_bush", "BerryBush", 5, 48),
    ):
        piles = max(2, density * size // divisor)
        for _ in range(piles):
            for _attempt in range(28):
                anchor = rng.randrange(4, size - 4), rng.randrange(4, size - 4)
                if not has_free_margin(anchor, 2):
                    continue
                cluster = grow_cluster(anchor, cluster_size, require_away=True, min_start_dist=16)
                if len(cluster) == cluster_size:
                    for tile in cluster:
                        place(kind, name, players, tile)
                    break

    # Ambient birds.
    for _ in range(max(3, size // 32)):
        for _attempt in range(16):
            tile = rng.randrange(4, size - 4), rng.randrange(4, size - 4)
            if is_land(tile) and tile not in occupied:
                place("bird", "Bird", players, tile)
                break

    if style == "river":
        for y in range(3, size - 3, 3):
            for x in range(1, size - 1):
                if terrain[y * size + x] == WATER and (x, y) not in occupied and rng.randrange(24) < density:
                    place("shore_fish", "Shorefish", players, (x, y))

    starting_bank = tuple(
        (f"de2_base.data.util.resource.types.{name.title()}", amount)
        for name, amount in STARTING_RESOURCES.items()
    )
    return ScenarioDefinition(
        id="standard_game",
        source="standard-game",
        source_file="",
        map=MapDefinition(size, size, terrain, elevation),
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
