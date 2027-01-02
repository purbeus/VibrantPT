# VibrantPT C++/HLSL & RenderDragon Contract (`v2.0.0-dev`)

**Target:** Retail Minecraft Bedrock `1.26.7101.0` (`6B1C57C1_149EE000`) | **Verified automatically on every build by** [tools/check_abi.py](../tools/check_abi.py).

## 1. Retail RenderDragon G-Buffer Bit Layout (DXIL-Verified)
- **`gbuf0Uint16` (`R16G16B16A16_UINT`):**
  - `.x[0..7]` = Emissive (`0..255`), `.x[8..15]` = LinearRoughness (`0..255`).
  - `.y[0..15]`, `.z[0..15]` = RGBM voxel blocklight (`blockLightRGB`).
  - `.w[0..7]` = Full 8-bit skylight (`0..255`), `.w[8]` = Actor bit (`1` = `ActorPrepass`), `.w[9..11]` = Quantized cardinal face normal (`0`=smooth, `1..6`=`±X/±Y/±Z`).
- **`gbuf1Unorm8` (`R8G8B8A8_UNORM`):** `.rgb` = linear/sRGB albedo * biome tint; `.a` = dual encoding (`> 0.5` = metalness `(a - 0.5)*2`, `< 0.5` = subsurface `(0.5 - a)*2`, `~0.5` = neutral dielectric).
- **`gbuf2Fp16` (`R16G16B16A16_FLOAT`):** `.xy` = octahedral world normal; `.zw` = screen-space motion vectors (zero MV is valid for stationary actors — never treated as invalid).

## 2. Companion PSO Hardware Stencil Masks (`targets.opaqueDepth` Plane 1 `S8`)
| Bit | Constant | Source Pass / Purpose |
| :--- | :--- | :--- |
| `0x02` | `FWD_S8_BANNER` | `ActorBannerForwardPBR` -> DXR relighting in `CSGlassComposite` |
| `0x04` | `FWD_S8_SIGN` | `GlowInkSignForwardPBR` / `MeshFallbackForwardPBR` -> DXR relighting + glow-ink in `CSGlassComposite` |
| `0x08` | `FWD_S8_CHUNK_FWD` | `RenderChunkForwardPBR` -> Nether portal vortex (`c7.a > 0.88`), rails, glass |
| `0x10` | `FWD_S8_ACTOR_FWD` | `ActorForwardPBR` 1-RT translucent -> beacon outer glowing sheath / translucent actors |
| `0x20` | `FWD_S8_PARTICLE` | `ParticleForwardPBR` & `WeatherForwardPBR` -> fireflies, embers, smoke, rain/snow |
| `0x40` | `FWD_S8_SEL_LINE` | Selection outline `LINE` PSO -> exact crisp outline in `CSFinalPost` |
| `0x80` | `FWD_S8_WATER` / pre-clear `0x80` | Pre-clear `mPreActorDepth` holds `MeshFallbackPrepass` (beacon inner core); post-forward holds `WaterPrepass` |

## 3. Internal `colortex1..7` & `RAY_MASK_*` Channels
| Surface / Mask | Encoding |
| :--- | :--- |
| `colortex1.a` (`8-bit` `pfMask`) | `0x0F`: `MAT_EMISSIVE_TIER_MASK` (`15` = beacon core); `0x10`: `FOLIAGE_CUTOUT`; `0x20`: `WATER_TRANSMISSIVE`; `0x40`: `FIRST_PERSON_HAND`; `0x80`: `SKY_UNLIT` |
| `colortex3.a` | `0.0`: terrain/solid (`+0.08` full skylight); `0.25`: rail; `0.60..0.88` (`0.75`): dynamic `ActorPrepass`; `1.0`: block entity |
| `colortex7.a` | `0.0`: none; `0.05..0.37`: water; `0.38..0.44`: Band-4 copper grate; `0.45..0.88`: DXR glass/gel (`rgb` = Beer-Lambert transmittance); `> 0.88`: Nether portal |
| `RAY_MASK_*` | `0x01` OPAQUE, `0x02` CUTOUT (`CutoutAlphaAtlas`), `0x04` WATER/GLASS, `0x08` ENTITY (`CSActorSkin`, `vertexStrideBytes == 0u`) |

## 4. Automated C++/HLSL Struct Sizes (`tools/check_abi.py` Verified)
**46 bitflags** and **5 structs** enforced across [ContractABI.h](../mod/src/ContractABI.h), [FinalPostPass.cpp](../mod/src/dxr/FinalPostPass.cpp), [contract_abi.hlsli](../mod/shaders/contract_abi.hlsli), and [texel_key.hlsli](../mod/shaders/texel_key.hlsli):
- `FrameConstants`: **`368 B`** (`22` fields)
- `TexelCacheParams`: **`1200 B`** (`50` fields)
- `FinalPostCBData`: **`528 B`** (`38` fields)
- `EmissiveLight`: **`32 B`** (`4` fields)
- `InstanceMetadata`: **`32 B`** (`6` fields)
- `DIReservoir` (`32 B`), `TexelCacheEntry` (`32 B`, `2^20` entries = 32 MB)
- **CSGlassComposite Post-Forward Bindings:** `t14` (`g_InTexelSlot`) = `fwdDepthStencil` Plane 1 (`X24_TYPELESS_G8_UINT` swizzled to `.r` -> exact `S8`), `t15` (`g_PrevVolumetric`) = `fwdDepthStencil` Plane 0 (`R24_UNORM_X8_TYPELESS` -> post-forward depth).
- **Cross-Repo Headers:** Byte-identical `BedrockHostApiV1.h` (3 repos) and `BedrockModInteropV1.h` (2 repos), plus `BedrockHostApiV3.h` (`HOST_DISABLE_BAKED_VERTEX_AO | HOST_SKIP_NATIVE_TERRAIN`).
- **Simple Mode Track 1 / Track 2 / Pass 4 Contract (`51` DXIL shaders):**
  - `TerrainQuad` (`56 B`) vertex-pulled into `VSTerrainOpaque`/`PSTerrain` (5 semantic MRTs + Reverse-Z `mDepthD32f`) and `VSTerrainTrans`/`PSTerrainTranslucent` (`mTransC6`/`mTransC7`/`mTransDepthD32f` -> `CSTranslucent`).
  - `ActorGbufVertex` (`64 B`) GPU-skinned in single-pass `CSActorSkin` (`u0` BLAS `float3`, `u1` G-buffer vertices; `prevPosRel = currPosRel + (currCamPos - prevCamPos)` in previous-camera-relative space), rasterized into `mColortex1..4` + `mDepthD32f` (`c3.a = 0.75`) strictly before `RenderTranslucent`.
  - `Weather.material.bin` replayed via 1x companion PSO onto `mTransC6` only (`c7.a == 0` -> `CSTranslucent` `isRainOnly`).
  - `CrossVendorUpscaler` (AMD FSR / Intel XeSS) + `PtDenoiserPass` (Demodulated SVGF) active whenever `!IsDLSSRRSupported()`.

## 5. HLSL `cs_6_5` Invariants
- Never hold two live `RayQuery` objects simultaneously; keep `WaveActiveAllTrue` early-outs intact.
- Non-forward pixels in `CSFinalPost` and `CSBloomPrefilter` MUST read full-precision FP16 `g_Color0` (`preF`/`preH`), never quantized `R11G11B10_FLOAT` `deferredHdr`.
- Never reintroduce screen-space pixel-diff, RGB-ratio, or ring-sampler heuristics for object classification or relighting.
