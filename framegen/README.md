# spirit-offload experiment — frame-offload first experiment (2026-12-22)

Opus 5.6's first-experiment brief: can a finished 1440p frame from the 9070 XT be copied to the
Arc B580 cheaply enough to be worth frame generation there?

Go/no-go lines (Opus):
- copy cost on the render card < 0.71 ms/frame
- p99 transfer + generation < 6.25 ms
- dma-buf import (or host-memory fallback) must actually work

## Files
- `spirit_offload.cpp` — present-time Vulkan layer (hooks `vkQueuePresentKHR`; copies the swapchain
  image into a linear buffer, GPU timestamps via query pool, fence checked on the NEXT present, stats line every N presents; optional Unix-socket handoff to the worker).
- `spirit_offload_worker.cpp` — separate process on the Arc B580: imports the buffer and runs the
  dummy compute pass (`worker.spv`) over the whole frame, replies with its time.
- `worker.comp` → `worker.spv` — the dummy compute shader (4 uints in → 1 out).
- `VK_LAYER_SPIRIT_offload.json` — layer manifest.
- `build.sh` — builds all three.

## How to run
```sh
# layer only (copy timing, no worker):
VK_LAYER_PATH=$PWD VK_INSTANCE_LAYERS=VK_LAYER_SPIRIT_offload SPIRIT_OFFLOAD=1 \
  vkcube --wsi wayland --gpu_number 0 --width 2560 --height 1440 --c 150

# with the worker:
./spirit_offload_worker /tmp/spirit-offload.sock "$PWD/worker.spv" &
VK_LAYER_PATH=$PWD VK_INSTANCE_LAYERS=VK_LAYER_SPIRIT_offload SPIRIT_OFFLOAD=1 \
  SPIRIT_OFFLOAD_SOCK=/tmp/spirit-offload.sock <game>
```
Env: `SPIRIT_OFFLOAD_REPORT=N` (stats every N presents; 0 = only final), `SPIRIT_OFFLOAD_DEBUG=1`,
`SPIRIT_OFFLOAD_LOG=path`.

vkcube GPU order on this box: 0 = 9070 XT, 1 = Arc B580, 2 = Vega FE, 3 = iGPU.

## Results so far (measured 2026-12-22, ~11:45–12:00)

### 1. Local copy on the render card — PASS
`vkcube` 2560×1440 on the 9070 XT (gpu 0), 150 frames:
- copy_ms mean **0.033**, p50 0.033, p99 0.036–0.048, max 0.048 (varies run to run: 0.033–0.034 mean)
- frame_ms avg 5.9–6.0 (≈167–169 fps uncapped), same as without the layer
- 0.033 ms vs the 0.71 ms kill line → **21× under**. Criterion 1 passes.
(500×500 test: copy 0.004 ms; on the B580 its own copy 0.066 ms.)

### 2. dma-buf handoff — BLOCKED (ANV side)
- Layer exports the buffer via `VK_EXT_external_memory_dma_buf` + `vkGetMemoryFdKHR`; fd sent to the
  worker with SCM_RIGHTS; worker imports on the B580 (`vkAllocateMemory` + `vkBindBufferMemory` **both
  succeed** — memory type 1).
- Any GPU work that touches the imported BO → **VK_ERROR_DEVICE_LOST (-4)** on `vkQueueSubmit`
  (compute dispatch AND a plain `vkCmdCopyBuffer`).
- Reproduced standalone in `/tmp/import_dispatch_probe.cpp` (not a layer bug).

### 3. Host-memory fallback — works on Intel, blocked on AMD by memfd
- `VK_EXT_external_memory_host` import on the B580 works: memfd → mmap → host-pointer import
  (memory type 1) → compute dispatch → submit/wait = 0. (`/tmp/intel_host_probe.cpp`)
- On the 9070 XT (RADV): `vkGetMemoryHostPointerPropertiesEXT` returns bit 0x20 (type 5, GTT);
  the import then fails — and strace shows why: `DRM_IOCTL_AMDGPU_GEM_USERPTR = -1 EPERM` for
  **memfd/shmem** memory.
- With **anonymous** memory (`posix_memalign(4096, size)`) the same ioctl returns 0 and the host
  import succeeds (`r=0`). (`/tmp/amd_host_probe2.cpp`)

### Next step (not built yet)
Both devices in ONE process (inside the layer): a `posix_memalign` buffer imported into the 9070 XT
and the B580 (own VkInstance for Intel, created with `MESA_VK_DEVICE_SELECT`/`VK_INSTANCE_LAYERS`
temporarily unset). That removes the memfd step entirely.

## Notes
- Risk: none to the running setup. Nothing installed system-wide; the layer is opt-in per launch via
  env vars; a normal launch never loads it. Files live only in this folder.
- `spirit probe` currently reports card1 (B580) as x1 Gen1 0.21 GB/s because it walks the on-card
  PCIe switch (8086:e2ff → e2f0 → GPU): the internal link is Gen1 x1 by design; the host link is
  16 GT/s x4 (63 GB/s). The probe's chain walk should stop at the card's own switch. (Found today;
  not fixed yet.)

## 12:17–12:20 — HDMI from the B580 to the Samsung display; the shared-buffer transfer measured

Display topology after the cable move (sysfs + kscreen-doctor):
- card1 (B580) HDMI-A-3: **connected, enabled, 2560x1440@144** — the Samsung now hangs off the B580.
- card3 (Vega FE) DP-9: connected, enabled (the desktop display).
- card2 (9070 XT) DP-6: now **disconnected/disabled** — the 9070 XT is headless (the render card).

`probes/dual_host_probe.cpp` — one process, both GPUs, ONE `posix_memalign` 14.7 MB buffer imported into
each via `VK_EXT_external_memory_host` (RADV mem type 5 / 0x20, ANV mem type 1 / 0xe):
- **9070 XT writes the whole 1440p frame into the shared buffer (`vkCmdFillBuffer`): 0.70 ms** (first run 1.10 ms incl. warm-up)
- **B580 runs its dummy compute over the same buffer: 2.74 ms**
- **Total 3.44 ms** — inside the 6.25 ms half-frame budget (80 fps), ~2.8 ms left for a real generator.
- Note: 0.70 ms is right at Opus's 0.71 ms "copy cost" kill line — but that line assumed cost serial with
  the game's frame. The copy is submitted and not waited on; whether it overlaps is the next test.

## 12:20–12:35 — the B580 inside the layer (no worker, no socket): the whole chain runs
`spirit_offload.cpp` now creates its own private VkInstance + Intel device in-process (hides
MESA_VK_DEVICE_SELECT / VK_INSTANCE_LAYERS while it opens the instance; loader's own vkCreateInstance
via dlopen — the layer-chain GIPA with NULL instance aborted in the loader) and imports the same
posix_memalign buffer the 9070 XT uses.

vkcube 2560×1440, gpu 0, 150 frames, layer active:
- copy (image → host buffer): **copy_ms mean 0.442, p50 0.439, p99 0.478, max 0.775**
- B580 dummy compute over the same buffer (in-process): **worker_ms avg 2.307, max 2.362, n=72/145**
  (n is half the copies: dispatch is gated one-in-flight — to open up next)
- sum ≈ **2.75 ms** per frame against the 6.25 ms (80 fps) budget.
- Frame time: 27.96 ms (35.8 fps) — but **no layer: 3.336 s/120 = same 28 ms**; inert layer 3.352 s;
  active 3.368 s. So the drop from the earlier 167 fps is the display move (Samsung now on the B580 /
  KWin across two GPUs), NOT the layer.

Go/no-go (Opus): copy 0.44 < 0.71 ✓ ; transfer+compute 2.75 < 6.25 ✓ ; cross-driver import works ✓.

## 12:36–12:53 — FF7 Remake in-game test (Steam, app 1462040), layer as an implicit flag-gated layer
- Implicit layer manifest in ~/.local/share/vulkan/implicit_layer.d + flag file ~/.config/spirit_offload/on
  (both removed after the test; layer inert again). Fixed: game creates several Vulkan devices → layer now
  tracks which device owns each queue (vkGetDeviceQueue hook) instead of taking the first device.
- Launch: `steam -applaunch 1462040`. KWin put the window on the Apple display (DP-9, Vega) first: **12 fps**.
  Ryan Alt-F3'd it to the Samsung (HDMI-A-3, B580): **51.4 fps**.
- 24,000 frames (~7.8 min, title screen "PRESS ANY BUTTON TO CONTINUE"): copy mean **0.223 ms**, p50 0.216,
  p99 0.437, max 1.135; B580 compute avg **5.49 ms** (max 99.2 = one spike); copies 23,975/24,000 (every frame).
  Sum ≈ 5.7 ms — inside the 6.25 ms budget, tighter than vkcube's 2.75 ms (B580 time rose 2.3 → 5.5 ms).
- 51 fps ceiling lines up with vkcube without any layer after the cable move (~36 fps): the display path
  through the B580 (KWin cross-GPU output) is the limiter, not the layer.

## 12:56–13:00 — first frame generation: B580 interpolator + presenting the in-between frame
- `interp.comp` (B580): per 8x8 block a ±R px SAD search (4 corner samples) -> half-motion blend of
  prev/cur (SWAR channel average). Runs over three shared host buffers: prev, cur -> gen.
- The generated frame is presented through an **extra image of the application's own swapchain**
  (vkAcquireNextImageKHR another image, copy the gen buffer into it, vkQueuePresentKHR via the real
  next present, wait-semaphore from the copy). A second VkSwapchainKHR on the same surface is refused:
  `VK_ERROR_NATIVE_WINDOW_IN_USE_KHR (-1000000001)`. Needs its own semaphores; first attempt crashed
  in ANV because the framegen path skipped the Arc command-pool setup.
- vkcube 2560×1440, framegen ON: **gen n=119 for 120 app frames** (one in-between presented per frame),
  interp_ms avg **17.7** (GPU timestamps 17.5) — app frame 31 ms (32 fps).
- The interpolator is slow and that is the next thing: (a) one thread per 8×8 block gives strided loads —
  a two-pass design (motion per block, blend per pixel) fixes coalescing; (b) all three buffers live in
  host memory: prev+cur (29 MB) read + gen (14.7 MB) written over PCIe 4.0 x4 ≈ ≥5.5 ms floor even at
  full bandwidth; prev/gen should stay in B580 VRAM with only the new frame crossing.
- Sync is still a CPU fence wait per frame (correct, not fast); external semaphores are the step after.
