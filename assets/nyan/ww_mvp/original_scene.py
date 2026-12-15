"""Convert original Wallace scenes to the existing Mission Pack and nyan assets."""

from dataclasses import replace
import gzip
import json
import math
from pathlib import Path

from openage.convert.value_object.conversion.aoc import internal_nyan_names as names
from openage.convert.value_object.conversion.de2 import internal_nyan_names as de2_names
from openage.convert.value_object.conversion.hd.ak import internal_nyan_names as ak_names
from openage.convert.value_object.conversion.hd.fgt import internal_nyan_names as fgt_names
from openage.convert.value_object.conversion.hd.raj import internal_nyan_names as raj_names
from openage.scenario.ir import EntityPlacement, PlayerDefinition, TriggerCondition, TriggerDefinition, TriggerEffect, VictoryDefinition
from original_map import convert_terrain


PREFIX = 'ww_mvp.campaign.william_wallace.original_entities'
RESOURCE_NAMES = ('Food', 'Wood', 'Stone', 'Gold')
GAMEPLAY_METADATA_VERSION = 7
_LOOKUP_MODULES = (names, fgt_names, ak_names, raj_names, de2_names)


def _merge_lookup(table_name):
    merged = {}
    for module in _LOOKUP_MODULES:
        merged.update(getattr(module, table_name, {}))
    return merged


def _de2_unit_lookups():
    return {83: ('Villager', 'villager'), 293: ('Villager', 'villager')} | _merge_lookup('UNIT_LINE_LOOKUPS')


def _de2_building_lookups():
    return _merge_lookup('BUILDING_LINE_LOOKUPS')


def _de2_tech_lookups():
    return _merge_lookup('TECH_GROUP_LOOKUPS')


def _resolve_tech_fqons(base: Path, tech_lookups: dict[int, tuple[str, str]]) -> dict[int, str]:
    """Resolve tech genie IDs to their actual de2_base FQONs (including unit/building upgrades)."""
    upgrade_by_stem = {}
    generic_entities = base / "data" / "game_entity" / "generic"
    if generic_entities.is_dir():
        for path in generic_entities.glob("*/*.nyan"):
            if path.stem != path.parent.name:
                upgrade_by_stem[path.stem] = (
                    f"de2_base.data.game_entity.generic.{path.parent.name}.{path.stem}"
                )
    resolved = {}
    for identifier, (name, folder) in tech_lookups.items():
        if (base / "data" / "tech" / "generic" / folder / f"{folder}.nyan").is_file():
            resolved[identifier] = f"de2_base.data.tech.generic.{folder}.{folder}.{name}"
        elif folder in upgrade_by_stem:
            resolved[identifier] = f"{upgrade_by_stem[folder]}.{name}"
        else:
            resolved[identifier] = f"de2_base.data.tech.generic.{folder}.{folder}.{name}"
    return resolved


def _de2_entity_lookups():
    """Merge AoC/HD/DE2 static entity lookups for converted de2_base FQON resolution."""
    lookup = _merge_lookup('UNIT_LINE_LOOKUPS') | _merge_lookup('BUILDING_LINE_LOOKUPS') | _merge_lookup('AMBIENT_GROUP_LOOKUPS')
    for module in _LOOKUP_MODULES:
        for _, (name, folder, variants, _) in getattr(module, "VARIANT_GROUP_LOOKUPS", {}).items():
            for variant in variants:
                lookup[variant] = (name, folder)
    lookup[83] = lookup[293] = ('Villager', 'villager')
    lookup[53] = ('Shorefish', 'shore_fish')
    return lookup


def _collect_sld_layers(
    original: Path,
    graphics: list,
    graphic_id: int,
    *,
    _offset_x: int = 0,
    _offset_y: int = 0,
    _depth: int = 0,
    _visited: set[int] | None = None,
) -> list[tuple[dict, int, int]]:
    """Resolve one graphic (and its angle-invariant deltas) into (sub_graphic, ox, oy) SLD layers."""
    if not (0 <= graphic_id < len(graphics)) or not graphics[graphic_id] or _depth > 2:
        return []
    visited = set() if _visited is None else _visited
    if graphic_id in visited:
        return []
    visited = visited | {graphic_id}

    graphic = graphics[graphic_id]
    gfx_dir = original / "resources/_common/drs/graphics"
    layers: list[tuple[dict, int, int]] = []
    file_name = graphic.get("file_name") or ""
    if file_name and file_name != "None" and (gfx_dir / f"{file_name}.sld").is_file():
        layers.append((graphic, _offset_x, _offset_y))

    for delta in graphic.get("deltas") or []:
        if delta.get("display_angle", -1) >= 0:
            continue
        layers.extend(
            _collect_sld_layers(
                original,
                graphics,
                int(delta.get("graphic_id", -1)),
                _offset_x=_offset_x + int(delta.get("offset_x", 0)),
                _offset_y=_offset_y + int(delta.get("offset_y", 0)),
                _depth=_depth + 1,
                _visited=visited,
            )
        )
    return layers


def _has_sld(original, graphics, graphic_id):
    return bool(_collect_sld_layers(original, graphics, graphic_id))


def _command_categories(units):
    return {
        f"de2_base.data.game_entity.generic.{folder}.{folder}.{name}": "military"
        if units[identifier]["interface_kind"] == 10
        else "economic"
        for identifier, (name, folder) in _de2_building_lookups().items()
        if 0 <= identifier < len(units) and units[identifier]
    }


def _wildlife_kind(unit):
    """Identify live wildlife from the source class and default flight task."""
    if unit["type"] != 70 or (unit.get("speed") or 0) <= 0:
        return ""
    if unit["class_"] == 58:
        return "herdable"
    if unit["class_"] == 9:
        return "prey"
    if unit["class_"] == 10:
        food = sum(item["amount"] for item in (unit.get("resource_storages") or []) if item["type"] == 0)
        return "prey" if food > 0 else "wolf"
    if any(
        task["action_type"] == 10 and task["is_default"] for task in (unit.get("bird") or {}).get("tasks", [])
    ):
        return "bird"
    return ""


def _entity_types(unit):
    """Return authentic de2_base GameEntityType FQONs for a fallback unit or building."""
    utype = unit.get("type")
    uclass = unit.get("class_")
    if utype == 80:
        if uclass == 27:
            return ("ge_type.Building", "ge_type.Wall")
        if uclass == 39:
            return ("ge_type.Building", "ge_type.Gate")
        if uclass == 52:
            return ("ge_type.Building", "ge_type.Tower")
        return ("ge_type.Building", "ge_type.BuildingMisc")
    mapping = {
        0: ("ge_type.Unit", "ge_type.Archer"),
        2: ("ge_type.Unit", "ge_type.TradeBoat"),
        4: ("ge_type.Unit", "ge_type.Villager"),
        6: ("ge_type.Unit", "ge_type.Infantry"),
        12: ("ge_type.Unit", "ge_type.Cavalry"),
        13: ("ge_type.Unit", "ge_type.SiegeWeapon"),
        18: ("ge_type.Unit", "ge_type.Monk"),
        20: ("ge_type.Unit", "ge_type.TransportShip"),
        21: ("ge_type.Unit", "ge_type.Warship"),
        22: ("ge_type.Unit", "ge_type.Warship"),
        36: ("ge_type.Unit", "ge_type.Cavalry", "ge_type.CavalryArcher"),
        43: ("ge_type.Unit", "ge_type.Monk"),
        47: ("ge_type.Unit", "ge_type.Cavalry", "ge_type.CavalryScout"),
        55: ("ge_type.Unit", "ge_type.SiegeWeapon", "ge_type.Scorpion"),
        59: ("ge_type.Unit", "ge_type.TradecCart"),
    }
    return mapping.get(uclass, ("ge_type.Unit",))


def _animal_definition(identifier, unit, kind, original, graphics, media):
    """Reuse converted animal abilities with the original actor's own graphics and stats."""
    parent = "bird.Bird" if kind == "bird" else "sheep.Sheep" if kind == "herdable" else "deer.Deer"
    abilities = ["Idle", "Move"]
    inherited = (
        ["Visibility", "TerrainRequirement", "Named", "Selectable"]
        if kind == "bird"
        else [
            "Activity",
            "Despawn",
            "Resistance",
            "SelectableSelf",
            "SelectableOthers",
            "Stop",
            "Turn",
            "Visibility",
            "TerrainRequirement",
            "Named",
        ]
    )
    food = sum(item["amount"] for item in unit["resource_storages"] if item["type"] == 0)
    if kind != "bird":
        abilities.extend(("Live", "LineOfSight", "Collision", "Death"))
        if food > 0:
            abilities.append("Harvestable")
    if kind == "wolf":
        abilities.append("Attack")
    animal_types = {
        "bird": "ge_type.DeadOrProjectileOrBird",
        "herdable": "ge_type.Herdable",
        "prey": "ge_type.AnimalPrey",
        "wolf": "ge_type.AnimalPredator",
    }[kind]
    lines = [
        "",
        f"Unit{identifier}({parent}):",
        f"    GameEntity.types = {{{animal_types}}}",
        "    GameEntity.abilities = {"
        + ", ".join(abilities + [f"{parent}.{name}" for name in inherited])
        + "}",
        "    GameEntity.variants = {}",
    ]
    standing_id = unit["standing_graphic"][0]
    walk_id = (unit.get("dead_fish") or {}).get("walking_graphic", -1)
    roles = [("Idle", standing_id), ("Move", walk_id if _has_sld(original, graphics, walk_id) else standing_id)]
    if kind != "bird":
        death_id = unit.get("dying_graphic", -1)
        roles.append(("Death", death_id if _has_sld(original, graphics, death_id) else standing_id))
    if kind == "wolf":
        attack_id = (unit.get("type_50") or {}).get("attack_graphic", -1)
        roles.append(("Attack", attack_id if _has_sld(original, graphics, attack_id) else standing_id))
    for role, graphic_id in roles:
        if graphic_id < 0 or not _has_sld(original, graphics, graphic_id):
            raise ValueError(f"Missing {role} graphic for original animal {identifier}")
        sprite = _sprite(original, graphics[graphic_id], media, graphics=graphics)
        base = f"{parent}.{role}" if role != "Attack" else "militia.Militia.Attack"
        lines.extend(
            ("", f"    {role}({base}):", "        Ability.properties = {property.Animated: Animated}")
        )
        if role == "Move":
            lines.append(f"        Move.speed = {unit['speed']}")
        elif role == "Attack":
            type_50 = unit.get("type_50") or {}
            lines.extend(
                (
                    f"        ApplyDiscreteEffect.reload_time = {max(float(type_50.get('reload_time') or 2.0), 0.1)}",
                    "        ApplyDiscreteEffect.batches = {Batch}",
                    "",
                    "        Batch(militia.Militia.Attack.Batch):",
                    "            EffectBatch.effects = {Melee}",
                    "",
                    "            Melee(militia.Militia.Attack.Batch.Melee):",
                    "                FlatAttributeChange.change_value = Amount",
                    "",
                    "                Amount(militia.Militia.Attack.Batch.Melee.ChangeAmount):",
                    f"                    AttributeAmount.amount = {max(int(type_50.get('displayed_attack') or 1), 1)}",
                )
            )
        lines.extend(
            (
                "",
                "        Animated(property.Animated):",
                "            Animated.animations = {Animation}",
                "",
                "            Animation(graphics.Animation):",
                f'                Animation.sprite = "{sprite}"',
            )
        )
    if kind != "bird":
        archetype = "Sheep" if kind == "herdable" else "Deer"
        lines.extend(
            (
                "",
                f"    Collision({parent}.Collision):",
                "        Collision.hitbox = Hitbox",
                "",
                f"        Hitbox({parent}.Collision.{archetype}Hitbox):",
                f"            Hitbox.radius_x = {float(unit['collision_size_x'])}",
                f"            Hitbox.radius_y = {float(unit['collision_size_y'])}",
            )
        )
        if food > 0:
            lines.extend(
                (
                    "",
                    f"    Harvestable({parent}.Harvestable):",
                    "        Harvestable.resources = Food",
                    "",
                    f"        Food({parent}.Harvestable.{archetype}ResourceSpot):",
                    f"            ResourceSpot.max_amount = {int(food)}",
                    f"            ResourceSpot.starting_amount = {int(food)}",
                    f"            ResourceSpot.decay_rate = {float(unit['resource_decay'])}",
                )
            )
        lines.extend(
            (
                "",
                f"    LineOfSight({parent}.LineOfSight):",
                f"        LineOfSight.range = {float(unit['line_of_sight'])}",
                "",
                f"    Live({parent}.Live):",
                "        Live.attributes = {Health}",
                "",
                f"        Health({parent}.Live.Health):",
                f"            AttributeSetting.max_value = {float(unit['hit_points'])}",
                f"            AttributeSetting.starting_value = {float(unit['hit_points'])}",
            )
        )
    return lines


def _unit_definition(identifier, unit, units, original, graphics, media):
    """Build a selectable fallback unit definition inheriting Militia/Archer/Galley abilities."""
    standing_id = unit["standing_graphic"][0]
    walk_id = (unit.get("dead_fish") or {}).get("walking_graphic", -1)
    death_id = unit.get("dying_graphic", -1)
    type_50 = unit.get("type_50") or {}
    attack_id = type_50.get("attack_graphic", -1)
    attack_value = type_50.get("displayed_attack", 0) or 0
    max_range = float(type_50.get("max_range") or 0.0)
    proj_unit_id = type_50.get("projectile_unit_id", -1)
    if proj_unit_id is None:
        proj_unit_id = -1
    speed = unit.get("speed") or 0

    is_ship = unit.get("class_") in (2, 20, 21, 22)
    is_ranged = (max_range > 1.5 or proj_unit_id >= 0) and attack_value > 0
    base_parent = "galley.Galley" if is_ship else "archer.Archer" if is_ranged else "militia.Militia"
    hitbox_name = "GalleyHitbox" if is_ship else "ArcherHitbox" if is_ranged else "MilitiaHitbox"

    lines = []
    proj_name = f"Unit{identifier}Projectile"
    if is_ranged:
        proj_base = "galley_proj.Projectile0" if is_ship else "archer_proj.Projectile0"
        proj_unit = units[proj_unit_id] if 0 <= proj_unit_id < len(units) and units[proj_unit_id] else {}
        proj_speed = float(max(proj_unit.get("speed") or 7.0, 1.0))
        proj_accuracy = float(type_50.get("accuracy_percent") or 80.0)
        proj_dispersion = float(type_50.get("accuracy_dispersion") or 0.33)
        proj_graphic = (proj_unit.get("standing_graphic") or [-1])[0]
        dmg_type = "Melee" if unit.get("class_") in (6, 12, 13) and max_range <= 1.5 else "Pierce"
        lines.extend(
            (
                "",
                f"{proj_name}({proj_base}):",
                f"    Projectile({proj_base}.Projectile):",
                "        Projectile.accuracy = {Accuracy}",
                "",
                f"        Accuracy({proj_base}.Projectile.Accuracy):",
                f"            Accuracy.accuracy = {proj_accuracy}",
                f"            Accuracy.accuracy_dispersion = {proj_dispersion}",
                "",
                f"    Move({proj_base}.Move):",
                f"        Move.speed = {proj_speed}",
            )
        )
        if _has_sld(original, graphics, proj_graphic):
            proj_sprite = _sprite(original, graphics[proj_graphic], media, graphics=graphics)
            lines.extend(
                (
                    "        Ability.properties = {property.Animated: Animated}",
                    "",
                    "        Animated(property.Animated):",
                    "            Animated.animations = {Animation}",
                    "",
                    "            Animation(graphics.Animation):",
                    f'                Animation.sprite = "{proj_sprite}"',
                )
            )
        lines.extend(
            (
                "",
                f"    Attack({proj_base}.Attack):",
                "        ApplyDiscreteEffect.batches = {Batch}",
                "",
                "        Batch(effect_batch_type.UnorderedBatch):",
                f"            EffectBatch.effects = {{{dmg_type}}}",
                "",
                f"            {dmg_type}(edisc_flac.FlatAttributeChangeDecrease):",
                f"                FlatAttributeChange.type = de2_base_attr_change_type.{dmg_type}",
                "                FlatAttributeChange.min_change_value = min_damage.AoE2MinChangeAmount",
                "                FlatAttributeChange.change_value = ChangeAmount",
                "                FlatAttributeChange.ignore_protection = {}",
                "",
                "                ChangeAmount(attribute.AttributeAmount):",
                "                    AttributeAmount.type = de2_base_attribute.Health",
                f"                    AttributeAmount.amount = {int(attack_value)}",
            )
        )

    inherited = [
        "Activity",
        "Delete",
        "Despawn",
        "Named",
        "Resistance",
        "SelectableOthers",
        "SelectableSelf",
        "Stop",
        "TerrainRequirement",
        "Turn",
        "Visibility",
        "Formation",
        "GameEntityStance",
    ]
    abilities = ["Idle", "Collision", "LineOfSight", "Live"]
    if speed > 0:
        abilities.append("Move")
    if _has_sld(original, graphics, death_id):
        abilities.append("Death")
    if attack_value > 0:
        abilities.append("Attack")

    types_str = ", ".join(_entity_types(unit))
    lines.extend(
        (
            "",
            f"Unit{identifier}({base_parent}):",
            f"    GameEntity.types = {{{types_str}}}",
            "    GameEntity.abilities = {"
            + ", ".join(abilities + [f"{base_parent}.{name}" for name in inherited])
            + "}",
            "    GameEntity.variants = {}",
        )
    )
    roles = [("Idle", standing_id)]
    if speed > 0:
        roles.append(("Move", walk_id if _has_sld(original, graphics, walk_id) else standing_id))
    if _has_sld(original, graphics, death_id):
        roles.append(("Death", death_id))
    if attack_value > 0:
        roles.append(("Attack", attack_id if _has_sld(original, graphics, attack_id) else standing_id))

    for role, graphic_id in roles:
        sprite = _sprite(original, graphics[graphic_id], media, graphics=graphics)
        base = "ability.Idle" if role == "Idle" else f"{base_parent}.{role}"
        lines.extend(
            ("", f"    {role}({base}):", "        Ability.properties = {property.Animated: Animated}")
        )
        if role == "Move":
            lines.append(f"        Move.speed = {float(speed)}")
        elif role == "Attack":
            reload_time = max(float(type_50.get("reload_time") or 2.0), 0.1)
            if is_ranged:
                min_range = float(type_50.get("min_range") or 0.0)
                eff_max_range = float(max(max_range, 1.5))
                lines.extend(
                    (
                        f"        ShootProjectile.projectiles = o{{{proj_name}}}",
                        f"        ShootProjectile.min_range = {min_range}",
                        f"        ShootProjectile.max_range = {eff_max_range}",
                        f"        ShootProjectile.reload_time = {reload_time}",
                    )
                )
            else:
                lines.extend(
                    (
                        f"        ApplyDiscreteEffect.reload_time = {reload_time}",
                        "        ApplyDiscreteEffect.batches = {Batch}",
                        "",
                        "        Batch(militia.Militia.Attack.Batch):",
                        "            EffectBatch.effects = {Melee}",
                        "",
                        "            Melee(militia.Militia.Attack.Batch.Melee):",
                        "                FlatAttributeChange.change_value = Amount",
                        "",
                        "                Amount(militia.Militia.Attack.Batch.Melee.ChangeAmount):",
                        f"                    AttributeAmount.amount = {int(attack_value)}",
                    )
                )
        lines.extend(
            (
                "",
                "        Animated(property.Animated):",
                "            Animated.animations = {Animation}",
                "",
                "            Animation(graphics.Animation):",
                f'                Animation.sprite = "{sprite}"',
            )
        )

    hp = float(max(unit.get("hit_points") or 1, 1))
    los = float(max(unit.get("line_of_sight") or 0.0, 0.0))
    rx = float(max(unit.get("collision_size_x") or 0.2, 0.2))
    ry = float(max(unit.get("collision_size_y") or 0.2, 0.2))
    lines.extend(
        (
            "",
            f"    Collision({base_parent}.Collision):",
            "        Collision.hitbox = Hitbox",
            "",
            f"        Hitbox({base_parent}.Collision.{hitbox_name}):",
            f"            Hitbox.radius_x = {rx}",
            f"            Hitbox.radius_y = {ry}",
            "",
            f"    LineOfSight({base_parent}.LineOfSight):",
            f"        LineOfSight.range = {los}",
            "",
            f"    Live({base_parent}.Live):",
            "        Live.attributes = {Health}",
            "",
            f"        Health({base_parent}.Live.Health):",
            f"            AttributeSetting.max_value = {hp}",
            f"            AttributeSetting.starting_value = {hp}",
        )
    )
    return lines


def _building_definition(identifier, unit, original, graphics, media):
    """Build a selectable fallback building definition inheriting House abilities."""
    standing_id = unit["standing_graphic"][0]
    death_id = unit.get("dying_graphic", -1)
    has_death = _has_sld(original, graphics, death_id)

    inherited = [
        "Despawn",
        "Named",
        "Resistance",
        "Selectable",
        "TerrainRequirement",
        "VisibilityConstruct0",
        "Pathable",
    ]
    if not has_death:
        inherited.append("Death")

    abilities = ["Idle", "Collision", "LineOfSight", "Live"]
    if has_death:
        abilities.append("Death")

    types_str = ", ".join(_entity_types(unit))
    lines = [
        "",
        f"Unit{identifier}(house.House):",
        f"    GameEntity.types = {{{types_str}}}",
        "    GameEntity.abilities = {"
        + ", ".join(abilities + [f"house.House.{name}" for name in inherited])
        + "}",
        "    GameEntity.variants = {}",
    ]
    roles = [("Idle", standing_id)]
    if has_death:
        roles.append(("Death", death_id))
    for role, graphic_id in roles:
        sprite = _sprite(original, graphics[graphic_id], media, graphics=graphics)
        base = "ability.Idle" if role == "Idle" else "house.House.Death"
        lines.extend(
            (
                "",
                f"    {role}({base}):",
                "        Ability.properties = {property.Animated: Animated}",
                "",
                "        Animated(property.Animated):",
                "            Animated.animations = {Animation}",
                "",
                "            Animation(graphics.Animation):",
                f'                Animation.sprite = "{sprite}"',
            )
        )

    hp = float(max(unit.get("hit_points") or 1, 1))
    los = float(max(unit.get("line_of_sight") or 0.0, 0.0))
    rx = float(max(unit.get("collision_size_x") or 0.5, 0.5))
    ry = float(max(unit.get("collision_size_y") or 0.5, 0.5))
    lines.extend(
        (
            "",
            "    Collision(house.House.Collision):",
            "        Collision.hitbox = Hitbox",
            "",
            "        Hitbox(house.House.Collision.HouseHitbox):",
            f"            Hitbox.radius_x = {rx}",
            f"            Hitbox.radius_y = {ry}",
            "",
            "    LineOfSight(house.House.LineOfSight):",
            f"        LineOfSight.range = {los}",
            "",
            "    Live(house.House.Live):",
            "        Live.attributes = {Health}",
            "",
            "        Health(house.House.Live.Health):",
            f"            AttributeSetting.max_value = {hp}",
            f"            AttributeSetting.starting_value = {hp}",
        )
    )
    return lines


def _decode_sld_atlas(sld_bytes: bytes, graphic: dict):
    """Decode an SLD byte blob into a merged Texture, clamped (frames, angles), and metadata."""
    from openage.convert.entity_object.export.texture import Texture
    from openage.convert.processor.export.texture_merge import merge_frames
    from openage.convert.value_object.read.media.sld import SLD

    texture = Texture(SLD(sld_bytes))
    frames = max(1, graphic["frame_count"])
    angles = max(1, graphic["angle_count"])
    expected = frames * angles
    if len(texture.frames) < expected:
        available = len(texture.frames)
        if available < 1:
            raise ValueError(f"Invalid source frame layout for graphic {graphic['id']}")
        if available < angles:
            angles = available
            frames = 1
        else:
            if available % angles == 1 and angles > 1:
                available -= 1
            frames = max(1, available // angles)
        expected = frames * angles
    del texture.frames[expected:]
    merge_frames(texture)
    return texture, frames, angles, texture.get_metadata()


def _layer_mode(graphic: dict, frames: int):
    from openage.convert.entity_object.export.formats.sprite_metadata import LayerMode

    sequence_type = graphic.get("sequence_type", 0)
    frame_duration = graphic.get("frame_duration") or 0.0
    if frames <= 1 or sequence_type == 0x00 or frame_duration <= 0.0:
        return LayerMode.OFF, None
    if sequence_type & 0x08:
        return LayerMode.ONCE, frame_duration
    return LayerMode.LOOP, frame_duration


def _sprite(original, graphic, destination, stem=None, graphics=None):
    """Convert one original graphic (or multi-layer delta composite) to .sprite/.texture/.png."""
    from openage.convert.entity_object.export.formats.sprite_metadata import SpriteMetadata
    from openage.convert.entity_object.export.formats.texture_metadata import TextureMetadata
    from openage.convert.processor.export.texture_merge import merge_frames
    from openage.convert.value_object.read.media.sld import SLD
    from openage.util.export_cache import ExportCache
    from inspect import getfile, getmodule, getsource

    stem = stem or f"graphic_{graphic['id']}"
    output = destination / f"{stem}.sprite"
    gfx_dir = original / "resources/_common/drs/graphics"
    layers = _collect_sld_layers(original, graphics, graphic["id"]) if graphics is not None else [(graphic, 0, 0)]
    if not layers:
        raise FileNotFoundError(gfx_dir / (graphic["file_name"] + ".sld"))

    version = getsource(_collect_sld_layers).encode("utf-8") + getsource(_sprite).encode("utf-8")
    for implementation in (
        getfile(SpriteMetadata),
        getfile(TextureMetadata),
        getmodule(merge_frames).__file__,
        getmodule(SLD).__file__,
    ):
        version += Path(implementation).read_bytes()

    if len(layers) == 1 and layers[0][1] == 0 and layers[0][2] == 0:
        single_g = layers[0][0]
        data = (gfx_dir / (single_g["file_name"] + ".sld")).read_bytes()
        version += json.dumps(single_g, sort_keys=True).encode("utf-8")
        cache = ExportCache(data, [output, output.with_suffix(".png"), output.with_suffix(".texture")], version)
        if cache.valid():
            return f"./original_entity_graphics/{stem}.sprite"
        texture, frames, angles, metadata = _decode_sld_atlas(data, single_g)
        texture.image_data.get_pil_image().save(destination / f"{stem}.png")
        descriptor = TextureMetadata(str(destination), f"{stem}.texture")
        descriptor.set_imagefile(f"{stem}.png")
        descriptor.set_size(*metadata["size"])
        descriptor.set_pxformat()
        for frame in metadata["subtex_metadata"]:
            descriptor.add_subtex(frame["x"], frame["y"], frame["w"], frame["h"], frame["cx"], frame["cy"])
        (destination / f"{stem}.texture").write_text(descriptor.dump())
        sprite = SpriteMetadata(str(destination), f"{stem}.sprite")
        sprite.add_texture(0, f"{stem}.texture")
        layer_mode, frame_duration = _layer_mode(single_g, frames)
        sprite.add_layer(0, layer_mode, position=single_g["layer"], time_per_frame=frame_duration)
        for direction in range(angles):
            angle = int((270 + direction * 360 / angles) % 360)
            sprite.add_angle(angle)
            for index in range(frames):
                sprite.add_frame(index, angle, 0, 0, direction * frames + index)
        output.write_text(sprite.dump())
        cache.commit()
        return f"./original_entity_graphics/{stem}.sprite"

    # Multi-layer delta composite: export shared PNG atlases and offset-shifted .texture descriptors.
    layer_blobs = [(gfx_dir / (sub_g["file_name"] + ".sld")).read_bytes() for sub_g, _, _ in layers]
    version += json.dumps(layers, sort_keys=True).encode("utf-8")
    tex_files: list[str] = []
    png_paths: dict[int, Path] = {}
    output_paths: list[Path] = [output]
    for sub_g, ox, oy in layers:
        gid = sub_g["id"]
        png_path = destination / f"graphic_{gid}.png"
        if gid not in png_paths:
            png_paths[gid] = png_path
            output_paths.append(png_path)
        tex_name = f"graphic_{gid}.texture" if (ox == 0 and oy == 0) else f"graphic_{gid}_ox{ox}_oy{oy}.texture"
        tex_files.append(tex_name)
        output_paths.append(destination / tex_name)

    cache = ExportCache(b"".join(layer_blobs), output_paths, version)
    if cache.valid():
        return f"./original_entity_graphics/{stem}.sprite"

    decoded: dict[int, tuple[int, int, dict]] = {}
    sprite = SpriteMetadata(str(destination), f"{stem}.sprite")
    layer_specs: list[tuple[int, int, int]] = []
    for layer_idx, ((sub_g, ox, oy), blob, tex_name) in enumerate(zip(layers, layer_blobs, tex_files)):
        gid = sub_g["id"]
        if gid not in decoded:
            texture, frames, angles, metadata = _decode_sld_atlas(blob, sub_g)
            texture.image_data.get_pil_image().save(png_paths[gid])
            decoded[gid] = (frames, angles, metadata)
        else:
            frames, angles, metadata = decoded[gid]
        descriptor = TextureMetadata(str(destination), tex_name)
        descriptor.set_imagefile(png_paths[gid].name)
        descriptor.set_size(*metadata["size"])
        descriptor.set_pxformat()
        for frame in metadata["subtex_metadata"]:
            descriptor.add_subtex(
                frame["x"], frame["y"], frame["w"], frame["h"], frame["cx"] - ox, frame["cy"] - oy
            )
        (destination / tex_name).write_text(descriptor.dump())
        sprite.add_texture(layer_idx, tex_name)
        layer_mode, frame_duration = _layer_mode(sub_g, frames)
        sprite.add_layer(
            layer_idx,
            layer_mode,
            position=int(sub_g["layer"]) * 100 + layer_idx,
            time_per_frame=frame_duration,
        )
        layer_specs.append((layer_idx, frames, angles))

    master_angles = max(angles for _, _, angles in layer_specs)
    for master_dir in range(master_angles):
        angle = int((270 + master_dir * 360 / master_angles) % 360)
        sprite.add_angle(angle)
        for layer_idx, l_frames, l_angles in layer_specs:
            layer_dir = 0 if l_angles == 1 else (master_dir * l_angles // master_angles) % l_angles
            for index in range(l_frames):
                sprite.add_frame(index, angle, layer_idx, layer_idx, layer_dir * l_frames + index)

    output.write_text(sprite.dump())
    cache.commit()
    return f"./original_entity_graphics/{stem}.sprite"


def _install_relic_glow(particles: Path, graphics: Path) -> None:
    """Attach a looping golden glow layer from DE2 particles to idle_relic.sprite."""
    from PIL import Image

    config_path = particles / "relic_glow.json"
    atlas_dir = particles / "textures" / "atlases"
    atlas_path = atlas_dir / "relic_glow.dds"
    meta_path = atlas_dir / "relic_glow.json"
    sprite_path = graphics / "idle_relic.sprite"
    if not (config_path.is_file() and atlas_path.is_file() and meta_path.is_file() and sprite_path.is_file()):
        return
    base = sprite_path.read_text(encoding="utf-8")
    if 'texture 1 "relic_glow.texture"' in base:
        return
    config = json.loads(config_path.read_text(encoding="utf-8"))
    metadata = json.loads(meta_path.read_text(encoding="utf-8"))
    start = int(config.get("ImageFirst", 0))
    count = int(config.get("ImageCount", 90))
    frames = metadata["frames"][start:start + count]
    if not frames:
        return
    scale = float(config.get("Scale", 0.5)) / 2.0
    images = []
    entries = []
    with Image.open(atlas_path) as source:
        atlas = source.convert("RGBA")
        for item in frames:
            region = item["frame"]
            x, y, w, h = (region[key] for key in ("x", "y", "w", "h"))
            if item.get("rotated"):
                crop = atlas.crop((x, y, x + h, y + w)).transpose(Image.Transpose.ROTATE_90)
            else:
                crop = atlas.crop((x, y, x + w, y + h))
            rw = max(1, round(crop.width * scale))
            rh = max(1, round(crop.height * scale))
            images.append((crop.resize((rw, rh), Image.Resampling.LANCZOS), item))
    sheet = Image.new("RGBA", (sum(im.width for im, _ in images), max(im.height for im, _ in images)))
    x_pos = 0
    for im, item in images:
        sheet.paste(im, (x_pos, 0))
        src_size = item.get("sourceSize") or {"w": 400, "h": 400}
        trim = item.get("spriteSourceSize") or {"x": 0, "y": 0}
        pivot = item.get("pivot") or {"x": 0.5, "y": 0.5675}
        cx = round((src_size["w"] * pivot["x"] - trim["x"]) * scale)
        cy = round((src_size["h"] * pivot["y"] - trim["y"]) * scale)
        entries.append(f"subtex {x_pos} 0 {im.width} {im.height} {cx} {cy}")
        x_pos += im.width
    alpha = sheet.getchannel("A")
    sheet.putalpha(alpha.point([0] + [value | 1 for value in range(1, 256)]))
    sheet.save(graphics / "relic_glow.png")
    texture = [
        "version 1",
        'imagefile "relic_glow.png"',
        f"size {sheet.width} {sheet.height}",
        "pxformat rgba8 cbits=False",
        *entries,
    ]
    (graphics / "relic_glow.texture").write_text("\n".join(texture) + "\n", encoding="utf-8")
    duration = float(config.get("Duration", 3.0))
    frame_time = duration / max(1, len(images))
    angles = [line.split()[1] for line in base.splitlines() if line.startswith("angle ")] or ["0"]
    sprite = base.replace("scalefactor", 'texture 1 "relic_glow.texture"\n\nscalefactor', 1)
    sprite += f"\nlayer 1 mode=loop position=21 time_per_frame={frame_time:.6f}\n"
    for angle in angles:
        for index in range(len(images)):
            sprite += f"frame {index} {angle} 1 1 {index}\n"
    sprite_path.write_text(sprite, encoding="utf-8")


def prepare_gameplay_graphics(original, de2_base, catalog, civilizations):
    """Prepare starting buildings and construction from the exported source catalog."""
    from openage.convert.service.conversion.internal_name_lookups import get_graphic_set_lookups
    from openage.convert.service.init.version_detect import create_version_objects
    from openage.convert.value_object.init.game_version import GameVersion
    from openage.util.fslike.directory import Directory

    config = Directory(str(Path(__file__).resolve().parents[3] / "cfg/converter/games")).root
    editions, _ = create_version_objects(config)
    edition = next(item for item in editions if item.game_id == "AOE2DE")
    graphics_sets = get_graphic_set_lookups(GameVersion(edition))
    raw = catalog / "raw"
    graphics = json.loads(gzip.decompress((raw / "graphics.json.gz").read_bytes()))
    metadata = json.loads(gzip.decompress((raw / "civilization_metadata.json.gz").read_bytes()))
    source = original / "resources/_common/drs/graphics"
    sets = {0: None}
    for index, record in enumerate(metadata):
        if index and record["data_name"] in civilizations:
            groups = [entry[2] for entry in graphics_sets.values() if index in entry[0]]
            if len(groups) != 1:
                raise ValueError(f"Missing graphics set for civilization {index}")
            sets[index] = groups[0]
    for civilization, group in sets.items():
        records = list((raw / "civilizations").glob(f"{civilization:02d}-*.json.gz"))
        if len(records) != 1:
            raise ValueError(f"Missing unit catalog for civilization {civilization}")
        units = json.loads(gzip.decompress(records[0].read_bytes()))["units"]

        def export(identifier, destination, stem):
            if identifier < 0 or not (destination / f"{stem}.sprite").is_file():
                return
            if not _has_sld(original, graphics, identifier):
                return
            _sprite(original, graphics[identifier], destination, stem=stem, graphics=graphics)

        shared = de2_base / "data/game_entity/shared/graphics"
        for identifier, (_, folder) in _de2_building_lookups().items():
            if not (0 <= identifier < len(units)) or not units[identifier]:
                continue
            unit = units[identifier]
            building = unit.get("building") if unit else None
            if not building:
                continue
            # Multipart buildings provide a complete preview rather than just their rear annex.
            head = building["head_unit"]
            standing = units[head] if head >= 0 else unit
            directory = de2_base / f"data/game_entity/generic/{folder}/graphics"
            if not directory.is_dir():
                continue
            if group is None:
                export(standing["standing_graphic"][0], directory, f"idle_{folder}")
                export(building["construction_graphic_id"], shared, f"idle_construct0_override_{folder}")
            else:
                export(standing["standing_graphic"][0], shared, f"idle_{group}_{folder}")
        workers = [
            task["working_graphic_id"]
            for unit in units
            if unit and unit["class_"] == 4 and unit.get("id_") in (118, 212)
            for task in (unit.get("bird") or {}).get("tasks", [])
            if task["action_type"] == 101 and task["working_graphic_id"] >= 0
        ]
        if not workers:
            workers = [
                task["working_graphic_id"]
                for unit in units
                if unit and unit["class_"] == 4
                for task in (unit.get("bird") or {}).get("tasks", [])
                if task["action_type"] == 101 and task["working_graphic_id"] >= 0
            ]
        if not workers:
            raise ValueError(f"Missing construction animation for civilization {civilization}")
        stem = f"construct_{group}_villager" if group else "construct_villager"
        export(workers[0], shared, stem)
        if group is None:
            relic_dir = de2_base / "data/game_entity/generic/relic/graphics"
            if relic_dir.is_dir() and 285 < len(units) and units[285]:
                export(units[285]["standing_graphic"][0], relic_dir, "idle_relic")
                _install_relic_glow(original / "resources/_common/particles", relic_dir)
            monk_dir = de2_base / "data/game_entity/generic/monk/graphics"
            if monk_dir.is_dir() and 286 < len(units) and units[286]:
                carry = units[286]
                export(carry["standing_graphic"][0], monk_dir, "idle_carry_override_monk")
                walk_id = (carry.get("dead_fish") or {}).get("walking_graphic", -1)
                export(walk_id, monk_dir, "move_carry_override_monk")

def _definitions(scene, original, destination, catalog, de2_base_dir=None, media_dir=None):
    units = json.loads(gzip.decompress((catalog / 'raw/civilizations/00-gaia.json.gz').read_bytes()))['units']
    graphics = json.loads(gzip.decompress((catalog / 'raw/graphics.json.gz').read_bytes()))
    lookup = _de2_entity_lookups()
    required = {unit['unit_const'] for unit in scene['units']}
    required.update(effect['object_list_unit_id'] for trigger in scene['triggers'] for effect in trigger['effects']
                    if effect['effect_type'] == 11 and effect.get('object_list_unit_id', -1) >= 0)
    required.update((38, 65, 74, 83, 96, 126, 293, 594, 600, 705))
    lines = ['!version 0.2.0',
             'import de2_base.data.game_entity.generic.bird.bird as bird',
             'import de2_base.data.game_entity.generic.deer.deer as deer',
             'import de2_base.data.game_entity.generic.sheep.sheep as sheep',
             'import de2_base.data.game_entity.generic.cliff.cliff as cliff',
             'import de2_base.data.game_entity.generic.forest_tree.forest_tree as forest',
             'import de2_base.data.game_entity.generic.house.house as house',
             'import de2_base.data.game_entity.generic.archer.archer as archer',
             'import de2_base.data.game_entity.generic.archer.projectiles.archer_projectiles as archer_proj',
             'import de2_base.data.game_entity.generic.galley.galley as galley',
             'import de2_base.data.game_entity.generic.galley.projectiles.galley_projectiles as galley_proj',
             'import de2_base.data.effect.discrete.flat_attribute_change.min_damage as min_damage',
             'import de2_base.data.util.attribute.types as de2_base_attribute',
             'import de2_base.data.util.attribute_change_type.types as de2_base_attr_change_type',
             'import de2_base.data.util.game_entity_type.types as ge_type',
             'import engine.util.game_entity as entity', 'import engine.ability.type as ability',
             'import engine.ability.property.type as property', 'import engine.util.graphics as graphics',
             'import engine.util.patch as patch',
             'import engine.util.attribute as attribute',
             'import engine.util.effect_batch.type as effect_batch_type',
             'import engine.effect.discrete.flat_attribute_change.type as edisc_flac',
             'import de2_base.data.tech.generic.loom.loom as base_tech',
             'import de2_base.data.game_entity.generic.militia.militia as militia', '',
             '# Tracking remains in the source scenario but has no standalone DE2 export.',
             'Tracking(base_tech.Loom):', '    Tech.updates = o{Update}', '',
             '    Update(patch.Patch):', '        Patch.patch = InfantrySight', '',
             '        InfantrySight<militia.Militia.LineOfSight>(patch.NyanPatch):',
             '            LineOfSight.range += 2.0']
    media = media_dir or (destination / 'original_entity_graphics')
    media.mkdir(parents=True, exist_ok=True)
    de2_base = de2_base_dir or (destination.parents[2] / 'de2_base')
    result = {}
    for identifier in sorted(required):
        unit = units[identifier]
        graphic_id = unit['standing_graphic'][0]
        has_sld = _has_sld(original, graphics, graphic_id)
        wildlife = _wildlife_kind(unit)
        if wildlife and has_sld:
            fqon = f'{PREFIX}.Unit{identifier}'
            lines.extend(_animal_definition(identifier, unit, wildlife, original, graphics, media))
        elif identifier in lookup and (
            (de2_base / f'data/game_entity/generic/{lookup[identifier][1]}/{lookup[identifier][1]}.nyan').is_file()
            and (
                not has_sld
                or (de2_base / f'data/game_entity/generic/{lookup[identifier][1]}/graphics/idle_{lookup[identifier][1]}.sprite').is_file()
            )
        ):
            name, folder = lookup[identifier]
            fqon = f'de2_base.data.game_entity.generic.{folder}.{folder}.{name}'
        else:
            fqon = f'{PREFIX}.Unit{identifier}'
            if not has_sld:
                lines.extend(('', f'Unit{identifier}(entity.GameEntity):',
                              '    GameEntity.types = {}', '    GameEntity.abilities = {}',
                              '    GameEntity.modifiers = {}', '    GameEntity.variants = {}'))
            elif unit['class_'] == 15:
                sprite = _sprite(original, graphics[graphic_id], media, graphics=graphics)
                lines.extend(('', f'Unit{identifier}(forest.ForestTree):',
                              '    GameEntity.abilities = {' + ', '.join('forest.ForestTree.' + name for name in ('Death', 'Collision', 'Live', 'Named', 'Resistance', 'TerrainRequirement', 'Visibility', 'Selectable', 'Pathable', 'Harvestable')) + ', Idle}',
                              '    GameEntity.variants = {}', '',
                              '    Idle(ability.Idle):', '        Ability.properties = {property.Animated: Animated}', '',
                              '        Animated(property.Animated):', '            Animated.animations = {Animation}', '',
                              '            Animation(graphics.Animation):', f'                Animation.sprite = "{sprite}"'))
            elif unit.get('selection_effect', 2) != 2 and unit['type'] == 70:
                lines.extend(_unit_definition(identifier, unit, units, original, graphics, media))
            elif unit.get('selection_effect', 2) != 2 and unit['type'] == 80:
                lines.extend(_building_definition(identifier, unit, original, graphics, media))
            else:
                sprite = _sprite(original, graphics[graphic_id], media, graphics=graphics)
                lines.extend(('', f'Unit{identifier}(cliff.Cliff):',
                              '    GameEntity.abilities = {Idle, cliff.Cliff.Visibility}',
                              '    GameEntity.variants = {}', '',
                              '    Idle(ability.Idle):', '        Ability.properties = {property.Animated: Animated}', '',
                              '        Animated(property.Animated):', '            Animated.animations = {Animation}', '',
                              '            Animation(graphics.Animation):', f'                Animation.sprite = "{sprite}"'))
        object_type = 2 if unit['type'] == 80 else 3 if unit['class_'] == 4 else 4 if unit['type'] == 70 and unit['class_'] not in (9, 10, 11, 38, 42) else 1
        graphic = graphics[graphic_id] if 0 <= graphic_id < len(graphics) and graphics[graphic_id] else None
        result[str(identifier)] = {'fqon': fqon, 'class': unit['class_'], 'object_type': object_type,
                                   'unit_type': unit['type'], 'sight': unit['line_of_sight'],
                                   'capturable': (unit['type'] == 80 or object_type in (3, 4)) and unit['class_'] != 42,
                                   'radius_x': unit['collision_size_x'], 'radius_y': unit['collision_size_y']}
        if graphic and graphic.get('frame_count', 1) == 1 and graphic.get('angle_count', 1) > 1 and (unit.get('speed') or 0) == 0:
            result[str(identifier)]['facet_count'] = graphic['angle_count']
        if wildlife:
            result[str(identifier)]['wildlife'] = {'kind': wildlife, 'speed': unit['speed']}
    (destination / 'original_entities.nyan').write_text('\n'.join(lines) + '\n')
    return result


def _hud_icons(original: Path, destination: Path, catalog: Path, definitions: dict[str, dict], hud_dir: Path | None = None, tech_fqons: dict[int, str] | None = None) -> None:
    """Prepare original portraits and action subjects without a runtime DAT reader."""
    from scripts.tech_tree.catalog import IconExporter

    exporter = IconExporter(original, hud_dir or (destination / "hud"))
    actions = original / "widgetui/textures/ingame/actions"
    for command, identifier in (("stop", 3), ("cancel", 0), ("pack", 16), ("unpack", 17)):
        source = actions / f"{identifier:03d}_.png"
        target = exporter.output / f"command.{command}.png"
        if source.is_file():
            exporter.export_image(source, target)
        else:
            target.unlink(missing_ok=True)
    units = json.loads(gzip.decompress((catalog / "raw/civilizations/00-gaia.json.gz").read_bytes()))["units"]
    technologies = json.loads(gzip.decompress((catalog / "raw/technologies.json.gz").read_bytes()))
    subjects = {}
    unit_lookups = _de2_unit_lookups()
    building_lookups = _de2_building_lookups()
    tech_lookups = _de2_tech_lookups()
    for identifier, (name, folder) in (unit_lookups | building_lookups).items():
        if not (0 <= identifier < len(units)) or not units[identifier]:
            continue
        subjects[f"de2_base.data.game_entity.generic.{folder}.{folder}.{name}"] = (
            units[identifier]["icon_id"],
            "building" if units[identifier]["type"] == 80 else "unit",
        )
    subjects["de2_base.data.game_entity.generic.villager.villager.Villager"] = (units[83]["icon_id"], "unit")
    for identifier, definition in definitions.items():
        unit = units[int(identifier)]
        subjects[definition["fqon"]] = (unit["icon_id"], "building" if unit["type"] == 80 else "unit")
    for identifier, (name, folder) in tech_lookups.items():
        if not (0 <= identifier < len(technologies)) or not technologies[identifier]:
            continue
        fqon = tech_fqons[identifier] if tech_fqons else f"de2_base.data.tech.generic.{folder}.{folder}.{name}"
        subjects[fqon] = (
            technologies[identifier]["icon_id"],
            "technology",
        )
    for subject, (icon_id, kind) in sorted(subjects.items()):
        target = exporter.output / f"{subject}.png"
        if icon_id < 0:
            target.unlink(missing_ok=True)
            continue
        if icon := exporter.icon(icon_id, kind):
            image = (exporter.output / icon).read_bytes()
            if not target.is_file() or target.read_bytes() != image:
                target.write_bytes(image)
        else:
            target.unlink(missing_ok=True)


def _civilization_actions(catalog, civilization, tech_fqons: dict[int, str] | None = None):
    metadata = json.loads(gzip.decompress((catalog / 'raw/civilization_metadata.json.gz').read_bytes()))
    record = next((item for item in metadata if item['data_name'] == civilization), None)
    if record is None:
        raise ValueError(f'Unknown source civilization: {civilization}')
    slug = record['internal_name'].lower().replace(' ', '-')
    matches = list((catalog / 'civilizations').glob(f'*-{slug}.json'))
    if len(matches) != 1:
        raise ValueError(f'Missing exported civilization availability: {civilization}')
    nodes = json.loads(matches[0].read_text())['nodes']
    units = _de2_unit_lookups() | _de2_building_lookups()
    techs = _de2_tech_lookups()
    allowed = set()
    for node in nodes:
        if not node['available']:
            continue
        technology = node['kind'] == 'technology'
        if technology and tech_fqons and node['genie_id'] in tech_fqons:
            allowed.add(tech_fqons[node['genie_id']])
            continue
        definition = (techs if technology else units).get(node['genie_id'])
        if definition:
            name, folder = definition
            namespace = 'tech' if technology else 'game_entity'
            allowed.add(f'de2_base.data.{namespace}.generic.{folder}.{folder}.{name}')
    return sorted(allowed)


def _placement_rotation(unit: dict, definition: dict) -> float:
    """Convert static multi-variant facet indices into sprite direction radians."""
    facet_count = definition.get('facet_count', 0)
    if facet_count > 1:
        facet = int(unit.get('initial_animation_frame', round(unit['rotation']))) % facet_count
        angle_deg = int((270 + facet * 360 / facet_count) % 360)
        return math.radians(angle_deg)
    return float(unit['rotation'])


def original_scene(template, mission, original, destination, catalog, de2_base_dir=None, shared_media_dir=None):
    scene = json.loads(mission.read_text()) if isinstance(mission, Path) else mission
    media_dir = (shared_media_dir / 'original_entity_graphics') if shared_media_dir else None
    terrain_dir = (shared_media_dir / 'original_terrain_graphics') if shared_media_dir else None
    hud_dir = (shared_media_dir / 'hud') if shared_media_dir else None
    base = de2_base_dir or (destination.parents[2] / 'de2_base')
    prepare_gameplay_graphics(original, base, catalog, {player['civilization'] for player in scene['players'] if player['active']})
    definitions = _definitions(scene, original, destination, catalog, de2_base_dir=de2_base_dir, media_dir=media_dir)
    tech_lookups = _de2_tech_lookups()
    tech_fqons = _resolve_tech_fqons(base, tech_lookups)
    _hud_icons(original, destination, catalog, definitions, hud_dir=hud_dir, tech_fqons=tech_fqons)
    # Reserve player 2 for Gaia, preserving other slots if a later scene uses them.
    remap = {0: 2, 1: 0, 2: 1, **{index: index for index in range(3, 9)}}
    active = {0, 1} | {unit['player'] for unit in scene['units']}
    active |= {index for index, player in enumerate(scene['players']) if player['active']}
    players = []
    source_players = []
    entity_lookups = _de2_unit_lookups() | _de2_building_lookups()
    for index in sorted(active):
        player = scene['players'][index]
        owner = remap[index]
        values = tuple((f'de2_base.data.util.resource.types.{resource}', player[resource.lower()]) for resource in RESOURCE_NAMES)
        players.append(PlayerDefinition(owner, player['tribe_name'] or ('Gaia' if index == 0 else f'Player {index}'), values))
        disabled = []
        for identifier in (player.get('disabled_techs') or []):
            if identifier in tech_fqons:
                disabled.append(tech_fqons[identifier])
        for identifier in (player.get('disabled_units') or []) + (player.get('disabled_buildings') or []):
            entry = entity_lookups.get(identifier)
            if entry:
                name, folder = entry
                disabled.append(f'de2_base.data.game_entity.generic.{folder}.{folder}.{name}')
        record = dict(player, runtime_id=owner, disabled_subjects=disabled)
        if index != 0:
            record['allowed_subjects'] = _civilization_actions(catalog, player['civilization'], tech_fqons=tech_fqons)
        source_players.append(record)
    placements = [
        EntityPlacement(
            f"object_{unit['reference_id']}",
            definitions[str(unit['unit_const'])]['fqon'],
            remap[unit['player']],
            (unit['x'], unit['y']),
            _placement_rotation(unit, definitions[str(unit['unit_const'])]),
            {
                'genie_id': unit['unit_const'],
                'height': unit['z'],
                'source_id': unit['reference_id'],
                **({'garrisoned_in_id': unit['garrisoned_in_id']} if unit.get('garrisoned_in_id', -1) >= 0 else {}),
            },
        )
        for unit in scene['units']
    ]
    triggers = []
    for trigger in scene['triggers']:
        conditions = tuple(TriggerCondition('AoE2Condition', args=dict(condition, parent=trigger['trigger_id']))
                           for condition in trigger['conditions'])
        order = trigger['effect_order'] or list(range(len(trigger['effects'])))
        effects = tuple(TriggerEffect('AoE2Effect', args=dict(trigger['effects'][index], parent=trigger['trigger_id']))
                        for index in order)
        triggers.append(TriggerDefinition(f"original.{trigger['trigger_id']}", bool(trigger['enabled']),
                                          bool(trigger['looping']), 0, conditions, effects))
    terrain = {'width': scene['width'], 'height': scene['height'],
               'terrain_ids': [tile['terrain_id'] for tile in scene['terrain']],
               'elevation': [tile['elevation'] for tile in scene['terrain']]}
    diplomacy = []
    for a in sorted(active):
        for b in sorted(active):
            if a == b:
                continue
            row = scene['players'][a].get('diplomacy') or []
            raw_stance = row[b - 1] if 0 <= b - 1 < len(row) else 1
            stance = 'neutral' if 0 in (a, b) else {0: 'ally', 1: 'neutral', 3: 'enemy'}.get(raw_stance, 'neutral')
            diplomacy.append((remap[a], remap[b], stance))
    match = __import__('re').search(r'_(\d+)\.', scene['source_file'])
    number = int(match.group(1)) if match else 1
    metadata = {'mission': number, 'source_sha256': scene['source_sha256'], 'players': source_players,
                'gameplay_metadata_version': GAMEPLAY_METADATA_VERSION,
                'ai_test_variant': scene.get('ai_test_variant', 'original'),
                'definitions': definitions,
                'technologies': {str(identifier): fqon for identifier, fqon in tech_fqons.items()},
                'player_map': {str(key): value for key, value in remap.items()},
                'variables': scene.get('variables', []),
                'triggers': [{key: value for key, value in trigger.items() if key not in ('conditions', 'effects', 'new_effect', 'new_condition')} for trigger in scene['triggers']],
                'objects': {str(unit['reference_id']): unit['unit_const'] for unit in scene['units']}}
    metadata['technologies']['90'] = f'{PREFIX}.Tracking'
    source_units = json.loads(
        gzip.decompress((catalog / 'raw/civilizations/00-gaia.json.gz').read_bytes())
    )['units']
    metadata['command_categories'] = _command_categories(source_units)
    raw_terrain = catalog / 'raw/globals.json.gz'
    terrain_definitions = json.loads(gzip.decompress(raw_terrain.read_bytes()))['terrain_block']['terrains']
    return replace(template, id=f'ww_mission{number}_original', source='original-aoe2scenario', source_file=scene['source_file'],
                   map=convert_terrain(terrain, original / 'resources/_common/terrain/textures/2x',
                                       destination, terrain_definitions, graphics_dir=terrain_dir),
                   players=players, placements=placements, areas=[], triggers=triggers,
                   victory=VictoryDefinition('original-triggers'), diplomacy=tuple(diplomacy), fog_of_war=True,
                   original_scenario=metadata)
