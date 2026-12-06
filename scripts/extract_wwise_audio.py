#!/usr/bin/env python3
# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Extract curated AoE2:DE Wwise audio (.pck -> .opus) for openage.

Produces a compact, self-contained audio bundle under assets/converted/audio/:
  - music/     : Base + DLC background music playlist + victory/defeat themes
  - sfx/       : UI, alerts, unit/building selection/commands, combat, economy
  - voice/en/  : English taunts & voice cues (default playback language)
  - voice/zh/  : Chinese taunts & voice cues
  - manifest.json : Semantic cue -> [.opus relative paths] index read by C++

Requires:
  - vgmstream-cli (on PATH or $OPENAGE_VGMSTREAM_BIN)
  - ffmpeg with libopus (on PATH or $OPENAGE_FFMPEG_BIN)
  - wwiser under .bin/wwiser/wwiser-master (or $OPENAGE_WWISER_DIR)
  - genieutils (run with venv/bin/python3)
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time


ROOT = Path(__file__).resolve().parent.parent
DEFAULT_AOE2_DIR = Path.home() / "Library/Application Support/Steam/steamapps/common/AoE2DE/AgeOfEmpires2Data"
DEFAULT_OUT_DIR = ROOT / "assets/converted/audio"

MAX_VARIANTS_PER_CUE = 3
MAX_BASE_BGM_TRACKS = 18
MAX_DLC_BGM_TRACKS_PER_PACK = 4


def fnv1_32(name: str) -> int:
    """Compute Wwise 32-bit FNV-1 hash of an event/bank name."""
    h = 2166136261
    for b in name.lower().encode("utf-8"):
        h = ((h * 16777619) ^ b) & 0xFFFFFFFF
    return h


def load_wwiser():
    env_dir = os.environ.get("OPENAGE_WWISER_DIR", "")
    candidates = [Path(env_dir)] if env_dir else []
    candidates.append(ROOT / ".bin/wwiser/wwiser-master")
    candidates.append(Path("/tmp/wwiser-master"))
    for d in candidates:
        if d.is_dir() and (d / "wwiser").is_dir():
            sys.path.insert(0, str(d))
            from wwiser.parser.wparser import Parser
            return Parser
    raise RuntimeError(f"wwiser not found in {candidates}")


class PckIndex:
    """Fast offset index over one or more Wwise AKPK .pck archives."""

    def __init__(self, pck_paths: list[Path]):
        self.pck_paths = [p for p in pck_paths if p.is_file()]
        # wem_id -> (pck_path, offset, size)
        self.loose_wems: dict[int, tuple[Path, int, int]] = {}
        # bank_id -> (pck_path, offset, size)
        self.banks: dict[int, tuple[Path, int, int]] = {}
        # embedded DIDX wem_id -> (pck_path, abs_offset, size)
        self.embedded_wems: dict[int, tuple[Path, int, int]] = {}
        self._index_all()

    def _index_all(self) -> None:
        for pck in self.pck_paths:
            with open(pck, "rb") as f:
                hdr_fixed = f.read(28)
                if len(hdr_fixed) < 28 or hdr_fixed[:4] != b"AKPK":
                    continue
                _, _hdr_size, _ver, lang_sz, bnk_sz, wem_sz, _ext_sz = struct.unpack(
                    "<4sIIIIII", hdr_fixed
                )
                f.read(lang_sz)
                bnk_buf = f.read(bnk_sz)
                wem_buf = f.read(wem_sz)

                if len(bnk_buf) >= 4:
                    bnk_cnt = struct.unpack_from("<I", bnk_buf, 0)[0]
                    for i in range(bnk_cnt):
                        bid, blk, sz, off, _lid = struct.unpack_from("<IIIII", bnk_buf, 4 + i * 20)
                        abs_off = off * blk
                        self.banks[bid] = (pck, abs_off, sz)
                        self._index_bank_didx(f, pck, abs_off, sz)

                if len(wem_buf) >= 4:
                    wem_cnt = struct.unpack_from("<I", wem_buf, 0)[0]
                    for i in range(wem_cnt):
                        wid, blk, sz, off, _lid = struct.unpack_from("<IIIII", wem_buf, 4 + i * 20)
                        self.loose_wems[wid] = (pck, off * blk, sz)

    def _index_bank_didx(self, f, pck: Path, bank_off: int, bank_sz: int) -> None:
        """Index DIDX+DATA embedded WEMs inside a bank without reading DATA."""
        pos = bank_off
        end = bank_off + bank_sz
        didx_entries: list[tuple[int, int, int]] = []
        while pos + 8 <= end:
            f.seek(pos)
            tag = f.read(4)
            sz_bytes = f.read(4)
            if len(sz_bytes) < 4:
                break
            sz = struct.unpack("<I", sz_bytes)[0]
            body = pos + 8
            if tag == b"DIDX":
                raw = f.read(sz)
                didx_entries = [
                    struct.unpack_from("<III", raw, i * 12) for i in range(sz // 12)
                ]
            elif tag == b"DATA" and didx_entries:
                for wid, rel_off, wlen in didx_entries:
                    self.embedded_wems[wid] = (pck, body + rel_off, wlen)
                didx_entries = []
            pos = body + sz

    def read_wem(self, wem_id: int) -> bytes | None:
        loc = self.loose_wems.get(wem_id) or self.embedded_wems.get(wem_id)
        if loc is None:
            return None
        pck, off, sz = loc
        with open(pck, "rb") as f:
            f.seek(off)
            return f.read(sz)

    def wem_size(self, wem_id: int) -> int:
        loc = self.loose_wems.get(wem_id) or self.embedded_wems.get(wem_id)
        return loc[2] if loc else 0

    def extract_banks(self, out_dir: Path, bank_ids: list[int] | None = None) -> list[tuple[int, Path]]:
        out: list[tuple[int, Path]] = []
        for bid, (pck, off, sz) in self.banks.items():
            if bank_ids is not None and bid not in bank_ids:
                continue
            with open(pck, "rb") as f:
                f.seek(off)
                data = f.read(sz)
            path = out_dir / f"{pck.stem}_{bid}.bnk"
            path.write_bytes(data)
            out.append((bid, path))
        return out


def parse_hirc_banks(parser_cls, bnk_paths: list[Path]):
    """Parse Wwise .bnk HIRC sections into event -> wem_ids and music wem_ids."""
    events: dict[int, list[int]] = {}
    actions: dict[int, int] = {}
    sounds: dict[int, int] = {}
    containers: dict[int, list[int]] = {}
    music_wems: list[int] = []

    def find_field(node, name: str):
        if hasattr(node, "get_name") and node.get_name() == name:
            v = node.value() if callable(getattr(node, "value", None)) else node.value
            return v
        for c in (node.get_children() or []):
            r = find_field(c, name)
            if r is not None:
                return r
        return None

    def all_desc(node):
        for c in (node.get_children() or []):
            yield c
            yield from all_desc(c)

    for bnk_path in bnk_paths:
        parser = parser_cls()
        parser.parse_banks([str(bnk_path)])
        for bnk in parser.get_banks():
            for node in all_desc(bnk):
                if not hasattr(node, "get_name"):
                    continue
                nm = node.get_name()
                if nm == "CAkEvent":
                    uid = find_field(node, "ulID")
                    aids = [
                        find_field(sub, "ulActionID")
                        for sub in all_desc(node)
                        if hasattr(sub, "get_name") and sub.get_name() == "Action"
                    ]
                    if uid is not None:
                        events[uid] = [a for a in aids if a is not None]
                elif nm and nm.startswith("CAkAction") and nm != "CAkAction":
                    uid = find_field(node, "ulID")
                    tgt = find_field(node, "idExt")
                    if uid is not None and tgt is not None:
                        actions[uid] = tgt
                elif nm == "CAkSound":
                    uid = find_field(node, "ulID")
                    src = find_field(node, "sourceID")
                    if uid is not None and src is not None:
                        sounds[uid] = src
                elif nm == "CAkMusicTrack":
                    uid = find_field(node, "ulID")
                    srcs = [
                        find_field(sub, "sourceID")
                        for sub in all_desc(node)
                        if hasattr(sub, "get_name") and sub.get_name() == "AkMediaInformation"
                    ]
                    srcs = [s for s in srcs if s is not None]
                    music_wems.extend(srcs)
                    if uid is not None:
                        containers[uid] = srcs
                elif nm in (
                    "CAkRanSeqCntr",
                    "CAkActorMixer",
                    "CAkSwitchCntr",
                    "CAkLayerCntr",
                    "CAkMusicSegment",
                    "CAkMusicRanSeqCntr",
                    "CAkMusicSwitchCntr",
                ):
                    uid = find_field(node, "ulID")
                    kids: list[int] = []
                    for sub in all_desc(node):
                        if hasattr(sub, "get_name") and sub.get_name() in ("Child", "ulChildID"):
                            cid = find_field(sub, "ulID")
                            if cid is None:
                                cid = (
                                    sub.value()
                                    if callable(getattr(sub, "value", None))
                                    else getattr(sub, "value", None)
                                )
                            if isinstance(cid, int):
                                kids.append(cid)
                    if uid is not None:
                        containers[uid] = kids

    def resolve_event(eid: int) -> list[int]:
        out: list[int] = []
        seen: set[int] = set()

        def walk_c(cid: int, depth: int = 0) -> None:
            if depth > 10 or cid in seen:
                return
            seen.add(cid)
            if cid in sounds:
                out.append(sounds[cid])
            elif cid in containers:
                for k in containers[cid]:
                    if k in sounds:
                        out.append(sounds[k])
                    elif k in containers:
                        walk_c(k, depth + 1)
                    else:
                        out.append(k)

        for aid in events.get(eid, []):
            tgt = actions.get(aid)
            if tgt is not None:
                walk_c(tgt)
        # deduplicate preserving order
        dedup: list[int] = []
        seen_w: set[int] = set()
        for w in out:
            if w not in seen_w:
                seen_w.add(w)
                dedup.append(w)
        return dedup

    return events, resolve_event, list(dict.fromkeys(music_wems))


def transcode_wem_to_opus(
    wem_bytes: bytes,
    out_opus: Path,
    bitrate_kbps: int,
    vgmstream_bin: str,
    ffmpeg_bin: str,
) -> bool:
    """Decode .wem via vgmstream-cli and encode to .opus via ffmpeg."""
    if out_opus.is_file() and out_opus.stat().st_size > 0:
        return True
    out_opus.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        wem_path = tdp / "in.wem"
        wav_path = tdp / "mid.wav"
        wem_path.write_bytes(wem_bytes)

        r1 = subprocess.run(
            [vgmstream_bin, "-o", str(wav_path), str(wem_path)],
            capture_output=True,
            check=False,
        )
        if r1.returncode != 0 or not wav_path.is_file():
            return False

        r2 = subprocess.run(
            [
                ffmpeg_bin,
                "-y",
                "-v",
                "error",
                "-i",
                str(wav_path),
                "-c:a",
                "libopus",
                "-b:a",
                f"{bitrate_kbps}k",
                "-ar",
                "48000",
                str(out_opus),
            ],
            capture_output=True,
            check=False,
        )
        return r2.returncode == 0 and out_opus.is_file() and out_opus.stat().st_size > 0


def collect_dat_sound_events(dat_path: Path) -> dict[str, list[int]]:
    """Extract semantic cue -> [wwise_event_id] from empires2_x2_p1.dat."""
    from genieutils.datfile import DatFile

    df = DatFile.parse(dat_path)
    civ = df.civs[1] if len(df.civs) > 1 else df.civs[0]

    def unit(uid: int):
        return civ.units[uid] if 0 <= uid < len(civ.units) else None

    def to_u32(val: int | None) -> int:
        if not val:
            return 0
        return val & 0xFFFFFFFF

    def add_if(lst: list[int], val: int | None) -> None:
        u = to_u32(val)
        if u and u not in lst:
            lst.append(u)

    cues: dict[str, list[int]] = {}

    def register(key: str, ids: list[int]) -> None:
        vals = [x for x in ids if x]
        if vals:
            cues[key] = list(dict.fromkeys(vals))

    def graphic_wwise_ids(gid: int) -> list[int]:
        out: list[int] = []
        if 0 <= gid < len(df.graphics) and df.graphics[gid]:
            g = df.graphics[gid]
            add_if(out, getattr(g, "wwise_sound_id", 0))
            for ang in getattr(g, "angle_sounds", []) or []:
                for attr in ("wwise_sound_id", "wwise_sound_id_2", "wwise_sound_id_3"):
                    add_if(out, getattr(ang, attr, 0))
            for delta in getattr(g, "deltas", []) or []:
                dg = getattr(delta, "graphic_id", -1)
                if 0 <= dg < len(df.graphics) and df.graphics[dg]:
                    add_if(out, getattr(df.graphics[dg], "wwise_sound_id", 0))
        return out

    # Core unit archetypes: (cue_prefix, [unit_ids])
    unit_groups = {
        "unit.villager": [83, 293],
        "unit.infantry": [74, 75, 93],
        "unit.archer": [4, 7],
        "unit.cavalry": [448, 38],
        "unit.siege": [35, 280, 331],
        "unit.monk": [125],
        "unit.ship": [13, 539, 545],
        "wildlife.sheep": [594],
        "wildlife.wolf": [126],
        "wildlife.boar": [48],
    }

    for prefix, uids in unit_groups.items():
        sel, mov, atk, trn, die = [], [], [], [], []
        for uid in uids:
            u = unit(uid)
            if not u:
                continue
            add_if(sel, u.wwise_selection_sound_id)
            add_if(trn, u.wwise_train_sound_id)
            add_if(die, u.wwise_dying_sound_id)
            for wid in graphic_wwise_ids(u.dying_graphic):
                add_if(die, wid)
            if u.bird:
                add_if(mov, u.bird.wwise_move_sound_id)
                add_if(atk, u.bird.wwise_attack_sound_id)
        register(f"{prefix}.select", sel)
        register(f"{prefix}.move", mov)
        register(f"{prefix}.attack_order", atk)
        register(f"{prefix}.train", trn)
        register(f"{prefix}.death", die)

    # Core buildings
    building_groups = {
        "building.town_center": [109],
        "building.barracks": [12],
        "building.house": [70],
        "building.mill": [68],
        "building.lumber_camp": [562],
        "building.mining_camp": [584],
        "building.market": [84],
        "building.archery_range": [87],
        "building.stable": [101],
        "building.blacksmith": [103],
        "building.castle": [82],
        "building.tower": [79],
        "building.dock": [45],
        "building.farm": [50],
        "building.wall": [117, 72],
    }
    bld_construct: list[int] = []
    bld_destroy: list[int] = []
    for prefix, uids in building_groups.items():
        sel = []
        for uid in uids:
            u = unit(uid)
            if not u:
                continue
            add_if(sel, u.wwise_selection_sound_id)
            add_if(bld_destroy, u.wwise_dying_sound_id)
            for wid in graphic_wwise_ids(u.dying_graphic):
                add_if(bld_destroy, wid)
            if u.building:
                add_if(bld_construct, getattr(u.building, "wwise_construction_sound_id", 0))
        register(f"{prefix}.select", sel)
    register("building.construct", bld_construct)
    register("building.destroy", bld_destroy)

    # Melee attack (militia 74, knight 38), arrow (archer 4), siege (mangonel 280)
    melee_ids, arrow_ids, siege_ids = [], [], []
    for uid, target in [(74, melee_ids), (38, melee_ids), (4, arrow_ids), (280, siege_ids)]:
        u = unit(uid)
        if u and u.type_50:
            for wid in graphic_wwise_ids(u.type_50.attack_graphic):
                add_if(target, wid)
            # Also check projectile graphic sound if ranged
            proj_id = getattr(u.type_50, "projectile_unit_id", -1)
            proj = unit(proj_id) if proj_id >= 0 else None
            if proj:
                for wid in graphic_wwise_ids(proj.standing_graphic[0] if proj.standing_graphic else -1):
                    add_if(target, wid)
    register("combat.melee", melee_ids)
    register("combat.arrow", arrow_ids)
    register("combat.siege", siege_ids)

    # Villager tasks: lumberjack (123), gold miner (579), builder (118), farmer (259), forager (120)
    econ_map = {
        "econ.chop": 123,
        "econ.mine": 579,
        "econ.build": 118,
        "econ.farm": 259,
        "econ.forage": 120,
    }
    for cue_key, uid in econ_map.items():
        u = unit(uid)
        ids: list[int] = []
        if u and u.type_50:
            for wid in graphic_wwise_ids(u.type_50.attack_graphic):
                add_if(ids, wid)
        if u and u.bird:
            for task in getattr(u.bird, "tasks", []) or []:
                for gattr in ("work_graphic_id", "proceeding_graphic_id"):
                    gid = getattr(task, gattr, -1)
                    for wid in graphic_wwise_ids(gid):
                        add_if(ids, wid)
        register(cue_key, ids)

    return cues


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--aoe2-dir", type=Path, default=DEFAULT_AOE2_DIR)
    ap.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR)
    ap.add_argument("--jobs", type=int, default=max(2, (os.cpu_count() or 4) // 2))
    args = ap.parse_args()

    started = time.monotonic()
    vgmstream_bin = shutil.which(os.environ.get("OPENAGE_VGMSTREAM_BIN", "vgmstream-cli"))
    ffmpeg_bin = shutil.which(os.environ.get("OPENAGE_FFMPEG_BIN", "ffmpeg"))
    if not vgmstream_bin:
        raise SystemExit("vgmstream-cli not found on PATH")
    if not ffmpeg_bin:
        raise SystemExit("ffmpeg not found on PATH")

    wwise_dir = args.aoe2_dir / "wwise"
    dat_path = args.aoe2_dir / "resources/_common/dat/empires2_x2_p1.dat"
    sounds_json_path = args.aoe2_dir / "resources/_common/dat/sounds.json"

    parser_cls = load_wwiser()
    out_dir: Path = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)

    print("[1/5] Indexing Wwise .pck archives...", flush=True)
    base_idx = PckIndex([wwise_dir / "Base.pck", wwise_dir / "Base.1.pck"])
    dlc_indices = {
        dlc: PckIndex([wwise_dir / f"{dlc}.pck"])
        for dlc in ("DLC1", "DLC2", "DLC3")
        if (wwise_dir / f"{dlc}.pck").is_file()
    }
    voice_indices = {
        lang: PckIndex([wwise_dir / lang / "Base.pck", wwise_dir / lang / "Base.1.pck"])
        for lang in ("en", "zh")
        if (wwise_dir / lang / "Base.pck").is_file()
    }

    print("[2/5] Parsing HIRC soundbanks via wwiser...", flush=True)
    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        base_bnks = [p for _, p in base_idx.extract_banks(tdp)]
        _, resolve_base, base_music_wems = parse_hirc_banks(parser_cls, base_bnks)

        # Parse taunt bank (1700278926) for en and zh
        taunt_bank_id = 1700278926
        voice_taunts: dict[str, dict[int, list[int]]] = {}
        for lang, vidx in voice_indices.items():
            lang_dir = tdp / lang
            lang_dir.mkdir(exist_ok=True)
            v_bnks = [p for _, p in vidx.extract_banks(lang_dir, [taunt_bank_id])]
            v_events, resolve_v, _ = parse_hirc_banks(parser_cls, v_bnks)
            voice_taunts[lang] = {}
            for eid in v_events:
                wems = resolve_v(eid)
                if wems:
                    voice_taunts[lang][eid] = wems

    print("[3/5] Reading empires2_x2_p1.dat and sounds.json...", flush=True)
    sounds_json = json.loads(sounds_json_path.read_text(encoding="utf-8"))
    dat_cues = collect_dat_sound_events(dat_path)

    # Build conversion jobs: (wem_bytes_loader, rel_path, bitrate_kbps)
    # and semantic manifest: cue_name -> [rel_path, ...]
    manifest_cues: dict[str, list[str]] = {}
    # unique out_path -> (index_obj, wem_id, bitrate_kbps)
    jobs: dict[str, tuple[PckIndex, int, int]] = {}

    def schedule(cue: str, idx: PckIndex, wem_ids: list[int], subdir: str, bitrate: int, max_n: int = MAX_VARIANTS_PER_CUE) -> None:
        chosen: list[str] = []
        for wid in wem_ids:
            if idx.wem_size(wid) <= 0:
                continue
            rel = f"{subdir}/{wid}.opus"
            if rel not in jobs:
                jobs[rel] = (idx, wid, bitrate)
            if rel not in chosen:
                chosen.append(rel)
            if len(chosen) >= max_n:
                break
        if chosen:
            manifest_cues.setdefault(cue, [])
            for rel in chosen:
                if rel not in manifest_cues[cue]:
                    manifest_cues[cue].append(rel)

    # 3a. sounds.json UI & global alerts
    for item in sounds_json["sound_list"]:
        key = item["key"]
        h = fnv1_32(item["name"])
        wems = resolve_base(h)
        if wems:
            schedule(f"ui.{key}", base_idx, wems, "sfx", bitrate=48, max_n=2)

    # 3b. DAT unit/building/combat/economy SFX
    for cue_key, eids in dat_cues.items():
        wems: list[int] = []
        for eid in eids:
            for w in resolve_base(eid):
                if w not in wems:
                    wems.append(w)
        if wems:
            schedule(cue_key, base_idx, wems, "sfx", bitrate=40, max_n=MAX_VARIANTS_PER_CUE)

    # 3c. Background Music: full-length stereo tracks from Base.1.pck / Base.pck + DLC1-3
    # Prefer large WEMs (>1.5 MB = full music tracks rather than 5s jingles)
    full_base_bgm = [
        wid for wid in base_music_wems if base_idx.wem_size(wid) >= 1_500_000
    ]
    full_base_bgm.sort(key=lambda w: -base_idx.wem_size(w))
    schedule("music.bgm", base_idx, full_base_bgm, "music", bitrate=64, max_n=MAX_BASE_BGM_TRACKS)

    # Add curated DLC1/DLC2/DLC3 full-length music tracks
    for dlc_name, dlc_idx in dlc_indices.items():
        dlc_wems = [
            wid for wid, (_p, _o, sz) in dlc_idx.loose_wems.items() if sz >= 1_500_000
        ]
        dlc_wems.sort(key=lambda w: -dlc_idx.wem_size(w))
        schedule(
            "music.bgm",
            dlc_idx,
            dlc_wems,
            f"music/{dlc_name.lower()}",
            bitrate=64,
            max_n=MAX_DLC_BGM_TRACKS_PER_PACK,
        )

    # Victory & defeat themes (already in sounds.json as ui.victory / ui.defeat, also alias under music.*)
    for theme in ("victory", "defeat"):
        if f"ui.{theme}" in manifest_cues:
            manifest_cues[f"music.{theme}"] = list(manifest_cues[f"ui.{theme}"])

    # 3d. Voice packs: English (default) + Chinese taunts (1..105)
    # Match standard AoE2DE taunt event names: Play_Taunt_01 .. Play_Taunt_105
    taunt_hashes = {}
    for num in range(1, 106):
        for fmt in (f"Play_Taunt_{num:02d}", f"Play_Taunt_{num}", f"Play_Taunt_{num:03d}"):
            taunt_hashes[fnv1_32(fmt)] = num

    for lang, vidx in voice_indices.items():
        matched_nums: set[int] = set()
        for eid, wems in voice_taunts.get(lang, {}).items():
            if eid in taunt_hashes:
                num = taunt_hashes[eid]
                matched_nums.add(num)
                schedule(f"voice.{lang}.taunt_{num}", vidx, wems, f"voice/{lang}", bitrate=32, max_n=1)
        # If event naming differs for some taunts, include all remaining taunt bank entries by index
        if len(matched_nums) < 10:
            for idx_i, (eid, wems) in enumerate(sorted(voice_taunts.get(lang, {}).items()), start=1):
                schedule(f"voice.{lang}.taunt_{idx_i}", vidx, wems, f"voice/{lang}", bitrate=32, max_n=1)

    print(
        f"[4/5] Transcoding {len(jobs)} unique WEMs -> Opus (workers={args.jobs})...",
        flush=True,
    )

    ok_count = 0
    fail_count = 0

    def _run_job(rel: str, item: tuple[PckIndex, int, int]) -> tuple[str, bool]:
        idx, wid, br = item
        data = idx.read_wem(wid)
        if not data:
            return rel, False
        ok = transcode_wem_to_opus(data, out_dir / rel, br, vgmstream_bin, ffmpeg_bin)
        return rel, ok

    failed_rels: set[str] = set()
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futs = {pool.submit(_run_job, rel, item): rel for rel, item in jobs.items()}
        for fut in as_completed(futs):
            rel, ok = fut.result()
            if ok:
                ok_count += 1
            else:
                fail_count += 1
                failed_rels.add(rel)

    # Prune any failed files from manifest
    clean_cues: dict[str, list[str]] = {}
    for cue, rels in sorted(manifest_cues.items()):
        valid = [r for r in rels if r not in failed_rels and (out_dir / r).is_file()]
        if valid:
            clean_cues[cue] = valid

    manifest = {
        "version": 1,
        "default_voice_language": "en",
        "voice_languages": [lang for lang in ("en", "zh") if any(k.startswith(f"voice.{lang}.") for k in clean_cues)],
        "cues": clean_cues,
    }
    manifest_path = out_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True), encoding="utf-8")

    total_bytes = sum(p.stat().st_size for p in out_dir.rglob("*.opus"))
    elapsed = time.monotonic() - started
    print(
        f"[5/5] Done in {elapsed:.1f}s: {ok_count} ok, {fail_count} failed, "
        f"{len(clean_cues)} cues, total size = {total_bytes / (1024 * 1024):.1f} MB",
        flush=True,
    )
    print(f"Manifest written to {manifest_path}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
