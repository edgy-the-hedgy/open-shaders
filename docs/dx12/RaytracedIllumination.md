# Raytraced Illumination

Select **DX12 → Raytraced Illumination** and restart Skyrim SE or AE. Use the plugin, DXIL and shader sources from the same build. The mode uses the same DXR 1.1 support as RT Shadows. It keeps raster materials, effects, upscaling and presentation. It replaces Screen Space GI and Dynamic Cubemaps for the session without changing their saved settings.

## Frame sequence

1. RT Shadows performs the primary traversal. Both shadow kernels write the signed eye-to-surface distance in one extra R32_UINT slice after the visibility words. A negative distance marks a moving receiver. Zero means no hit. RT Shadows alone keeps the original allocation.
2. At the opaque boundary, DX11 reads that slice after the existing shadow fence. It matches the hit to scene depth and supplies the material normal, gloss, reflectance and lit diffuse color. A missing or mismatched hit uses raster depth. No second camera ray is needed, including in cells without eligible lights.
3. The DX12 compute queue reuses the shadow scene. At the default settings it traces one diffuse bounce and at most one reflection per 2×2 block of internal pixels. Where a water plane lies between the camera and the opaque receiver, the reflection uses that plane and its wave normal. GI still uses the opaque receiver. GPU fences order the snapshot and the deferred read. Subsurface scattering can run between them.
4. DX11 filters the results by depth, normal and gloss and applies the raster material weights. Forward water accepts only reflections matching its plane. Existing flow, ripple and fallback reflection paths remain available.

## Direct shadows

Use **DX12 → Settings → Native Scene** for the same shadow controls as RT Shadows. In Raytraced Illumination, each eligible receiver traces at full internal resolution. The shadow pass bypasses adaptive visibility reuse, spatial filtering and denoising. Hard shadows take one sample per eligible light. Soft shadows directly test three positions on the emitter. This costs more than the adaptive RT Shadows path. Overdrive and softness remain live.

The opaque scene already includes direct visibility. The deferred GI pass adds bounced light without subtracting ambient occlusion a second time. Disabling GI or changing its checkerboard and regeneration options leaves direct shadow sampling unchanged. **Trace shadows at secondary hits** only affects light arriving at an offscreen bounce.

## Geometry shared with shadows

The initial ray still belongs to RT Shadows. Primary and shadow rays use their original instance masks. GI and reflections also see a secondary-only bit in the same static TLAS. Selecting different traversal methods for these signals never repeats the primary ray or builds a second world TLAS. Moving actors use the existing dynamic TLAS.

In an exterior, the renderer also checks loaded landscape quadrants and the terrain and object LOD roots. It snapshots active triangles within the configured reach, including geometry outside the camera view. GPU-only buffers use nonblocking staging. A worker decodes the captured data without retaining engine pointers. Newly streamed surfaces may appear over several batches. The scene status fields `tlas.illuminationOnly` and `tlas.illuminationCutouts` report the extra instance count and its alpha-tested subset.

Attached trees and flora, streamed grass and distant tree cards use the same scene. Instances of each grass or distant tree mesh share a BLAS and hit record. The capture prioritizes nearby groups within the active reach, up to 32,768 grass and 16,384 distant tree placements. Shader wind and collision deformation are omitted. Grass blades and distant trees use their rest poses.

Both traversal methods sample the alpha of supplemental cutouts at the hit UV and continue through holes. When UVs or the tile are missing the ray skips the card. Existing alpha-baked shadow meshes keep their baked geometry. A separate crop of the distant-tree atlas is cached for each UV rectangle. GI weights the cutout color by visible alpha.

## Offscreen lighting

The nearest static or moving hit supplies its instance, primitive and barycentric coordinates from the same secondary query. A depth-matched raster sample takes priority, followed by up to 12 frames of cached lighting for a static surface. Valid black samples count as hits. Moving geometry skips the static cache.

When neither source is available, the pass shades the hit in world space. A worker reads a small diffuse DDS mip from loose files or game archives. GI uses the linear average of the resulting tile. Opaque and water reflections sample the 32×32 tile with interpolated UVs and bilinear filtering. For layered landscapes the proxy selects the available diffuse tile with the highest total paint weight per mesh. This approximates the raster layer blend. Tint, emission, procedural snow and ice are applied at the hit. Moving actors use their current posed geometry and separate material ranges for body and equipment.

Static instances refer to packed triangle normals and UVs, shared across placements with the same mesh and UV layout. Each table follows its own shadow TLAS ordering. These resources are independent of Full Native material evaluation and texture streaming.

Lighting uses directional ambient sampled on six axes, the directional light and the strongest contributing local light from up to 32 world-cluster candidates. While clusters are unavailable, the pass considers up to 32 entries from the current light inventory. Secondary shadows test visibility from the hit to each contributing direct source.

## Live settings

Open **DX12 → Illumination** while Raytraced Illumination is running. Changes take effect on the next dispatch. The settings are saved in `DX12.RaytracedIllumination` and available through the DX12 `illumination` query.

| Control | Default | Effect |
| --- | --- | --- |
| Enable diffuse GI | On | Trace one diffuse bounce. |
| GI strength | 1 | Scale bounced light from 0 to 3. Zero also skips its ray. |
| GI distance | 8192 | Limit the diffuse ray to 128–32768 game units. |
| Offscreen GI | On | Use averaged materials when screen and cache samples are unavailable. |
| Enable reflections | On | Trace opaque and water reflections. |
| Reflection strength | 1 | Scale reflected light from 0 to 3. Zero also skips reflection rays. |
| Reflection distance | 8192 | Limit reflection rays to 128–32768 game units. |
| Maximum surface roughness | 1 | Lower this to skip rougher opaque receivers. |
| Trace water reflections | On | Give water the shared reflection ray where it crosses the view. |
| Offscreen reflections | On | Use textured hits when screen and cache samples are unavailable. |
| Trace shadows at secondary hits | On | Test direct light visibility at offscreen hits for both signals. |

### Per-signal controls

GI and reflections have independent **Ray traversal**, **Checkerboard** and **FSR Ray Regeneration** controls. Water and opaque surfaces share the reflection settings, target and history. The saved objects are `giTrace` and `reflectionTrace`, each with the booleans `pipeline`, `checkerboard` and `rayRegeneration`. They default to Inline RayQuery, checkerboarding off and regeneration off. When loading an older profile, `reflectionTrace` takes precedence over `waterTrace`.

- **Ray traversal** selects Inline RayQuery or the DXR pipeline with `DispatchRays` and `TraceRay`. Signals using the same method run together. Mixed selections run two passes, each writing only its assigned outputs. If the DXR state object cannot be created, the affected signals use RayQuery.
- **Checkerboard** traces alternating pixels on the existing half-width, half-height grid. Parity flips each frame. This halves the candidate rays again, before material and distance tests. With regeneration off, the existing depth and normal filter fills gaps. Water checks for matching plane heights.
- **FSR Ray Regeneration** accepts either full or checkerboard input on this grid. When both signals use regeneration and water is enabled, GI retains opaque depth and motion while the reflection history follows the reflecting surface. Water pixels use their own material ID, wave normal, depth and motion in that history. Regeneration allocates extra GPU resources. If the provider, guides or memory are unavailable, spatial filtering remains active. Check the log for provider status and the Tracy plot `DX12.Illumination.Regenerated` for the successful mask (1 GI, 2 reflections, 3 both).

Indirect sampling uses independent white-noise dimensions for GI and rough reflections, keyed by pixel and frame. The inputs exclude first-bounce albedo. The raster composite applies receiver weights once. See [AMD’s Ray Regeneration integration guide](https://gpuopen.com/manuals/fsr_sdk/techniques/denoising/) for the sampling and radiance conventions.

## Limits

Only loaded, supported geometry within the scene and memory budgets can contribute. Supplemental capture skips unrelated billboards, blended effects and unsupported vertex or instance layouts. The 32×32 tile can lose fine leaf and blade detail. Animated surfaces use raster motion with an approximate depth change. A true miss keeps the existing ambient or water fallback. Offscreen surfaces use geometric normals and approximate diffuse lighting. The texture atlas holds up to 8192 tiles (32 MiB), with averages used for missing UVs or unavailable tile space. Pending and unreadable textures use neutral gray. Static hit pages use 16 bytes per triangle per unique mesh and UV layout, up to 512 MiB subject to available memory. Geometry without a resident hit page still participates in visibility.

TruePBR keeps its authored material evaluation. Procedural snow uses painted, projected and weather coverage on legacy surfaces. Legacy mesh ice depends on recognizable ice and glacier texture paths. Custom names can keep their original shading. The water reflection assumes the local cell's flat water plane.

## Verification in game

- Compare RT Shadows and Raytraced Illumination at the same internal resolution, weather and exposure. Restart after changing modes. Check the DX12 `mode` query for `raytraced_illumination` and confirm that `ScreenSpaceGI` and `DynamicCubemaps` are absent from the loaded features.
- Replay `DragonsreachTorchThirdPerson` with hard and soft shadows. Inspect moving casters, small objects, skin and authored PBR. In Tracy, `DX12.Illumination.SharedReceiver` reports whether a current shadow frame was supplied. Per-pixel depth disagreement still falls back to raster.
- Replay `GuardianStonesToWhiterun` for water edges, reflected objects leaving the screen and camera motion. Check a snowy exterior for painted terrain and legacy ice. Repeat after loading another cell, changing resolution and toggling reverse Z between sessions.
- Check RT Shadows alone, Off and Full Native for unchanged feature ownership. VR retains its existing DX11 path.
- Face a reflective surface and rotate a colored object out of view for longer than 12 frames. Toggle **Offscreen GI** and **Offscreen reflections** separately. Verify color bleed and reflected texture detail return independently. Repeat with an actor crossing behind the camera.
- Place a wall between a lamp and the reflected surface. Toggle **Trace shadows at secondary hits** and compare the illumination behind the wall. Confirm that changing GI distance leaves reflection reach unchanged.
- At an exterior shoreline, look for distant terrain and object LOD behind the camera. Change reflection distance, walk across a cell boundary and confirm streaming updates without new shadow silhouettes.
- Use RayQuery for GI and the DXR pipeline for reflections, then reverse them. Toggle checkerboarding and regeneration independently for both signals. Check for holes on smooth surfaces and at water edges, then move the camera and reload the cell to check history resets.
- At a forest edge, compare holes in near and distant foliage with both tracing methods. Rotate the foliage offscreen, wait for the lighting cache to expire and confirm it remains visible in reflections. Watch the two TLAS counters while crossing a cell boundary.
- Toggle GI while facing a shaded wall. With no bounced radiance, direct lighting should stay unchanged. Compare hard and soft shadows with checkerboard GI and reflections enabled.
