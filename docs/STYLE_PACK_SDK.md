# VibrantPT Style Pack SDK (`docs/STYLE_PACK_SDK.md`)

**VibrantPT** separates the core physically based DXR 1.1 path-tracing engine from drop-in **Style Packs** stored under `BedrockRuntime\VibrantPT\packs\<your_pack>\`.

## 1. Folder Layout
```text
BedrockRuntime\VibrantPT\
  VibrantPT.dll
  sdk\
    vibrantpt_style_sdk.hlsli
  packs\
    dithertracer\
      pack.json
    retro_amber\
      pack.json
    <your_pack>\
      pack.json
      shaders\
        my_post.cso   (optional Tier 2 shader hook)
```

## 2. Tier 1 Data Pack (`pack.json`, `schemaVersion: 1`)
Supports `"stylization"` flags (`texelLocked`, `preDlssShadowSnap`, `postDlssTexelSnap`, `generatedNormals*`, `bayerCrush`, `bayerLevels`, `skySteps`, `skyDitherSize`) and `"overrides"` (`sunIntensity`, `ambientScale`, `giBounceStrength`, `fogDensity`, `waterClarity`, `waterReflectivity`, `glassOpacity`, `bloomStrength`, `exposure`, `saturation`, `contrast`, `sunsetWarmth`, `blocklightWarmth`, `purkinjeStrength`, `starGlareStrength`). See `packs/dithertracer/pack.json` and `packs/retro_amber/pack.json` for complete working examples.

## 3. Tier 2 Shader-Hook Pack (`cs_6_5` `.cso`)
Add `"shaders": { "finalPost": "shaders/my_post.cso" }` to `pack.json` (relative path only, no `..`), compiled against `sdk/vibrantpt_style_sdk.hlsli`:
```powershell
dxc.exe -T cs_6_5 -E CSFinalPost -O3 -I sdk -Fo packs\my_pack\shaders\my_post.cso my_post.hlsl
```
- **Hot-Reload & Safe Fallback:** Reload live in `F8 -> Style Packs`; invalid JSON, missing files, or mismatched root signatures log a `[STYLE_PACK]` warning and fall back cleanly to VibrantPT Core.
