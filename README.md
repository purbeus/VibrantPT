# VibrantPT (`v1.1.12`)

Standalone native **DXR 1.1 (`cs_6_5` inline `RayQuery`) + 2-Bounce SHaRC GI + ReSTIR DI + NVIDIA Streamline DLSS Ray Reconstruction** path-tracing engine (`VibrantPT.dll`) for retail **Minecraft Bedrock `1.26.7101.0`** (`6B1C57C1_149EE000`). Ships with the built-in **DitherTracer** drop-in Style Pack (`packs/dithertracer/`).

## Core Capabilities
- **Zero-Assumption RenderDragon Prepass & Forward Routing:** Decodes all 64 bits of retail `gbuf0Uint16` + native `metalness`/`subsurface` from `gbuf1Unorm8` + octahedral normals and valid zero actor MVs from `gbuf2Fp16`. Routes forward passes via exact hardware stencil bits stamped by Companion PSOs (`0x02` banners, `0x04` signs, `0x08` chunk forward, `0x10` translucent actors/beacon outer sheath, `0x20` particles, `0x40` selection outline, `0x80` pre-clear `MeshFallbackPrepass` beacon inner core).
- **Full-Scene DXR 1.1 Path Tracing:** `CSActorSkin` dynamic entity BLAS (Overworld/Nether/End), `BlockVisualRegistry`-backed 16×16 `CutoutAlphaAtlas`, nearest-16,384 emitter selection + power-of-2 bitonic light tree + 32³ light grid, 2-bounce `2^20` SHaRC GI, ReSTIR DI, smooth volumetrics, NVIDIA DLSS-RR, `CSTranslucent` water, and `CSGlassComposite` (DXR glass, Band-4 copper grates, and full DXR shadow/hemisphere-GI/emitter relighting for hanging banners & signs).
- **Clean Post-Processing & Style Packs:** Full-precision FP16 `g_Color0` path for non-forward pixels + soft-knee quadratic bloom (zero sky/beacon flicker), Khronos/Soft-Filmic/AgX tonemapping, `post_aa.hlsl`, and live-swappable Style Packs (`VibrantPT`, `DitherTracer`, `Retro Amber`) via `F8`.
- **Ecosystem Interop (`5 -> 10 -> 20`):** Co-loads seamlessly with `BedrockInjector.dll` (`BedrockHostApiV1.h`) and `BedrockLOD.dll` (`BedrockModInteropV1.h`, sharing live sky/horizon/cloud/fog parameters and streaming live `LevelChunk` RAM snapshots).

## Requirements & Build
- **Host:** Windows 10/11 x64, VC++ 2015–2022 x64 Redistributable, retail Bedrock `1.26.7101.0`, DXR 1.1 RTX GPU (4 GB `LowVram4GB` & 8 GB+ 4K Desktop tiers).
- **Build:** Run `python ..\BedrockInjector\tools\direct_dev.py build all` (or `xmake f -P mod -p windows -a x64 -m release -y; xmake build -P mod VibrantPT`). Automatically runs `tools/check_abi.py` and compiles all **20** HLSL shaders (`mod/shaders/*.hlsl`, `dxc -WX -O3`).
- **Forensics & Offset Porting:**
  - `python tools/inspect_vv_materials.py` — Offline `.material.bin` DXIL/digest ground-truth analyzer via `dxc -dumpbin`.
  - `python tools/port_bedrock_offsets.py` — Retail offset porter + `ActorPrepass` bone-register verifier.
  - `F8 -> Dump 1:1 Frame Graph` — Live `RenderDragonDumper` PSO state + crosshair G-buffer/depth/S8/HDR probe capture.

## Documentation
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — RenderDragon 5-point splice, PSO/S8 routing, and module map
- [docs/CONTRACT.md](docs/CONTRACT.md) — Verified C++/HLSL ABI, G-buffer bit layout, stencil bits, and `RAY_MASK_*`
- [docs/STYLE_PACK_SDK.md](docs/STYLE_PACK_SDK.md) — Tier 1 JSON & Tier 2 `.cso` Style Pack spec
- Resource budgets: [../BedrockLOD/docs/RESOURCE_BUDGET.md](../BedrockLOD/docs/RESOURCE_BUDGET.md)
