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

Hardware counters are not available on this device and driver, and the log says so:

- Turnip T30 (PurpleVK 26.3.0) does not expose `VK_KHR_performance_query`, even with `TU_DEBUG=perfc`.
- The KGSL kernel lets the app reserve counters (`IOCTL_KGSL_PERFCOUNTER_GET` succeeds for all 24), but `IOCTL_KGSL_PERFCOUNTER_READ` returns `-EPERM`.

The stall breakdown inside the scene pass (ALU, texture, memory, LRZ) therefore stays unmeasured.
