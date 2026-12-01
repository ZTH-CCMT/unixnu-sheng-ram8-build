# AdrenoMetal

Metal frontend through `UniXNU/metal2vulkan` and Turnip.

## Translator and runtime

This repository targets the `UniXNU/metal2vulkan` fork (`development` branch, pinned in `UniXNU/scripts/data/gpu-metal-vulkan-inputs.json` at `87a869f7fc4b73265d4812c40d8cccb6a83c7b17`, based on upstream `steelbrain/metal2vulkan` `0c9db4976504d3eba5898506098e7ec00b7418dc`).

The five UniXNU runtime and translator changes are maintained directly in `UniXNU/metal2vulkan` rather than as carried files under `bridge/patches/`:

- Nonpresenting Vulkan instance creation without surface or swapchain requirements for native scanout.
- Deferred native display scheduling after the final driver submission so display fence capture includes the current frame.
- Read-only host-memory buffer imports.
- Zero-copy in-place linear textures (with `VK_EXT_attachment_feedback_loop_layout`) over imported host memory.
- Entry-return floor tail guard across translator shader stages.

## Bridge architecture

Indirect buffer and texture declarations, heap declarations, encoder barriers, concurrent compute and queue enqueueing use the runtime public APIs. Commands retain both Objective-C resource owners and consumer placement leases until real GPU completion. Native IOSurface writes are marked across render attachments, resolves, blits and shader-write bindings; ordinary commands keep upstream scheduling behavior.

AdrenoMetal owns descriptor-index grants, heap and buffer placement leases, bounded completion waits, pooled private storage for memoryless descriptors, and compute-based two-plane YCbCr IOSurface conversion with seed-tracked refresh. Commands retain consumer ownership tokens through GPU retirement. Texture views retain backing leases separately from descriptor indices.

Binary archives and the read-only system cache populate the runtime cache directory, isolated by runtime build identity. Imports preserve the generation lock, byte accounting and version record. A system-cache writer publishes readable files; ordinary applications create no publication worker. Pipeline creation and cache decoding remain runtime operations.

## Validation

Host regression tests cover descriptor-index exhaustion and retirement, completion timeouts, concurrent cache imports, cache ownership checks, heap placement, indirect declarations, texture views and heap retention behind an unsignaled event.

End-to-end macOS 27.3 (`26C5035r`) rendering, live window dragging, zero-copy host-import linear textures and fault-free SMMU/GPU execution have been validated on `sheng` (Adreno 740).

## Local compatibility repairs carried in this candidate

This overlay is based on AdrenoMetal `a4f768f`. It retains the arm64e x30 PAC reservation and immutable Vulkan callback-chain copy, QuartzCore image-relative BGRA patch and three-state permission restoration, checked texture transfer ranges, per-resource commit/lifetime waits and bounded compiler requests. The explicit diagnostic origin remains attached to deferred encoding and callbacks. Failed command buffers deliver scheduled handlers before completed handlers without reporting a successful GPU schedule. The old forced `TU_DEBUG=sysmem,nocb` default is intentionally absent.

Priming records include library size/mtime and the current runtime/Turnip cohort; completed attempts clear the crash marker immediately, cancelled passes remain incomplete, and missing libraries count as failures. The macOS standalone Shader Cache worker resolves the optional origin scope through the loaded plugin. Target builds still require the platform SDK; host-only checks are separate from hardware acceptance.

## Frame diagnostics

With `gpu-trace=1`, the render server writes command phases, encoding batches, attachments and Turnip pass timings to its frame trace. Kernel event 63 identifies the render, encode and completion threads. In `iconservicesagent`, event 65 records the Metal device and queue, then up to eight completed command buffers containing draws or dispatches. Each work record includes the command buffer status and draw and dispatch counts. [GPU frame diagnostics](https://unixnu.com/porting/gpu-diagnostics)

`wallpaper-freeze=1` enables wallpaper isolation. A Poster renderer freezes GPU submission after a successful command draws into and stores an IOSurface of at least two million pixels. The completed output stays retained. Later commands remain committed and unscheduled, with their resources and queue leases retained. Already submitted work completes normally. PosterBoard and other processes keep submitting. The switch defaults to off; `NATIVE_METAL_FREEZE_WALLPAPER=1` selects the same mode directly in a renderer process.

`metal-flow=1` enables the runtime's lowering thread, commit submission and pipeline warm pass for testing. The switch defaults to off. Either value of `metal-flow=` logs the `FL` counts to os_log when they change.

Slow encoding operations retain source lines and enqueue times. Completion handlers and resource destructors carry individual timing and identities. Kernel sampling of the render, encode and completion threads and blocked-thread waits provide the cross-thread wait record.

`python3 scripts/check-wallpaper-freeze-host.py` in the resolved tree checks real pixels, callbacks, concurrent parked submissions and process selection.

The macOS plugin entry (the IOGPUMetalDevice subclass), the layout of block-compressed textures and WindowServer's frame pacing options follow [macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM), the DroidVM port booted with UniXNU.


## V5.4 opt-in pipeline-chain capture

`metal-chain=1 gpu-trace=1 diag=1` enables the diagnostic candidate. Preserve the existing V5.3 RAM8/audio4 boot settings. Only the render-server process writes `frames.trace`; other processes do not share that file. These changes label and record existing operations; they do not change pipeline descriptors, compile retry decisions, queue scheduling, GPU timeouts or rendering defaults.

Pipeline creation records distinguish client, shader priming, benchmark and frontend self-test origins. They capture the render/compute descriptor fields consumed by this bridge, function constants, linked functions, attempt boundaries, native result and untruncated error chunks up to 32 KiB per text. Inputs longer than that remain explicitly incomplete. A descriptor is the caller's API input, not a serialized replacement for the compiled shader or every Metal SDK property. A priming refusal is not evidence that a client request failed.

Bindings connect diagnostic pipeline IDs to frontend command IDs. Commits connect frontend IDs to runtime IDs; runtime event 45 now retains Vulkan command handles and batch numbers. Runtime pointer identities are valid within an observed command lifetime, not globally. Terminal records cover both actual runtime callbacks and local refusals, independent of the old 32-entry commit history. Scanout records include the offered buffer length and completion transport return code, in addition to the existing copy result.

The opt-in recorder publishes complete records through a synchronized fixed-size queue. A background writer retains 32,768 metadata records and a rolling 131,072-record event window (11.25 MiB plus one 72-byte header). Metadata after the persistent partition fills enters the rolling event window. Header counters expose queue loss, metadata spill, overwritten events, pending records and I/O errors. The recorder does not promise the complete boot history or persistence of records still queued when a process dies. Existing non-chain recording is unchanged.

Run `tools/decode_metal_chain.py frames.trace --out chain.json --flat frames-flat.trace` from the handoff. The optional flat file contains the retained original-format records for upstream frame tools. Use the pinned device's `scripts/decode-gpu-trace.py` for `gpu.trace.bin` and full `trace_sequence` values from `frames.trace`. Schema 2 keeps its 72-byte record layout. If the producer ordinal crosses 32 bits, the writer appends a sparse `NBSEQHI1` table containing the high word for each retained slot. The command-summary record keeps its separate command index. Commit-to-callback duration includes queueing and callback work; it is not GPU busy time. Neither time proximity nor a matching pointer alone proves a command-to-scanout association. This candidate does not add power-button or audio tracing. The fixed capture budget does not itself guarantee that every export fits the device's diagnostic region; inspect the exporter result for truncation.

The host suite compiles the production queue/file templates, stresses concurrent producers, tests circular retention and write failures, and decodes an actual writer fixture. Apple Objective-C++ compilation and hardware capture require the resolved Mac build and remain separate acceptance steps.
