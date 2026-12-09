# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Desktop launcher for the native engine, test suites and asset converter."""

from __future__ import annotations

import argparse
import codecs
import json
import os
import queue
import re
import shlex
import signal
import subprocess
import sys
import threading
from copy import deepcopy
from dataclasses import asdict, dataclass, fields
from dataclasses import field as dataclass_field
from datetime import datetime
from pathlib import Path
from secrets import randbelow
from tempfile import TemporaryDirectory
from typing import Any, Callable

ROOT = Path(__file__).resolve().parents[1]
if __name__ == "__main__":
    sys.path.insert(0, str(ROOT))

from openage.scenario import random_map  # noqa: E402 - direct launcher execution needs the source root

STANDARD_GAME = "标准游戏"
SETTINGS = ROOT / "logs/launcher/settings.json"
CAMPAIGN_CATALOG = ROOT / "assets/converted/campaigns/catalog.json"
BUILTIN_CATEGORY = "内置默认与 Wallace 教学"
RUN = ROOT / "bin" / ("run.exe" if os.name == "nt" else "run")
GAME_MODES = {
    STANDARD_GAME: "standard",
    "项目默认": "engine",
    "Wallace 第 1 关 · Marching and Fighting": "marching",
    "Wallace 第 2 关 · Feeding the Army": "feeding",
    "Wallace 原版地形预览": "terrain",
    "当前已安装的 Wallace 场景": "installed",
}
AI_STRATEGIES = ("hd_reference", "hd_3_5_ai", "hd_3_6_ai")
AI_DIFFICULTIES = {
    "最简单": "easiest",
    "简单": "easy",
    "中等": "moderate",
    "困难": "hard",
    "最难": "hardest",
    "极限": "extreme",
}
AI_SWITCHES = {
    "economy": "经济与生产",
    "construction": "建造",
    "economy_buildings": "经济建筑规划",
    "military_buildings": "军事建筑规划",
    "research": "科技研究",
    "scouting": "侦察",
    "defense": "防守",
    "attacks": "主动进攻",
    "retreat": "撤退",
    "trade": "市场与贸易",
    "tribute": "主动进贡",
    "resign": "自动投降",
}
AI_NUMBERS = {
    "workers": ("村民目标", 0, 1000, 1),
    "army": ("军队目标", 0, 1000, 1),
    "actions_per_minute": ("每分钟下令", 1, 600, 1),
    "actions_per_second": ("每秒下令", 1, 9, 1),
    "reaction_ms": ("反应延迟 (ms)", 100, 60000, 50),
    "seed": ("随机种子", 0, 2147483647, 1),
    "max_orders": ("日志保留条数", 1, 100000, 100),
}
RESOURCE_LABELS = {"food": "食物", "wood": "木材", "gold": "黄金", "stone": "石料"}
VICTORY_LABELS = {
    "original-triggers": "原版关卡目标",
    "objective-driven": "关卡目标",
    "resource-stockpile": "资源收集",
    "defeat-enemy": "消灭指定目标",
}
TEST_SUITES = (
    "综合测试:自动测试 + Wallace 无头回归",
    "全部自动测试",
    "文本快照回归",
    "Wallace 无头回归",
    "Wallace 启动验证(会打开游戏窗口)",
    "指定测试 / 前缀",
    "模拟演示(指定 ID)",
    "列出测试与演示",
)


@dataclass
class Options:
    """Shared launch inputs, persisted only when the user saves settings."""

    executable: str = str(RUN)
    build_dir: str = str(ROOT / "bin")
    build_first: bool = False
    asset_dir: str = ""
    cfg_dir: str = ""
    verbose: bool = False
    game_mode: str = next(label for label, mode in GAME_MODES.items() if mode == "marching")
    width: int = 1280
    height: int = 720
    window_mode: str = "windowed"
    vsync: bool = False
    gl_debug: bool = False
    headless: bool = False
    ignore_user_input: bool = False
    modpacks: str = ""
    campaign_category: str = BUILTIN_CATEGORY
    campaign_id: str = ""
    mission_id: str = ""
    source_save: str = ""
    terrain_dir: str = ""
    standard_template: str = next(iter(random_map.TEMPLATES))
    standard_seed: str = "1"
    standard_size: int = 96
    standard_abundance: str = "标准"
    standard_players: int = 2
    suite: str = TEST_SUITES[0]
    have_assets: bool = False
    update_golden: bool = False
    golden_jobs: int = 1
    golden_timings: bool = False
    test_name: str = "testing.snapshot.headless_regression"
    demo_id: int = 7
    source_dir: str = ""
    output_dir: str = str(ROOT / "assets")
    jobs: int = 2
    compression: int = 2
    low_memory: bool = True
    no_media: bool = False
    no_sounds: bool = False
    no_graphics: bool = False
    export_api: bool = False
    ai: dict[str, Any] = dataclass_field(default_factory=dict)


@dataclass
class AiScene:
    """Selectable runtime slots and the selected map's authored rules."""

    key: str
    slots: dict[int, str]
    instances: dict[int, dict[str, str]] = dataclass_field(default_factory=dict)
    map_size: tuple[int, int] | None = None
    victory: str = ""
    fog: bool | None = None
    allied_vision: bool | None = None
    civilizations: dict[int, str] = dataclass_field(default_factory=dict)
    starting_resources: dict[int, dict[str, int]] = dataclass_field(default_factory=dict)


def game_choices(catalog: dict[str, Any]) -> dict[str, dict[str, str]]:
    """Return launchable maps and missions for the setup selector."""
    choices = {
        label: {"game_mode": label, "campaign_category": BUILTIN_CATEGORY}
        for label in GAME_MODES
    }
    categories = {item["id"]: item["title"] for item in catalog.get("categories", [])}
    for campaign in catalog.get("campaigns", []):
        category = categories.get(campaign["category"])
        if not category:
            continue
        for mission in campaign.get("missions", []):
            if mission.get("status") != "converted":
                continue
            label = f"{campaign['title']} · {mission['title']}"
            if label in choices:
                label += f" ({campaign['id']}/{mission['id']})"
            choices[label] = {
                "campaign_category": category,
                "campaign_id": campaign["id"],
                "mission_id": mission["id"],
            }
    return choices


def map_dimensions(data: dict[str, Any]) -> tuple[int, int] | None:
    """Read the width and height from a map header."""
    width, height = data.get("width"), data.get("height")
    return (width, height) if isinstance(width, int) and isinstance(height, int) else None


def original_opening(scene: AiScene, player: int, source: dict[str, Any]) -> None:
    """Use the original slot metadata that the runtime applies at startup."""
    civilization = source.get("civilization")
    if isinstance(civilization, str) and civilization:
        scene.civilizations[player] = civilization.removesuffix("-CIV").replace("_", " ").title()
    scene.starting_resources[player] = {
        key: source[key] for key in RESOURCE_LABELS if type(source.get(key)) is int
    }


def ai_scene_key(options: Options) -> str:
    """Use the selected mission identity, so slot assignments stay with their map."""
    if options.campaign_category and options.campaign_category != BUILTIN_CATEGORY:
        return f"campaign/{options.campaign_id}/{options.mission_id}"
    return GAME_MODES.get(options.game_mode, "")


def standard_settings(options: Options) -> tuple[int, int, str, int, str]:
    """Resolve the selected Standard Game options for the map generator."""
    try:
        seed = int(options.standard_seed)
    except ValueError as error:
        raise ValueError("地图种子必须为整数。") from error
    settings = (
        seed, options.standard_size, options.standard_abundance, options.standard_players,
        options.standard_template,
    )
    random_map.validate_settings(*settings)
    return settings


def default_ai_profile(scene: AiScene, player: int) -> dict[str, Any]:
    opponent = scene.key == "standard" and player != 0
    return {
        "enabled": opponent,
        "strategy": "hd_3_6_ai" if opponent else AI_STRATEGIES[0],
        "difficulty": "moderate",
    }


def load_ai_scene(options: Options) -> AiScene:
    """Read player slots from the mission pack or the matching Wallace source."""
    key = ai_scene_key(options)
    if key == "standard":
        players = range(options.standard_players)
        return AiScene(
            key,
            {i: f"玩家 {i + 1}" if i else "本机玩家" for i in players},
            map_size=(options.standard_size, options.standard_size),
            victory="摧毁所有对手的起始城镇中心",
            fog=True,
            allied_vision=False,
            civilizations=dict.fromkeys(players, "通用文明"),
            starting_resources=dict.fromkeys(players, random_map.STARTING_RESOURCES),
        )
    if key == "engine":
        return AiScene(key, {0: "本机玩家"}, victory="自由测试")
    if key == "terrain" or not key:
        return AiScene(key, {})
    installed = ROOT / "assets/converted/ww_mvp/campaign/william_wallace/scenario.json"
    if key.startswith("campaign/"):
        path = (
            ROOT / "assets/converted/campaigns" / options.campaign_id / options.mission_id / "scenario.json"
        )
    else:
        path = installed
    scenario = json.loads(path.read_text(encoding="utf-8"))["ScenarioDefinition"] if path.is_file() else {}
    original = scenario.get("original_scenario") or {}
    if key == "installed" and scenario:
        key = f"installed/{scenario.get('id', '')}/{scenario.get('source_file', '')}"
    if key in ("marching", "feeding"):
        mission = 1 if key == "marching" else 2
        source_file = f"1_Wallace_{mission}.aoe2scenario"
        if scenario.get("source_file") != source_file or original.get("mission") != mission:
            source = ROOT / f"logs/wallace-original/mission-{mission}.json"
            if not source.is_file():
                return AiScene(key, {0: "Scots", 1: "English"} if mission == 1 else {0: "Scots"})
            data = json.loads(source.read_text(encoding="utf-8"))
            runtime_players = {1: 0, 2: 1}
            present = {unit["player"] for unit in data["units"]}
            slots = {
                runtime_players.get(player["player_id"], player["player_id"]): player.get("tribe_name")
                or f"玩家 {player['player_id']}"
                for player in data["players"]
                if player["player_id"] != 0
                and (player["player_id"] == 1 or player["active"] or player["player_id"] in present)
            }
            instances: dict[int, dict[str, str]] = {}
            for unit in data["units"]:
                owner = unit["player"]
                if owner:
                    runtime = runtime_players.get(owner, owner)
                    instances.setdefault(runtime, {})[f"object_{unit['reference_id']}"] = (
                        f"单位类型 {unit['unit_const']}"
                    )
            result = AiScene(
                key,
                dict(sorted(slots.items())),
                instances,
                map_size=map_dimensions(data),
                victory="original-triggers",
                fog=True,
            )
            for source_player in data["players"]:
                source_id = source_player["player_id"]
                runtime = runtime_players.get(source_id, source_id)
                if source_id and runtime in slots:
                    original_opening(result, runtime, source_player)
            return result
    gaia = {player["runtime_id"] for player in original.get("players", []) if player["player_id"] == 0}
    slots = {
        item["PlayerDefinition.player_id"]: item["PlayerDefinition.name"]
        for item in scenario.get("players", [])
        if item["PlayerDefinition.player_id"] not in gaia and item["PlayerDefinition.name"].lower() != "gaia"
    }
    instances = {}
    for placement in scenario.get("EntityPlacement", []):
        owner = placement["PlayerId"]
        if owner in slots:
            definition = placement["entity_definition_fqon"].rsplit(".", 1)[-1]
            instances.setdefault(owner, {})[placement["ScenarioObjectId"]] = definition
    result = AiScene(
        key,
        dict(sorted(slots.items())),
        instances,
        map_size=map_dimensions(scenario.get("MapDefinition", {})),
        victory=scenario.get("VictoryDefinition", {}).get("kind", ""),
        fog=scenario.get("fog_of_war"),
        allied_vision=scenario.get("share_allied_vision"),
    )
    for item in scenario.get("players", []):
        player = item["PlayerDefinition.player_id"]
        if player in slots:
            result.starting_resources[player] = {
                fqon.rsplit(".", 1)[-1].lower(): amount
                for fqon, amount in item.get("PlayerDefinition.starting_resources", [])
            }
    for record in original.get("players", []):
        if record["runtime_id"] in slots:
            original_opening(result, record["runtime_id"], record)
    return result


def build_ai_config(options: Options) -> dict[str, Any] | None:
    """Resolve launcher selections into the engine's AI JSON schema."""
    key = ai_scene_key(options)
    if not options.ai and key != "standard":
        return None
    scene = load_ai_scene(options) if key in ("installed", "standard") else None
    selected = options.ai.get(scene.key if scene else key, {})
    assignments = selected.get("players", {})
    if scene and scene.key == "standard":
        assignments = {
            str(player): assignments.get(str(player), default_ai_profile(scene, player))
            for player in scene.slots
        }
    active = {slot: profile for slot, profile in assignments.items() if profile.get("enabled")}
    population = selected.get("population_limit")
    if not active and population is None:
        return None
    scene = scene or load_ai_scene(options)
    profiles = []
    for slot, preferences in sorted(active.items(), key=lambda item: int(item[0])):
        player = int(slot)
        if player not in scene.slots:
            raise ValueError(f"所选关卡没有玩家槽位 {player}。请检查 AI 设置。")
        profile = {key: value for key, value in preferences.items() if key not in ("enabled", "mission_file")}
        if (
            profile.get("strategy") not in AI_STRATEGIES
            or profile.get("difficulty") not in AI_DIFFICULTIES.values()
        ):
            raise ValueError(f"玩家 {player} 的 AI 策略或难度无效。")
        unknown = set(profile.get("protected_instances", [])) - scene.instances.get(player, {}).keys()
        if unknown:
            raise ValueError(f"玩家 {player} 的保护单位已不在当前关卡 ({', '.join(sorted(unknown))})。")
        if mission_file := preferences.get("mission_file"):
            mission = json.loads(Path(mission_file).read_text(encoding="utf-8"))
            if not isinstance(mission, dict) or not isinstance(mission.get("tasks"), list):
                raise ValueError(f"AI 任务方案 {mission_file} 必须包含 tasks 列表。")
            profile["mission"] = mission
        profiles.append({"player": player, **profile})
    config: dict[str, Any] = {"players": profiles}
    if population is not None:
        if not scene.slots or type(population) is not int or population < 1:
            raise ValueError("请选择可用关卡并设置正整数人口上限。")
        config["population_limit"] = population
    return config


def create_ai_panel(parent, selections: dict[str, Any], get_options: Callable[[], Options]):
    """Edit the selected mission's computer players using Tk selection controls."""
    import tkinter as tk
    from tkinter import filedialog, ttk

    scene = AiScene("", {})
    slots: dict[str, int] = {}
    updating = False
    slot = tk.StringVar()
    status = tk.StringVar()
    map_info = tk.StringVar()
    rules = ttk.LabelFrame(parent, text="地图与规则", padding=6)
    rules.pack(fill="x", pady=(0, 5))
    ttk.Label(rules, textvariable=map_info, wraplength=790).pack(anchor="w")
    ttk.Label(rules, text="战役的地图规则、文明和初始资源由选中的关卡决定。").pack(anchor="w", pady=(3, 0))
    players = ttk.LabelFrame(parent, text="玩家设置", padding=6)
    players.pack(fill="x")
    setup = ttk.Frame(players)
    setup.pack(fill="x")
    ttk.Label(setup, text="玩家槽位").pack(side="left", padx=(0, 6))
    slot_picker = ttk.Combobox(setup, state="readonly", textvariable=slot, width=27)
    slot_picker.pack(side="left")
    cap_override = tk.BooleanVar()
    cap = tk.StringVar(value="200")
    cap_toggle = ttk.Checkbutton(setup, text="自定义人口上限", variable=cap_override)
    cap_toggle.pack(side="left", padx=(16, 4))
    cap_widget = ttk.Spinbox(setup, from_=1, to=1000, textvariable=cap, width=6, state="readonly")
    cap_widget.pack(side="left")
    opening = tk.StringVar()
    ttk.Label(players, textvariable=opening, wraplength=760).pack(fill="x", pady=(6, 2))
    ttk.Label(players, textvariable=status, wraplength=760).pack(fill="x", pady=(2, 4))

    editor = ttk.Frame(players)
    editor.pack(fill="x")
    enabled = tk.BooleanVar()
    strategy = tk.StringVar(value=AI_STRATEGIES[0])
    difficulty = tk.StringVar(value="中等")
    basic = ttk.Frame(editor)
    basic.pack(fill="x")
    ttk.Checkbutton(basic, text="由 AI 控制此玩家", variable=enabled).pack(side="left")
    ttk.Label(basic, text="策略").pack(side="left", padx=(14, 4))
    strategy_picker = ttk.Combobox(
        basic, state="readonly", textvariable=strategy, values=AI_STRATEGIES, width=17
    )
    strategy_picker.pack(side="left")
    ttk.Label(basic, text="难度").pack(side="left", padx=(14, 4))
    difficulty_picker = ttk.Combobox(
        basic, state="readonly", textvariable=difficulty, values=list(AI_DIFFICULTIES), width=8
    )
    difficulty_picker.pack(side="left")

    behaviors = ttk.LabelFrame(editor, text="行为开关", padding=6)
    behaviors.pack(fill="x", pady=(7, 4))
    switches = {}
    switch_pickers = []
    for index, (name, label) in enumerate(AI_SWITCHES.items()):
        row, column = divmod(index, 4)
        switches[name] = tk.StringVar(value="默认")
        ttk.Label(behaviors, text=label).grid(row=row, column=column * 2, sticky="w", padx=(4, 2))
        picker = ttk.Combobox(
            behaviors, textvariable=switches[name], values=("默认", "开启", "关闭"), state="readonly", width=5
        )
        picker.grid(row=row, column=column * 2 + 1, sticky="w", padx=(0, 9), pady=2)
        switch_pickers.append(picker)

    targets = ttk.LabelFrame(editor, text="数值覆盖", padding=6)
    targets.pack(fill="x", pady=(0, 4))
    numbers = {}
    for index, (name, (label, low, high, step)) in enumerate(AI_NUMBERS.items()):
        row, column = divmod(index, 4)
        override, value = tk.BooleanVar(), tk.StringVar(value=str(low))
        toggle = ttk.Checkbutton(targets, text=label, variable=override)
        toggle.grid(row=row * 2, column=column, sticky="w", padx=5)
        widget = ttk.Spinbox(
            targets, from_=low, to=high, increment=step, state="readonly", width=10, textvariable=value
        )
        widget.grid(row=row * 2 + 1, column=column, sticky="w", padx=6, pady=(0, 4))
        numbers[name] = (override, value, toggle, widget)
    ttk.Label(targets, text="取消勾选时使用策略和难度默认值。").grid(row=3, column=3, sticky="w")

    mission_file = tk.StringVar()
    protection: list[str] = []
    campaign = ttk.Frame(editor)
    campaign.pack(fill="x")

    def choose_protection():
        available = scene.instances.get(slots[slot.get()], {})
        dialog = tk.Toplevel(parent)
        dialog.title("选择保护单位")
        dialog.transient(parent.winfo_toplevel())
        dialog.grab_set()
        frame = ttk.Frame(dialog, padding=10)
        frame.pack(fill="both", expand=True)
        ttk.Label(frame, text="选中的单位不会由 AI 下令。可多选。").pack(anchor="w")
        holder = ttk.Frame(frame)
        holder.pack(fill="both", expand=True, pady=5)
        box = tk.Listbox(holder, selectmode="multiple", height=12, width=52, exportselection=False)
        scrollbar = ttk.Scrollbar(holder, orient="vertical", command=box.yview)
        box.configure(yscrollcommand=scrollbar.set)
        scrollbar.pack(side="right", fill="y")
        box.pack(side="left", fill="both", expand=True)
        lookup = list(available)
        for index, name in enumerate(lookup):
            box.insert("end", f"{available[name]}  ·  {name}")
            if name in protection:
                box.selection_set(index)

        def accept():
            protection[:] = [lookup[index] for index in box.curselection()]
            update()
            dialog.destroy()

        ttk.Button(frame, text="确定", command=accept).pack(side="right")
        ttk.Button(frame, text="取消", command=dialog.destroy).pack(side="right", padx=5)

    def choose_mission():
        path = filedialog.askopenfilename(parent=parent, filetypes=[("JSON 任务方案", "*.json")])
        if path:
            mission_file.set(path)

    protection_button = ttk.Button(campaign, command=choose_protection)
    protection_button.pack(side="left")
    mission_button = ttk.Button(campaign, text="选择任务方案…", command=choose_mission)
    mission_button.pack(side="left", padx=(6, 0))
    clear_button = ttk.Button(campaign, text="清除方案", command=lambda: mission_file.set(""))
    clear_button.pack(side="left", padx=6)
    mission_name = ttk.Label(campaign, width=32)
    mission_name.pack(side="left")

    def update(*_args):
        if updating or slot.get() not in slots:
            return
        player = slots[slot.get()]
        selected = selections.setdefault(scene.key, {})
        if cap_override.get():
            selected["population_limit"] = int(cap.get())
        else:
            selected.pop("population_limit", None)
        cap_widget.configure(state="readonly" if cap_override.get() else "disabled")
        profile: dict[str, Any] = {
            "enabled": enabled.get(),
            "strategy": strategy.get(),
            "difficulty": AI_DIFFICULTIES[difficulty.get()],
        }
        for name, variable in switches.items():
            if variable.get() != "默认":
                profile[name] = variable.get() == "开启"
        for name, (override, value, toggle, widget) in numbers.items():
            toggle.configure(state="normal" if enabled.get() else "disabled")
            widget.configure(state="readonly" if enabled.get() and override.get() else "disabled")
            if override.get():
                profile[name] = int(value.get())
        for widget in (strategy_picker, difficulty_picker, *switch_pickers):
            widget.configure(state="readonly" if enabled.get() else "disabled")
        if protection:
            profile["protected_instances"] = protection.copy()
        if mission_file.get():
            profile["mission_file"] = mission_file.get()
        protection_button.configure(
            text=f"保护单位… ({len(protection)})",
            state="normal" if enabled.get() and scene.instances.get(player) else "disabled",
        )
        mission_button.configure(state="normal" if enabled.get() and scene.key != "engine" else "disabled")
        clear_button.configure(state="normal" if enabled.get() and mission_file.get() else "disabled")
        mission_name.configure(text=Path(mission_file.get()).name if mission_file.get() else "无任务方案")
        selected.setdefault("players", {})[str(player)] = profile
        count = sum(
            selected["players"].get(str(pid), default_ai_profile(scene, pid))["enabled"]
            for pid in scene.slots
        )
        status.set(f"已启用 {count} 个 AI。本机槽位启用后也会收到 AI 指令。")

    def show_player(*_args):
        nonlocal updating
        if slot.get() not in slots:
            return
        updating = True
        selected = selections.get(scene.key, {})
        player_id = slots[slot.get()]
        player = selected.get("players", {}).get(str(player_id), default_ai_profile(scene, player_id))
        balances = scene.starting_resources.get(player_id, {})
        resources = "  ".join(
            f"{label} {balances[name]:,}" if name in balances else f"{label} —"
            for name, label in RESOURCE_LABELS.items()
        )
        opening.set(f"文明  {scene.civilizations.get(player_id, '关卡未提供')}    |    初始资源  {resources}")
        enabled.set(player.get("enabled", False))
        strategy.set(player.get("strategy", AI_STRATEGIES[0]))
        difficulty.set(
            next(
                label for label, key in AI_DIFFICULTIES.items() if key == player.get("difficulty", "moderate")
            )
        )
        population = selected.get("population_limit")
        cap_override.set(population is not None)
        cap.set(str(population if population is not None else 200))
        for name, variable in switches.items():
            variable.set(("开启" if player[name] else "关闭") if name in player else "默认")
        for name, (override, value, _, _) in numbers.items():
            suggested = {
                "workers": 20,
                "army": 12,
                "actions_per_minute": 48,
                "actions_per_second": 2,
                "reaction_ms": 1200,
                "seed": 1,
                "max_orders": 10000,
            }[name]
            override.set(name in player)
            value.set(str(player.get(name, suggested)))
        mission_file.set(player.get("mission_file", ""))
        protection[:] = player.get("protected_instances", [])
        updating = False
        update()

    def refresh():
        nonlocal scene, slots
        try:
            current = load_ai_scene(get_options())
        except (KeyError, OSError, ValueError, tk.TclError) as error:
            editor.pack_forget()
            slot_picker.configure(values=(), state="disabled")
            cap_toggle.configure(state="disabled")
            cap_widget.configure(state="disabled")
            opening.set("")
            map_info.set("关卡规则暂不可用")
            status.set(f"无法读取关卡的 AI 槽位 ({error})")
            return
        previous = slot.get() if scene.key == current.key else ""
        scene = current
        size = f"{scene.map_size[0]} x {scene.map_size[1]}" if scene.map_size else "—"
        victory = VICTORY_LABELS.get(scene.victory, scene.victory) or "—"
        visible = {True: "开启", False: "关闭", None: "—"}
        map_info.set(
            f"地图尺寸  {size}    |    战争迷雾  {visible[scene.fog]}    |    "
            f"盟友视野  {visible[scene.allied_vision]}    |    胜利条件  {victory}"
        )
        slots = {
            f"{player} · {name}" + (" (本机)" if player == 0 and scene.key != "engine" else ""): player
            for player, name in scene.slots.items()
        }
        slot_picker.configure(values=list(slots), state="readonly" if slots else "disabled")
        cap_toggle.configure(state="normal" if slots else "disabled")
        if not slots:
            editor.pack_forget()
            slot.set("")
            opening.set("")
            cap_widget.configure(state="disabled")
            status.set("当前选择没有可配置的玩家槽位。请选择已转换的关卡。")
            return
        editor.pack(fill="x")
        slot.set(
            previous
            if previous in slots
            else next((label for label, player in slots.items() if player != 0), next(iter(slots)))
        )
        show_player()

    slot_picker.bind("<<ComboboxSelected>>", show_player)
    for variable in (
        enabled,
        strategy,
        difficulty,
        cap_override,
        cap,
        mission_file,
        *switches.values(),
        *(value for override, value, _, _ in numbers.values()),
        *(override for override, _, _, _ in numbers.values()),
    ):
        variable.trace_add("write", update)
    return refresh


def load_campaign_catalog(path: Path = CAMPAIGN_CATALOG) -> dict[str, Any]:
    """Load converted campaign catalog if present; return empty structure otherwise."""
    if not path.is_file():
        return {"categories": [], "campaigns": []}
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return {"categories": [], "campaigns": []}
    if not isinstance(data, dict):
        return {"categories": [], "campaigns": []}
    return data


def load_options(path: Path) -> Options:
    """Reject corrupt preferences instead of starting with misinterpreted flags."""
    if not path.is_file():
        return Options()
    data = json.loads(path.read_text(encoding="utf-8"))
    defaults = asdict(Options())
    if not isinstance(data, dict) or set(data) - defaults.keys():
        raise ValueError(f"无效的启动器设置: {path}")
    for name, value in data.items():
        if type(value) is not type(defaults[name]):
            raise ValueError(f"设置字段类型错误: {name}")
    for scene in data.get("ai", {}).values():
        if not isinstance(scene, dict) or not isinstance(scene.get("players", {}), dict):
            raise ValueError("AI 设置必须按关卡和玩家保存。")
        population = scene.get("population_limit", 200)
        if type(population) is not int or not 1 <= population <= 1000:
            raise ValueError("AI 设置的人口上限必须在 1-1000 之间。")
        for player, profile in scene.get("players", {}).items():
            if (
                not player.isdecimal()
                or not isinstance(profile, dict)
                or type(profile.get("enabled")) is not bool
                or profile.get("strategy") not in AI_STRATEGIES
                or profile.get("difficulty") not in AI_DIFFICULTIES.values()
            ):
                raise ValueError(f"玩家 {player} 的 AI 设置无效。")
            for name, (_, low, high, _) in AI_NUMBERS.items():
                if name in profile and (type(profile[name]) is not int or not low <= profile[name] <= high):
                    raise ValueError(f"玩家 {player} 的 {name} 设置超出范围。")
            if any(name in profile and type(profile[name]) is not bool for name in AI_SWITCHES):
                raise ValueError(f"玩家 {player} 的 AI 行为开关无效。")
            protected = profile.get("protected_instances", [])
            if (
                not isinstance(protected, list)
                or not all(isinstance(item, str) for item in protected)
                or not isinstance(profile.get("mission_file", ""), str)
            ):
                raise ValueError(f"玩家 {player} 的保护单位或任务方案设置无效。")
    return Options(**data)


def command_text(command: list[str]) -> str:
    """Format for display only; execution always uses an argv list without a shell."""
    return subprocess.list2cmdline(command) if os.name == "nt" else shlex.join(command)


def build_plan(
    options: Options, task: str, ai_config_path: Path | None = None, standard_assets: Path | None = None,
    *, checkpoint: tuple[Path, int] | None = None,
) -> list[list[str]]:
    """Resolve a launch into explicit commands; raise on incompatible settings."""
    executable = str(Path(options.executable).expanduser().resolve())
    common = ["--verbose"] if options.verbose else []
    standard_game = task == "game" and ai_scene_key(options) == "standard"
    asset_dir = str(standard_assets or "<标准游戏临时资源>") if standard_game else options.asset_dir
    for flag, path in (("--asset-dir", asset_dir), ("--cfg-dir", options.cfg_dir)):
        if path:
            common.extend((flag, str(Path(path).expanduser().resolve())))
    plan = []
    if options.build_first or task == "build":
        plan.append(["cmake", "--build", str(Path(options.build_dir).expanduser().resolve())])
    if task == "build":
        return plan
    if task == "game":
        if options.width <= 0 or options.height <= 0:
            raise ValueError("窗口宽高必须为正整数。")
        if options.window_mode not in ("windowed", "borderless", "fullscreen"):
            raise ValueError("未知的窗口模式。")
        if options.game_mode not in GAME_MODES:
            raise ValueError("请选择游戏或 Wallace 关卡。")
        mode = GAME_MODES[options.game_mode]
        game_args = [
            *common,
            "--window-size",
            str(options.width),
            str(options.height),
            "--window-mode",
            options.window_mode,
        ]
        for enabled, flag in (
            (options.vsync, "--vsync"),
            (options.gl_debug, "--gl-debug"),
            (options.headless, "--headless"),
            (options.ignore_user_input, "--ignore-user-input"),
        ):
            if enabled:
                game_args.append(flag)
        if standard_game:
            game_args.extend(("--modpacks", *dict.fromkeys(("de2_base", *options.modpacks.split()))))
        elif options.modpacks.strip():
            game_args.extend(("--modpacks", *options.modpacks.split()))
        if ai_config_path is not None:
            game_args.extend(("--ai-config", str(ai_config_path)))
        if checkpoint is not None:
            source, player = checkpoint
            game_args.extend(("--load-save", str(source), "--save-player", str(player)))
        if options.campaign_category and options.campaign_category != BUILTIN_CATEGORY:
            if options.headless:
                raise ValueError("战役启动需要窗口;无头回归请使用测试页。")
            if executable != str(RUN.resolve()) or options.asset_dir or options.cfg_dir:
                raise ValueError("战役使用项目 bin/run 和默认资源/配置路径,请还原这些设置。")
            if not options.campaign_id or not options.mission_id:
                raise ValueError("请选择具体的战役与关卡。")
            mission_pack = ROOT / "assets/converted/campaigns" / options.campaign_id / options.mission_id
            if not (mission_pack / "scenario.json").is_file():
                raise ValueError(f"所选关卡尚未转换或不支持: {options.campaign_id}/{options.mission_id}")
            plan.append(
                [
                    sys.executable,
                    str(ROOT / "scripts/campaign_launcher.py"),
                    "--campaign",
                    options.campaign_id,
                    "--mission",
                    options.mission_id,
                    "--game-args",
                    *game_args,
                ]
            )
            return plan
        if standard_game:
            standard_settings(options)
            plan.append([
                executable, "main", "--no-convert", "--no-prompts", *game_args,
                "--scenario", "--scenario-fqon", random_map.SCENARIO_FQON, "--player-setup-fqon", "",
            ])
        elif mode == "engine":
            plan.append([executable, "main", "--no-convert", "--no-prompts", *game_args])
        else:
            if options.headless:
                raise ValueError("Wallace 游戏启动需要窗口;无头回归请使用测试页。")
            if executable != str(RUN.resolve()) or options.asset_dir or options.cfg_dir:
                raise ValueError("Wallace 使用项目 bin/run 和默认资源/配置路径,请还原这些设置。")
            if mode == "installed":
                plan.append(["bash", str(ROOT / "scripts/run_ww_mission1.sh"), *game_args])
            else:
                command = [sys.executable, str(ROOT / "scripts/campaign_launcher.py"), "--mode", mode]
                for flag, path in (("--save", options.source_save), ("--terrain-dds", options.terrain_dir)):
                    if path:
                        command.extend((flag, str(Path(path).expanduser().resolve())))
                plan.append([*command, "--game-args", *game_args])
    elif task == "tests":
        if options.golden_jobs < 1:
            raise ValueError("Golden 并行用例数必须为正整数。")
        if options.suite not in TEST_SUITES:
            raise ValueError("请选择测试套件。")
        suite = TEST_SUITES.index(options.suite)
        if options.update_golden and suite not in (0, 1, 2, 5):
            raise ValueError("更新 golden 只适用于自动测试或指定快照测试。")
        if suite in (0, 1, 2, 5, 7):
            command = [executable, "test", *common, "--golden-jobs", str(options.golden_jobs)]
            if options.golden_timings:
                command.append("--golden-timings")
            if suite in (0, 1):
                command.append("--run-all-tests")
                if options.have_assets:
                    command.append("--have-assets")
            elif suite == 2:
                command.append("testing.snapshot.headless_regression")
            elif suite == 5:
                if not options.test_name.strip() or options.test_name.startswith("-"):
                    raise ValueError("请填写测试名称或前缀。")
                command.append(options.test_name.strip())
            else:
                command.append("--list")
            if options.update_golden:
                command.append("--update-golden")
            plan.append(command)
        if suite in (0, 3, 4):
            if executable != str(RUN.resolve()) or options.asset_dir or options.cfg_dir:
                raise ValueError("Wallace 回归脚本固定使用项目 bin/run 和 assets/cfg,请使用默认路径。")
            script = "verify_ww_mission1.sh" if suite == 4 else "p4_4d_regression.sh"
            command = ["bash", str(ROOT / "scripts" / script)]
            if suite != 4:
                command.append("--regression")
            plan.append(command)
        if suite == 6:
            if options.demo_id < 0:
                raise ValueError("演示 ID 不能为负数。")
            plan.append(
                [
                    executable,
                    "test",
                    *common,
                    "--demo",
                    "gamestate.tests.simulation_demo",
                    str(options.demo_id),
                    *(["--asset-dir", options.asset_dir] if options.asset_dir else []),
                    *(["--cfg-dir", options.cfg_dir] if options.cfg_dir else []),
                ]
            )
    elif task == "convert":
        if not options.source_dir.strip():
            raise ValueError("请选择原版游戏安装目录。")
        if not options.output_dir.strip():
            raise ValueError("请选择转换输出的资源根目录。")
        if options.jobs < 1 or options.compression not in range(5):
            raise ValueError("并发数必须大于 0,PNG 压缩级别必须为 0-4。")
        # --force is required: convert --no-prompts alone performs no conversion.
        command = [
            executable,
            "convert",
            "--force",
            "--no-prompts",
            "--source-dir",
            str(Path(options.source_dir).expanduser().resolve()),
            "--output-dir",
            str(Path(options.output_dir).expanduser().resolve()),
            "--jobs",
            str(options.jobs),
            "--compression-level",
            str(options.compression),
        ]
        if options.verbose:
            command.append("--verbose")
        for field, flag in (
            ("low_memory", "--low-memory"),
            ("no_media", "--no-media"),
            ("no_sounds", "--no-sounds"),
            ("no_graphics", "--no-graphics"),
            ("export_api", "--export-api"),
        ):
            if getattr(options, field):
                command.append(flag)
        plan.append(command)
    else:
        raise ValueError(f"未知任务:{task}")
    return plan


def run_plan(
    plan: list[list[str]],
    emit: Callable[[str], None],
    stop: threading.Event,
    publish: Callable[[subprocess.Popen[bytes] | None], None],
) -> int:
    """Run sequentially, stream output and preserve the first failing exit code."""
    for command in plan:
        if stop.is_set():
            return 130
        emit(f"\n$ {command_text(command)}\n")
        process = subprocess.Popen(
            command,
            cwd=ROOT,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            stdin=subprocess.PIPE,
            bufsize=0,
            start_new_session=os.name != "nt",
            creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0,
            env={**os.environ, "PYTHONUNBUFFERED": "1"},
        )
        publish(process)
        try:
            assert process.stdout is not None
            decoder = codecs.getincrementaldecoder("utf-8")("replace")
            while chunk := process.stdout.read(4096):
                emit(decoder.decode(chunk))
            emit(decoder.decode(b"", final=True))
            code = process.wait()
        finally:
            if process.poll() is None:
                stop_process(process, force=True)
                process.wait()
            for stream in (process.stdin, process.stdout):
                if stream:
                    stream.close()
            publish(None)
        if stop.is_set():
            return 130
        if code:
            return code
    return 0


def stop_process(process: subprocess.Popen[bytes], force: bool = False) -> None:
    """Stop only the process group created for this launch, including its children."""
    try:
        if os.name == "nt":
            subprocess.run(
                ["taskkill", "/PID", str(process.pid), "/T", "/F"],
                check=False,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
        else:
            os.killpg(process.pid, signal.SIGKILL if force else signal.SIGTERM)
    except ProcessLookupError:
        pass


STOP_HINT = "停止当前任务并关闭启动器?"
EMBLEMS_DIR = ROOT / "logs/tech-trees/emblems"
CAMPAIGN_EMBLEMS: dict[str, str] = {
    "cam0": "chinese",
    "cam1": "celts",
    "cam2": "franks",
    "cam3": "saracens",
    "cam4": "mongols",
    "cam5": "teutons",
    "xcam1": "huns",
    "xcam2": "spanish",
    "xcam3": "aztecs",
    "fcam1": "goths",
    "fcam2": "slavs",
    "fcam3": "byzantines",
    "fcam4": "italians",
    "fcam5": "incas",
    "fcam6": "gurjaras",
    "fcam7": "britons",
    "acam1": "berbers",
    "acam2": "malians",
    "acam3": "portuguese",
    "acam4": "ethiopians",
    "rcam1": "malay",
    "rcam2": "khmer",
    "rcam3": "burmese",
    "rcam4": "vietnamese",
    "kcam1": "tatars",
    "kcam2": "bulgarians",
    "kcam3": "cumans",
    "wecam1": "britons",
    "wecam2": "burgundians",
    "wecam3": "sicilians",
    "eecam1": "lithuanians",
    "eecam2": "poles",
    "eecam3": "bohemians",
    "incam1": "indians",
    "incam2": "dravidians",
    "incam3": "bengalis",
    "coop3": "saracens",
    "coop6": "huns",
    "coop9": "britons",
    "coop10": "goths",
    "coop17": "berbers",
    "coop22": "khmer",
    "coop25": "tatars",
    "dcam0": "mongols",
    "e3_bonus": "britons",
}
CATEGORY_EMBLEMS: dict[str, str] = {
    "art_of_war": "chinese",
    "age_of_kings": "celts",
    "conquerors": "aztecs",
    "forgotten": "byzantines",
    "historical_battles": "britons",
    "african_kingdoms": "ethiopians",
    "rise_of_the_rajas": "khmer",
    "last_khans": "mongols",
    "lords_of_the_west": "burgundians",
    "dawn_of_the_dukes": "poles",
    "dynasties_of_india": "indians",
    "coop": "franks",
    "events": "tatars",
}


def create_window(settings_path: Path = SETTINGS):
    """Build the graphical campaign browser UI with an Advanced Options drawer."""
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk
    from tkinter.scrolledtext import ScrolledText

    try:
        from PIL import Image, ImageTk
    except ImportError:
        Image = None  # type: ignore[assignment]
        ImageTk = None  # type: ignore[assignment]

    options = load_options(settings_path)
    try:
        window = tk.Tk()
    except tk.TclError as error:
        raise ValueError(f"Tk 窗口初始化失败:{error}") from error

    BG = "#161920"
    PANEL = "#1E222B"
    CARD = "#252A36"
    CARD_SELECTED = "#323A4C"
    BORDER = "#343B4D"
    GOLD = "#E0B861"
    FG = "#F2EEE5"
    MUTED = "#9CA3B4"
    GREEN = "#64C27B"
    RED = "#E06C75"

    window.title("openage · 帝国时代 II 战役大厅")
    window.geometry("1220x820")
    window.minsize(980, 680)
    window.configure(bg=BG)
    window.columnconfigure(0, weight=1)
    window.rowconfigure(1, weight=1)

    button_style = ttk.Style(window)
    window.launcher_button_images = []

    def set_button_style(role, foreground, surface, hover, pressed, padding):
        # Aqua draws native button backgrounds regardless of the requested color.
        def surface_image(color, border):
            image = tk.PhotoImage(master=window, width=9, height=9)
            image.put(border, to=(0, 0, 9, 9))
            image.put(color, to=(1, 1, 8, 8))
            window.launcher_button_images.append(image)
            return image

        style = f"Launcher{role}.TButton"
        element = f"Launcher{role}.surface"
        button_style.element_create(
            element,
            "image",
            surface_image(surface, BORDER),
            ("disabled", surface_image(CARD, BORDER)),
            ("pressed", surface_image(pressed, GOLD)),
            ("focus", surface_image(hover, GOLD)),
            ("active", surface_image(hover, MUTED)),
            border=2,
            sticky="nsew",
        )
        label = ("Button.label", {"sticky": "nsew"})
        padded_label = ("Button.padding", {"sticky": "nsew", "children": [label]})
        button_style.layout(style, [(element, {"sticky": "nsew", "children": [padded_label]})])
        button_style.configure(style, foreground=foreground, padding=padding, anchor="center")
        button_style.map(style, foreground=[("disabled", MUTED), ("!disabled", foreground)])
        return style

    toolbar_button = set_button_style("Toolbar", FG, "#303B4C", "#40506A", "#253246", (12, 6))
    footer_button = set_button_style("Footer", FG, "#303B4C", "#40506A", "#253246", (12, 8))
    stop_button = set_button_style("Stop", "#FFF0F1", "#813844", "#963F4D", "#702E39", (12, 8))
    play_button = set_button_style("Play", BG, GOLD, "#F1CC84", "#C49B50", (20, 8))
    button_style.configure(play_button, font=("TkDefaultFont", 12, "bold"))

    variables: dict[str, tk.Variable] = {}
    for field in fields(Options):
        value = getattr(options, field.name)
        if field.name == "ai":
            continue
        variables[field.name] = (
            tk.BooleanVar(value=value) if isinstance(value, bool) else tk.StringVar(value=str(value))
        )
    events: queue.Queue[tuple[str, Any]] = queue.Queue(maxsize=2048)
    stop = threading.Event()
    active = None
    running = False
    closing = False
    log_path = Path()
    ansi = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]")
    image_cache: dict[tuple[str, int], Any] = {}

    def load_emblem(name: str, size: int):
        if Image is None or ImageTk is None or not name:
            return None
        key = (name, size)
        if key in image_cache:
            return image_cache[key]
        path = EMBLEMS_DIR / f"{name}.png"
        if not path.is_file():
            return None
        try:
            img = Image.open(path).convert("RGBA").resize((size, size), Image.Resampling.LANCZOS)
            photo = ImageTk.PhotoImage(img)
            image_cache[key] = photo
            return photo
        except OSError:
            return None

    def scrollable_frame(parent, bg=BG, *, bind_wheel=True):
        container = tk.Frame(parent, bg=bg)
        container.columnconfigure(0, weight=1)
        container.rowconfigure(0, weight=1)
        canvas = tk.Canvas(container, bg=bg, highlightthickness=0, bd=0)
        vbar = ttk.Scrollbar(container, orient="vertical", command=canvas.yview)
        canvas.configure(yscrollcommand=vbar.set)
        canvas.grid(row=0, column=0, sticky="nsew")
        vbar.grid(row=0, column=1, sticky="ns")
        inner = tk.Frame(canvas, bg=bg)
        win_id = canvas.create_window((0, 0), window=inner, anchor="nw")
        inner.bind("<Configure>", lambda _e: canvas.configure(scrollregion=canvas.bbox("all")))
        canvas.bind("<Configure>", lambda e: canvas.itemconfigure(win_id, width=e.width))

        def _on_wheel(event):
            delta = -1 * (event.delta // 120) if abs(event.delta) >= 120 else (-1 if event.delta > 0 else 1)
            canvas.yview_scroll(delta, "units")

        if bind_wheel:
            canvas.bind("<Enter>", lambda _e: canvas.bind_all("<MouseWheel>", _on_wheel))
            canvas.bind("<Leave>", lambda _e: canvas.unbind_all("<MouseWheel>"))
        return container, canvas, inner

    # ---- Top Header Bar ----
    header = tk.Frame(window, bg=PANEL, padx=18, pady=12)
    header.grid(row=0, column=0, sticky="ew")
    header.columnconfigure(1, weight=1)
    tk.Label(
        header,
        text="⚔  openage · 帝国时代 II 战役大厅",
        bg=PANEL,
        fg=GOLD,
        font=("TkDefaultFont", 18, "bold"),
    ).grid(row=0, column=0, sticky="w")

    search_var = tk.StringVar()
    search_box = tk.Frame(header, bg=PANEL)
    search_box.grid(row=0, column=1, sticky="e", padx=12)
    tk.Label(search_box, text="搜索战役/关卡:", bg=PANEL, fg=MUTED).pack(side="left", padx=(0, 6))
    search_entry = ttk.Entry(search_box, textvariable=search_var, width=26)
    search_entry.pack(side="left")

    header_btns = tk.Frame(header, bg=PANEL)
    header_btns.grid(row=0, column=2, sticky="e")

    # ---- Main Body: Left Category Sidebar + Right Campaign/Mission Browser ----
    body = tk.Frame(window, bg=BG, padx=12, pady=10)
    body.grid(row=1, column=0, sticky="nsew")
    body.columnconfigure(1, weight=1)
    body.rowconfigure(0, weight=1)

    sidebar_wrap = tk.Frame(body, bg=PANEL, width=270, highlightbackground=BORDER, highlightthickness=1)
    sidebar_wrap.grid(row=0, column=0, sticky="ns", padx=(0, 12))
    sidebar_wrap.grid_propagate(False)
    sidebar_wrap.columnconfigure(0, weight=1)
    sidebar_wrap.rowconfigure(1, weight=1)
    tk.Label(
        sidebar_wrap,
        text="战役类目",
        bg=PANEL,
        fg=GOLD,
        font=("TkDefaultFont", 12, "bold"),
        anchor="w",
        padx=12,
        pady=10,
    ).grid(row=0, column=0, sticky="ew")
    cat_container, _cat_canvas, cat_list_frame = scrollable_frame(sidebar_wrap, bg=PANEL)
    cat_container.grid(row=1, column=0, sticky="nsew", padx=4, pady=(0, 6))

    right_pane = tk.PanedWindow(
        body,
        orient="vertical",
        bg=BG,
        sashwidth=6,
        sashrelief="flat",
        bd=0,
    )
    right_pane.grid(row=0, column=1, sticky="nsew")

    camp_section = tk.Frame(right_pane, bg=PANEL, highlightbackground=BORDER, highlightthickness=1)
    camp_section.columnconfigure(0, weight=1)
    camp_section.rowconfigure(1, weight=1)
    camp_header_var = tk.StringVar(value="选择战役")
    tk.Label(
        camp_section,
        textvariable=camp_header_var,
        bg=PANEL,
        fg=GOLD,
        font=("TkDefaultFont", 12, "bold"),
        anchor="w",
        padx=14,
        pady=8,
    ).grid(row=0, column=0, sticky="ew")
    camp_container, _camp_canvas, camp_grid = scrollable_frame(camp_section, bg=BG)
    camp_container.grid(row=1, column=0, sticky="nsew", padx=6, pady=(0, 6))

    mission_section = tk.Frame(right_pane, bg=PANEL, highlightbackground=BORDER, highlightthickness=1)
    mission_section.columnconfigure(0, weight=1)
    mission_section.rowconfigure(1, weight=1)
    mission_header_var = tk.StringVar(value="关卡列表")
    tk.Label(
        mission_section,
        textvariable=mission_header_var,
        bg=PANEL,
        fg=GOLD,
        font=("TkDefaultFont", 12, "bold"),
        anchor="w",
        padx=14,
        pady=8,
    ).grid(row=0, column=0, sticky="ew")
    mission_container, _mission_canvas, mission_grid = scrollable_frame(mission_section, bg=BG)
    mission_container.grid(row=1, column=0, sticky="nsew", padx=6, pady=(0, 6))

    right_pane.add(camp_section, minsize=210, stretch="always")
    right_pane.add(mission_section, minsize=220, stretch="always")

    # ---- Bottom Launch Bar ----
    footer = tk.Frame(window, bg=PANEL, padx=18, pady=10, highlightbackground=BORDER, highlightthickness=1)
    footer.grid(row=2, column=0, sticky="ew")
    footer.columnconfigure(0, weight=1)
    selection_summary = tk.StringVar(value="请选择战役与关卡")
    status = tk.StringVar(value="就绪")
    info_col = tk.Frame(footer, bg=PANEL)
    info_col.grid(row=0, column=0, sticky="w")
    tk.Label(info_col, textvariable=selection_summary, bg=PANEL, fg=FG, font=("TkDefaultFont", 12, "bold")).pack(
        anchor="w"
    )
    tk.Label(info_col, textvariable=status, bg=PANEL, fg=MUTED, font=("TkDefaultFont", 10)).pack(anchor="w")

    btn_bar = tk.Frame(footer, bg=PANEL)
    btn_bar.grid(row=0, column=1, sticky="e")

    # ---- Advanced Options & Logs Toplevel Window ----
    adv_win = tk.Toplevel(window)
    adv_win.title("openage · 高级选项与开发工具")
    adv_win.geometry("1020x780")
    adv_win.minsize(860, 640)
    adv_win.withdraw()
    adv_win.protocol("WM_DELETE_WINDOW", adv_win.withdraw)
    adv_win.columnconfigure(0, weight=1)
    adv_win.rowconfigure(0, weight=1)
    advanced_split = ttk.Panedwindow(adv_win, orient="vertical")
    advanced_split.grid(row=0, column=0, sticky="nsew", padx=12, pady=(10, 4))
    split_initialized = False

    def show_advanced(tab_index: int | None = None):
        nonlocal split_initialized
        if tab_index is not None:
            adv_tabs.select(tab_index)
        adv_win.deiconify()
        adv_win.lift()
        if not split_initialized:
            adv_win.update_idletasks()
            advanced_split.sashpos(0, advanced_split.winfo_height() * 2 // 5)
            split_initialized = True
        refresh_game_setup()

    def entry(parent, row, label, key, browse=None):
        ttk.Label(parent, text=label).grid(row=row, column=0, sticky="w", padx=6, pady=3)
        widget = ttk.Entry(parent, textvariable=variables[key])
        widget.grid(row=row, column=1, sticky="ew", padx=6, pady=3)
        if browse:

            def choose():
                path = (
                    filedialog.askdirectory(parent=adv_win)
                    if browse == "dir"
                    else filedialog.askopenfilename(parent=adv_win)
                )
                if path:
                    variables[key].set(path)

            ttk.Button(parent, text="浏览…", command=choose).grid(row=row, column=2, padx=6)
        return widget

    def checks(parent, keys):
        for index, (key, label) in enumerate(keys):
            ttk.Checkbutton(parent, text=label, variable=variables[key]).grid(
                row=index // 4, column=index % 4, sticky="w", padx=8, pady=3
            )

    def combo(parent, row, label, key, choices):
        ttk.Label(parent, text=label).grid(row=row, column=0, sticky="w", padx=6, pady=3)
        widget = ttk.Combobox(parent, textvariable=variables[key], values=choices, state="readonly")
        widget.grid(row=row, column=1, columnspan=2, sticky="ew", padx=6, pady=3)
        return widget

    adv_tabs = ttk.Notebook(advanced_split, height=300)
    advanced_split.add(adv_tabs, weight=0)
    adv_pages = []
    for name in ("运行与窗口设置", "测试套件", "资源转换 (Converter)", "建立游戏", "存档查看"):
        page = ttk.Frame(adv_tabs, padding=10)
        page.columnconfigure(1, weight=1)
        adv_tabs.add(page, text=name)
        adv_pages.append(page)
    page_runtime, page_tests, page_converter, page_setup, page_save = adv_pages

    setup_scroll, setup_canvas, setup_body = scrollable_frame(
        page_setup, bg=ttk.Style(adv_win).lookup("TFrame", "background"), bind_wheel=False,
    )
    setup_scroll.pack(fill="both", expand=True)

    def scroll_setup(event):
        if adv_tabs.select() != str(page_setup):
            return None
        widget = event.widget
        while widget is not None and widget is not setup_canvas:
            if isinstance(widget, (tk.Listbox, tk.Text)):
                return None
            widget = widget.master
        if widget is not setup_canvas:
            return None
        if event.num in (4, 5):
            amount = -1 if event.num == 4 else 1
        elif event.delta:
            amount = -(int(event.delta / 120) or (1 if event.delta > 0 else -1))
        else:
            return None
        setup_canvas.yview_scroll(amount, "units")
        return "break"

    for event_name in ("<MouseWheel>", "<Button-4>", "<Button-5>"):
        adv_win.bind(event_name, scroll_setup, add="+")

    save_path = tk.StringVar()
    save_player = tk.StringVar(value="0")
    save_ai = tk.BooleanVar(value=False)
    original_save_suffixes = {".aoe2spgame", ".aoe2mpgame"}

    def choose_save():
        path = filedialog.askopenfilename(parent=adv_win, filetypes=[
            ("游戏存档", ("*.oasave", "*.aoe2spgame", "*.aoe2mpgame")),
            ("所有文件", "*"),
        ])
        if path:
            save_path.set(path)

    def selected_save():
        if running:
            return
        if not save_path.get().strip():
            choose_save()
        if selected := save_path.get().strip():
            return Path(selected).expanduser().resolve()

    def inspect_save(export: bool = False):
        source = selected_save()
        if source is None:
            return
        executable = Path(variables["executable"].get()).expanduser().resolve()
        original = source.suffix.lower() in original_save_suffixes
        command = [str(executable), "inspect-aoe2" if original else "dump-save", str(source)]
        if export:
            suffix = ".json" if original else ".txt"
            path = filedialog.asksaveasfilename(
                parent=adv_win, defaultextension=suffix, filetypes=[("文本文件", f"*{suffix}")],
                initialfile=source.with_suffix(suffix).name,
            )
            if not path:
                return
            command.extend(("--output", path))
        launch_custom([command])

    def open_save():
        source = selected_save()
        if source is None:
            return
        try:
            selected = current_options()
            if source.suffix.lower() in original_save_suffixes:
                executable = Path(selected.executable).expanduser().resolve()
                launch_custom([[str(executable), "main", "--load-save", str(source)]])
                return
            player = int(save_player.get())
            if not 0 <= player <= 0xFFFFFFFF:
                raise ValueError("玩家席位必须是非负整数。")
            profiles = build_ai_config(selected) if save_ai.get() else None
            opponents = [entry for entry in (profiles or {}).get("players", []) if entry["player"] != player]
            config = {"players": opponents} if opponents else None
            checkpoint = (source, player)
            plan = build_plan(selected, "game", checkpoint=checkpoint)
            prepare = config is not None or ai_scene_key(selected) == "standard"
            launch_custom(plan, game_launch=(selected, config) if prepare else None, checkpoint=checkpoint)
        except (ValueError, OSError, KeyError, tk.TclError) as error:
            messagebox.showerror("无法打开存档", str(error), parent=adv_win)

    ttk.Label(page_save, text="存档文件").grid(row=0, column=0, sticky="w", padx=6)
    ttk.Entry(page_save, textvariable=save_path).grid(row=0, column=1, sticky="ew", padx=6)
    ttk.Button(page_save, text="浏览…", command=choose_save).grid(row=0, column=2, padx=6)
    ttk.Button(page_save, text="打印到日志", command=inspect_save).grid(
        row=1, column=1, sticky="w", padx=6, pady=6,
    )
    ttk.Button(page_save, text="导出文本…", command=lambda: inspect_save(True)).grid(
        row=1, column=2, padx=6, pady=6,
    )
    ttk.Label(page_save, text="玩家席位").grid(row=2, column=0, sticky="w", padx=6)
    ttk.Entry(page_save, textvariable=save_player, width=8).grid(row=2, column=1, sticky="w", padx=6)
    ttk.Checkbutton(page_save, text="为其他席位启动已配置的 AI", variable=save_ai).grid(
        row=3, column=1, sticky="w", padx=6,
    )
    ttk.Button(page_save, text="打开存档", command=open_save).grid(row=2, column=2, rowspan=2, padx=6)
    ttk.Label(
        page_save, text="原生存档使用当前关卡或地图。AoE II DE 原版存档目前可检查导入状态。",
    ).grid(
        row=4, column=0, columnspan=3, sticky="w", padx=6, pady=6,
    )

    def ai_selection():
        return Options(
            **{
                key: variables[key].get()
                for key in ("game_mode", "campaign_category", "campaign_id", "mission_id")
            },
            standard_size=int(variables["standard_size"].get()),
            standard_players=int(variables["standard_players"].get()),
        )

    map_choices: dict[str, dict[str, str]] = {}
    setup_actions = ttk.Frame(setup_body)
    setup_actions.pack(fill="x", pady=(0, 6))
    ttk.Label(setup_actions, text="游戏 / 关卡").pack(side="left", padx=(0, 6))
    map_picker = ttk.Combobox(setup_actions, state="readonly", width=50)
    map_picker.pack(side="left", fill="x", expand=True)
    setup_play_btn = ttk.Button(setup_actions, text="开始游戏", command=lambda: launch("game"))
    setup_play_btn.pack(side="right", padx=(8, 0))

    map_settings = ttk.LabelFrame(setup_body, text="随机地图", padding=(8, 5))
    for column, (label, key, values) in enumerate((
        ("模板", "standard_template", tuple(random_map.TEMPLATES)),
        ("地图边长", "standard_size", random_map.SIZES),
        ("地图资源", "standard_abundance", tuple(random_map.ABUNDANCE)),
        ("玩家数", "standard_players", random_map.PLAYER_COUNTS),
    )):
        ttk.Label(map_settings, text=label).grid(row=0, column=column, sticky="w", padx=4)
        picker = ttk.Combobox(
            map_settings, state="readonly", width=12 if column == 0 else 7,
            textvariable=variables[key], values=values,
        )
        picker.grid(row=1, column=column, sticky="ew", padx=4)
    seed = variables["standard_seed"]
    ttk.Label(map_settings, text="种子").grid(row=0, column=4, sticky="w", padx=4)
    ttk.Entry(map_settings, width=12, textvariable=seed).grid(row=1, column=4, padx=4)
    ttk.Button(
        map_settings, text="随机种子", command=lambda: seed.set(str(randbelow(random_map.MAX_SEED + 1))),
    ).grid(row=1, column=5, padx=4)

    def apply_game_selection(selection: dict[str, str]):
        if search_var.get():
            search_var.set("")
        for key, value in selection.items():
            variables[key].set(value)
        render_categories()
        render_campaigns()

    def open_standard_game():
        apply_game_selection({"game_mode": STANDARD_GAME, "campaign_category": BUILTIN_CATEGORY})
        adv_tabs.select(page_setup)
        show_advanced()

    def select_map(_event):
        apply_game_selection(map_choices[map_picker.get()])

    map_picker.bind("<<ComboboxSelected>>", select_map)
    refresh_ai = create_ai_panel(setup_body, options.ai, ai_selection)

    def refresh_game_setup(*_args):
        nonlocal map_choices, setup_refresh
        setup_refresh = None
        if adv_tabs.select() != str(page_setup) or adv_win.state() == "withdrawn":
            return
        map_choices = game_choices(catalog_data)
        map_picker.configure(values=list(map_choices))
        selected = next(
            (
                label
                for label, choice in map_choices.items()
                if all(variables[key].get() == value for key, value in choice.items())
            ),
            "",
        )
        map_picker.set(selected)
        if ai_scene_key(ai_selection()) == "standard":
            map_settings.pack(fill="x", pady=(0, 6), after=setup_actions)
        else:
            map_settings.pack_forget()
        refresh_ai()

    adv_tabs.bind("<<NotebookTabChanged>>", refresh_game_setup)
    setup_refresh = None

    def schedule_setup_refresh(*_args):
        nonlocal setup_refresh
        if setup_refresh is not None:
            window.after_cancel(setup_refresh)
        setup_refresh = window.after_idle(refresh_game_setup)

    for key in (
        "game_mode", "campaign_category", "campaign_id", "mission_id", "standard_size", "standard_players",
    ):
        variables[key].trace_add("write", schedule_setup_refresh)

    # Tab 1: Runtime & Window Settings
    entry(page_runtime, 0, "运行程序", "executable", "file")
    entry(page_runtime, 1, "构建目录", "build_dir", "dir")
    entry(page_runtime, 2, "资源根目录(留空用默认)", "asset_dir", "dir")
    entry(page_runtime, 3, "配置目录(留空用默认)", "cfg_dir", "dir")
    dimensions = ttk.Frame(page_runtime)
    dimensions.grid(row=4, column=0, columnspan=3, sticky="w", padx=4, pady=3)
    for key, label in (("width", "窗口宽"), ("height", "窗口高")):
        ttk.Label(dimensions, text=label).pack(side="left", padx=4)
        ttk.Entry(dimensions, textvariable=variables[key], width=8).pack(side="left")
    combo(page_runtime, 5, "窗口模式", "window_mode", ["windowed", "borderless", "fullscreen"])
    entry(page_runtime, 6, "Modpacks(空格分隔,留空自动)", "modpacks")
    entry(page_runtime, 7, "原版存档(仅地形预览)", "source_save", "file")
    entry(page_runtime, 8, "原版 terrain/textures/2x", "terrain_dir", "dir")
    rt_checks = ttk.Frame(page_runtime)
    rt_checks.grid(row=9, column=0, columnspan=3, sticky="w")
    checks(
        rt_checks,
        [
            ("build_first", "运行前构建"),
            ("verbose", "详细日志"),
            ("vsync", "VSync"),
            ("gl_debug", "OpenGL 调试"),
            ("headless", "项目无头模式"),
            ("ignore_user_input", "自动验证: 仅响应 Esc"),
        ],
    )

    # Tab 2: Tests
    combo(page_tests, 0, "测试套件", "suite", TEST_SUITES)
    entry(page_tests, 1, "指定测试 / 前缀", "test_name")
    entry(page_tests, 2, "模拟演示 ID", "demo_id")
    entry(page_tests, 3, "Golden 并行用例数", "golden_jobs")
    test_checks = ttk.Frame(page_tests)
    test_checks.grid(row=4, column=0, columnspan=3, sticky="w")
    checks(
        test_checks,
        [
            ("have_assets", "自动测试包含资产用例"),
            ("update_golden", "更新 golden 基准"),
            ("golden_timings", "Golden 分阶段耗时"),
        ],
    )
    ttk.Label(
        page_tests,
        text="综合测试 = 自动测试 + Wallace 回归,首个失败即停止。Wallace 需要已转换资产。",
    ).grid(row=5, column=0, columnspan=3, sticky="w", padx=6, pady=6)
    test_run_btn = ttk.Button(page_tests, text="运行测试套件", command=lambda: launch("tests"))
    test_run_btn.grid(row=6, column=2, sticky="e", padx=6, pady=4)

    # Tab 3: Converter
    entry(page_converter, 0, "原版游戏安装目录", "source_dir", "dir")
    entry(page_converter, 1, "输出资源根目录(写入 converted/)", "output_dir", "dir")
    entry(page_converter, 2, "并发数", "jobs")
    combo(page_converter, 3, "PNG 压缩级别", "compression", list(range(5)))
    convert_checks = ttk.Frame(page_converter)
    convert_checks.grid(row=4, column=0, columnspan=3, sticky="w")
    checks(
        convert_checks,
        [
            ("low_memory", "低内存"),
            ("no_media", "跳过全部媒体"),
            ("no_sounds", "跳过声音"),
            ("no_graphics", "跳过游戏图形"),
            ("export_api", "导出 nyan API"),
        ],
    )
    conv_btns = ttk.Frame(page_converter)
    conv_btns.grid(row=5, column=0, columnspan=3, sticky="e", pady=4)
    conv_run_btn = ttk.Button(conv_btns, text="转换基础资源", command=lambda: launch("convert"))
    conv_run_btn.pack(side="left", padx=4)
    camp_conv_btn = ttk.Button(
        conv_btns,
        text="批量转换全部战役 (含 DLC / 孙子兵法)",
        command=lambda: launch_custom(
            [[sys.executable, str(ROOT / "scripts/convert_all_campaigns.py")]],
            refresh_after=True,
        ),
    )
    camp_conv_btn.pack(side="left", padx=4)

    # Advanced Logs & Actions
    log_frame = ttk.LabelFrame(advanced_split, text="运行日志与命令输出", padding=6)
    advanced_split.add(log_frame, weight=1)
    log_frame.columnconfigure(0, weight=1)
    log_frame.rowconfigure(0, weight=1)
    output = ScrolledText(log_frame, height=14, wrap="word", state="disabled", font="TkFixedFont")
    output.grid(row=0, column=0, columnspan=2, sticky="nsew")
    input_text = ttk.Entry(log_frame)
    input_text.grid(row=1, column=0, sticky="ew", pady=(6, 0))

    adv_actions = ttk.Frame(adv_win, padding=(12, 6))
    adv_actions.grid(row=1, column=0, sticky="ew")

    # ---- Catalog State & Graphical Rendering ----
    catalog_data: dict[str, Any] = load_campaign_catalog()
    campaigns_by_category: dict[str, list[dict[str, Any]]] = {}
    campaigns_by_id: dict[str, dict[str, Any]] = {}
    category_id_to_title: dict[str, str] = {}

    def reload_catalog_index():
        nonlocal catalog_data
        catalog_data = load_campaign_catalog()
        campaigns_by_category.clear()
        campaigns_by_id.clear()
        category_id_to_title.clear()
        for cat in catalog_data.get("categories", []):
            category_id_to_title[cat["id"]] = cat["title"]
        for camp in catalog_data.get("campaigns", []):
            campaigns_by_id[camp["id"]] = camp
            campaigns_by_category.setdefault(camp["category"], []).append(camp)

    def update_summary():
        cat_title = variables["campaign_category"].get()
        if not cat_title or cat_title == BUILTIN_CATEGORY:
            mode_label = variables["game_mode"].get()
            selection_summary.set(f"当前选择: {BUILTIN_CATEGORY} · {mode_label}")
            return
        cid = variables["campaign_id"].get()
        mid = variables["mission_id"].get()
        camp = campaigns_by_id.get(cid)
        mission = next((m for m in (camp or {}).get("missions", []) if m.get("id") == mid), None)
        if camp and mission:
            if mission.get("status") == "converted":
                selection_summary.set(
                    f"当前选择: {camp['title']} → {mission['title']}  "
                    f"({mission.get('width', '?')}×{mission.get('height', '?')} · "
                    f"{mission.get('objects', 0)} 单位 · {mission.get('triggers', 0)} 触发器)"
                )
            else:
                selection_summary.set(f"当前选择: {camp['title']} → {mission['title']} [格式暂不支持]")
        elif camp:
            selection_summary.set(f"当前选择: {camp['title']}")
        else:
            selection_summary.set("请选择战役与关卡")

    def render_missions():
        for child in mission_grid.winfo_children():
            child.destroy()
        cat_title = variables["campaign_category"].get()
        if cat_title == BUILTIN_CATEGORY:
            mission_header_var.set("内置教学与默认模式")
            for idx, (label, mode_id) in enumerate(GAME_MODES.items()):
                selected = variables["game_mode"].get() == label
                card = tk.Frame(
                    mission_grid,
                    bg=CARD_SELECTED if selected else CARD,
                    highlightbackground=GOLD if selected else BORDER,
                    highlightthickness=2 if selected else 1,
                    padx=12,
                    pady=10,
                    cursor="hand2",
                )
                card.grid(row=idx // 2, column=idx % 2, sticky="ew", padx=6, pady=6)
                mission_grid.columnconfigure(idx % 2, weight=1)
                t_lbl = tk.Label(
                    card,
                    text=label,
                    bg=card["bg"],
                    fg=GOLD if selected else FG,
                    font=("TkDefaultFont", 11, "bold"),
                    anchor="w",
                )
                t_lbl.pack(fill="x")
                s_lbl = tk.Label(
                    card,
                    text="配置随机地图和 AI 对手" if label == STANDARD_GAME else f"模式标识: {mode_id}",
                    bg=card["bg"],
                    fg=MUTED,
                    font=("TkDefaultFont", 9),
                    anchor="w",
                )
                s_lbl.pack(fill="x", pady=(3, 0))

                def pick_builtin(_e=None, m_label=label):
                    variables["game_mode"].set(m_label)
                    render_missions()
                    update_summary()

                def activate_builtin(_event, m_label=label):
                    if m_label == STANDARD_GAME:
                        open_standard_game()
                    else:
                        pick_builtin(m_label=m_label)
                        launch("game")

                for w in (card, t_lbl, s_lbl):
                    w.bind("<Button-1>", pick_builtin)
                    w.bind("<Double-Button-1>", activate_builtin)
            update_summary()
            return

        cid = variables["campaign_id"].get()
        camp = campaigns_by_id.get(cid)
        if not camp:
            mission_header_var.set("关卡列表")
            update_summary()
            return
        query = search_var.get().strip().lower()
        missions = camp.get("missions", [])
        if query:
            filtered = [m for m in missions if query in m["title"].lower() or query in m["id"].lower()]
            if filtered:
                missions = filtered
        mission_header_var.set(f"{camp['title']} · 关卡列表 ({len(missions)} 关)")
        if not any(m["id"] == variables["mission_id"].get() for m in missions):
            first_ok = next((m["id"] for m in missions if m.get("status") == "converted"), missions[0]["id"] if missions else "")
            variables["mission_id"].set(first_ok)

        cols = 2
        for c in range(cols):
            mission_grid.columnconfigure(c, weight=1)
        for idx, mission in enumerate(missions):
            mid = mission["id"]
            ok = mission.get("status") == "converted"
            selected = variables["mission_id"].get() == mid
            card = tk.Frame(
                mission_grid,
                bg=CARD_SELECTED if selected else CARD,
                highlightbackground=GOLD if selected else BORDER,
                highlightthickness=2 if selected else 1,
                padx=12,
                pady=9,
                cursor="hand2" if ok else "arrow",
            )
            card.grid(row=idx // cols, column=idx % cols, sticky="ew", padx=6, pady=5)
            row_frame = tk.Frame(card, bg=card["bg"])
            row_frame.pack(fill="x")
            badge = tk.Label(
                row_frame,
                text=f"{idx + 1:02d}",
                bg=GOLD if selected else "#2E3546",
                fg="#111318" if selected else FG,
                font=("TkDefaultFont", 10, "bold"),
                width=3,
                pady=2,
            )
            badge.pack(side="left", padx=(0, 8))
            title_lbl = tk.Label(
                row_frame,
                text=mission["title"],
                bg=card["bg"],
                fg=FG if ok else MUTED,
                font=("TkDefaultFont", 11, "bold"),
                anchor="w",
            )
            title_lbl.pack(side="left", fill="x", expand=True)
            detail_text = (
                f"地图 {mission.get('width', '?')}×{mission.get('height', '?')} · "
                f"单位 {mission.get('objects', 0)} · 触发器 {mission.get('triggers', 0)}"
                if ok
                else f"未支持格式: {str(mission.get('error', ''))[:46]}"
            )
            detail_lbl = tk.Label(
                card,
                text=detail_text,
                bg=card["bg"],
                fg=GREEN if ok else RED,
                font=("TkDefaultFont", 9),
                anchor="w",
            )
            detail_lbl.pack(fill="x", pady=(4, 0))

            def pick_mission(_e=None, target_id=mid):
                variables["mission_id"].set(target_id)
                render_missions()
                update_summary()

            def run_mission(_e=None, target_id=mid, can_run=ok):
                variables["mission_id"].set(target_id)
                render_missions()
                update_summary()
                if can_run:
                    launch("game")

            for w in (card, row_frame, badge, title_lbl, detail_lbl):
                w.bind("<Button-1>", pick_mission)
                w.bind("<Double-Button-1>", run_mission)
        update_summary()

    def render_campaigns():
        for child in camp_grid.winfo_children():
            child.destroy()
        cat_title = variables["campaign_category"].get()
        query = search_var.get().strip().lower()
        if cat_title == BUILTIN_CATEGORY and not query:
            camp_header_var.set("内置教学与默认入口")
            card = tk.Frame(
                camp_grid,
                bg=CARD_SELECTED,
                highlightbackground=GOLD,
                highlightthickness=2,
                padx=14,
                pady=12,
            )
            card.grid(row=0, column=0, sticky="ew", padx=6, pady=6)
            camp_grid.columnconfigure(0, weight=1)
            emblem = load_emblem("celts", 52)
            if emblem is not None:
                tk.Label(card, image=emblem, bg=CARD_SELECTED).pack(side="left", padx=(0, 12))
            text_box = tk.Frame(card, bg=CARD_SELECTED)
            text_box.pack(side="left", fill="x", expand=True)
            tk.Label(
                text_box,
                text="William Wallace 教学与项目默认启动",
                bg=CARD_SELECTED,
                fg=GOLD,
                font=("TkDefaultFont", 12, "bold"),
                anchor="w",
            ).pack(fill="x")
            tk.Label(
                text_box,
                text="在下方选择项目默认模式或 Wallace 第 1/2 关，双击即可直接启动。",
                bg=CARD_SELECTED,
                fg=MUTED,
                font=("TkDefaultFont", 10),
                anchor="w",
            ).pack(fill="x", pady=(3, 0))
            render_missions()
            return

        if query:
            camps = [
                c
                for c in catalog_data.get("campaigns", [])
                if query in c["title"].lower()
                or query in c["id"].lower()
                or any(query in m["title"].lower() or query in m["id"].lower() for m in c.get("missions", []))
            ]
            camp_header_var.set(f"搜索结果 ({len(camps)} 个战役)")
        else:
            cat_id = next((c["id"] for c in catalog_data.get("categories", []) if c["title"] == cat_title), "")
            camps = campaigns_by_category.get(cat_id, [])
            camp_header_var.set(f"{cat_title} ({len(camps)} 个战役)")

        if not camps:
            tk.Label(
                camp_grid,
                text="未找到匹配的战役。可点击右上角「高级选项」运行批量战役转换。",
                bg=BG,
                fg=MUTED,
                pady=20,
            ).grid(row=0, column=0, sticky="w", padx=12)
            render_missions()
            return

        if not any(c["id"] == variables["campaign_id"].get() for c in camps):
            variables["campaign_id"].set(camps[0]["id"])

        cols = 3
        for c in range(cols):
            camp_grid.columnconfigure(c, weight=1)
        for idx, camp in enumerate(camps):
            cid = camp["id"]
            selected = variables["campaign_id"].get() == cid
            missions = camp.get("missions", [])
            ok_count = sum(1 for m in missions if m.get("status") == "converted")
            card = tk.Frame(
                camp_grid,
                bg=CARD_SELECTED if selected else CARD,
                highlightbackground=GOLD if selected else BORDER,
                highlightthickness=2 if selected else 1,
                padx=10,
                pady=10,
                cursor="hand2",
            )
            card.grid(row=idx // cols, column=idx % cols, sticky="nsew", padx=6, pady=6)
            emblem = load_emblem(CAMPAIGN_EMBLEMS.get(cid, "britons"), 46)
            widgets: list[Any] = [card]
            if emblem is not None:
                img_lbl = tk.Label(card, image=emblem, bg=card["bg"])
                img_lbl.pack(side="left", padx=(0, 10))
                widgets.append(img_lbl)
            meta = tk.Frame(card, bg=card["bg"])
            meta.pack(side="left", fill="both", expand=True)
            widgets.append(meta)
            t_lbl = tk.Label(
                meta,
                text=camp["title"],
                bg=card["bg"],
                fg=GOLD if selected else FG,
                font=("TkDefaultFont", 10, "bold"),
                anchor="w",
                wraplength=175,
                justify="left",
            )
            t_lbl.pack(fill="x")
            c_lbl = tk.Label(
                meta,
                text=f"{ok_count}/{len(missions)} 关已转换",
                bg=card["bg"],
                fg=GREEN if ok_count else RED,
                font=("TkDefaultFont", 9),
                anchor="w",
            )
            c_lbl.pack(fill="x", pady=(4, 0))
            widgets.extend((t_lbl, c_lbl))

            def pick_campaign(_e=None, target_cid=cid, target_cat=camp["category"]):
                if query:
                    variables["campaign_category"].set(category_id_to_title.get(target_cat, BUILTIN_CATEGORY))
                    render_categories()
                variables["campaign_id"].set(target_cid)
                render_campaigns()

            for w in widgets:
                w.bind("<Button-1>", pick_campaign)
        render_missions()

    def render_categories():
        for child in cat_list_frame.winfo_children():
            child.destroy()
        current_cat = variables["campaign_category"].get()
        entries: list[tuple[str, str, str]] = [(BUILTIN_CATEGORY, "celts", f"{len(GAME_MODES)} 项")]
        for cat in catalog_data.get("categories", []):
            camps = campaigns_by_category.get(cat["id"], [])
            if not camps:
                continue
            ok_total = sum(1 for c in camps for m in c.get("missions", []) if m.get("status") == "converted")
            entries.append((cat["title"], CATEGORY_EMBLEMS.get(cat["id"], "britons"), f"{ok_total} 关"))

        for idx, (cat_title, emblem_name, count_text) in enumerate(entries):
            selected = current_cat == cat_title
            row_btn = tk.Frame(
                cat_list_frame,
                bg=CARD_SELECTED if selected else PANEL,
                highlightbackground=GOLD if selected else PANEL,
                highlightthickness=1,
                padx=8,
                pady=7,
                cursor="hand2",
            )
            row_btn.pack(fill="x", padx=4, pady=2)
            emblem = load_emblem(emblem_name, 22)
            widgets: list[Any] = [row_btn]
            if emblem is not None:
                e_lbl = tk.Label(row_btn, image=emblem, bg=row_btn["bg"])
                e_lbl.pack(side="left", padx=(0, 8))
                widgets.append(e_lbl)
            t_lbl = tk.Label(
                row_btn,
                text=cat_title,
                bg=row_btn["bg"],
                fg=GOLD if selected else FG,
                font=("TkDefaultFont", 10, "bold" if selected else "normal"),
                anchor="w",
            )
            t_lbl.pack(side="left", fill="x", expand=True)
            cnt_lbl = tk.Label(
                row_btn,
                text=count_text,
                bg=row_btn["bg"],
                fg=MUTED,
                font=("TkDefaultFont", 9),
            )
            cnt_lbl.pack(side="right")
            widgets.extend((t_lbl, cnt_lbl))

            def pick_cat(_e=None, title=cat_title):
                search_var.set("")
                variables["campaign_category"].set(title)
                render_categories()
                render_campaigns()

            for w in widgets:
                w.bind("<Button-1>", pick_cat)

    def refresh_catalog_ui():
        reload_catalog_index()
        valid_titles = {BUILTIN_CATEGORY, *category_id_to_title.values()}
        if variables["campaign_category"].get() not in valid_titles:
            variables["campaign_category"].set(BUILTIN_CATEGORY)
        render_categories()
        render_campaigns()
        schedule_setup_refresh()

    search_var.trace_add("write", lambda *_args: render_campaigns())

    # ---- Execution, Logging & Lifecycle ----
    def append(text):
        output.configure(state="normal")
        output.insert("end", ansi.sub("", text))
        lines = int(output.index("end-1c").split(".")[0])
        if lines > 3000:
            output.delete("1.0", f"{lines - 3000}.0")
        output.see("end")
        output.configure(state="disabled")

    def current_options():
        values: dict[str, Any] = {"ai": deepcopy(options.ai)}
        for field in fields(Options):
            if field.name == "ai":
                continue
            value = variables[field.name].get()
            if isinstance(getattr(options, field.name), int) and not isinstance(value, bool):
                value = int(value)
            values[field.name] = value
        return Options(**values)

    def preview():
        try:
            selected = current_options()
            config = build_ai_config(selected)
            plan = build_plan(selected, "game", Path("AI-临时配置.json") if config is not None else None)
            append("\n命令预览(未执行):\n" + "\n".join(command_text(cmd) for cmd in plan) + "\n")
            if config is not None:
                append(json.dumps(config, ensure_ascii=False, indent=2) + "\n")
            show_advanced(0)
        except (ValueError, OSError, KeyError, tk.TclError) as error:
            messagebox.showerror("参数无效", str(error), parent=window)

    def save():
        try:
            data = asdict(current_options())
            settings_path.parent.mkdir(parents=True, exist_ok=True)
            temporary = settings_path.with_suffix(".tmp")
            temporary.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
            temporary.replace(settings_path)
            status.set(f"设置已保存:{settings_path}")
        except (ValueError, OSError, tk.TclError) as error:
            messagebox.showerror("保存失败", str(error), parent=window)

    def publish(process):
        events.put(("process", process))

    def launch_custom(
        plan: list[list[str]],
        refresh_after: bool = False,
        game_launch: tuple[Options, dict[str, Any] | None] | None = None,
        checkpoint: tuple[Path, int] | None = None,
    ):
        nonlocal running, log_path
        if running:
            return
        try:
            log_dir = ROOT / "logs/launcher"
            log_dir.mkdir(parents=True, exist_ok=True)
            log_path = log_dir / f"{datetime.now():%Y%m%d_%H%M%S_%f}.log"
        except OSError as error:
            messagebox.showerror("无法启动", str(error), parent=window)
            return
        stop.clear()
        running = True
        play_btn.configure(state="disabled")
        setup_play_btn.configure(state="disabled")
        stop_btn.configure(state="normal")
        build_btn.state(["disabled"])
        test_run_btn.state(["disabled"])
        conv_run_btn.state(["disabled"])
        camp_conv_btn.state(["disabled"])
        status.set(f"运行中 · 日志:{log_path.name}")
        current_log = log_path

        def worker():
            code = 1
            try:
                with current_log.open("w", encoding="utf-8") as log:

                    def emit(text):
                        log.write(text)
                        log.flush()
                        events.put(("text", text))

                    if game_launch is None:
                        code = run_plan(plan, emit, stop, publish)
                    else:
                        selected, config = game_launch
                        with TemporaryDirectory(prefix="openage-launcher-") as directory:
                            work = Path(directory)
                            config_path = None
                            if config is not None:
                                config_path = work / "ai.json"
                                config_path.write_text(
                                    json.dumps(config, ensure_ascii=False), encoding="utf-8",
                                )
                            standard_assets = None
                            if ai_scene_key(selected) == "standard":
                                standard_assets = work / "assets"
                                base = (
                                    Path(selected.asset_dir).expanduser().resolve()
                                    if selected.asset_dir
                                    else ROOT / "assets"
                                )
                                seed, size, abundance, players, template = standard_settings(selected)
                                emit(
                                    f"标准游戏 · {template} · {size} x {size} · {players} 人"
                                    f" · {abundance} · 种子 {seed}\n"
                                )
                                scenario = random_map.generate_map(seed, size, abundance, players, template)
                                random_map.prepare_assets(base, standard_assets, scenario)
                            resolved = build_plan(
                                selected, "game", config_path, standard_assets, checkpoint=checkpoint,
                            )
                            code = run_plan(resolved, emit, stop, publish)
            except (OSError, ValueError, KeyError) as error:
                events.put(("text", f"\n启动失败:{error}\n"))
            finally:
                events.put(("done", (code, refresh_after)))

        threading.Thread(target=worker, daemon=True).start()

    def launch(task="game"):
        try:
            selected = current_options()
            plan = build_plan(selected, task)
            config = build_ai_config(selected) if task == "game" else None
        except (ValueError, OSError, KeyError, tk.TclError) as error:
            messagebox.showerror("无法启动", str(error), parent=window)
            return
        needs_preparation = task == "game" and (config is not None or ai_scene_key(selected) == "standard")
        launch_custom(plan, game_launch=(selected, config) if needs_preparation else None)

    def request_stop():
        stop.set()
        if active is not None:
            try:
                stop_process(active)
                process = active

                def force_stop():
                    if active is process:
                        stop_process(process, force=True)

                window.after(2000, force_stop)
            except OSError as error:
                append(f"停止失败:{error}\n")
        status.set("正在停止…")

    def send_input(_event=None):
        if active is not None and active.stdin is not None:
            try:
                active.stdin.write((input_text.get() + "\n").encode("utf-8"))
                active.stdin.flush()
                input_text.delete(0, "end")
            except (OSError, ValueError) as error:
                append(f"输入失败:{error}\n")

    def open_logs():
        folder = ROOT / "logs/launcher"
        folder.mkdir(parents=True, exist_ok=True)
        try:
            if os.name == "nt":
                os.startfile(folder)
            else:
                subprocess.Popen(["open" if sys.platform == "darwin" else "xdg-open", str(folder)])
        except OSError as error:
            messagebox.showerror("打开失败", str(error), parent=window)

    def poll():
        nonlocal active, running
        for _ in range(300):
            try:
                kind, value = events.get_nowait()
            except queue.Empty:
                break
            if kind == "text":
                append(value)
            elif kind == "process":
                active = value
                if active is not None and stop.is_set():
                    request_stop()
            elif kind == "done":
                code, refresh_after = value
                running = False
                active = None
                play_btn.configure(state="normal")
                setup_play_btn.configure(state="normal")
                stop_btn.configure(state="disabled")
                build_btn.state(["!disabled"])
                test_run_btn.state(["!disabled"])
                conv_run_btn.state(["!disabled"])
                camp_conv_btn.state(["!disabled"])
                result = "已停止" if stop.is_set() else "完成" if code == 0 else "失败"
                status.set(f"{result} · 退出码 {code} · {log_path.name}")
                append(f"\n{result},退出码 {code}。完整日志:{log_path}\n")
                if refresh_after and code == 0:
                    refresh_catalog_ui()
                if closing:
                    window.destroy()
                    return
        window.after(80, poll)

    def close():
        nonlocal closing
        if not running:
            window.destroy()
        elif messagebox.askyesno("任务仍在运行", STOP_HINT, parent=window):
            closing = True
            request_stop()

    # Wire remaining buttons
    ttk.Button(
        header_btns,
        text="新建标准游戏",
        command=open_standard_game,
        style=toolbar_button,
        cursor="hand2",
    ).pack(side="left", padx=(0, 8))
    ttk.Button(
        header_btns,
        text="刷新战役",
        command=refresh_catalog_ui,
        style=toolbar_button,
        cursor="hand2",
    ).pack(side="left", padx=(0, 8))
    ttk.Button(
        header_btns,
        text="高级选项与工具",
        command=lambda: show_advanced(),
        style=toolbar_button,
        cursor="hand2",
    ).pack(side="left")

    ttk.Button(
        btn_bar,
        text="高级选项",
        command=lambda: show_advanced(),
        style=footer_button,
        cursor="hand2",
    ).pack(side="left", padx=4)
    stop_btn = ttk.Button(
        btn_bar,
        text="停止",
        command=request_stop,
        state="disabled",
        style=stop_button,
    )
    stop_btn.pack(side="left", padx=4)
    play_btn = ttk.Button(
        btn_bar,
        text="开始战役",
        command=lambda: launch("game"),
        style=play_button,
        cursor="hand2",
    )
    play_btn.pack(side="left", padx=(6, 0))

    ttk.Button(log_frame, text="发送输入", command=send_input).grid(row=1, column=1, padx=(6, 0), pady=(6, 0))
    input_text.bind("<Return>", send_input)
    ttk.Button(adv_actions, text="打开日志目录", command=open_logs).pack(side="right", padx=3)
    ttk.Button(adv_actions, text="保存设置", command=save).pack(side="right", padx=3)
    ttk.Button(adv_actions, text="预览命令", command=preview).pack(side="right", padx=3)
    build_btn = ttk.Button(adv_actions, text="仅构建引擎", command=lambda: launch("build"))
    build_btn.pack(side="right", padx=3)

    refresh_catalog_ui()
    window.protocol("WM_DELETE_WINDOW", close)
    window.after(80, poll)
    return window


def main() -> int:
    """Open the launcher without importing or initializing the game engine."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--settings", type=Path, default=SETTINGS, help="launcher preferences JSON path")
    args = parser.parse_args()
    try:
        window = create_window(args.settings)
    except (ImportError, OSError, ValueError) as error:
        parser.exit(1, f"无法打开启动器:{error}\n需要带 Tk 支持的 Python;原有 bin/run 命令仍可直接使用。\n")
    window.mainloop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
