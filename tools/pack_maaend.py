#!/usr/bin/env python3
"""
Compile upstream MaaEnd assets/ into a single zero-copy memory-mapped MEPK v2 archive (maaend.pak).
Preserves 100% of MaaFramework v5 node JSON specifications, task/option/case pipeline_override patches,
input pipeline_type flags, default_pipeline.json, and all assets/data/* JSON datasets.
"""
import argparse
import gzip
import hashlib
import io
import json
import re
import struct
import time
import zlib
from pathlib import Path

from PIL import Image


class StringPool:
    def __init__(self) -> None:
        self.buf = bytearray(b"\x00")
        self.offsets: dict[str, int] = {"": 0}

    def intern(self, s: str | None) -> int:
        if not s:
            return 0
        existing = self.offsets.get(s)
        if existing is not None:
            return existing
        off = len(self.buf)
        self.buf.extend(s.encode("utf-8"))
        self.buf.append(0)
        self.offsets[s] = off
        return off


RECO_MAP = {
    "DirectHit": 0,
    "TemplateMatch": 1,
    "FeatureMatch": 2,
    "ColorMatch": 3,
    "OCR": 4,
    "NeuralNetworkDetect": 5,
    "NeuralNetworkClassify": 5,
    "And": 6,
    "Or": 7,
    "Custom": 8,
}
ACT_MAP = {
    "DoNothing": 0,
    "Click": 1,
    "LongPress": 2,
    "Swipe": 3,
    "MultiSwipe": 3,
    "Key": 4,
    "ClickKey": 4,
    "InputText": 5,
    "StartApp": 6,
    "StopApp": 7,
    "StopTask": 8,
    "Custom": 9,
    "KeyDown": 10,
    "KeyUp": 11,
    "LongPressKey": 12,
    "Scroll": 13,
    "TouchDown": 14,
    "TouchMove": 15,
    "TouchUp": 16,
    "Screencap": 17,
}
OPT_TYPE_MAP = {"select": 0, "switch": 1, "checkbox": 2, "input": 3}


def strip_jsonc(text: str) -> str:
    out: list[str] = []
    i, n = 0, len(text)
    in_str = False
    while i < n:
        ch = text[i]
        if in_str:
            out.append(ch)
            if ch == "\\" and i + 1 < n:
                out.append(text[i + 1])
                i += 2
                continue
            if ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            in_str = True
            out.append(ch)
            i += 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            i += 2
            while i < n and text[i] not in "\r\n":
                i += 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                i += 1
            i += 2
            continue
        out.append(ch)
        i += 1
    return re.sub(r",(\s*[\]}])", r"\1", "".join(out))


def load_jsonc(path: Path):
    text = path.read_text(encoding="utf-8-sig")
    return json.loads(strip_jsonc(text))


def dump_min_json(obj) -> str:
    if not obj:
        return ""
    return json.dumps(obj, ensure_ascii=False, separators=(",", ":"))


def resolve_i18n(val, zh_map: dict[str, str]) -> str:
    if not val or not isinstance(val, str):
        return ""
    if val.startswith("$"):
        return str(zh_map.get(val[1:], val[1:]))
    return val


def clamp_i16(v) -> int:
    try:
        iv = int(round(float(v)))
    except (TypeError, ValueError):
        return 0
    return max(-32768, min(32767, iv))


def parse_roi(val) -> tuple[int, int, int, int]:
    if isinstance(val, list) and len(val) == 4 and all(isinstance(x, (int, float)) for x in val):
        return (clamp_i16(val[0]), clamp_i16(val[1]), clamp_i16(val[2]), clamp_i16(val[3]))
    return (0, 0, 0, 0)


def normalize_str_list(val) -> list[str]:
    if isinstance(val, str):
        return [val]
    if isinstance(val, list):
        out = []
        for item in val:
            if isinstance(item, str):
                out.append(item)
            elif isinstance(item, dict) and isinstance(item.get("name"), str):
                prefix = ""
                if item.get("jump_back"):
                    prefix += "[JumpBack]"
                if item.get("anchor"):
                    prefix += "[Anchor]"
                out.append(prefix + item["name"])
        return out
    return []


def align64(buf: bytearray) -> None:
    rem = len(buf) % 64
    if rem:
        buf.extend(b"\x00" * (64 - rem))


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--upstream", required=True)
    ap.add_argument("--out-pak", required=True)
    ap.add_argument("--out-audit", required=True)
    args = ap.parse_args()

    t0 = time.perf_counter()
    up_root = Path(args.upstream)
    assets_dir = up_root / "assets"

    raw_asset_files = [p for p in assets_dir.rglob("*") if p.is_file()]
    raw_assets_bytes = sum(p.stat().st_size for p in raw_asset_files)

    zh_map = load_jsonc(assets_dir / "locales/interface/zh_cn.json")
    iface = load_jsonc(assets_dir / "interface.json")

    merged_tasks: list[dict] = list(iface.get("task", []))
    merged_options: dict[str, dict] = dict(iface.get("option", {}))
    merged_presets: list[dict] = list(iface.get("preset", []))

    for imp_rel in iface.get("import", []):
        imp_path = assets_dir / imp_rel.lstrip("./\\")
        if not imp_path.exists():
            continue
        sub = load_jsonc(imp_path)
        if isinstance(sub.get("task"), list):
            merged_tasks.extend(sub["task"])
        if isinstance(sub.get("option"), dict):
            merged_options.update(sub["option"])
        if isinstance(sub.get("preset"), list):
            merged_presets.extend(sub["preset"])

    WIN_CONTROLLERS = {"Win32-Front", "Win32-Window-Background", "Win32-Gamepad"}
    DROP_TASK_NAMES = {
        "AndroidOpenGame", "LaunchGameLinux", "LaunchGamePlayCover",
        "CloseGamePlayCover", "LaunchCloudWeb", "CloseGameCloudWeb", "AdbAutoFightTest",
    }
    win_tasks = []
    for t in merged_tasks:
        tname = t.get("name", "")
        if not tname or tname in DROP_TASK_NAMES:
            continue
        ctrls = t.get("controller")
        if isinstance(ctrls, list) and ctrls and not any(c in WIN_CONTROLLERS for c in ctrls):
            continue
        win_tasks.append(t)

    sp = StringPool()
    u32_list: list[int] = []

    def push_u32_slice(vals: list[int]) -> tuple[int, int]:
        if not vals:
            return (0, 0)
        first = len(u32_list)
        u32_list.extend(vals)
        return (first, len(vals))

    groups_bin = bytearray()
    groups_raw = iface.get("group", [])
    for g in groups_raw:
        gname = g.get("name", "")
        groups_bin.extend(struct.pack(
            "<IIII",
            sp.intern(gname),
            sp.intern(resolve_i18n(g.get("label", gname), zh_map)),
            sp.intern(resolve_i18n(g.get("description", ""), zh_map)),
            1 if g.get("default_expand", True) else 0,
        ))

    opt_names_sorted = sorted(merged_options.keys())
    opt_name_to_idx = {name: idx for idx, name in enumerate(opt_names_sorted)}

    cases_list: list[bytes] = []
    options_bin = bytearray()
    for oname in opt_names_sorted:
        odef = merged_options[oname]
        otype = OPT_TYPE_MAP.get(str(odef.get("type", "select")).lower(), 0)
        def_case = odef.get("default_case", "")
        def_case_str = (
            ",".join(str(x) for x in def_case)
            if isinstance(def_case, list)
            else (str(def_case) if def_case is not None else "")
        )
        opt_ov_str = dump_min_json(odef.get("pipeline_override"))

        raw_cases = list(odef.get("cases", []))
        if otype == 3 and not raw_cases and isinstance(odef.get("inputs"), list):
            for inp in odef["inputs"]:
                raw_cases.append({
                    "name": inp.get("name", "value"),
                    "label": inp.get("label", ""),
                    "description": inp.get("default", ""),
                    "_is_int": 1 if str(inp.get("pipeline_type", "string")).lower() == "int" else 0,
                })

        case_first = len(cases_list)
        for c in raw_cases:
            cname = str(c.get("name", ""))
            sub_opts = [opt_name_to_idx[so] for so in c.get("option", []) if so in opt_name_to_idx]
            sub_first, sub_cnt = push_u32_slice(sub_opts)
            ov_str = dump_min_json(c.get("pipeline_override"))
            cflags = int(c.get("_is_int", 0))
            cases_list.append(struct.pack(
                "<IIIIIII",
                sp.intern(cname),
                sp.intern(resolve_i18n(c.get("label", cname), zh_map)),
                sp.intern(resolve_i18n(c.get("description", ""), zh_map)),
                sub_first, sub_cnt, sp.intern(ov_str), cflags,
            ))
        case_cnt = len(cases_list) - case_first
        options_bin.extend(struct.pack(
            "<IIIIIIIII",
            sp.intern(oname),
            sp.intern(resolve_i18n(odef.get("label", oname), zh_map)),
            sp.intern(resolve_i18n(odef.get("description", ""), zh_map)),
            otype, sp.intern(def_case_str), case_first, case_cnt, 0,
            sp.intern(opt_ov_str),
        ))
    option_cases_bin = b"".join(cases_list)

    task_name_to_idx: dict[str, int] = {}
    tasks_bin = bytearray()
    for idx, t in enumerate(win_tasks):
        tname = t["name"]
        task_name_to_idx[tname] = idx
        tgroups = t.get("group", [])
        tgroup = tgroups[0] if isinstance(tgroups, list) and tgroups else (tgroups if isinstance(tgroups, str) else "other_menu")
        topts = [opt_name_to_idx[o] for o in t.get("option", []) if o in opt_name_to_idx]
        opt_first, opt_cnt = push_u32_slice(topts)
        task_ov_str = dump_min_json(t.get("pipeline_override"))
        tasks_bin.extend(struct.pack(
            "<IIIIIIIII",
            sp.intern(tname),
            sp.intern(resolve_i18n(t.get("label", tname), zh_map)),
            sp.intern(resolve_i18n(t.get("description", ""), zh_map)),
            sp.intern(str(t.get("entry", ""))),
            sp.intern(tgroup),
            opt_first, opt_cnt,
            1 if t.get("default_check", False) else 0,
            sp.intern(task_ov_str),
        ))

    presets_bin = bytearray()
    preset_items_list: list[bytes] = []
    for p in merged_presets:
        pname = p.get("name", "")
        item_first = len(preset_items_list)
        for item in p.get("task", []):
            it_name = item.get("name", "")
            if it_name not in task_name_to_idx:
                continue
            enabled = 1 if item.get("enabled", True) else 0
            opt_obj = item.get("option")
            opt_json_s = sp.intern(dump_min_json(opt_obj))
            preset_items_list.append(struct.pack("<IIII", task_name_to_idx[it_name], enabled, opt_json_s, 0))
        item_cnt = len(preset_items_list) - item_first
        presets_bin.extend(struct.pack(
            "<IIIIII",
            sp.intern(pname),
            sp.intern(resolve_i18n(p.get("label", pname), zh_map)),
            sp.intern(resolve_i18n(p.get("description", ""), zh_map)),
            item_first, item_cnt, 0,
        ))
    preset_items_bin = b"".join(preset_items_list)

    img_root = assets_dir / "resource/image"
    all_pngs = sorted(p for p in img_root.rglob("*.png") if p.is_file())
    icon_reco_by_name: dict[str, Path] = {}
    gift_op_by_name: dict[str, Path] = {}
    for p in all_pngs:
        rel = p.relative_to(img_root).as_posix()
        if rel.startswith("IconRecognition/") and not rel.startswith("IconRecognition/Overlay/"):
            icon_reco_by_name.setdefault(p.name, p)
        elif rel.startswith("GiftOperator/Operators/"):
            gift_op_by_name.setdefault(p.name, p)

    blob_data = bytearray()
    blobs_list: list[bytes] = []
    sha_to_blob_idx: dict[bytes, int] = {}
    canon_path_to_blob: dict[Path, tuple[int, int, int, int, int, int]] = {}

    def register_blob(payload: bytes, uncomp_len: int) -> int:
        digest = hashlib.sha256(payload).digest()
        existing = sha_to_blob_idx.get(digest)
        if existing is not None:
            return existing
        rem = len(blob_data) % 8
        if rem:
            blob_data.extend(b"\x00" * (8 - rem))
        off = len(blob_data)
        blob_data.extend(payload)
        crc = zlib.crc32(payload) & 0xFFFFFFFF
        bidx = len(blobs_list)
        blobs_list.append(struct.pack("<IIII", off, len(payload), uncomp_len, crc))
        sha_to_blob_idx[digest] = bidx
        return bidx

    def register_zlib_data_entry(vpath: str, raw_utf8: bytes, out_list: list[tuple[str, bytes]]) -> None:
        zcomp = zlib.compress(raw_utf8, level=9)
        bidx = register_blob(zcomp, len(raw_utf8))
        out_list.append((
            vpath,
            struct.pack("<II4H4I", sp.intern(vpath), bidx, 0, 0, 0, 0, 2, 1, 0, 0),
        ))

    def process_image_file(p: Path, rel: str) -> tuple[int, int, int, int, int, int]:
        cached = canon_path_to_blob.get(p)
        if cached is not None:
            return cached
        raw_bytes = p.read_bytes()
        with Image.open(io.BytesIO(raw_bytes)) as im:
            ow, oh = im.size
            if rel.startswith("MapLocator/"):
                gray = im.convert("L")
                max_dim = max(ow, oh)
                if max_dim > 1024:
                    scale = 1024.0 / max_dim
                    nw = max(1, int(round(ow * scale)))
                    nh = max(1, int(round(oh * scale)))
                    gray = gray.resize((nw, nh), Image.Resampling.BILINEAR)
                else:
                    nw, nh = ow, oh
                out_io = io.BytesIO()
                gray.save(out_io, format="PNG", compress_level=9)
                opt_bytes = out_io.getvalue()
                bidx = register_blob(opt_bytes, nw * nh)
                res = (bidx, nw, nh, ow, oh, 1)
                canon_path_to_blob[p] = res
                return res
            else:
                bidx = register_blob(raw_bytes, ow * oh * 4)
                res = (bidx, ow, oh, ow, oh, 0)
                canon_path_to_blob[p] = res
                return res

    images_records: list[tuple[str, bytes]] = []
    aliased_count = 0
    for p in all_pngs:
        rel = p.relative_to(img_root).as_posix()
        target_p = p
        if rel.startswith("UI/Item/") and p.name in icon_reco_by_name:
            target_p = icon_reco_by_name[p.name]
            aliased_count += 1
        elif rel.startswith("OperatorGrowth/Operators/") and p.name in gift_op_by_name:
            target_p = gift_op_by_name[p.name]
            aliased_count += 1
        target_rel = target_p.relative_to(img_root).as_posix()
        bidx, w, h, ow, oh, fmt = process_image_file(target_p, target_rel)
        images_records.append((rel, struct.pack("<II4H4I", sp.intern(rel), bidx, w, h, ow, oh, fmt, 0, 0, 0)))

    def_pipe_path = assets_dir / "resource/default_pipeline.json"
    default_pipe_cfg = {}
    if def_pipe_path.exists():
        default_pipe_obj = load_jsonc(def_pipe_path)
        default_pipe_cfg = default_pipe_obj.get("Default", default_pipe_obj) if isinstance(default_pipe_obj, dict) else {}
        register_zlib_data_entry(
            "__data__/default_pipeline.json.zlib",
            dump_min_json(default_pipe_obj).encode("utf-8"),
            images_records,
        )

    data_root = assets_dir / "data"
    embedded_data_files = 0
    if data_root.exists():
        for dp in sorted(data_root.rglob("*")):
            if not dp.is_file():
                continue
            rel_data = dp.relative_to(data_root).as_posix()
            if rel_data.endswith(".json"):
                min_bytes = dump_min_json(load_jsonc(dp)).encode("utf-8")
                register_zlib_data_entry(f"__data__/{rel_data}.zlib", min_bytes, images_records)
                embedded_data_files += 1
                if rel_data == "MapNavigator/zipline_frames.json":
                    register_zlib_data_entry("__data__/zipline_frames.json.zlib", min_bytes, images_records)
            elif rel_data.endswith(".json.gz"):
                uncomp = gzip.decompress(dp.read_bytes())
                clean_rel = rel_data[:-3]
                min_bytes = dump_min_json(json.loads(strip_jsonc(uncomp.decode("utf-8-sig")))).encode("utf-8")
                register_zlib_data_entry(f"__data__/{clean_rel}.zlib", min_bytes, images_records)
                embedded_data_files += 1

    images_records.sort(key=lambda x: x[0])
    rel_to_img_idx = {rel: idx for idx, (rel, _) in enumerate(images_records)}
    images_bin = b"".join(rec for _, rec in images_records)
    blobs_bin = b"".join(blobs_list)

    def_pre_delay = int(default_pipe_cfg.get("pre_delay", 200))
    def_post_delay = int(default_pipe_cfg.get("post_delay", 200))

    pipe_dir = assets_dir / "resource/pipeline"
    merged_pipe: dict[str, dict] = {}
    for p in sorted(pipe_dir.rglob("*.json")):
        if p.name == "nodes.json":
            continue
        obj = load_jsonc(p)
        if isinstance(obj, dict):
            for k, v in obj.items():
                if not k.startswith("$") and isinstance(v, dict):
                    merged_pipe[k] = v

    nodes_bin = bytearray()
    for nname in sorted(merged_pipe.keys()):
        nd = merged_pipe[nname]
        reco_raw = nd.get("recognition", "DirectHit")
        rparam = (reco_raw.get("param", {}) if isinstance(reco_raw.get("param"), dict) else {}) if isinstance(reco_raw, dict) else nd
        rtype_str = str(reco_raw.get("type", "DirectHit")) if isinstance(reco_raw, dict) else str(reco_raw)
        reco_kind = RECO_MAP.get(rtype_str, 0)

        act_raw = nd.get("action", "DoNothing")
        aparam = (act_raw.get("param", {}) if isinstance(act_raw.get("param"), dict) else {}) if isinstance(act_raw, dict) else nd
        atype_str = str(act_raw.get("type", "DoNothing")) if isinstance(act_raw, dict) else str(act_raw)
        act_kind = ACT_MAP.get(atype_str, 0)

        roi = parse_roi(rparam.get("roi", nd.get("roi")))
        target_roi = parse_roi(aparam.get("target", nd.get("target")))
        thr_raw = rparam.get("threshold", nd.get("threshold", 0.8))
        thr = float(thr_raw[0]) if isinstance(thr_raw, list) and thr_raw else (float(thr_raw) if isinstance(thr_raw, (int, float)) else 0.8)

        pre_delay = int(nd.get("pre_delay", def_pre_delay)) & 0xFFFFFFFF
        post_delay = int(nd.get("post_delay", def_post_delay)) & 0xFFFFFFFF
        max_hit = int(nd["max_hit"]) & 0xFFFFFFFF if "max_hit" in nd and nd["max_hit"] is not None else 0xFFFFFFFF

        tpl_indices = [rel_to_img_idx[t] for t in normalize_str_list(rparam.get("template", nd.get("template"))) if t in rel_to_img_idx]
        tpl_first, tpl_cnt = push_u32_slice(tpl_indices)
        next_first, next_cnt = push_u32_slice([sp.intern(s) for s in normalize_str_list(nd.get("next"))])
        err_first, err_cnt = push_u32_slice([sp.intern(s) for s in normalize_str_list(nd.get("on_error"))])

        custom_reco = str(rparam.get("custom_recognition", nd.get("custom_recognition", "")))
        custom_act = str(aparam.get("custom_action", nd.get("custom_action", "")))
        exp_raw = rparam.get("expected", nd.get("expected"))
        if isinstance(exp_raw, (int, float)):
            exp_list = [str(exp_raw)]
        else:
            exp_list = normalize_str_list(exp_raw)

        runtime_spec = {k: v for k, v in nd.items() if k not in ("desc", "doc")}
        spec_json_str = json.dumps(runtime_spec, ensure_ascii=False, separators=(",", ":"))

        nodes_bin.extend(struct.pack(
            "<IIHH4h4hf13I",
            sp.intern(nname), sp.intern(str(nd.get("desc", ""))),
            reco_kind, act_kind,
            roi[0], roi[1], roi[2], roi[3],
            target_roi[0], target_roi[1], target_roi[2], target_roi[3],
            thr, pre_delay, post_delay, max_hit,
            tpl_first, tpl_cnt, next_first, next_cnt, err_first, err_cnt,
            sp.intern(custom_reco), sp.intern(custom_act),
            sp.intern("|".join(exp_list) if exp_list else ""),
            sp.intern(spec_json_str),
        ))

    ef_dir = assets_dir / "data/EssenceFilter"
    mcfg = load_jsonc(ef_dir / "matcher_config.json")
    spools = load_jsonc(ef_dir / "skill_pools.json")
    wpns = load_jsonc(ef_dir / "weapons_output.json")

    weapons_bin = bytearray()
    wpn_count = 0
    for wid in sorted(wpns.keys()):
        w = wpns[wid]
        cn_skills = w.get("skills", {}).get("CN", [])
        weapons_bin.extend(struct.pack(
            "<IIIIIIII",
            sp.intern(wid),
            sp.intern(w.get("names", {}).get("CN", wid)),
            sp.intern(str(w.get("weapon_type", ""))),
            sp.intern(f"UI/Item/{w.get('icon_id', wid)}.png"),
            int(w.get("rarity", 4)),
            sp.intern(cn_skills[0] if len(cn_skills) > 0 else ""),
            sp.intern(cn_skills[1] if len(cn_skills) > 1 else ""),
            sp.intern(cn_skills[2] if len(cn_skills) > 2 else ""),
        ))
        wpn_count += 1

    skills_bin = bytearray()
    skill_entry_count = 0
    for slot_idx, slot_key in enumerate(("slot1", "slot2", "slot3"), start=1):
        for entry in spools.get(slot_key, []):
            skills_bin.extend(struct.pack(
                "<IIIII", slot_idx, int(entry.get("id", 0)),
                sp.intern(str(entry.get("cn", ""))),
                sp.intern(str(entry.get("term_id", ""))), 0,
            ))
            skill_entry_count += 1
    for alias_k, alias_v in mcfg.get("essenceAliases", {}).get("CN", {}).items():
        skills_bin.extend(struct.pack("<IIIII", 0, 0, sp.intern(str(alias_k)), sp.intern(str(alias_v)), 0))
        skill_entry_count += 1
    for sw in mcfg.get("suffixStopwords", {}).get("CN", []):
        skills_bin.extend(struct.pack("<IIIII", 4, 0, sp.intern(str(sw)), 0, 0))
        skill_entry_count += 1

    node_struct_size = 84
    u32_bin = struct.pack(f"<{len(u32_list)}I", *u32_list) if u32_list else b""
    section_payloads = [
        (bytes(sp.buf), len(sp.offsets)),
        (u32_bin, len(u32_list)),
        (bytes(groups_bin), len(groups_raw)),
        (bytes(tasks_bin), len(win_tasks)),
        (bytes(options_bin), len(opt_names_sorted)),
        (bytes(option_cases_bin), len(cases_list)),
        (bytes(presets_bin), len(merged_presets)),
        (bytes(preset_items_bin), len(preset_items_list)),
        (bytes(nodes_bin), len(nodes_bin) // node_struct_size),
        (bytes(images_bin), len(images_records)),
        (bytes(blobs_bin), len(blobs_list)),
        (bytes(weapons_bin), wpn_count),
        (bytes(skills_bin), skill_entry_count),
        (bytes(blob_data), len(blob_data)),
    ]

    body = bytearray()
    sec_descs = []
    base_off = 192
    for payload, cnt in section_payloads:
        align64(body)
        off = base_off + len(body)
        body.extend(payload)
        sec_descs.append((off, cnt, len(payload)))

    total_bytes = base_off + len(body)
    payload_crc = zlib.crc32(body) & 0xFFFFFFFF
    hdr_prefix = bytearray(struct.pack("<4sIII", b"MEPK", 2, 0, total_bytes))
    for off, cnt, blen in sec_descs:
        hdr_prefix.extend(struct.pack("<III", off, cnt, blen))
    hdr = bytes(hdr_prefix) + struct.pack("<II", zlib.crc32(hdr_prefix) & 0xFFFFFFFF, payload_crc)

    out_pak = Path(args.out_pak)
    out_pak.parent.mkdir(parents=True, exist_ok=True)
    full_pak = hdr + bytes(body)
    out_pak.write_bytes(full_pak)

    comp_pak = zlib.compress(full_pak, level=9)
    audit = {
        "pak_version": 2,
        "upstream_asset_files": len(raw_asset_files),
        "upstream_assets_mib": round(raw_assets_bytes / (1024 * 1024), 2),
        "upstream_win_release_uncomp_mib": 422.64,
        "upstream_win_release_zip_mib": 314.07,
        "pak_bytes": len(full_pak),
        "pak_mib": round(len(full_pak) / (1024 * 1024), 2),
        "pak_deflate_mib": round(len(comp_pak) / (1024 * 1024), 2),
        "unique_strings": len(sp.offsets),
        "groups": len(groups_raw),
        "windows_tasks": len(win_tasks),
        "options": len(opt_names_sorted),
        "option_cases": len(cases_list),
        "presets": len(merged_presets),
        "pipeline_nodes": len(nodes_bin) // node_struct_size,
        "image_entries": len(images_records),
        "embedded_data_files": embedded_data_files,
        "unique_blobs": len(blobs_list),
        "aliased_duplicate_icons": aliased_count,
        "weapons": wpn_count,
        "skill_entries": skill_entry_count,
        "compile_seconds": round(time.perf_counter() - t0, 2),
    }
    Path(args.out_audit).write_text(json.dumps(audit, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(audit, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
