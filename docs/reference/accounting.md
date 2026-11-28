# First-principles accounting (`DM_VK_ACCT`)

The Switch 2 in handheld mode and the Adreno 740 at 680 MHz have about the same raw throughput:

| | Switch 2 handheld | Adreno 740 (AYN Thor) |
|---|---|---|
| ALU | 1,536 Ampere lanes at 561 MHz, 1.71 TFLOPS | about 1.74 TFLOPS at 680 MHz |
| DRAM | 68 GB/s | about 67 GB/s |

Ocarina of Time holds about 60 fps on the console in handheld mode (with dynamic resolution), so it does a frame in 16.7 ms or less. The replay takes 70–90 ms. `DM_VK_ACCT=1` (Android, restart) measures where the extra time goes. It changes nothing the game sees.

## What it measures

It works on the GPU profiler's steps (`vka_gprof.c`). A step is what the replay records between two of its full barriers: one render pass, one dispatch, or the copies of one op. The accounting adds three things to every step of a profiled frame (one frame in `DM_VK_GPUPROF_AUTO`, 120 by default):

- **Hardware counters**, read with `VK_KHR_performance_query`. Turnip reads the Adreno's perfcounters around the step.
  - The driver's whole counter list is logged once, in the `acct hw counters:` lines.
  - `DM_VK_ACCT_HWC=<name>,...` picks the counters. A name matches exactly first, then as a substring.
  - A counter that would need a second pass is dropped, and the log says so.
  - `-` reads no counters.
- **Pipeline statistics**: input vertices and primitives, and vertex, clipping, fragment and compute invocations.
- **What the game asked for**: its draws with their vertices times instances, its mesh draws, and its dispatches with their workgroups.

It also keeps four facts about each shader key:

- **Guest length.** The Ampere code from `hle_nvn.c`, counted in 16-byte slots, without NOPs or empty slots.
- **SPIR-V instructions by kind**: address math, storage-buffer memory, constant buffers, register arrays, texture, flow, selects, compares, NaN-exact forms, conversions, bitcasts, float and integer ALU, composites and the rest.
- **The driver's statistics.** The accounting turns on `DM_VK_SH_STATS` for every shader and reads the instruction count plus its NOP, MOV and COV counts, (ss) and (sy) syncs, registers, waves and cycles.
- **GPU time.** A pixel shader gets its time from per-draw split frames (`DM_VK_GPUPROF_SPLIT=1`). A compute shader gets its time from its dispatch steps.

## The log

Every summary window (`DM_VK_GPUPROF_SUM`, 30 s by default), and in every A/B phase, the log gets these lines:

- `acct hw`: the counters per frame, for the 10 costliest passes, the mesh emulation's steps and the costliest dispatches, with ratios: ALU busy, texture, memory and varying stalls, texture L1 misses, and pixels that pass LRZ.
- `acct work`: what the game asked for against what the GPU ran. It also gives fragments per target pixel (overdraw) and the pass openings over the same targets as the pass before (passes the replay split).
- `acct expansion`: the 20 costliest shaders, each with its guest, SPIR-V and driver instruction counts, and the SPIR-V broken down by kind.
- `acct table`: the one-page table.

A run takes base and split timings in one go:

```
DM_VK_ACCT=1
DM_VK_AB=base:;split:DM_VK_GPUPROF_SPLIT=1
```

The base phases give the table. The split phases give the per-shader times.

## Where the time goes (Ocarina of Time, Kokiri Forest, plus51)

Filled in from the device runs (see below).

These numbers come from four Thor runs on 2026-11-28, with the AYN Thor's GPU at 680 MHz and Turnip T30. The main source is the A/B run's two base phases: 36 s each of walking, with 19 profiled frames per phase.

| Category | ms a frame | Evidence |
|---|---|---|
| Frame interval | 96.4 (10.4 fps) | `acct table ab base r1/r2` |
| GPU busy (profiled steps) | 85.6 | sum of the steps |
| — mesh shading emulated through compute | 29.5 | task 99280b7b 11.3, mesh eb021183 7.3, 65a079a2 3.2, fed302d7 1.3 and smaller ones. The console runs these as native mesh shaders. The emulation's compute shaders are 4.4–17× the guest's instruction count in the driver's own count (2.6–10× without NOPs), and about half of their instructions are NOPs |
| — main scene pass 960x540 (colour + depth) | 32.9 | 19 openings a frame. It runs 724k primitives (1.0M in a denser spot), 1.96M input vertices against 450k the game's vertex draws asked for (the rest comes from mesh-emulated geometry), and 3.5M fragment invocations, which is 6.7 fragments a pixel |
| — other render passes | 11.1 | shadow map 128x128 3.1, volumetric 480x270 2.3 (already a quarter of 960x540), depth 1000x1000 0.6, … |
| — the game's own dispatches | 9.8 | its compute shaders are 2.3–2.7× the guest (1.8× without NOPs) |
| — clears, copies, barriers | 2.0 | transfer rows 1.3, empty steps 0.7 |
| Not on the GPU | 10.8 | wall minus GPU busy. Profiled frames show 13.7–15.4 ms of gaps inside the frame's submissions where the GPU waits for recording. That figure is too high, because profiled frames record without the encoder thread |
| Passes we split | ≈0.7 | 36 openings a frame over the previous pass's targets, at about 0.019 ms each. That cost per opening comes from the split phase: 1,703 more openings cost 32 ms more |
| Translation of the pixel shaders | ≈1–3 | the top pixel shaders (5684f5e6 8.4 ms, 560bba8a 3.8, 1e4d2630 2.6) are 1.33–1.40× the guest's instructions, and 1.13× without NOPs. Two exceptions are 5ad65c0e (volumetric, 4.9×: bitcasts, COV) and 178b4138 (5.7×) |

### Hardware counters

Turnip T30 (PurpleVK 26.3.0) does not expose `VK_KHR_performance_query`, even with `TU_DEBUG=perfc`.

KGSL lets the app reserve counters (`IOCTL_KGSL_PERFCOUNTER_GET`). Whether the app can then read them (`IOCTL_KGSL_PERFCOUNTER_READ`) depends on `/sys/class/kgsl/kgsl-3d0/perfcounter`:
- **At 0 (the default):** every read returns `-EPERM`.
- **At 1 (written as root; it resets at reboot):** the reads work. `acct kgsl` lines then give whole-GPU counts for each window, not counts per step.

The countable numbers are in the a6xx layout and are not verified on the a7xx. SP countable 9 reads the same as SP countable 0, so at least that one is a different countable.

With that caveat, a gameplay window read:

| Counter | Value |
|---|---|
| GPU busy | 94 % of cycles |
| ALU working | 31 % of SP busy |
| Non-execution | 37 % of SP busy |
| Memory (UCHE) stall | 16 % of SP busy |
| Texture stall | 3 % of SP busy |
| Texture L1 miss | 37 % |

The shaders are latency-bound, not ALU-bound. The driver's statistics agree: about half of the mesh emulation's instructions are NOPs, with long (sy) stalls.

### Shader lab: what the mesh emulation's instructions come from (plus52)

`DM_VK_SH_LAB=<key>,...` compiles each listed compute pipeline again with one kind of operation taken out. It never runs these variants; it only logs the driver's statistics for each.

The mesh emulation's compute forms behave as follows on Turnip:
- **Each subgroup shuffle of a computed lane becomes a loop over the lanes.** Without shuffles, 65a079a2 drops from 49 hardware loops to 1, and 99280b7b drops from 49 to 17.
- **Each ballot becomes a macro sequence.** Without ballots, 65a079a2 has 31 % fewer instructions, and 99280b7b goes from 6 waves to 10 and from 32 registers to 19.

### The fix: `vk_opt mesh_sg_lds` (`DM_VK_MESH_SG_LDS`)

The compute form's workgroup is one subgroup and one hardware wave. Its ballots and 32-bit shuffles become stores and loads of workgroup words, with workgroup-scope memory barriers between them (`vka_memu_spv.c` `vka_memu_sg_lds`).

A/B over 4 rounds, standing in Kokiri Forest, on the AYN Thor:

| | Before | After |
|---|---|---|
| GPU busy | 63.8 ms | 45.3 ms (−29 %) |
| Frame rate | 14.0 fps | 18.9 fps |
| Mesh-emulation dispatches | 35.7 ms | 16.9 ms |
| Task 99280b7b | 12.5 ms | 1.0 ms |
| Mesh eb021183 | 7.1 ms | 2.5 ms |
| Mesh 65a079a2 | 3.1 ms | 0.7 ms |

The screenshots match.

It is on in Ocarina of Time's profile. It is a candidate to become default-on for every game that draws mesh shaders through compute.

### Submission parts

Cutting parts by recording time (`DM_VK_CHUNK_US=0`, `_FIRST=0`) was also tested. Standing, over 4 rounds, it changes nothing: GPU ±0.1 %.

### Render passes (plus53)

#### Shader lab on the scene pass's pixel and vertex shaders

Pixel shaders checked: 1e4d2630, 560bba8a, 5684f5e6, f48e7950, 00ce4088. Vertex shader checked: b1f06157.

- **No lowering pathology.** Unlike the mesh emulation, these shaders contain no subgroup operations, derivatives, dynamic array indexing or integer division.
- **The variants that apply barely move the counts.** `nonan` saves 1–2 % of the instructions and `nokill` saves 0–1 instructions.
- **The heavy materials are close to the guest's size.** They run 2,000–2,450 driver instructions, about 1.13× the guest without NOPs, with 32 registers and 6 waves.

#### Fragments by pixel shader

These counts come from split frames: each draw's fragment invocations, with its depth state.

| Source | Fragments a frame |
|---|---|
| All draws | 9.4 M |
| Draws drawn through compute (mesh emulation) | 22 % |
| Draws testing depth EQUAL (the material colour draws after a depth prepass) | 10 % |
| Draws writing depth | 27 % |

- **The scene's opaque materials are cheap in fragments.** For example, 1e4d2630 runs 106k fragments a frame over 143 draws.
- **Most fragments are full-screen passes.** Many of them cover 960x540 once each, with no depth test.
- **The depth prepass exists.** The colour draws use EQUAL. LRZ passes 96 % of pixels, which is expected after a prepass, and RB rejects 13 % (Z fail per Z pass 0.15).

#### a7xx counters (KGSL, standing)

| Counter | Value |
|---|---|
| SP busy: long sync (memory, texture) | 60 % |
| SP busy: short sync | 28 % |
| SP busy: NOP | 12 % |
| ALU working | 25 % of SP busy |
| Texture L1 miss | 37 % |
| DRAM traffic | 206 MB read and 155 MB write a frame, 7.1 GB/s |

The mesh emulation's arena reserves 50 MB a frame. The compute forms write it and the vertex shaders read it back, where the console keeps mesh output on chip.

#### Where the scene pass's time is

The 960x540 pass opens about 19 times a frame. Most openings are a few draws between mesh-emulation batches, and they cost 0.02–0.08 ms each: Turnip renders them in system memory, so they pay no load or store.

The time sits in one opening: the material colour pass, about 11 ms with 194 draws and 166 occlusion queries.

#### Other costly single steps

| Step | Time | Cause |
|---|---|---|
| Volumetric 480x270, one draw of 5ad65c0e | 2.7 ms | 4.9× the guest in the driver (8,169 instructions, 668 COV, 48 registers, 4 waves) |
| The game's own compute | about 3 ms + 2.6 ms | |

5ad65c0e and 178b4138 (5.7×) are the remaining translation outliers. Their bitcast and COV counts point to emulated packed-half math (the guest's HADD2/HFMA2). That is in the offline translator, not in the replay.

### UBWC, occlusion queries, arena outputs (plus55, standing in Kokiri Forest, about 20 fps)

#### UBWC

| | Live images | Size |
|---|---|---|
| With the compression metadata | 1,460 | 1,742 MB (962 MB of them attachments) |
| Without it, where a clean create info has it | 90 | 86 MB, all attachments |

- **Why the 90 lack it:** 79 have a format list, and 11 have storage use. The audit compares each image's memory size from `vkGetDeviceImageMemoryRequirements` with the size for a clean create info.
- **Which images:** the largest are B10G11R11 (VkFormat 122) targets at 960x540 and 1280x720, with 2–3 entry format lists.
- **What UBWC is worth here:** with `TU_DEBUG=noubwc` on every image, GPU busy goes 42.6 → 44.4 ms (+4 %) and DRAM 338 → 442 MB a frame (+31 %).
- **Upshot:** the images we keep from UBWC are worth at most a part of that 4 %.

#### Occlusion queries

`DM_VK_OCCLUSION=0` makes every samples-passed report 1. A/B results:

| Run | GPU busy |
|---|---|
| UBWC run | −6.0 % (42.6 → 40.1 ms), 20.1 → 20.5 fps |
| noubwc run | −5.6 % |

This changes what the game culls (every query reads visible), so it stays off. The existing `DM_VK_OQ_REUSE=2` remains the profile's setting.

#### Mesh-emulation arena

Every mesh/pixel pairing seen reads every per-vertex location the mesh shader writes (64 pairings logged), so writing only the read outputs saves nothing. The arena reserves about 40 MB a frame.

### Occupancy and half precision (plus56)

The shader lab compiled the hot pixel shaders in three precision variants: `relaxall` (every 32-bit float arithmetic result RelaxedPrecision), `halfconv` (the translator's PackHalf2x16 / UnpackHalf2x16 as 16-bit vectors converted to and from 32-bit), and both together. These are the driver's statistics:

| Shader | Original | relaxall |
|---|---|---|
| 1e4d2630 | 32 regs, 6 waves, 2,452 instr, 32 COV | 24 regs, **4 waves**, 2,685 instr, 259 COV |
| 560bba8a | 32 regs, 6 waves, 2,066 instr | 24 regs, **4 waves**, 2,212 instr |
| 5684f5e6 | 32 regs, 6 waves, 2,124 instr | 24 regs, **4 waves**, 2,259 instr |
| 5ad65c0e | 48 regs, 4 waves, 8,169 instr, 668 COV | 48 regs, **2 waves**, 8,298 instr, 1,137 COV |
| 178b4138 | 48 regs, 4 waves, 5,661 instr | 48 regs, **2 waves**, 6,692 instr |

- **Turnip does take RelaxedPrecision.** Full registers drop from 32 to 24, so the values do go to 16 bits.
- **That costs waves instead of gaining them.** Waves fall from 6 to 4 (and from 4 to 2), with more instructions and many more conversions. The driver still reports "Half-registers used=0", although the half registers evidently take room in the file.
- **`halfconv` changes nothing.** In 1e4d2630, 560bba8a and 5684f5e6 the instruction counts are identical. 5ad65c0e and 178b4138 have no PackHalf2x16 at all, so their COV count comes from something else.

Wider fp16 on this driver lowers occupancy, so `DM_VK_SH_RELAX` stays at mode 1 and fp16 is no route to more waves here.
