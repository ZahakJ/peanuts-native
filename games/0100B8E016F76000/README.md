# NieR:Automata The End of YoRHa Edition, Asian release (`0100B8E016F76000`)
<!-- games table row: name=NieR:Automata The End of YoRHa Edition, Asian release | sdk=12.3.9 | engine=PlatinumGames' engine -->

Update 1.0.3 (v131072, update title `0100B8E016F76800`) over the Asian base game, SDK 12.3.9; update 1.0.2 (v65536) is registered too ([Update 1.0.2](#update-102)): the Japanese / Korean / Chinese release under its own title ID. PlatinumGames' engine on NVN, as in the global release ([010056B015FE8000](../010056B015FE8000/README.md)), whose note covers the game, its keys, its shaders and its 60 fps. Modules `main`, `subsdk0` and `sdk`; `subsdk0` (`be1ee79a…`) and `sdk` (`e8cdceb1…`) are the global release's builds, `main` (`98397a10…`) is not.

## What it needs

The global profile's keys:

| Setting | Where | Why |
|---|---|---|
| Memory, `sys_resource`, `pad_layout`, `present_interval display`, `fps_target 60` (GPU timestamps per segment: the host's default since 0.1.11, this profile set `gpu_timestamps segment` until then) | [`game.tsv`](game.tsv) | as the global profile ([its note](../010056B015FE8000/README.md#what-it-needs)) |
| [texture follow](../../peanuts-docs/reference/nvn-objects.md#cpu-written-textures-followed-for-every-game-texture-follow-android) (host default on Android since 0.1.11, `DM_VK_TEX_FOLLOW`) | none | the title background and the textures the global profile's keys uploaded ([its note](../010056B015FE8000/README.md#what-it-needs)); this profile set `tex_flush_upload on` and `tex_dirty_upload on` until then, and the Metal host (Mac, iOS) reads only the keys |
| [the measured join cap](../../peanuts-docs/reference/memory.md#a-range-given-to-the-gpu-across-two-placed-parts-of-a-pool-android) (host default on Android since 0.1.11) | none | as the global profile ([its note](../010056B015FE8000/README.md#what-it-needs); GitHub issues #394, #651); this profile set `place_join_mb 512` until then |
| Six dynamic-resolution cuts | [`patches.tsv`](patches.tsv) | the global build's 60 fps thresholds and preset-following lower bounds. The function is the global build's, `0x13c0` further on: each original sequence matches once in this `main`, at the global address + `0x13c0` |
| Two frame-interval defaults (`0x591198`, `0x9bc128`) | `patches.tsv` | 60 fps as the game's own default, as the global build's. Single instructions, matched by what the code does: the first loads the mode right before the mode setter (`0x9c0590`), the second is the interval the present-interval function stores at the device's `+0x9c160` |
| Frame rate (`DM_FPS_TARGET`, 30 or 60) | `game.tsv` `fps_lock` (`interval_mode_u32`, `interval_i32`; Android, `DM_FPS_LOCK_ROWS`) | the host sets the frame-interval mode at the display object's `+0x504` and the device's present interval, as for the global build. The display object is `main+0x192d600`, the target of the relocation of the slot the mode setter reads (`main+0x12c2d18`) |
| `DYNAMIC_RESOLUTION` capability | `patches.tsv` | the launcher's **Dynamic resolution** (`DM_DYNAMIC_RESOLUTION`, off by default): the game's own controller may scale between 70 and 100 %. The host sets the preset minimum at `main+0x128f130`, the target of the relocation of the slot the function reads it through (`main+0x12c8500`), after checking the clamp (`0x9c0928`) and publish (`0x9c0938`) instructions and both floor cuts (`game.tsv` `drs_floor`; Android, `DM_DRS_FLOOR_ROWS`) |

## Files and shaders

- The same files as the global release; `shader_map.tsv`, `shader_pairs.tsv`, `shader_facts.tsv`, `bf_want.tsv` and `pso_manifest.tsv` are identical to its tables (1,225 shaders).
- `geo_mesh.tsv` (also in the global profile): the 96 pairs of the four `IndexBuildIndependent_*` geometry shaders with the 24 shadow-map vertex shaders (`zmap_vs_*`), named by the shaders' `.gso` / `.vso` files. Each gets a mesh library; the Resistance Camp draws seven of them.

## Status

- Reported in [PR #416](https://github.com/seedds/nxnative/pull/416), Mac (M1, 720p handheld mode): title, a new Easy game with auto-chips (name entry through `DM_KBD`), the opening flight, the ocean and the factory: 60 fps held for four minutes after the [lean geometry path](../../peanuts-docs/reference/shaders.md#passthrough-geometry-shaders-drawn-by-the-vertex-shader) (50 ms frames before it).
- iPhone 15 Pro (player's report, handheld mode): 60 fps through most of the flight; the heaviest later scenes (1,100–2,070 draws a frame) fell to about 15 fps once the phone was thermally serious, with up to 28 ms of translation and 56 ms of GPU work a frame. The dynamic-resolution control was not yet in that build.

- Current reconciliation: all 1,225 shaders and 96 mesh pairs build for Mac and iOS on chain `a78f966a7b38`, with a separate Asian-profile stamp. The shader inputs match the verified global package. The Asian executable and iPhone runtime were not locally retested for this reconciliation.

## Android (Peanuts Native)

packed on Linux from 1.0.3 with its DLC (`0100B8E016F77001`): all 1,225 shaders and 1,476 modules valid, a 12.3 MB library; the targeted split reads 1 of 661 RomFS files (1.1 s, against 197 s for the full scan, with the same tables and package hashes). Played on an AYN Thor (Adreno 740) with Turnip v26.2.0 R5, docked mode, 2026-11-20:

- Title, menus, the Downloadable Content page (its items listed from the mounted DLC; their use in play is not checked), save creation, name entry through the Android text dialog, Easy with auto-chips, the opening formation cinematic and the ocean flight with combat: 60 fps, frame time 16.7 ms, GPU 7 to 14 ms, about 1.9 GB. Left stick movement and auto-fire respond. Wwise through AAudio, 48 kHz: no underruns in 56,000 callbacks. A relaunch loads the save. No crash in about 15 minutes over several runs.
- The system driver (Qualcomm) draws the same scenes right but runs the formation cinematic at 36 to 39 fps (25.6 ms of GPU work a frame, against 13.7 on Turnip).
- One log line besides the Metal-only statistics: `SetRenderEnableConditional: the host draws anyway for now`. No wrong picture was seen.
- Frame limits ([`game.tsv`](game.tsv)): the native clock steps by elapsed time in 60 Hz ticks, clamped to one or two a frame. The interval between two subtitles of the opening cinematic took 6.41 s at 60, 6.51 s at 45 and 6.19 s at 30 (correct, within the 0.6 s screenshot timing) and 7.53 s at 20 (slow, past the two-tick clamp). The launcher offers 30, 40, 45 and 60; above 60 the one-tick floor would run the game fast, so 90 and 120 are not offered.
- Shader seed (`vk_prewarm.bin`, 225 pipeline keys from the title, menus and the opening flight): a cold launch prepares them before the game starts (2.3 s, 142 made, 83 dropped as on every run); the relaunch reads the pipeline cache and prepares nothing.

## Found on this game

- [A range given to the GPU across two placed parts of a pool](../../peanuts-docs/reference/memory.md#a-range-given-to-the-gpu-across-two-placed-parts-of-a-pool-android): the profile's `place_join_mb` (Android) until the measured join cap (0.1.11), as the global release. <!-- GitHub issues #394, #651 -->
- [Passthrough geometry shaders drawn by the vertex shader](../../peanuts-docs/reference/shaders.md#passthrough-geometry-shaders-drawn-by-the-vertex-shader): the lean kernels, their hoisting, and the mesh draws (Resistance Camp on an M1: 21.2 → about 17 ms a frame).
- [Controller haptic engines without advanced players](../../peanuts-docs/reference/services.md#controller-haptic-engines-without-advanced-players): a GameSir Super Nova on the iPhone.

## Tested on

- 1.0.3: the Mac, the iPhone and the AYN Thor, in the sections above.
- 1.0.2: AYN Thor (Snapdragon 8 Gen 2, Adreno 740, 16 GB, Android 13) with Turnip (PurpleVK 26.3.0-devel, driver version `0x6802063`), [On the AYN Thor](#update-102).

## Builds

| Version | `main` | `subsdk0` | `sdk` |
|---|---|---|---|
| 1.0.3 (`v131072`), the package | `98397a10419894652f372d4dc1b6fc2c` | `be1ee79a9968a35a6b63fc8f1036a6d4` | `e8cdceb1e77a8465fe20f21928e8d296` |
| 1.0.2 (`v65536`) | `992787e2b54259948b844059a8ab21ad` | the same | the same |

## Open

- The dynamic-resolution control and the 30 fps choice on the iPhone are untested.
- 1.0.2 on the Thor: the Qualcomm system driver, the 30 fps cap and the game speed were not run; play was a loaded save at the Resistance Camp, not a route through the game.

- The [targeted shader split](../../peanuts-docs/development/android/SHADERS.md#targeted-split) uses [1 observed RomFS files](shader_files.tsv) out of 660 on 1.0.3. A full split took 194.8 s and the targeted one 1.3 s on a PC; the targeted tables match the full scan's and the profile's byte for byte.

## Frame interval and dynamic resolution

The host's frame interval and dynamic-resolution floor for this build were a table in shared code (`hle_fpslock.c` `k_nier_dr`); they are this profile's rows now (`game.tsv`): two `fps_lock` rows (the frame-interval mode at `main+0x192db04`, the display object's `+0x504`, kind `interval_mode_u32`; the present interval behind the display object `main+0x192d600` at the NVN device's `+0x9c160`, kind `interval_i32`) and one `drs_floor` row (the scale bounds at `main+0x128f130`, floor 0.7, after the four checked words above). Same writes and checks as the table (packer/tests/test_nier_profile_rows.py; a differential of the old and new host code over 6,912 scripted sessions, writes and memory identical). Android only, as the other profile rows the launcher passes: a Mac or iPhone build no longer applies them.

## Update 1.0.2

Update 1.0.2 (`v65536`) over the same base. Its `subsdk0` and `sdk` are 1.0.3's (the same build IDs); only `main` differs (`992787e2b54259948b844059a8ab21ad`). The profile registers it with 1.0.3's settings, and the rows keyed by `main`'s build are 1.0.3's at 1.0.2's places. The global release's 1.0.2 has its dynamic-resolution controller 0x50 before its 1.0.3's ([its note](../010056B015FE8000/README.md#update-102)); this release's 1.0.2 is the same against this release's 1.0.3. Each place was found in 1.0.2's decompressed `main` and checked by its instructions (capstone) and, for the two objects, by the RELATIVE relocation of the GOT slot the code loads them through.

| Rows | 1.0.3 | 1.0.2 | How it was found |
|---|---|---|---|
| cut: present interval mode 1 → 0 | `0x591198` | `0x591198` | `mov w0, #1` before the call of `main+0x9c0540`, which stores its argument at the display object + 0x504 (the frame-interval mode) |
| cut: NVN present interval 2 → 1 | `0x9bc128` | `0x9bc0d8` | `mov w1, #2` on the mode-1 branch that stores the interval at the NVN device + 0x9c160 |
| cuts: the four thresholds | `0x9c07f4`, `0x9c0844`, `0x9c0894`, `0x9c08b8` | `0x9c07a4`, `0x9c07f4`, `0x9c0844`, `0x9c0868` | 1.0.3's original bytes at 1.0.3's places less 0x50, in a controller that matches 1.0.3's instruction for instruction |
| cuts: the two lower bounds | `0x9c08e8`, `0x9c08f4` | `0x9c0898`, `0x9c08a4` | the only places of 1.0.3's original bytes within 128 KiB |
| `drs_floor` checks | `0x9c0928`, `0x9c0938` | `0x9c08d8`, `0x9c08e8` | the scale clamp (`fcsel`) and the publish branch (`b.ls`), the same words: the controller is 1.0.3's instruction for instruction, 0x50 earlier |
| `fps_lock`: the display object | `main+0x192d600` | `main+0x192c800` | the GOT slot (`main+0x12c4d20`) the interval-mode setter loads it from |
| `drs_floor`: the scale bounds | `main+0x128f130` | `main+0x1291130` | the GOT slot (`main+0x12ca508`) the controller loads the preset minimum through |

The display object moves by −0xe00 and the scale bounds by +0x2000, the same steps as between the global release's 1.0.3 and 1.0.2. The rewrite asserts every cut's original bytes on 1.0.2's `main`, and all eight apply (`main.cuts.tsv`).

**Shaders.** A full split of 1.0.2 on a PC (its RomFS and `main` read in place from the `.nup`, `DM_SPLIT_FILES` on) took 1,323 s and finds the same 1,225 shaders (31 compute, 4 geometry, 739 pixel, 451 vertex) and 902 pairs; a targeted split of the same build took 4 s (1 of 660 RomFS files, `data000.cpk`, 5 of its 245 entries). Both give `shader_map.tsv`, `shader_facts.tsv` and `shader_pairs.tsv` the profile's row for row, the same `shader_files.tsv`, and an empty `pso_pairs.tsv`; only the first two tables' header comments are worded otherwise by today's tool. The tables therefore serve both versions (`shader_versions v65536 v131072`), so a 1.0.2 dump takes the targeted split; on the phone it logged "targeted split: its tables match the profile for v65536" in 5 s.

**On the AYN Thor.** Snapdragon 8 Gen 2 (Adreno 740), 16 GB, Android 13, Turnip (PurpleVK 26.3.0-devel, driver version `0x6802063`); a pack made on the phone from a `.nup` of the cartridge, update 1.0.2 and the DLC (`0100B8E016F77001`), by an app whose rows for this build are the ones above. The log names `PN_BUILD_ID=992787E2…`, "game versions: update 65536 (1.0.2)", the DLC given to the game and "NieR frame interval 2 → 1". A save from the player's own console run (1:26:44, at the Resistance Camp) loads; 2B standing and walking through the camp, with and without dynamic resolution. No `[RED]` line besides the Metal-only statistics, no crash.

Frame times at the 60 fps cap, from SurfaceFlinger's present times (the panel refreshes at 118.9 Hz, so a 60 fps frame is two refreshes, 16.82 ms):

| Where | Dynamic resolution | Window | fps | Median / p99 / slowest |
|---|---|---:|---:|---|
| Resistance Camp, standing | off | 29 s | 42.48 | 16.82 / 33.64 / 50.45 ms |
| Resistance Camp, walking | off | 35 s | 41.48 | 16.82 / 50.44 / 67.27 ms |
| Resistance Camp, standing | on | 29 s | 59.25 | 16.81 / 16.82 / 33.63 ms |
| Resistance Camp, walking | on | 35 s | 56.09 | 16.81 / 33.62 / 50.43 ms |

With dynamic resolution off the GPU is the limit at full resolution in the camp (about 22 ms of GPU work a frame); on, the game's own controller (70 to 100 %, the `drs_floor` row) holds it near 60.
