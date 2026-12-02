# BeamNG.drive Vulkan VRAM & WDDM Fix (`vulkanVramFix`)

> 🇧🇷 **Prefere ler em Português?** Veja [README.pt-BR.md](README.pt-BR.md).

A hybrid **C++20 Native Vulkan Layer + Zero-Allocation LuaJIT 2.1** fix (`v2.1.0`) for **BeamNG.drive** (`Vulkan` backend) that eliminates progressive **Vulkan pool leaks**, protects BeamNG's VRAM from **Windows WDDM background eviction ("SWAP")** via OS-level DXGI video memory reservation, and guards pool flushes against **async Texture Streaming / camera upload races**.

- **100% Vulkan Host-Synchronization Compliant (`v2.1.0`):** Never calls `vkDeviceWaitIdle` or `vkQueueWaitIdle` from inside the layer, never intercepts `vkQueueSubmit` or `vkCreateSwapchainKHR`, and performs **zero** Vulkan parameter mutation by default (opt-in env vars only).
- **Works cleanly with or without the native C++20 layer:** the LuaJIT controller (`vulkanVramFix.lua`) runs standalone and activates native DXGI reservation + ~30 µs telemetry automatically when `VK_LAYER_BEAMNG_vram_opt` is installed.
- **Process-scoped & non-destructive:** never modifies Steam game files or your graphics settings; the native DLL only activates inside `BeamNG.drive.x64.exe` and acts as a zero-overhead passthrough for all other Vulkan apps.
- **Zero third-party DLL dependencies:** compiles with MinGW `g++` (`-march=x86-64 -mtune=generic`) into a self-contained Win64 DLL importing strictly `KERNEL32.dll` and `msvcrt.dll`, exporting strictly the 3 Khronos loader entrypoints.
- **AMD, NVIDIA, and Intel GPUs** (Vulkan only; automatically stays idle on DirectX 11 / DirectX 12).

---

## Why This Happens (Engine Binary & WDDM Root Causes)

Binary analysis of `BeamNG.drive.x64.exe` (`v0.40.6.0`) and live hardware telemetry on an **RX 580 8 GB (256 MB BAR)** revealed four interacting bottlenecks:

1. **Retired buffers & staging slabs leak until `waitIdleAndFreeResources()`:**
   - `GFXVkDevice::endScene` (`0x140F0F580`) moves per-frame dynamic vertex/index buffer handles (`this+0x438` / `0x4b8`) into retired vectors (`this+0x4a0` / `0x528`), whose destructor (`freePool_4a0_528` @ `0x140EF5940`) is **only** called inside `GFXVkDevice::waitIdleAndFreeResources()` (`0x140F1A710`).
   - Staging upload slabs (`"Buffer volatile cpu"` / `0xe38`) beyond 20 slabs also stay retained until `waitIdleAndFreeResources()`.
2. **Orphaned built-in VRAM flusher:**
   - `GFXVkDevice::vtable[+0x108]` (`0x140F10260` → `checkVmaHeapBudgets(0.85f)` @ `0x140F0ED80` → `waitIdleAndFreeResources()` @ `0x140F1A710`) triggers cleanly in **1 tap** at `VMA >= 85%`, `SWAP >= 1 GiB`, or every 5th call — but its only caller is `GuiCanvas::repaintUIThrottled()` (`0x140446360`), which vanilla Lua only invokes on loading screens.
3. **`waitIdleAndFreeResources()` async upload hazard:**
   - `waitIdleAndFreeResources()` waits on `mTransferQueue`, `mGraphicsQueue`, and `mPresentQueue`, then unlocks them before freeing retired buffers and memory blocks. Triggering flushes while async **Texture Streaming**, **vehicle spawning**, or **camera LOD switches** are actively uploading on `transferAcc` increases GPU crash risk.
4. **WDDM VRAM eviction & `1536 MB` transient RT hoarding:**
   - Background desktop apps (Discord, browsers, overlays) share Windows VidMm. Without an OS-level DXGI video memory reservation, WDDM pages BeamNG allocations into slow PCIe system RAM (`SWAP`), while `$gfx::transientPoolBudgetMB = 1536 MB` hoards priority-`1.0f` transient render targets.

---

## What's New in `v2.1.0` (Since `v1.3.1`)

### Part A — Spec-Compliant Native C++20 Vulkan Layer (`native/VkLayer_beamng_vram_opt.dll`)
- **OS-Level WDDM VRAM Reservation (`IDXGIAdapter3::SetVideoMemoryReservation`):** Matches the exact Vulkan adapter LUID (`VkPhysicalDeviceIDProperties`) and reserves up to 95% of `AvailableForReservation` (`3,616 MB` on an 8 GB RX 580) from a low-priority Win32 background thread, protecting BeamNG's VRAM from background desktop eviction (`dxgiLocalBudget` held flat at `7,368 MB`).
- **Zero Host-Synchronization Overhead or Violations:** Never hooks `vkQueueSubmit/2`, `vkQueueWaitIdle`, `vkDeviceWaitIdle`, `vkDestroyBuffer`, `vkDestroyImage`, or `vkCreate/DestroySwapchainKHR`, and never calls `vkDeviceWaitIdle` internally — eliminating submit-path overhead and swapchain fence stalls.
- **Zero Unrequested Parameter Mutation by Default:** `BEAMNG_VRAM_BOOST_PRIORITY` and `BEAMNG_VRAM_BUDGET_CUSHION_MB` default to `0` (OFF), passing `VkMemoryAllocateInfo` and `heapBudget` untouched unless explicitly opted in.
- **~30 µs Read-Only Telemetry & Pool Diagnostics:** Exports `vulkan_vram_layer_stats.txt` (`seq`, DXGI local/non-local usage & reservation, per-heap Vulkan bytes `vkLocal`/`vkRebar`/`vkNonLocal`, plus lock-free atomic `liveCmdPools`, `liveDescPools`, and `liveAllocs` counters), replacing heavy `Engine.Platform.getGPUAdaptersInfo()` (`vkEnumeratePhysicalDevices`) polls during gameplay.

### Part B — Zero-Allocation LuaJIT 2.1 Controller (`lua/ge/extensions/vulkanVramFix.lua`)
- **Native Layer VFS Bridge:** Reads `/vulkan_vram_layer_stats.txt` through BeamNG's VFS (`~30 µs`) with automatic fallback to `Engine.Platform.getGPUAdaptersInfo()` if the native layer is not installed, logging live `vkLocal`, `cmdPools`, `descPools`, and `allocs` in `status()` and flush logs.
- **Texture Streaming, Spawn & Camera Safety Guards:** Replaces `camera_cut_opportunistic` with a **`2.5 s` post-camera grace window**, raises `spawnGraceSec` to **`4.0 s`**, and checks `Engine.Render.getTextureStreamingStats().pendingRequests == 0` across all tiers (overridden only at emergency ceilings: `>= 92.5%` VMA, `<= 0.85 GiB` physical free, or `>= 1,800 MB` SWAP).
- **Low-SWAP Safe-Window Deferral (`85.2% → 89.5%`):** Even when DXGI reservation keeps SWAP below `1,032 MB`, smoothly defers guaranteed **1-tap** cleanups between `85.2%` and `89.5%` VMA for up to `12 s` waiting for a slowdown (`<= 3.5 m/s`) or pause while transfers are quiet.
- **Single-Tap Menu Early-Stop & Zero Per-Tick Allocations:** Stops invisible menu/pause bursts as soon as a tap genuinely runs `waitIdleAndFreeResources()` (`>= 20 ms`), verifies reclaim after `0.25 s` & `>= 6` frames, and eliminates per-tick LuaJIT allocations via cached handles, localized stdlib functions, and reusable telemetry tables.

---

## Verified Behavior & Hardware Tests

- **Real gameplay (`BeamNG.drive v0.40.6.0`, RX 580 8 GB, West Coast USA & East Coast USA, Citybus + 7 Traffic/Police, FSR 3 Custom):**
  - Native layer detected cleanly via `/vulkan_vram_layer_stats.txt` (`DXGI res=3616 MB`, `vkLocal=3122–3634 MB`, `cmdPools=191–205`, `descPools=97–121`, `allocs=36–38`).
  - Zero `Failed to wait for fences` errors and zero crashes across multi-session testing; pause-menu pool spikes reclaimed cleanly (`> 2,200 MB` VRAM and `> 700 MB` SWAP recovered on demand).
- **Automated RX 580 hardware smoke tests (`vulkan-1.dll`, Medium-integrity `HKCU` implicit layer discovery):**
  - **Active default mode:** `dxgiResMB=3616`, `prioBoosts=0`, `budgetAdj=0`, `vkLocal=20 MB → 0`, `vkNonLocal=4 MB → 0`, `liveCmdPools=3 → 0`, `liveDescPools=2 → 0`, `liveAllocs=3 → 0` (`SMOKE_TEST_OK`).
  - **Passthrough mode:** Zero stats/log creation and zero interception outside `BeamNG.drive.x64.exe`.
  - **Opt-in mode (`BOOST_PRIORITY=0.90`, `CUSHION_MB=128`):** `prioBoosts=1`, `budgetAdj=2` (`SMOKE_TEST_OK`).
  - **PE hygiene:** Imports strictly `KERNEL32.dll` and `msvcrt.dll`; exports strictly the 3 Khronos loader entrypoints.

---

## Installation

### Step 1 — Install the Lua Controller (Works Standalone or With Native Layer)

#### Option 1 — Easy Install (`.zip`, Recommended)
1. Download `beamng_vulkan_vram_fix.zip` from the [**Releases**](https://github.com/arthurquadro/beamng-vulkan-vram-fix/releases/latest) page.
2. Drop the `.zip` file (without extracting) into:
   ```text
   %LOCALAPPDATA%\BeamNG\BeamNG.drive\current\mods\
   ```
3. Make sure the mod is **Active** in BeamNG's Mod Manager.

#### Option 2 — Unpacked Install (From Repository Source)
1. Copy `scripts/` and `lua/` from this repository into:
   ```text
   %LOCALAPPDATA%\BeamNG\BeamNG.drive\current\mods\unpacked\beamng_vulkan_vram_fix\
   ```

#### Option 3 — Deactivation-Proof Root Install (Optional Power-User)
1. Copy `lua/ge/extensions/vulkanVramFix.lua` and `scripts/beamng_vulkan_vram_fix/modScript.lua` directly into:
   ```text
   %LOCALAPPDATA%\BeamNG\BeamNG.drive\current\
   ```
   > **Upgrade note:** If you previously installed an older version directly in `%LOCALAPPDATA%\BeamNG\BeamNG.drive\current\lua\ge\extensions\vulkanVramFix.lua`, be sure to overwrite or delete that root copy when updating — BeamNG's root `lua/` overrides `mods/`!

### Step 2 — Install the C++20 Native Vulkan Layer (Recommended on Windows)
Adds OS-level DXGI VRAM reservation (`SetVideoMemoryReservation`) and ~30 µs zero-stall telemetry:

1. Download and extract `beamng_vulkan_vram_native_layer_v2.1.0.zip` from [**Releases**](https://github.com/arthurquadro/beamng-vulkan-vram-fix/releases/latest) (or use the `native/` folder from this repository).
2. Run:
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\install_layer.ps1
   ```
   *(If running from the repository root, use `.\native\install_layer.ps1`.)*

- Installs `VkLayer_beamng_vram_opt.dll` and `VkLayer_beamng_vram_opt.json` into `%LOCALAPPDATA%\BeamNG\BeamNG.drive\current\vk_layer_beamng_vram_opt\` and registers it in `HKCU:\SOFTWARE\Khronos\Vulkan\ImplicitLayers` (`DWORD 0`).
- **No administrator privileges required**, no game files touched, and inactive for every program other than `BeamNG.drive.x64.exe`.
- To disable temporarily per launch without uninstalling: add `set DISABLE_VK_LAYER_BEAMNG_VRAM_OPT=1&` to Steam Launch Options.
- To uninstall completely:
  ```powershell
  powershell -NoProfile -ExecutionPolicy Bypass -File .\uninstall_layer.ps1
  ```

### Building the C++20 DLL From Source (Optional)
Requires MinGW-w64 `g++` (C++20, Win64) on `PATH`:
```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\native\build.ps1
```

---

## Native Layer Environment Overrides (Optional)

| Variable | Default | Description |
| :--- | :--- | :--- |
| `DISABLE_VK_LAYER_BEAMNG_VRAM_OPT` | unset | Set to `1` to bypass the native layer completely. |
| `BEAMNG_VRAM_RESERVATION_PCT` | `95` | Percentage of DXGI `AvailableForReservation` locked for BeamNG (`0` disables reservation). |
| `BEAMNG_VRAM_BOOST_PRIORITY` | `0` (OFF) | Optional opt-in (`0.01`–`0.99`): boosts existing non-external VMA `DEVICE_LOCAL` priority structs (`0.49–0.86`). |
| `BEAMNG_VRAM_BUDGET_CUSHION_MB` | `0` (OFF) | Optional opt-in (`1`–`2048`): fixed `heapBudget` safety cushion in MB (never clamps below 75% physical heap). |

---

## Console Commands (Optional)

Open the in-game console (`~` or `'`), switch to **BeamNG - Lua / GE**, and run:

| Command | Description |
| :--- | :--- |
| `vulkanVramFix.status()` | Prints version, native layer status (`res`, `vkLocal`, `vkRebar`, `vkSwap`, `cmdPools`, `descPools`, `allocs`), VMA budget %, physical VRAM, SWAP, `$gfx::transientPoolBudgetMB`, texture streaming stats, and flush totals. |
| `vulkanVramFix.flushNow()` | Triggers an immediate Vulkan pool purge on demand. |
| `vulkanVramFix.setBudgetMB(384)` | Adjusts `$gfx::transientPoolBudgetMB` (`128`–`2048` MB; default `384`). Useful on 12 GB+ GPUs. |
| `vulkanVramFix.setAutoFlush(false)` | Temporarily disables automatic flushing (`true` to re-enable). |

---

## Optional: Recommended Steam Launch Options (Windows)

Multiple third-party Vulkan Implicit Layers (OBS, Steam Overlay, Steam Fossilize, Epic Online Services, RTSS, AMD Switchable Graphics) can stack on top of the driver and add overhead or instability. You can disable them per-game in **Steam → BeamNG.drive → Properties → Launch Options** (keep no space before `&`):

```cmd
cmd /c "set DISABLE_VULKAN_OBS_CAPTURE=1& set EOS_OVERLAY_DISABLE_VULKAN_WIN64=1& set DISABLE_VK_LAYER_VALVE_steam_overlay_1=1& set DISABLE_VK_LAYER_VALVE_steam_fossilize_1=1& set DISABLE_LAYER_AMD_SWITCHABLE_GRAPHICS_1=1& set DISABLE_RTSS_LAYER=1& %command% -gfx vk"
```

- Remove `set DISABLE_RTSS_LAYER=1&` if you want to keep MSI Afterburner / RivaTuner OSD visible.
- `DISABLE_LAYER_AMD_SWITCHABLE_GRAPHICS_1=1` only applies to AMD systems and is safely ignored on NVIDIA/Intel.

---

## Known Notes & Limitations

- A flush executes `Canvas:repaintUIThrottled()`, which can cause a brief (~1 frame) visual blink when an emergency cleanup triggers outside an invisible menu.
- By design in Vulkan, once a buffer or texture has been paged to non-local system RAM (`SWAP`), it cannot be migrated back to VRAM in place without reloading. Using `VK_LAYER_BEAMNG_vram_opt` + `vulkanVramFix` together prevents background WDDM eviction proactively.
- Tested on **BeamNG.drive v0.40.6.0**. Future BeamNG updates may fix the engine-side Vulkan pool trimming natively, making this workaround unnecessary.

---

## License

Licensed under the **MIT License** — see [LICENSE](LICENSE).
