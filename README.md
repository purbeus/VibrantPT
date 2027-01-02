# VibrantPT (`v2.0.0-dev`)

Standalone native **DXR 1.1 (`cs_6_5` inline `RayQuery`) + 2-Bounce SHaRC GI + ReSTIR DI + NVIDIA DLSS Ray Reconstruction / AMD FSR / Intel XeSS (+ RR-free Demodulated SVGF)** path-tracing engine (`VibrantPT.dll`) for retail **Minecraft Bedrock `1.26.7101.0`** (`6B1C57C1_149EE000`) on Windows x64 and Steam Deck (WineGDK / Proton). Ships with the built-in **DitherTracer** drop-in Style Pack (`packs/dithertracer/`).

## Core Capabilities
- **Dual-Mode Frontend (Vibrant Visuals & Track 1 Simple Mode):**
  - **Simple Mode (`SimpleGBufferFrontend` + `GpuDrivenTerrain`):** Harvests exact Mojang geometry + live `[0..1]` `atlas.terrain` UVs at `Tessellator::end` (`0x2238370`), splits opaque vs. translucent GPU terrain (`VSTerrainOpaque`/`VSTerrainTrans`/`PSTerrainTranslucent` -> `CSTranslucent`), GPU-skins single-texture actors (`Actor`/`ActorBase`/`Entity`) directly into the unified 5-MRT G-buffer (Track 2 Phase B), and replays `Weather.material.bin` rain/snow curtains into `mTransC6` (Pass 4) — ~620 MB leaner and ~15 FPS faster than VV at 4K.
  - **Vibrant Visuals:** Decodes all 64 bits of retail `gbuf0Uint16` + native `metalness`/`subsurface` from `gbuf1Unorm8` + octahedral normals and valid zero actor MVs from `gbuf2Fp16`, routing forward passes via exact hardware stencil bits stamped by Companion PSOs (`0x02` banners, `0x04` signs, `0x08` chunk forward, `0x10` translucent actors/beacon outer sheath, `0x20` particles/weather, `0x40` selection outline, `0x80` pre-clear `MeshFallbackPrepass` beacon inner core).
- **Cross-Vendor Upscaling & RR-Free Denoising:** NVIDIA Streamline DLSS-RR on RTX GPUs; automatic `CrossVendorUpscaler` (AMD FSR / Intel XeSS) + built-in Demodulated SVGF (`PtDenoiserPass`) on AMD/Intel/Steam Deck (WineGDK bypasses `sl.interposer.dll` automatically).
- **Full-Scene DXR 1.1 Path Tracing:** `CSActorSkin` dynamic entity BLAS (Overworld/Nether/End), `BlockVisualRegistry`-backed 16×16 `CutoutAlphaAtlas`, nearest-16,384 emitter selection + power-of-2 bitonic light tree + 32³ light grid, 2-bounce `2^20` SHaRC GI, ReSTIR DI (64 m secondary light range), smooth volumetrics, `CSTranslucent` water/glass/portals, and `CSGlassComposite`.
- **Clean Post-Processing & Style Packs:** Full-precision FP16 `g_Color0` path for non-forward pixels + soft-knee quadratic bloom, Khronos/Soft-Filmic/AgX tonemapping, `post_aa.hlsl`, and live-swappable Style Packs (`VibrantPT`, `DitherTracer`, `Retro Amber`) via `F8`.
- **Ecosystem Interop (`5 -> 10 -> 20`):** Co-loads seamlessly with `BedrockInjector.dll` (`BedrockHostApiV1..V3`) and `BedrockLOD.dll` (`BedrockModInteropV1.h`, sharing live sky/horizon/cloud/fog parameters and streaming live `LevelChunk` RAM snapshots).

## Requirements & Build
- **Host:** Windows 10/11 x64 (VC++ 2015–2022 x64 Redistributable) or Steam Deck / Linux (WineGDK / Proton via `version.dll` proxy), retail Bedrock `1.26.7101.0`, DXR 1.1 GPU (NVIDIA RTX, AMD RDNA 2+, Intel Arc; `LowVram4GB` / `Handheld15W` <= 340 MB & Desktop 8 GB+ 4K tiers).
- **Build:** Run `python ..\BedrockInjector\tools\direct_dev.py build all` (or `xmake f -P mod -p windows -a x64 -m release -y; xmake build -P mod VibrantPT`). Automatically runs `tools/check_abi.py` and compiles all **51** DXIL shader entry points (`dxc -WX -O3`).
- **Forensics & Offset Porting:**
  - `python tools/inspect_vv_materials.py` — Offline `.material.bin` DXIL/digest ground-truth analyzer via `dxc -dumpbin`.
  - `python tools/port_bedrock_offsets.py` — Retail offset porter + `ActorPrepass` bone-register verifier.
  - `F8 -> Dump 1:1 Frame Graph` — Live `RenderDragonDumper` PSO state + crosshair G-buffer/depth/S8/HDR probe capture.

## Documentation
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — RenderDragon 5-point splice, PSO/S8 routing, and module map
- [docs/CONTRACT.md](docs/CONTRACT.md) — Verified C++/HLSL ABI, G-buffer bit layout, stencil bits, and `RAY_MASK_*`
- [docs/STYLE_PACK_SDK.md](docs/STYLE_PACK_SDK.md) — Tier 1 JSON & Tier 2 `.cso` Style Pack spec
- Resource budgets: [../BedrockLOD/docs/RESOURCE_BUDGET.md](../BedrockLOD/docs/RESOURCE_BUDGET.md)
