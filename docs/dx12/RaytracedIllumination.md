# Raytraced Illumination

Select **DX12 → Raytraced Illumination** and restart Skyrim SE or AE. Use the plugin, DXIL and shader sources from the same build. The mode uses the same DXR 1.1 support as RT Shadows. It keeps raster materials, effects, upscaling and presentation. It replaces Screen Space GI and Dynamic Cubemaps for the session without changing their saved settings.

## Frame sequence

1. RT Shadows performs the primary traversal. Both shadow kernels write the signed eye-to-surface distance in one extra R32_UINT slice after the visibility words. A negative distance marks a moving receiver. Zero means no hit. RT Shadows alone keeps the original allocation.
2. At the opaque boundary, DX11 reads that slice after the existing shadow fence. It matches the hit to scene depth and supplies the material normal, gloss, reflectance and lit diffuse color. A missing or mismatched hit uses raster depth. No second camera ray is needed, including in cells without eligible lights.
3. The DX12 compute queue reuses the shadow scene and traces one diffuse bounce per 2×2 block of internal pixels, a reflection for reflective receivers and a separate reflection where the camera ray crosses a water plane. GPU fences order the snapshot and the deferred read. Subsurface scattering can run between them.
4. DX11 filters the results by depth, normal and gloss and applies the raster material weights. Forward water accepts only reflections matching its plane. Existing flow, ripple and fallback reflection paths remain available.

## Limits

DXR finds secondary hits in world space. Hit color comes from the current opaque image or a small world-space cache of static surfaces seen within 12 frames. Unknown hits supply no additional diffuse radiance. Opaque reflection misses use directional ambient light. Water misses keep the existing water reflection. The cache clears on scene changes and history resets.

TruePBR keeps its authored material evaluation. Procedural snow uses painted, projected and weather coverage on legacy surfaces. Legacy mesh ice depends on recognizable ice and glacier texture paths. Custom names can keep their original shading. The water reflection assumes the local cell's flat water plane.

## Verification in game

- Compare RT Shadows and Raytraced Illumination at the same internal resolution, weather and exposure. Restart after changing modes. Check the DX12 `mode` query for `raytraced_illumination` and confirm that `ScreenSpaceGI` and `DynamicCubemaps` are absent from the loaded features.
- Replay `DragonsreachTorchThirdPerson` with hard and soft shadows. Inspect moving casters, small objects, skin and authored PBR. In Tracy, `DX12.Illumination.SharedReceiver` reports whether a current shadow frame was supplied. Per-pixel depth disagreement still falls back to raster.
- Replay `GuardianStonesToWhiterun` for water edges, reflected objects leaving the screen and camera motion. Check a snowy exterior for painted terrain and legacy ice. Repeat after loading another cell, changing resolution and toggling reverse Z between sessions.
- Check RT Shadows alone, Off and Full Native for unchanged feature ownership. VR retains its existing DX11 path.
