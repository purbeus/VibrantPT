# VibrantPT Architecture (`v2.0.0-dev`)

Standalone native DXR 1.1 (`cs_6_5` `RayQuery`) + 2-Bounce SHaRC GI + ReSTIR DI + NVIDIA Streamline DLSS-RR / AMD FSR / Intel XeSS (+ RR-free Demodulated SVGF) engine for retail **Minecraft Bedrock `1.26.7101.0`** (`6B1C57C1_149EE000`), injected at priority **`10`** (`5: BedrockInjector.dll -> 10: VibrantPT.dll -> 20: BedrockLOD.dll`).

## 0. Simple-Mode GPU-Driven Frontend (Track 1 + Pass 2 + Track 2 Phase B + Pass 4)
- **Track 1 Live-Atlas Terrain (`StandaloneChunkStreamer` + `GpuDrivenTerrain` + `TerrainAtlasCapture`):** `Tessellator::end` (`0x2238370`) harvests exact Mojang geometry + live `[0..1]` `atlas.terrain` UVs (supporting both 1024×1024 vanilla and 2048×1024 packs like Actions & Stuff), with `BedrockHostApiV3` `PassSkipFlags = 0xC` (`HOST_DISABLE_BAKED_VERTEX_AO | HOST_SKIP_NATIVE_TERRAIN`).
- **Track 2 Phase B Textured Unified Actor G-Buffer (`ActorGeometryCapture` + `SimpleGBufferFrontend`):** Single-pass `CSActorSkin` writes both `u0` dynamic BLAS triangles (`RAY_MASK_ENTITY`) and `u1` 64-byte `ActorGbufVertex` records (`currPosRel`, camera-reprojected `prevPosRel`, skinned world normals, `UVAnimation`-transformed `uv0`, `COLOR0`). Single-texture `Actor`/`ActorBase`/`Entity` draws rasterize into `mColortex1..4` + `mDepthD32f` (`c3.a = 0.75`) **before** `mDepthD32f -> mTransDepthD32f` copy and `RenderTranslucent`, so mobs/chests/paintings appear cleanly behind glass & water and receive full DXR GI/shadows/reflections + DLSS-RR/SVGF. Multi-layer/tinted actors (`ActorBanner`/`ActorTint`/`ActorPattern`/`ActorGlint`/`ActorMultiTexture`) remain in the dynamic shadow BLAS and are relit on `simpleColor` via `simple_entity_relight.hlsl`.
- **Pass 2 Translucent Split & Pass 4 Simple Weather:** `VSTerrainOpaque`/`PSTerrain` feeds opaque/cutout MRTs; `VSTerrainTrans`/`PSTerrainTranslucent` writes water (including waterlogged `stor1` Blend-layer quads), glass, and portals to `mTransC6`/`mTransC7`/`mTransDepthD32f` for post-upscaler `CSTranslucent`. `Weather.material.bin` rain/snow curtains are replayed via a 1x companion PSO into `mTransC6` only (`c7.a == 0` -> `CSTranslucent` `isRainOnly`).
- **Cross-Vendor Upscaler & SVGF (`StreamlineManager` + `CrossVendorUpscaler` + `PtDenoiserPass`):** Bypasses `sl.interposer.dll` under WineGDK/Proton (Steam Deck) and falls back to AMD FSR / Intel XeSS + Demodulated SVGF whenever `!IsDLSSRRSupported()` on both VV and Simple Mode.

## 1. PSO Classification & Companion Hardware Stencil Tagging (`RenderDragonFrontend` + `D3D12Hook`)
- `RenderDragonFrontend` resolves every `CreateGraphicsPipelineState` / `CreatePipelineState` stream via exact shader-digest matching (verified from retail `.material.bin` via `tools/inspect_vv_materials.py`) and caches companion PSOs with hardware stencil writes (`STENCIL_OP_REPLACE`, write mask per class):
  - **Skipped passes:** Mojang shadow cascades, `Clouds*`, `SunMoon*`, `Stars*`, `Bloom`, `DeferredMixedResolution*`, `WaterExtinction`, `DeferredWater`, `CS:Volumetrics*`, and duplicate `WaterPrepass`.
  - **Neutral companion swaps:** `VolumeScattering` (`rd_neutral_volume.hlsl`) and `LuminanceHistogram` (`rd_neutral_exposure.hlsl`, locking `preExposure = 1.0`).
  - **Hardware `S8` stencil masks (`opaqueDepth` `D24_UNORM_S8_UINT`):**
    - `0x80` — `MeshFallbackPrepass` (beacon inner core; captured pre-clear in `mPreActorDepth` before Mojang's mid-frame stencil clear).
    - `0x02` — `ActorBannerForwardPBR` (hanging/standing banners).
    - `0x04` — `GlowInkSignForwardPBR` / `MeshFallbackForwardPBR` (signs).
    - `0x08` — `RenderChunkForwardPBR` (portals, glass, rails, grates).
    - `0x10` — `ActorForwardPBR` 1-RT translucent (beacon outer glowing sheath, translucent actors).
    - `0x20` — `ParticleForwardPBR` (fireflies, embers, smoke, rain).
    - `0x40` — Selection outline `LINE` PSO (`rd_selection_outline_ps.hlsl`).

## 2. 5-Point `ExecuteCommandLists` Splice (`RenderDragonSplice`)
1. **`listA0` (after `MeshFallbackPrepass`, before `ActorPrepass` / mid-frame `ClearDepthStencilView(STENCIL)`):** Copies `targets.opaqueDepth` (D24+S8) -> `mPreActorDepth` so `MeshFallbackPrepass` bit `0x80` survives Mojang's stencil clear without altering any Mojang actor stencil state.
2. **`listA1` (after `opaqueIdx`):** Copies `opaqueDepth` -> `mRdOpaqueDepthCopy`; runs `RenderDragonUnpackPass` (`gbuffer_rd_unpack.hlsl`), binding `mPreActorDepth` Plane 1 (`t7`) to decode untouched `0x80` beacon inner cores, all 64 bits of `gbuf0`, native `metalness`/`subsurface` from `gbuf1`, octahedral normals & valid zero actor MVs from `gbuf2`, `256^3` toroidal `g_VoxelBlockIdTex`, and `CutoutAlphaAtlas`.
3. **`listA2` (after `transIdx`):**
   - `CSActorSkin` -> dynamic entity BLAS (`RAY_MASK_ENTITY`, Overworld/Nether/End).
   - Chunk BLAS/TLAS updates (8-slot compaction ring, bounded per-frame destroy drain) + `gbuffer_rd_translucent_unpack.hlsl`.
   - **B0 Light Hierarchy:** Nearest-16,384 emitter selection -> `CSMortonCodes` -> dynamic power-of-2 `CSBitonicSort*` -> `CSInitLeaves` -> `CSReduceLevel` -> `CSBuildTop4Grid`.
   - **B1–B3 SHaRC (`2^20` entries, 32 MB):** `CSVisibility`, `CSTrace`, `CSResolve`.
   - **B4 Lighting:** `CSVolumetrics` -> `CSComposite` (ReSTIR DI + sun/moon DXR shadows + roof-ray indoor rain gating) -> `CSIndirectAndSpec` (1-bounce GI + glossy GGX reflections).
   - **Stage C & C2:** NVIDIA Streamline DLSS-RR -> `mHdrTarget` (`RGBA16F`) -> `CSTranslucent` (water, underwater caustics, Snell's window, native-4K interior-sky bypass).
4. **`listCPre` (before Mojang forward draws):** Copies `mHdrTarget` -> `targets.deferredHdr` (`R11G11B10_FLOAT`) via `hdr_blit.hlsl`. Mojang forward draws execute with Companion PSOs stamping exact `S8` bits into `targets.opaqueDepth`.
5. **`listC` (after `fwdEndIdx`) & `listB` (before Present):**
   - Transitions `mRdOpaqueDepthCopy` + post-forward `targets.opaqueDepth` (`fwdDepthStencil`) once to `NON_PIXEL_SHADER_RESOURCE`.
   - `CSGlassComposite` (`glass_composite.hlsl`): reads post-forward `S8` (`t14`) + depth (`t15`) to run **real DXR relighting** (sun/moon shadows + thin-cloth backlighting + 4-ray deterministic hemisphere sky/SHaRC GI + top-4 shadow-tested `g_EmissiveLights` + `ApplyFogG`) for banners (`0x02`) & signs (`0x04`) directly into `mHdrTarget`, then composites DXR glass & Band-4 copper grates on top.
   - `BedrockLOD` interop pass (`RecordLodPasses`, receiving live `skyZenith`/`skyHorizon`/`cloudParams`).
   - `CSBloomPrefilter` (soft-knee quadratic threshold, full-precision FP16 `g_Color0` on non-forward pixels, full inner-core preservation under beacon outer sheaths) -> `CSBloomDownsample`/`Upsample` -> `CSFinalPost` -> `post_aa.hlsl` -> Tier-2 Style Pack hook -> `listB` blit to `preHudLdr` + `ImGuiOverlay` (`F8`/`F9`).

## 3. Codebase Map
- **`mod/src/hook/`:** `D3D12Hook.cpp`, `D3D12Runtime.{h,cpp}`, `RenderDragonSplice.{h,cpp}`, `RenderDragonFrontend.{h,cpp}`, `ResourceStateTracker.{h,cpp}`, `RenderDragonDumper.{h,cpp}`.
- **`mod/src/dxr/`:** `RayQueryLightingPass`, `AccelerationStructureManager`, `ChunkGeometryPool`, `TexelCache`, `FinalPostPass`, `ActorGeometryCapture`, `CutoutAlphaAtlas`, `RenderDragonUnpackPass`, `EmissivePalette.h`.
- **`mod/src/interop/`:** `InteropHost.{h,cpp}`, byte-identical `BedrockHostApiV1.h` (3 repos) & `BedrockModInteropV1.h` (2 repos).
- **`mod/src/standalone/`:** `StandaloneEntry.cpp`, `BedrockOffsets.{h,cpp}`, `StandaloneWorldAdapter.cpp`, `StandaloneChunkStreamer.cpp` (feeds DXR voxel/mesh geometry + `BedrockLodLiveChunkV1` RAM snapshots).
- **`mod/src/core/`, `style/`, `overlay/`:** `SettingsStore`, `ShippingDefaults.inl`, `FrameTelemetry`, `AsyncLogger`, `StylePackManager`, `ImGuiOverlay`.
- **`mod/shaders/` (`51` compiled DXIL entry points):** All compute passes (`cs_6_5`), vertex-pulled GPU terrain + unified actor G-buffer (`terrain_render.hlsl`, `terrain_cull.hlsl`, `actor_skin.hlsl`, `simple_gbuf_downsample.hlsl`, `simple_entity_relight.hlsl`), RR-free Demodulated SVGF (`pt_denoise.hlsl`), `hdr_blit.hlsl`, and companion shaders (`rd_neutral_{exposure,volume}.hlsl`, `rd_selection_outline_ps.hlsl`).
- **`tools/`:** `check_abi.py`, `inspect_vv_materials.py`, `port_bedrock_offsets.py`, `plot_bench.py`, `audit_blocks.py`.
- Resource budgets: [../BedrockLOD/docs/RESOURCE_BUDGET.md](../BedrockLOD/docs/RESOURCE_BUDGET.md).
