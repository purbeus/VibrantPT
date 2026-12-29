#!/usr/bin/env python3
"""
Extract Mojang's exact retail Vibrant Visuals atmospherics, lighting, color_grading,
water, pbr, shadows, and fog JSONs directly from Microsoft.MinecraftUWP *.brarchive files.
"""
import json
import os
import struct
import subprocess
import sys
from pathlib import Path

PROJECTS_ROOT = Path(__file__).resolve().parent.parent.parent
OUT_MD   = PROJECTS_ROOT / "BedrockInjector" / "docs" / "audits" / "vv_palette_ground_truth.md"
OUT_JSON = PROJECTS_ROOT / "BedrockInjector" / "docs" / "audits" / "vv_palette_ground_truth.json"


def find_minecraft_install() -> Path:
    ps = subprocess.check_output(
        ["powershell", "-NoProfile", "-Command",
         "(Get-AppxPackage -Name 'Microsoft.MinecraftUWP' | Select-Object -First 1).InstallLocation"],
        text=True,
    ).strip()
    if not ps or not Path(ps).is_dir():
        raise SystemExit("[ERROR] Microsoft.MinecraftUWP install not found.")
    return Path(ps)


def unpack_brarchive(path: Path) -> dict[str, bytes]:
    data = path.read_bytes()
    if len(data) < 16:
        return {}
    _magic, count, version = struct.unpack_from("<QII", data, 0)
    if version != 1 or count > 100000:
        return {}
    table_end = 16 + count * 256
    if table_end > len(data):
        return {}
    out: dict[str, bytes] = {}
    for i in range(count):
        base = 16 + i * 256
        name_len = data[base]
        name = data[base + 1 : base + 1 + name_len].decode("utf-8", errors="replace")
        off, size = struct.unpack_from("<II", data, base + 248)
        payload = data[table_end + off : table_end + off + size]
        out[name] = payload
    return out


def strip_json_comments(text: str) -> str:
    lines = []
    for ln in text.splitlines():
        s = ln.lstrip()
        if s.startswith("//"):
            continue
        lines.append(ln)
    return "\n".join(lines)


def main() -> int:
    mc = find_minecraft_install()
    packs_root = mc / "data" / "resource_packs"
    categories = ("atmospherics", "lighting", "color_grading", "water", "pbr", "shadows")
    # Merge in ascending pack version order so newer overrides (e.g. vanilla_1.26.70) win cleanly
    pack_dirs = sorted(
        [d for d in packs_root.iterdir() if d.is_dir() and d.name.startswith("vanilla")],
        key=lambda d: [(0, int(x)) if x.isdigit() else (1, x) for x in d.name.replace("_", ".").split(".")],
    )

    merged: dict[str, dict[str, dict]] = {c: {} for c in categories}
    sources: dict[str, dict[str, str]] = {c: {} for c in categories}

    for pdir in pack_dirs:
        arch_dir = pdir / "__brarchive"
        if not arch_dir.is_dir():
            continue
        for cat in categories:
            arch = arch_dir / f"{cat}.brarchive"
            if not arch.is_file():
                continue
            entries = unpack_brarchive(arch)
            for fname, blob in entries.items():
                try:
                    obj = json.loads(strip_json_comments(blob.decode("utf-8", errors="replace")))
                except Exception:
                    continue
                merged[cat][fname] = obj
                sources[cat][fname] = f"{pdir.name}/__brarchive/{cat}.brarchive"

    # Also capture key renderer JSONs
    renderer_cfg = {}
    for rel in (
        "renderer/atmospheric_weather.json",
        "renderer/average_luminance.json",
        "renderer/deferred_renderer.json",
        "renderer/tone_mapping.json",
        "renderer/shared_config/bloom_configuration.shared.json",
        "renderer/shared_config/deferred_lighting_configuration.shared.json",
    ):
        fp = mc / "data" / rel
        if fp.is_file():
            try:
                renderer_cfg[rel] = json.loads(strip_json_comments(fp.read_text(encoding="utf-8", errors="replace")))
            except Exception:
                pass

    OUT_MD.parent.mkdir(parents=True, exist_ok=True)
    OUT_JSON.write_text(
        json.dumps({"install": str(mc), "renderer": renderer_cfg, "categories": merged, "sources": sources}, indent=2),
        encoding="utf-8",
    )

    md_lines = [
        "# Retail Minecraft Bedrock Vibrant Visuals Palette Ground Truth",
        "",
        f"Install: `{mc}`",
        "",
    ]
    for cat in categories:
        md_lines.append(f"## Category: `{cat}` ({len(merged[cat])} files)")
        for fname in sorted(merged[cat].keys()):
            md_lines.append(f"### `{fname}` (from `{sources[cat][fname]}`)")
            md_lines.append("```json")
            md_lines.append(json.dumps(merged[cat][fname], indent=2))
            md_lines.append("```")
            md_lines.append("")

    OUT_MD.write_text("\n".join(md_lines) + "\n", encoding="utf-8")
    print(f"[vv_palette] Wrote {OUT_MD} ({OUT_MD.stat().st_size / 1024:.1f} KB)")
    for cat in categories:
        print(f"  {cat:16s}: {len(merged[cat]):3d} files -> {', '.join(sorted(merged[cat].keys())[:8])}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
