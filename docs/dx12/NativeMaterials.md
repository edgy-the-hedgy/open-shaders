# Full Native material coverage

This matrix tracks source coverage. A matching input still needs in-game comparison under the same weather, exposure, camera and equipment pose.

| Family | Input and ownership | DXR evaluation | Remaining differences to check |
| --- | --- | --- | --- |
| Legacy lighting | NIF diffuse and normal slots 0 and 1, shader gloss, specular color and scale, glow slot 3 | Color SRV, normal alpha or separate gloss, roughness conversion and emissive modulation | Baseline gloss uses different highlight math. Verify bright metals and dim interiors. |
| Complex materials | Environment mask slot 2 or live override | Red controls reflection strength, green modifies gloss, blue controls metal response, alpha supplies relief after coarse mask validation | Compare grayscale, black height-only and mixed masks. DXR replaces the raster cubemap response. |
| Mesh relief | Legacy slot 4, PBR slot 3 or complex alpha | Triangle footprint, ray-cone fallback for secondary hits, grazing fade and local shadowing | Verify mirrored UVs, decals and seams. Alpha-baked hits lack an original triangle footprint. |
| Legacy multilayer | Layer map slot 6, NIF thickness, refraction scale and UV scale | Project the view through the mapped surface and blend by view angle and base alpha | Check grazing-angle offsets on ice. |
| TruePBR | Original NIF properties, TXST definitions from `Data/PBRTextureSets`, optional `PBRThinSurface` and `PBRFuzz` blocks | RMAOS slot 5, emission slot 2, feature slots 7 and 6, vertex AO, coat, fuzz and thin-surface response | Check roughness, AO and specular response under moving lights. |
| Projected TruePBR | Per-reference single-pass MATO, `Data/PBRMaterialObjects`, loaded diffuse and normal slots | World-space triplanar textures, directional falloff, vertex coverage, tint, roughness, specular and glints | Procedural noise and ray footprint approximate the raster sampler. Unloaded textures use the authored tint. |
| Glints | Authored mesh or landscape glint parameters | Primary-hit UV footprint and a bounded procedural distribution in direct lighting | Baseline uses its own noise texture and simplex filtering. Compare sparkle density during camera motion. |
| Landscape | Six seasonal texture sets and packed paint weights | Per-layer color, normal, height, RMAOS and mip selection, normalized height-aware blend | Validate transitions to LOD, winter overlays and missing layers. |
| Faces and skin | FaceGen tint/detail, RGB tint, model-space maps and skin sidecars | Posed axes from the skinning palette, XZY normal decode, gloss, dual specular lobes, detail and transmission | The pose basis approximates nonuniform scale. Compare active head, neck seam, hands and equipped skin overrides. |
| Hair and eyes | Strand profile, authored tint, eye centers, reflection scale and mask | Anisotropic strand lobes and nearest eye center | Check overlapping hair cards and eye selection. |
| Actor fur | [Fur Shells](../../src/Features/FurShells.cpp) resolves adjacent `_shell.dds`, vanilla fallback, JSON overrides and global body or armor settings | Depth-ordered virtual layers at the original triangle, adaptive density, droop, threshold and root shading. Secondary rays use up to two layers. | No silhouette extrusion, separate shell shadows, dynamic wind, wetness, touch or inertia. Alpha-baked geometry retains its base material. |
| Refractive sheets | Non-actor lighting geometry with explicit refraction flags and power | Replace the straight alpha destination ray with a bent ray when enabled. Fades, skin and gear retain straight coverage. | Refraction power maps to an approximate index of refraction. Secondary layers use straight continuation. |
| Water | Water shader property, normal layers, shallow/deep color, fog distance and optical settings when exposed by the engine | Matching cell texture scroll, procedural fallback, reflection, refractive attenuation, shallow river foam and underwater fog | Flow direction textures and waterfall-specific geometry remain open. River foam uses ray thickness and slope as an approximation. |
| Effects | Effect properties, texture, palette, UV transform, blend and opacity | Emission and transparent continuation for mesh effects, separate particle composite, textureless sprites and depth-aware sprite refraction | Multi-frame sprites need an accessible frame index. Strip geometry and exact projected coordinates remain open. |

## Source map

* [Material capture](../../src/Features/NativeMaterials/MaterialCapture.h) and [texture definitions](../../src/Features/NativeTextures/NativeTextureSubstitution.cpp) resolve engine-side paths before DX12 binding.
* [Material bindings](../../src/Features/NativeMaterials/MaterialBindings.h) select linear or color views and assign the surface record. Landscape and non-landscape payloads share storage.
* [Surface evaluation](../../features/DX12/Shaders/DX12NativeScene/NativeMaterialEvaluation.hlsli), [procedural materials](../../features/DX12/Shaders/DX12NativeScene/NativeProceduralMaterials.hlsli) and [lighting](../../features/DX12/Shaders/DX12NativeScene/NativeLighting.hlsli) consume these values.
* [Baseline lighting](../../package/Shaders/Lighting.hlsl), [TruePBR data](../../src/TruePBR.cpp) and [NIF parameter interpretation](../../src/TruePBR/BSLightingShaderMaterialPBR.cpp) define the reference behavior.
