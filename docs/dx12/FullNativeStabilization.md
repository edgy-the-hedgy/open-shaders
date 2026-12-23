# Full Native stabilization handoff

The implementation targets `dx12-exclusive`. The last code revision covered here is [`120b6701a`](https://github.com/edgy-the-hedgy/open-shaders/commit/120b6701aeb783658a7bf8e4db83981bf2022979). Source review and GitHub publication are complete. Builds, visual inspection and performance measurements are pending.

## What to check first

Install the plugin and the DXIL files from the same build. The manifest now includes `NativeStaticVisibility`, `NativeAmdCacheApply`, `ClearNativeCaches`, `PackNativeRayRegeneration` and `ReconstructNativeLighting`. Mixing old DXIL with new entry points can prevent startup. The per-library limit remains 4 MiB.

At the main menu the startup overlay should progress from FXC to DX12. During preparation the game uses the compatibility presentation path. Required world programs are prepared sequentially on the compilation pool. Static overlap, AMD cache application and ray regeneration packing are optional. A hot toggle can take effect after its worker job finishes. The main renderer continues during that interval. Failed optional jobs log a warning and require a shader revision change or restart for another attempt.

Presentation shaders must already be available to draw the menu. Their setup remains tied to the swap chain. FidelityFX contexts depend on the actual resolution and signal layout. They are created when those resources are admitted. Persistent PSO blobs apply to supported compute pipelines. DXR state objects remain in memory for the active device and shader revision.

### Interpreting Stats

| Reading | Interpretation |
|---|---|
| Submitted frame and scope | The last accepted native visibility submission. A clear and a scene dispatch are counted separately. |
| Prepared and observed geometry | The static scene can include runtime observations even when no prepared tile is ready. Actor and mover references come from the dynamic scene. |
| Active and predictive tiles | Readiness in the preparation grid. A zero here alone cannot diagnose missing scene geometry. Check the scope, queue and publication as the player moves. |
| Inventory and clustered lights | Inventory is the latest same-scope LLF snapshot. Cluster counts describe the submitted frame and can lag by a publication. |
| Reconstruction | Check for an active filter before comparing screenshots. A requested filter can fall back to full-density unfiltered lighting. |
| Last publication wait | CPU time at the final consumer. Recording can overlap engine work. Only the exact frame and camera revision are consumed. The wait has a 250 ms upper bound. |
| Recorded GPU intervals | Query timestamps come from retired slots. Intervals can overlap between queues. Queue waits and fence gaps describe dependencies. A GPU trace is needed to measure hardware stall duration. |
| Memory | Private commit and DXGI peaks are sampled. A short driver allocation can fall between samples. Frame storage includes cache storage, so those rows should not be summed. |

The restored filter reserves 52 bytes of guides and composition per pixel plus up to 16 bytes for signals and two 36-byte history records. At full signal density the theoretical payload is about **277 MiB at 1920×1080** and **1,107 MiB at 3840×2160**, before resource alignment. The original 512 MiB history limit is retained. Internal render dimensions determine admission. A 4K display with a lower FSR input resolution can use a different path from native 4K. The fixed cap cannot be overcome by a retry. Transient allocation pressure permits a later retry.

### Local verification matrix

Use the same save, camera, weather, internal resolution, settings and capture duration for each pair. Keep cold and warm startup runs separate. Record the plugin revision, deployed shader manifest and driver version. Capture the pre-FG interval separately from presented FPS.

| Scenario | Evidence to collect |
|---|---|
| Fresh shader rebuild, then warm launch | FXC drain, individual DX12 jobs, total menu preparation, peak commit, working set and DXGI usage. Check responsiveness, cancellation, shader reload and shutdown. |
| First load, repeated load, fast travel, interior and exterior transitions | Menu continuity, first usable frame, stable program revision, slot waits, upload backlog and retired allocations. |
| Dragonsreach and dense exterior geometry | Matched CPU and GPU captures. Record capture, worker queue latency, AS builds, primary rays, reconstruction, composite, GPU active time and frame pacing. Use a GPU trace for hardware occupancy and queue stalls. |
| Fire, smoke, spell trails and enchanted weapons | Compare DX11 and Full Native at the same camera. Check occlusion behind a pillar, palette animation, first-person alignment and single rendering with transmission at zero and one. Repeat with FSR and frame generation. Compare `NativeComposite.BaselineEffectDraws`, `NativeVisibility.CompositeGpuMs`, queue waits and VRAM against a quiet scene. A shared FP16 layer costs about 63 MiB at a 4K main target. Up to four layers can be allocated as frames overlap. |
| Crowds, weapons, physics, equipment changes and camera switches | Check for missing or doubled actor surfaces, frozen props and stale equipment. Compare first and third person while moving and stationary. New movers can appear late when the bounded queue is full. |
| Night sky, moon, clouds, distant terrain, translucent hair, glass and effects | Hold the camera and time fixed. Compare transmission at zero and one. Check rectangular borders, polygon edges, exposure and character shading. Legacy DDS alpha metadata can require a corner-sample heuristic. |
| Native reconstruction off and on, then optional RR and both cache modes | Verify filter admission, valid black signals, disocclusion, checkerboard edges, motion trails and temporal resets. Compare against cf97b3e58 for the filter and a matched recent build for sky rendering. |
| FSR with FG off and on, SDR and HDR, menus and loading screens | Check guide alignment, UI brightness and replay, clean transitions and stable exposure. Skyrim still provides Scaleform and interactive previews. |
| DX12 Off and RT Shadows | Exercise the same startup, save and rendering paths to check for regressions in shared code. |

Record primary DXIL size and per-entry disassembly from the local build. The shader split and changes to allocation policy do not establish a performance result on their own.

## Stabilization commits

[Compare the stabilization changes](https://github.com/edgy-the-hedgy/open-shaders/compare/04cd1e95a382402fb91d8f1cd204d60e143228a1...120b6701aeb783658a7bf8e4db83981bf2022979)

| Commit | Change |
|---|---|
| [`ef2bb66ae`](https://github.com/edgy-the-hedgy/open-shaders/commit/ef2bb66ae05a1c6b74ae6426b7bcd9bb5e18f5c7) | E • Restore the pre-03991d640 filter, history layout, sampling policy and related test expectations from cf97b3e58. |
| [`ee8e7c2b4`](https://github.com/edgy-the-hedgy/open-shaders/commit/ee8e7c2b438e61166c07f623aed4a12013f0a200) | B • Validate persistent compute pipeline blobs against the adapter, driver, root signature and DXIL. |
| [`37a432f95`](https://github.com/edgy-the-hedgy/open-shaders/commit/37a432f95f42d8e87dd0554827914d736a44ef1d) | D • Order visibility work, allow texture service while loading and reduce descriptor comparison cost. |
| [`f7ecc9dbd`](https://github.com/edgy-the-hedgy/open-shaders/commit/f7ecc9dbdc85be44c93c1ef6dca303acc804beac) | A/B • Prepare required programs in the existing compilation pool after startup FXC. Retain the programs through scene changes. |
| [`030c75019`](https://github.com/edgy-the-hedgy/open-shaders/commit/030c750194a1731789c15fab3b15414371050a14) | D • Schedule both visibility offers and wait only at the matching consumer. |
| [`bb798f65a`](https://github.com/edgy-the-hedgy/open-shaders/commit/bb798f65a42d7903ea87a3cf7ede20d20779e47b) | H • Bound concurrent DDS preparation and batch fence-tracked uploads. |
| [`800f7d806`](https://github.com/edgy-the-hedgy/open-shaders/commit/800f7d806da5b62937e5aa939c4029187b9603e5) | F • Separate ordinary transparency from optical transmission. Account for sky coverage, weather color and exposure metering. |
| [`e1289f637`](https://github.com/edgy-the-hedgy/open-shaders/commit/e1289f6371a0afa2acecfc0eb8b745a5b4b2e65b) | C • Dispatch reconstruction, cache clears and guide packing as compute. Share the DXR cache recovery path. |
| [`a95a4f2f3`](https://github.com/edgy-the-hedgy/open-shaders/commit/a95a4f2f3d7749b257277617b6960c7b6641ee1d) | D • Reuse immutable mesh decoding and acceleration storage. Refit eligible TLAS instances. |
| [`1cdb5fa8c`](https://github.com/edgy-the-hedgy/open-shaders/commit/1cdb5fa8c6cf7afc97105be1432e3c363251147f) | G/I • Separate submitted geometry and lighting from prepared tile residency. Add retired GPU timestamps and CPU and memory telemetry. |
| [`47ceeaaba`](https://github.com/edgy-the-hedgy/open-shaders/commit/47ceeaaba152813ff7b4678a7c5765d4de11460e) | D • Move combined dynamic acceleration recording and submission to the worker scheduler. |
| [`269283871`](https://github.com/edgy-the-hedgy/open-shaders/commit/26928387145a77580e3735d108a711c96213d060) | A/C • Isolate static and AMD ray libraries. Load optional programs on demand. |
| [`203862469`](https://github.com/edgy-the-hedgy/open-shaders/commit/2038624696a4b0ae156a164619d1c7b222150f72) | B/H • Invalidate compatible history in place. Bound particle upload admission and compact tile lists. |
| [`8c17fd9f9`](https://github.com/edgy-the-hedgy/open-shaders/commit/8c17fd9f95542a43120b8b954c1eb7fa52132c54) | D • Move seasonal JSON reads to the scheduler and reuse stable placed light ownership. |
| [`1e920d53e`](https://github.com/edgy-the-hedgy/open-shaders/commit/1e920d53efb9721954847b07a2d98a12711a1431) | D/J • Invalidate explicitly excluded movers, serialize skinning revision changes and retry deferred TLAS replacement. |
| [`6573d0882`](https://github.com/edgy-the-hedgy/open-shaders/commit/6573d08829be584c8fa770d66d7b693903f1c39d) | A/I • Handle cancellation and runtime disable for optional tasks. Preserve completed FXC timing. |
| [`2d3e6fc12`](https://github.com/edgy-the-hedgy/open-shaders/commit/2d3e6fc12b0e0c8b97e59eb396611bee8fba501b) | D • Publish clusters with the LLF inventory and reuse identical GPU light inputs. |
| [`120b6701a`](https://github.com/edgy-the-hedgy/open-shaders/commit/120b6701aeb783658a7bf8e4db83981bf2022979) | H/I • Retain empty configurations, bound history retries and show actual filter and wait status. |

## Preceding renderer work

[Compare the preceding changes](https://github.com/edgy-the-hedgy/open-shaders/compare/808818e2dd9dfe79c01c63eb35024097dbe1e15b...04cd1e95a382402fb91d8f1cd204d60e143228a1)

| Commit | Change |
|---|---|
| [`a14393ad4`](https://github.com/edgy-the-hedgy/open-shaders/commit/a14393ad45f49c42087558c518254c29ee1cf78d) | Use per-cell flow maps and mesh UVs for river surfaces. |
| [`de9c29b27`](https://github.com/edgy-the-hedgy/open-shaders/commit/de9c29b2723aecf3979f1d70275b9a2ce4ccdbd1) | Trace early static visibility against a matching camera and scene. |
| [`b1d3bb54b`](https://github.com/edgy-the-hedgy/open-shaders/commit/b1d3bb54b9ffb188da3a147a0d37cbbdaa781ab1) | Reconcile actor effects and equipment by rig and view. |
| [`406de0b0a`](https://github.com/edgy-the-hedgy/open-shaders/commit/406de0b0a64cbb9df5ababe533a4ec19fef40d13) | Use weather, cloud transitions and celestial orientation for the native sky. |
| [`36ae1d865`](https://github.com/edgy-the-hedgy/open-shaders/commit/36ae1d8656da91a19a2b2ae76e1fcda6a6b82e17) | Add budgeted actor fur geometry with motion and weather inputs. |
| [`8963bcef1`](https://github.com/edgy-the-hedgy/open-shaders/commit/8963bcef10eaac5a01cb1e3d0175630f24a4dfa3) | Capture live particle atlas frames and clipped strips. |
| [`ccfa470fd`](https://github.com/edgy-the-hedgy/open-shaders/commit/ccfa470fda655d0f67db8098d95280ba495edbd0) | Composite live menu and world UI on the DX12 HDR path. |
| [`d76c9ccd6`](https://github.com/edgy-the-hedgy/open-shaders/commit/d76c9ccd60024920d7f665ce161d7c7d020153ed) | Project authored sky dome UVs and opacity. |
| [`bc6855fc5`](https://github.com/edgy-the-hedgy/open-shaders/commit/bc6855fc56ce826b93fe66f81876a3c9662c49d8) | Encode HDR UI for FSR frame generation on DX12. |
| [`21e0b7722`](https://github.com/edgy-the-hedgy/open-shaders/commit/21e0b7722968a37e56d5ff9305894180323f7897) | Keep existing fur samples stable through changes in shell count. |
| [`fb88b687e`](https://github.com/edgy-the-hedgy/open-shaders/commit/fb88b687ef3538f11ddcb1e61401d73201d5f36e) | Use rotating sky dome vertex heights for the star fade. |
| [`0274a1a50`](https://github.com/edgy-the-hedgy/open-shaders/commit/0274a1a50a03e34dd174b0298711316a89777068) | Use projected TruePBR axis masks and per-plane footprints. |
| [`04cd1e95a`](https://github.com/edgy-the-hedgy/open-shaders/commit/04cd1e95a382402fb91d8f1cd204d60e143228a1) | Integrate cloud motion continuously through weather changes. |
