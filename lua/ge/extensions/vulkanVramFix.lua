-- BeamNG.drive Vulkan VRAM & WDDM Fix (vulkanVramFix v2.1.0 - Native C++20 Layer + LuaJIT 2.1)
-- Non-destructive user-folder extension (does not alter original game files or user graphics settings).
-- Works on AMD, NVIDIA, and Intel GPUs under Vulkan; stays inactive on DirectX 11 / DirectX 12.
--
-- Extension name: vulkanVramFix (no underscores -> maps directly to lua/ge/extensions/vulkanVramFix.lua)
--
-- Root Causes Addressed (BeamNG.drive v0.40.6.0):
--   1. $gfx::transientPoolBudgetMB defaults to 1536 MB (0x600), hoarding priority-1.0f transient
--      render targets that crowd out priority-0.75f map geometry & textures under WDDM paging.
--      Capped at 384 MB (proven crash-free without unnecessary transient RT recreation churn).
--   2. GFXVkDevice::endScene retires per-frame dynamic vertex/index buffer handles into this+0x4a0
--      and this+0x528 without freeing them until GFXVkDevice::waitIdleAndFreeResources() (0x140F1A710),
--      and never trims retired 16 MB staging slabs ("Buffer volatile cpu") or dynamic VRAM slabs.
--   3. GFXVkDevice::vtable[+0x108] (0x140F10260), BeamNG's built-in VMA heap pressure flusher
--      (checkVmaHeapBudgets(0.85f) @ 0x140F0ED80 -> waitIdleAndFreeResources() @ 0x140F1A710),
--      is only called from GuiCanvas::repaintUIThrottled() (0x140446360) during loading screens.
--   4. waitIdleAndFreeResources() unlocks transfer/graphics queues before destroying buffer pools
--      and VkDeviceMemory blocks; flushing while async Texture Streaming or camera LOD uploads
--      are active on transferAcc risks transferAcc->queue.submit VK_ERROR_DEVICE_LOST (0x0 ReadInvalid).
--   5. v2.1.0 Spec-Compliant Hybrid Architecture:
--      - Native C++20 Layer (VK_LAYER_BEAMNG_vram_opt): 100% Vulkan host-sync compliant (NEVER calls
--        vkDeviceWaitIdle or intercepts vkQueueSubmit/vkCreateSwapchainKHR). Locks WDDM VRAM via
--        IDXGIAdapter3::SetVideoMemoryReservation(95%) on a background Win32 thread and exports
--        zero-mutation read-only DXGI + Vulkan pool telemetry (liveCmdPools, liveDescPools, liveAllocs).
--      - Zero-Allocation LuaJIT 2.1 Controller: reads layer telemetry over BeamNG VFS (~30 us,
--        eliminating Engine.Platform.getGPUAdaptersInfo() vkEnumeratePhysicalDevices hitches),
--        guards flushes with Engine.Render.getTextureStreamingStats().pendingRequests == 0 + camera/spawn
--        graces, uses safe-window slowdown deferral (85.2%->89.5%), and stops menu bursts after the
--        first genuine waitIdle tap (>= 20 ms).

local M = {}

local logTag = "vulkanVramFix"
local BYTES_PER_MB = 1024 * 1024
local BYTES_PER_GB = 1024 * 1024 * 1024

-- Localized LuaJIT stdlib & globals (avoids global/table hash lookups on hot paths)
local math_max = math.max
local math_min = math.min
local math_floor = math.floor
local str_format = string.format
local str_sub = string.sub
local str_find = string.find
local str_match = string.match
local io_open = io.open
local tonumber = tonumber
local tostring = tostring
local type = type
local pcall = pcall
local ipairs = ipairs

local config = {
  version = "2.1.0",
  enabled = true,
  autoFlush = true,
  transientPoolBudgetMB = 384,          -- Vanilla default is 1536 MB; 384 MB avoids RT churn
  checkIntervalSec = 1.0,               -- Poll fast VMA budget once per second
  swapPollMinVmaRatio = 0.68,           -- Fast SWAP polling threshold (VMA >= 68%)
  swapCheckEveryNTicks = 4,             -- Poll SWAP at most every 4s in fast zone
  swapPollMinSlowVmaRatio = 0.50,       -- Slow SWAP polling threshold (50% <= VMA < 68%)
  swapSlowCheckEveryNTicks = 12,        -- Poll SWAP at most every 12s in slow zone

  -- Native C++20 Vulkan Layer bridge (falls back cleanly to Engine.Platform if inactive/stale)
  layerStatsFile = "vulkan_vram_layer_stats.txt",
  layerMaxStaleReads = 4,               -- Fallback to Engine.Platform if layer seq stalls > 4 polls

  -- Tier 1: Invisible UI / Menu / Pause windows
  menuVmaBudgetRatio = 0.60,            -- Clean invisibly in pause / radial / BigMap / menus
  menuFallbackVmaRatio = 0.72,          -- Threshold if vramFloorMB is not yet calibrated
  menuMinGainMB = 320,                  -- Required MB above observed VRAM floor
  menuMinSwapGainMB = 256,              -- Also clean invisibly if SWAP grew >= 256 MB over floor
  minMenuFlushStopMs = 20,              -- Stop multi-tap menu bursts once waitIdle ran (>= 20ms)

  -- Tier 2: Vehicle Reset / Switch / Spawn & Camera Transfer Safety Grace windows
  eventCutVmaBudgetRatio = 0.68,        -- Clean inside player reset / vehicle switch cut
  eventCutMinGainMB = 650,
  uiPollIntervalSec = 0.25,             -- Check focus/menu transitions at 4 Hz (low overhead)
  spawnGraceSec = 4.0,                  -- Block flushes while new vehicle uploads via transferAcc
  cameraGraceSec = 2.5,                 -- Block flushes after camera switch while LODs/FSR3 upload
  maxUploadDeferSec = 10.0,             -- Max seconds to wait for pendingRequests == 0 / graces

  -- Tier 3: Stationary / Stopped vehicle (bus stops, red lights, parked)
  stoppedSpeedMaxMS = 0.80,             -- <= ~2.9 km/h counts as stopped
  stoppedMinHoldSec = 1.0,              -- Must stay stopped >= 1s
  stoppedMinSamples = 2,                -- Require >= 2 consecutive stationary samples
  stoppedVmaBudgetRatio = 0.72,         -- 1-tap clean while stationary if guaranteed 1-tap
  stoppedMinGainMB = 800,

  -- Tier 2 / Tier 4: Post-replace cleanup, safe-window deferral & hard ceilings
  postReplaceMinVmaRatio = 0.50,        -- Min VMA ratio to allow deferred post-replace 1-tap cleanup
  postReplaceMinGainMB = 256,           -- Min VRAM or SWAP reclaimable gain for post-replace cleanup
  activeVmaBudgetRatio = 0.852,         -- Entry to guaranteed 1-tap safe-window deferral (@ 0x140F0EF05)
  activeHardVmaBudgetRatio = 0.895,     -- Hard 1-tap VMA ceiling when SWAP < 1450 MB
  activeEmergencyVmaRatio = 0.925,      -- Emergency ceiling overriding busy transferAcc uploads
  activeSafeDeferMaxSec = 12.0,         -- Max seconds at 85.2%-89.5% waiting for slowdown + quiet transfer
  activeHardUploadDeferSec = 8.0,       -- Max seconds >= 89.5% waiting for pendingRequests == 0
  activeSwapAssistedSoftRatio = 0.78,   -- Enter soft-deferral zone when SWAP >= 1032 MB
  activeSwapAssistedHardRatio = 0.835,  -- Hard 1-tap ceiling when SWAP >= 1032 MB
  wddmBudgetShrinkMB = 128,             -- Tighten pressure zones when WDDM shrinks budget >= 128 MB
  wddmShrinkSoftRatio = 0.72,           -- Enter soft-deferral zone at 72% shrunk budget + SWAP >= 1032 MB
  wddmShrinkHardRatio = 0.79,           -- Hard ceiling at 79% shrunk budget + SWAP >= 1032 MB
  swapExcessMinVmaRatio = 0.50,         -- Allow SWAP-excess handling outside 78% once VMA >= 50%
  swapExcessMinGainMB = 256,            -- Soft-defer when SWAP climbs >= 256 MB above swapFloorMB
  swapExcessImmediateGainMB = 450,      -- Hard-flush when SWAP climbs >= 450 MB above floor
  activeSwapSafeHardMB = 1450,          -- Override 85.2%-89.5% safe deferral if SWAP climbs >= 1450 MB
  activeSwapEscalationMB = 1800,        -- Emergency SWAP ceiling overriding transfer busy waits
  activeSlowSpeedMaxMS = 3.5,           -- <= ~12.6 km/h counts as slowdown inside safe deferral zone
  activeSoftDeferMaxSec = 20.0,         -- Max seconds to wait for slowdown at 78%-83.5% VMA (SWAP >= 1 GiB)
  activeSwapHardMB = 1032,              -- Just above C++ 1 GiB (1024 MB) 1-tap threshold @ 0x140F0EEA3
  activeFallbackUsedRatio = 0.78,       -- Fallback ratio only when budgetBytes is unavailable
  activeMinPhysicalFreeGB = 1.35,       -- Physical VRAM hard safety floor in GiB
  activeEmergencyFreeGB = 0.85,         -- Emergency physical VRAM floor overriding transfer busy waits

  -- Effectiveness, throttle retry, cooldowns & deferred verification
  minReclaimedMB = 192,                 -- Strict VRAM-only effectiveness check (MB)
  minSwapReclaimedMB = 128,             -- Also count flush effective when >= 128 MB SWAP freed
  throttleDetectMs = 8,                 -- < 8ms means GuiCanvas::repaintUIThrottled skipped via 1/30s gate
  throttleRetryDelaySec = 0.06,         -- Retry 1-tap flush once after 60ms (> 33.3ms gate)
  minValidFlushMs = 15,                 -- Confirms waitIdleAndFreeResources() actually ran for floor recalibration
  normalCooldownSec = 15.0,             -- Cooldown after an effective flush so transferAcc settles
  backoffCooldownSec = 30.0,            -- Cooldown if VRAM is genuinely filled by static scene assets
  maxBackoffSec = 90.0,
  missionGraceSec = 15.0,               -- Grace period after mission load
  settingsGraceSec = 5.0,               -- Grace period after graphics settings change / level end
  burstStepSec = 0.05,                  -- Must exceed repaintUIThrottled's 1/30s (0.0333s) throttle
  maxBurstTaps = 5,                     -- Forces C++ checkVmaHeapBudgets 5-call bypass when needed
  verifyDelaySec = 0.25,                -- Wait briefly for WDDM/VMA counters to settle before verifying
  verifyMinFrames = 6,                  -- Require >= 6 rendered frames before verifying reclaim
}

local state = {
  isVulkan = false,
  loggedFirstSample = false,
  loggedLayerDetected = false,
  checkTimer = 0,
  cooldownTimer = 0,
  currentBackoff = config.backoffCooldownSec,
  swapPollTick = 0,
  swapSlowPollTick = 0,
  wasInSwapZone = false,
  cachedSwap = nil,
  layerStatsPath = nil,
  layerSeq = 0,
  layerStaleTicks = 0,
  layerConfirmed = false,
  vramFloorMB = 0,
  swapFloorMB = 0,
  budgetPeakMB = 0,
  wasFocused = true,
  wasInMenu = false,
  uiPollTimer = 0,
  stoppedTime = 0,
  stoppedSamples = 0,
  spawnGraceTimer = 0,
  cameraGraceTimer = 0,
  pendingPostSpawnClean = false,
  softDeferTimer = 0,
  softDeferActive = false,
  uploadDeferTimer = 0,
  wasUploadDefer = false,
  uploadDeferCount = 0,
  hasTimingApi = false,
  burstActive = false,
  burstTapsDone = 0,
  burstMaxTaps = config.maxBurstTaps,
  burstStepTimer = 0,
  burstRetryUsed = false,
  burstPreUsedMB = 0,
  burstPreSwapMB = 0,
  burstFlushMs = 0,
  verifyPending = false,
  verifyTimer = 0,
  verifyFramesLeft = 0,
  flushCount = 0,
  totalReclaimedMB = 0,
  totalSwapReclaimedMB = 0,
  lastFlushReason = "none",
  lastReclaimedMB = 0,
  lastSwapReclaimedMB = 0,
  lastFlushMs = 0,
}

-- Cached engine & UI API references (eliminates repeated global table indexing)
local apiCache = {
  resolved = false,
  fnGetMemoryInfo = nil,
  fnGetAdaptersInfo = nil,
  fnIsFocused = nil,
  fnGetSystemTimeMS = nil,
  fnGetAdapterType = nil,
  fnGetTexStreamStats = nil,
  fnVarGet = nil,
  fnVarSet = nil,
  cachedCanvas = nil,
}

-- Preallocated module-level telemetry buffers (zero GC pressure on 1 Hz / burst paths)
local swapOut = {
  swapUsedBytes = 0,
  swapUsedMB = 0,
  swapBudgetBytes = nil,
  swapBudgetMB = nil,
}

local layerStats = {
  seq = 0,
  dxgiLocalUsed = 0,
  dxgiLocalBudget = 0,
  dxgiLocalRes = 0,
  dxgiNonLocalUsed = 0,
  dxgiNonLocalBudget = 0,
  vkLocal = 0,
  vkRebar = 0,
  vkNonLocal = 0,
  prioBoosts = 0,
  budgetAdj = 0,
  liveCmdPools = 0,
  liveDescPools = 0,
  liveAllocs = 0,
}

local memOut = {
  raw = nil,
  isDedicated = false,
  hasExactBudget = false,
  usedBytes = 0,
  usedMB = 0,
  budgetBytes = 0,
  budgetMB = 0,
  budgetPeakMB = 0,
  budgetShrinkMB = 0,
  vmaBudgetRatio = 0,
  totalBytes = 0,
  totalMB = 0,
  usedRatio = 0,
  availableBytes = 0,
  availableGB = 0,
  budgetFreeGB = 0,
  hasSwapInfo = false,
  swapUsedBytes = nil,
  swapUsedMB = nil,
  swapBudgetBytes = nil,
  swapBudgetMB = nil,
}

local function resolveApiCache(force)
  if apiCache.resolved and not force then return end
  if Engine then
    apiCache.fnIsFocused = Engine.isProgramFocused
    if Engine.Platform then
      apiCache.fnGetAdaptersInfo = Engine.Platform.getGPUAdaptersInfo
      apiCache.fnGetSystemTimeMS = Engine.Platform.getSystemTimeMS
    end
    if Engine.Render then
      apiCache.fnGetMemoryInfo = Engine.Render.getMemoryInfo
      apiCache.fnGetAdapterType = Engine.Render.getAdapterType
      apiCache.fnGetTexStreamStats = Engine.Render.getTextureStreamingStats
    end
  end
  if VariableRegistry then
    apiCache.fnVarGet = VariableRegistry.get
    apiCache.fnVarSet = VariableRegistry.set
  end
  apiCache.resolved = true
end

local function invalidateRuntimeCaches()
  apiCache.cachedCanvas = nil
  state.layerStatsPath = nil
end

local function getSystemTimeMS()
  resolveApiCache(false)
  local fn = apiCache.fnGetSystemTimeMS
  if fn then
    local ok, ms = pcall(fn)
    if ok and type(ms) == "number" then
      return ms
    end
  end
  return nil
end

local function isVulkanBackend()
  resolveApiCache(true)
  local fn = apiCache.fnGetAdapterType
  if not fn then return false end
  local ok, adapter = pcall(fn)
  return ok and adapter == "Vulkan"
end

local function isProgramFocused()
  local fn = apiCache.fnIsFocused
  if fn then
    local ok, focused = pcall(fn)
    if ok and focused == false then
      return false
    end
  end
  return true
end

local function isLoadingInProgress()
  local varGet = apiCache.fnVarGet
  if varGet and varGet("$loadingLevel") then
    return true
  end
  if core_gamestate and core_gamestate.loading then
    local ok, loading = pcall(core_gamestate.loading)
    if ok and loading then
      return true
    end
  end
  return false
end

local function isEditorOpen()
  if Engine and Engine.getEditorEnabled then
    local ok, enabled = pcall(Engine.getEditorEnabled)
    if ok and enabled then
      return true
    end
  end
  if type(editor) == "table" and editor.active == true then
    return true
  end
  return false
end

local function getPendingTexStreamRequests()
  resolveApiCache(false)
  local fn = apiCache.fnGetTexStreamStats
  if not fn then return 0 end
  local ok, ts = pcall(fn)
  if ok and type(ts) == "table" and ts.available then
    return tonumber(ts.pendingRequests) or 0
  end
  return 0
end

local function isTransferUploadBusy()
  local pending = getPendingTexStreamRequests()
  local busy = (pending > 0) or (state.cameraGraceTimer > 0) or (state.spawnGraceTimer > 0)
  return busy, pending
end

local function isInInvisibleMenuWindow()
  -- World Editor keeps full 3D scene rendering live; never treat it as an invisible menu
  if isEditorOpen() then
    return false, nil, false
  end

  local routeName = nil
  local uiRouter = (extensions and extensions.ui_router) or ui_router
  if uiRouter and uiRouter.getCurrent then
    local ok, cur = pcall(uiRouter.getCurrent)
    if ok and type(cur) == "table" then
      routeName = (type(cur.resolved) == "table" and cur.resolved.name)
        or (type(cur.request) == "table" and cur.request.name)
    end
  end

  -- Photo Mode (pause.photomode) & Radial Mirrors preview keep the 3D scene front-and-center (zero string.lower alloc)
  if type(routeName) == "string" then
    if str_find(routeName, "photomode", 1, true)
      or str_find(routeName, "PhotoMode", 1, true)
      or str_find(routeName, "Photomode", 1, true)
      or routeName == "radial.mirrors" then
      return false, nil, false
    end
  end

  -- Full-screen / paused invisible windows (allow multi-tap bursts cleanly out of sight)
  if simTimeAuthority and simTimeAuthority.getPause then
    local ok, paused = pcall(simTimeAuthority.getPause)
    if ok and paused then
      return true, "paused", true
    end
  end
  if freeroam_bigMapMode and freeroam_bigMapMode.bigMapActive then
    local ok, active = pcall(freeroam_bigMapMode.bigMapActive)
    if ok and active then
      return true, "bigmap", true
    end
  end
  if type(routeName) == "string" and routeName ~= "" then
    if routeName == "menu" or str_sub(routeName, 1, 5) == "menu." then
      return true, "main_menu", true
    end
    if routeName == "pause" or str_sub(routeName, 1, 6) == "pause." then
      return true, "pause_menu", true
    end
    if routeName == "scenario.end" or routeName == "scenario.quickrace.end"
      or (str_sub(routeName, 1, 9) == "scenario." and str_sub(routeName, -4) == ".end") then
      return true, "scenario_end", true
    end
  end

  -- Unpaused semi-transparent Radial Menu: strictly allow 1-tap only (never 5-tap flashes over 3D view)
  if core_quickAccess and core_quickAccess.isEnabled then
    local ok, open = pcall(core_quickAccess.isEnabled)
    if ok and open then
      return true, "radial_menu", false
    end
  end

  return false, nil, false
end

local function getPlayerSpeedMS()
  local veh = nil
  if be and be.getPlayerVehicle then
    local ok, v = pcall(be.getPlayerVehicle, be, 0)
    if ok then veh = v end
  elseif getPlayerVehicle then
    local ok, v = pcall(getPlayerVehicle, 0)
    if ok then veh = v end
  end
  if veh and veh.getVelocity then
    local ok, vel = pcall(veh.getVelocity, veh)
    if ok and vel and vel.length then
      local okLen, spd = pcall(vel.length, vel)
      if okLen and type(spd) == "number" then
        return spd
      end
    end
  end
  return nil
end

local function getPlayerVehicleIdSafe()
  if be and be.getPlayerVehicleID then
    local ok, vid = pcall(be.getPlayerVehicleID, be, 0)
    if ok and type(vid) == "number" then
      return vid
    end
  end
  return nil
end

local function applyTransientBudget()
  if not state.isVulkan then return end
  resolveApiCache(false)
  local varSet = apiCache.fnVarSet
  if not varSet then return end
  local varGet = apiCache.fnVarGet
  local cur = varGet and tonumber(varGet("$gfx::transientPoolBudgetMB")) or nil
  if cur ~= config.transientPoolBudgetMB then
    varSet("$gfx::transientPoolBudgetMB", config.transientPoolBudgetMB)
    log("I", logTag, str_format("Set $gfx::transientPoolBudgetMB = %d MB (was %s)", config.transientPoolBudgetMB, tostring(cur)))
  end
end

local function readRawStatsFile(path)
  if type(path) ~= "string" or path == "" then return nil end
  local f = io_open(path, "r")
  if f then
    local content = f:read("*a")
    f:close()
    if type(content) == "string" and content ~= "" then
      return content
    end
  end
  if readFile then
    local ok, content = pcall(readFile, path)
    if ok and type(content) == "string" and content ~= "" then
      return content
    end
  end
  return nil
end

local function readLayerStatsContent()
  if state.layerStatsPath then
    local c = readRawStatsFile(state.layerStatsPath)
    if c then return c end
    state.layerStatsPath = nil
  end

  -- Try BeamNG VFS paths first (Torque3D io.open is sandboxed to VFS), then OS path fallbacks
  local candidates = {
    "/" .. config.layerStatsFile,
    config.layerStatsFile,
  }
  local base = FS and FS.getUserPath and FS:getUserPath()
  if type(base) == "string" and base ~= "" then
    local last = str_sub(base, -1)
    if last ~= "/" and last ~= "\\" then
      base = base .. "/"
    end
    candidates[#candidates + 1] = base .. config.layerStatsFile
  end
  if os and os.getenv then
    local la = os.getenv("LOCALAPPDATA")
    if type(la) == "string" and la ~= "" then
      candidates[#candidates + 1] = la .. "\\BeamNG\\BeamNG.drive\\current\\" .. config.layerStatsFile
    end
  end

  for _, candidate in ipairs(candidates) do
    local c = readRawStatsFile(candidate)
    if c then
      state.layerStatsPath = candidate
      return c
    end
  end
  return nil
end

local function parseStatNum(line, key)
  local v = str_match(line, key .. "=(%d+)")
  return v and tonumber(v) or nil
end

local function readLayerTelemetry()
  local content = readLayerStatsContent()
  if type(content) ~= "string" or content == "" then return nil end

  local seq = parseStatNum(content, "seq")
  local nonLocalUsed = parseStatNum(content, "dxgiNonLocalUsed")
  if not seq or not nonLocalUsed then return nil end

  layerStats.seq = seq
  layerStats.dxgiLocalUsed = parseStatNum(content, "dxgiLocalUsed") or 0
  layerStats.dxgiLocalBudget = parseStatNum(content, "dxgiLocalBudget") or 0
  layerStats.dxgiLocalRes = parseStatNum(content, "dxgiLocalRes") or 0
  layerStats.dxgiNonLocalUsed = nonLocalUsed
  layerStats.dxgiNonLocalBudget = parseStatNum(content, "dxgiNonLocalBudget") or 0
  layerStats.vkLocal = parseStatNum(content, "vkLocal") or 0
  layerStats.vkRebar = parseStatNum(content, "vkRebar") or 0
  layerStats.vkNonLocal = parseStatNum(content, "vkNonLocal") or 0
  layerStats.prioBoosts = parseStatNum(content, "prioBoosts") or 0
  layerStats.budgetAdj = parseStatNum(content, "budgetAdj") or 0
  layerStats.liveCmdPools = parseStatNum(content, "liveCmdPools") or 0
  layerStats.liveDescPools = parseStatNum(content, "liveDescPools") or 0
  layerStats.liveAllocs = parseStatNum(content, "liveAllocs") or 0

  if state.layerSeq == 0 then
    state.layerSeq = seq
    state.layerStaleTicks = 0
  elseif seq ~= state.layerSeq then
    state.layerSeq = seq
    state.layerStaleTicks = 0
    state.layerConfirmed = true
    if not state.loggedLayerDetected then
      state.loggedLayerDetected = true
      log("I", logTag, str_format(
        "Native C++ Vulkan Layer detected (%s): DXGI res=%.0f MB, vkLocal=%.0f MB, cmdPools=%d, descPools=%d, allocs=%d",
        tostring(state.layerStatsPath),
        layerStats.dxgiLocalRes / BYTES_PER_MB,
        layerStats.vkLocal / BYTES_PER_MB,
        layerStats.liveCmdPools,
        layerStats.liveDescPools,
        layerStats.liveAllocs
      ))
    end
  else
    state.layerStaleTicks = state.layerStaleTicks + 1
    if state.layerStaleTicks > config.layerMaxStaleReads then
      state.layerConfirmed = false
    end
  end

  if state.layerConfirmed then
    return layerStats
  end
  return nil
end

local function populateSwapOut(swapUsedBytes, swapBudgetBytes)
  swapOut.swapUsedBytes = swapUsedBytes
  swapOut.swapUsedMB = swapUsedBytes / BYTES_PER_MB
  swapOut.swapBudgetBytes = swapBudgetBytes
  swapOut.swapBudgetMB = swapBudgetBytes and (swapBudgetBytes / BYTES_PER_MB) or nil
  return swapOut
end

local function readNonLocalSwap(dedicatedBytesHint)
  -- Zero-stall fast path: read DXGI telemetry written by VK_LAYER_BEAMNG_vram_opt's worker thread (~30 us)
  local layer = readLayerTelemetry()
  if layer then
    local budgetB = (layer.dxgiNonLocalBudget > 0) and layer.dxgiNonLocalBudget or nil
    return populateSwapOut(math_max(0, layer.dxgiNonLocalUsed), budgetB)
  end

  -- Fallback: BeamNG C++ Engine.Platform.getGPUAdaptersInfo() (calls vkEnumeratePhysicalDevices)
  local fn = apiCache.fnGetAdaptersInfo
  if not fn then return nil end
  local ok, adapters = pcall(fn)
  if not ok or type(adapters) ~= "table" or #adapters == 0 then
    return nil
  end

  local chosen = nil
  local bestScore = -1
  for _, gpu in ipairs(adapters) do
    if type(gpu) == "table" and type(gpu.nonLocalUsageBytes) == "number" then
      local score = 1
      if gpu.api == "Vulkan" then score = score + 100 end
      if gpu.type == "dedicated" then score = score + 50 end
      if dedicatedBytesHint and gpu.dedicatedVideoMemoryBytes == dedicatedBytesHint then
        score = score + 25
      end
      if type(gpu.localUsageBytes) == "number" and gpu.localUsageBytes > 0 then
        score = score + 10
      end
      if score > bestScore
        or (score == bestScore and chosen and (gpu.localUsageBytes or 0) > (chosen.localUsageBytes or 0)) then
        bestScore = score
        chosen = gpu
      end
    end
  end

  if not chosen then
    return nil
  end

  local swapUsedBytes = math_max(0, chosen.nonLocalUsageBytes)
  local swapBudgetBytes = (type(chosen.nonLocalBudgetBytes) == "number" and chosen.nonLocalBudgetBytes > 0)
    and chosen.nonLocalBudgetBytes or nil

  return populateSwapOut(swapUsedBytes, swapBudgetBytes)
end

local function readGpuMemory(swapMode)
  -- swapMode: "force" = query now; "lazy" = poll by VMA/WDDM schedule; "none" = cache only
  resolveApiCache(false)
  local fnMem = apiCache.fnGetMemoryInfo
  if not fnMem then return nil end

  local ok, mem = pcall(fnMem)
  if not ok or type(mem) ~= "table" or not mem.valid then
    return nil
  end

  local dedicatedBytes = (type(mem.dedicatedBytes) == "number" and mem.dedicatedBytes > 0) and mem.dedicatedBytes or nil
  local budgetBytes = (type(mem.budgetBytes) == "number" and mem.budgetBytes > 0) and mem.budgetBytes or nil
  local sharedBytes = (type(mem.sharedBytes) == "number" and mem.sharedBytes > 0) and mem.sharedBytes or nil
  local totalBytes = dedicatedBytes or budgetBytes or sharedBytes
  local availBytes = (type(mem.availableBytes) == "number" and mem.availableBytes >= 0) and mem.availableBytes or nil

  if not totalBytes or totalBytes <= 0 then
    return nil
  end

  local vmaUsageBytes = nil
  if type(mem.usageBytes) == "number" and mem.usageBytes > 0 then
    vmaUsageBytes = mem.usageBytes
  elseif budgetBytes and availBytes then
    -- C++ GFXVkDevice::getMemoryInfo sets availableBytes = max(0, budgetBytes - usageBytes)
    vmaUsageBytes = math_max(0, budgetBytes - availBytes)
  elseif availBytes then
    vmaUsageBytes = math_max(0, totalBytes - availBytes)
  end

  if not vmaUsageBytes then
    return nil
  end

  local hasExactBudget = (budgetBytes ~= nil)
  local vmaBudgetBytes = budgetBytes or totalBytes
  local usedMB = vmaUsageBytes / BYTES_PER_MB
  local vmaBudgetMB = vmaBudgetBytes / BYTES_PER_MB
  local totalMB = totalBytes / BYTES_PER_MB
  local vmaBudgetRatio = (vmaBudgetBytes > 0) and (vmaUsageBytes / vmaBudgetBytes) or 0
  local physicalFreeBytes = math_max(0, totalBytes - vmaUsageBytes)
  local physicalUsedRatio = (totalBytes > 0) and (vmaUsageBytes / totalBytes) or vmaBudgetRatio
  local budgetFreeGB = (availBytes or math_max(0, vmaBudgetBytes - vmaUsageBytes)) / BYTES_PER_GB

  local budgetShrinkMB = 0
  if hasExactBudget and vmaBudgetMB > 0 then
    if state.budgetPeakMB <= 0 or vmaBudgetMB > state.budgetPeakMB then
      state.budgetPeakMB = vmaBudgetMB
    else
      budgetShrinkMB = state.budgetPeakMB - vmaBudgetMB
    end
  end

  local isDedicated = (mem.isDedicatedMemory == true) or (mem.isDedicatedMemory == nil and dedicatedBytes ~= nil)
  if isDedicated then
    local mode = swapMode or "lazy"
    local shouldRefreshSwap = false
    if mode == "force" then
      shouldRefreshSwap = true
      state.wasInSwapZone = (vmaBudgetRatio >= config.swapPollMinVmaRatio)
      state.swapSlowPollTick = 0
    elseif mode == "lazy" then
      local inFastZone = (vmaBudgetRatio >= config.swapPollMinVmaRatio)
        or (budgetShrinkMB >= config.wddmBudgetShrinkMB)
        or state.layerConfirmed
      if inFastZone then
        state.swapSlowPollTick = 0
        if isProgramFocused() and not isLoadingInProgress() then
          local risingEdge = not state.wasInSwapZone
          state.wasInSwapZone = true
          state.swapPollTick = state.swapPollTick + 1
          if state.layerConfirmed or risingEdge or state.cachedSwap == nil or state.swapPollTick >= config.swapCheckEveryNTicks then
            shouldRefreshSwap = true
          end
        end
      elseif vmaBudgetRatio >= config.swapPollMinSlowVmaRatio then
        state.wasInSwapZone = false
        state.swapPollTick = 0
        if isProgramFocused() and not isLoadingInProgress() then
          state.swapSlowPollTick = state.swapSlowPollTick + 1
          if state.cachedSwap == nil or state.swapSlowPollTick >= config.swapSlowCheckEveryNTicks then
            shouldRefreshSwap = true
          end
        end
      else
        state.wasInSwapZone = false
        state.swapPollTick = 0
        state.swapSlowPollTick = 0
      end
    end
    if shouldRefreshSwap then
      local freshSwap = readNonLocalSwap(dedicatedBytes)
      if freshSwap then
        state.cachedSwap = freshSwap
        state.swapPollTick = 0
        state.swapSlowPollTick = 0
      end
    end
  end

  local swapInfo = isDedicated and state.cachedSwap or nil
  local swapUsedBytes = swapInfo and swapInfo.swapUsedBytes or nil
  local swapUsedMB = swapInfo and swapInfo.swapUsedMB or nil
  local swapBudgetBytes = swapInfo and swapInfo.swapBudgetBytes or nil
  local swapBudgetMB = swapInfo and swapInfo.swapBudgetMB or nil
  local hasSwapInfo = (swapUsedMB ~= nil)

  memOut.raw = mem
  memOut.isDedicated = isDedicated
  memOut.hasExactBudget = hasExactBudget
  memOut.usedBytes = vmaUsageBytes
  memOut.usedMB = usedMB
  memOut.budgetBytes = vmaBudgetBytes
  memOut.budgetMB = vmaBudgetMB
  memOut.budgetPeakMB = state.budgetPeakMB
  memOut.budgetShrinkMB = budgetShrinkMB
  memOut.vmaBudgetRatio = vmaBudgetRatio
  memOut.totalBytes = totalBytes
  memOut.totalMB = totalMB
  memOut.usedRatio = physicalUsedRatio
  memOut.availableBytes = physicalFreeBytes
  memOut.availableGB = physicalFreeBytes / BYTES_PER_GB
  memOut.budgetFreeGB = budgetFreeGB
  memOut.hasSwapInfo = hasSwapInfo
  memOut.swapUsedBytes = swapUsedBytes
  memOut.swapUsedMB = swapUsedMB
  memOut.swapBudgetBytes = swapBudgetBytes
  memOut.swapBudgetMB = swapBudgetMB
  return memOut
end

local function lowerVramFloorIfNeeded(usedMB)
  if type(usedMB) ~= "number" or usedMB <= 0 then return end
  if state.vramFloorMB <= 0 or usedMB < state.vramFloorMB then
    state.vramFloorMB = usedMB
  end
end

local function recalibrateVramFloorAfterFlush(usedMB)
  if type(usedMB) ~= "number" or usedMB <= 0 then return end
  state.vramFloorMB = usedMB
end

local function lowerSwapFloorIfNeeded(swapUsedMB)
  if type(swapUsedMB) ~= "number" or swapUsedMB <= 0 then return end
  if state.swapFloorMB <= 0 or swapUsedMB < state.swapFloorMB then
    state.swapFloorMB = swapUsedMB
  end
end

local function recalibrateSwapFloorAfterFlush(swapUsedMB)
  if type(swapUsedMB) ~= "number" or swapUsedMB <= 0 then return end
  state.swapFloorMB = swapUsedMB
end

local function recalibrateBudgetPeakAfterFlush(budgetMB)
  if type(budgetMB) ~= "number" or budgetMB <= 0 then return end
  state.budgetPeakMB = budgetMB
end

local function getEstimatedReclaimableMB(mem)
  if not mem or state.vramFloorMB <= 0 then return 0 end
  return math_max(0, mem.usedMB - state.vramFloorMB)
end

local function getEstimatedSwapReclaimableMB(mem)
  if not mem or not mem.hasSwapInfo or state.swapFloorMB <= 0 then return 0 end
  return math_max(0, mem.swapUsedMB - state.swapFloorMB)
end

local function formatMemSummary(mem)
  if not mem then return "unavailable" end
  local shrinkStr = (mem.hasExactBudget and mem.budgetShrinkMB and mem.budgetShrinkMB >= 32)
    and str_format(", WDDM -%.0f MB", mem.budgetShrinkMB)
    or ""
  local base = str_format(
    "VMA %.0f / %.0f MB (%.1f%% budget%s) | Physical VRAM %.0f / %.0f MB (%.1f%%, free %.2f GiB)",
    mem.usedMB, mem.budgetMB, mem.vmaBudgetRatio * 100, shrinkStr,
    mem.usedMB, mem.totalMB, mem.usedRatio * 100, mem.availableGB
  )
  local swapPart = ""
  if mem.hasSwapInfo then
    if mem.swapBudgetMB and mem.swapBudgetMB > 0 then
      swapPart = str_format(" | SWAP %.0f / %.0f MB", mem.swapUsedMB, mem.swapBudgetMB)
    else
      swapPart = str_format(" | SWAP %.0f MB", mem.swapUsedMB)
    end
  end
  local layerPart = ""
  if state.layerConfirmed then
    layerPart = str_format(
      " | vkLocal=%.0fMB cmdPools=%d descPools=%d allocs=%d",
      layerStats.vkLocal / BYTES_PER_MB,
      layerStats.liveCmdPools,
      layerStats.liveDescPools,
      layerStats.liveAllocs
    )
  end
  return base .. swapPart .. layerPart
end

local function resetUploadDeferState()
  state.uploadDeferTimer = 0
  state.wasUploadDefer = false
end

local function resetPendingFlushState()
  state.burstActive = false
  state.burstTapsDone = 0
  state.burstStepTimer = 0
  state.burstRetryUsed = false
  state.burstFlushMs = 0
  state.verifyPending = false
  state.verifyTimer = 0
  state.verifyFramesLeft = 0
  state.stoppedTime = 0
  state.stoppedSamples = 0
  state.softDeferTimer = 0
  state.softDeferActive = false
  state.cameraGraceTimer = 0
  resetUploadDeferState()
end

local function isSafeToFlush()
  if not state.isVulkan then return false end
  if isLoadingInProgress() then
    return false
  end
  if not isProgramFocused() then
    return false
  end
  local canvas = apiCache.cachedCanvas
  if not canvas or not canvas.repaintUIThrottled then
    canvas = scenetree and scenetree.findObject and scenetree.findObject("Canvas")
    if not canvas or not canvas.repaintUIThrottled then
      apiCache.cachedCanvas = nil
      return false
    end
    apiCache.cachedCanvas = canvas
  end
  return true, canvas
end

local function startFlushBurst(reason, mem, maxTaps)
  local safe = isSafeToFlush()
  if not safe then return false end

  local resolvedMaxTaps = maxTaps
  if resolvedMaxTaps == nil then
    if mem and ((mem.hasExactBudget and mem.vmaBudgetRatio >= config.activeVmaBudgetRatio)
      or (mem.isDedicated and mem.hasSwapInfo and mem.swapUsedMB >= config.activeSwapHardMB)) then
      resolvedMaxTaps = 1
    else
      resolvedMaxTaps = config.maxBurstTaps
    end
  end

  state.burstActive = true
  state.burstTapsDone = 0
  state.burstMaxTaps = resolvedMaxTaps
  state.burstStepTimer = 0
  state.burstRetryUsed = false
  state.burstFlushMs = 0
  state.verifyPending = false
  state.verifyTimer = 0
  state.verifyFramesLeft = 0
  state.softDeferTimer = 0
  state.softDeferActive = false
  resetUploadDeferState()
  state.burstPreUsedMB = mem and mem.usedMB or 0
  state.burstPreSwapMB = (mem and mem.hasSwapInfo and mem.swapUsedMB) or 0
  state.lastFlushReason = reason or "threshold"

  log("I", logTag, str_format(
    "Triggering Vulkan pool flush (%s): %s",
    state.lastFlushReason,
    formatMemSummary(mem)
  ))
  return true
end

local function deferForBusyTransfer(dtCheck, maxDeferSec)
  if not state.wasUploadDefer then
    state.wasUploadDefer = true
    state.uploadDeferCount = state.uploadDeferCount + 1
  end
  state.uploadDeferTimer = state.uploadDeferTimer + dtCheck
  return state.uploadDeferTimer < maxDeferSec
end

local function recordEffectiveFlush(curMem, tapCount)
  local vramDelta = curMem and (state.burstPreUsedMB - curMem.usedMB) or 0
  local swapDelta = (curMem and curMem.hasSwapInfo) and (state.burstPreSwapMB - curMem.swapUsedMB) or 0
  local vramGain = math_max(0, vramDelta)
  local swapGain = math_max(0, swapDelta)

  state.flushCount = state.flushCount + 1
  state.totalReclaimedMB = state.totalReclaimedMB + vramGain
  state.totalSwapReclaimedMB = state.totalSwapReclaimedMB + swapGain
  state.lastReclaimedMB = vramDelta
  state.lastSwapReclaimedMB = swapDelta
  state.lastFlushMs = state.burstFlushMs
  state.currentBackoff = config.backoffCooldownSec
  state.cooldownTimer = config.normalCooldownSec

  if curMem then
    recalibrateVramFloorAfterFlush(curMem.usedMB)
    if curMem.hasSwapInfo then
      recalibrateSwapFloorAfterFlush(curMem.swapUsedMB)
    end
    if curMem.hasExactBudget then
      recalibrateBudgetPeakAfterFlush(curMem.budgetMB)
    end
  end

  local msStr = state.burstFlushMs > 0 and str_format(" in %.0fms", state.burstFlushMs) or ""
  if curMem and curMem.hasSwapInfo then
    log("I", logTag, str_format(
      "Vulkan pool flush succeeded after %d tap(s)%s: reclaimed %.0f MB VRAM, %.0f MB SWAP (now %s)",
      tapCount, msStr, vramDelta, swapDelta, formatMemSummary(curMem)
    ))
  else
    log("I", logTag, str_format(
      "Vulkan pool flush succeeded after %d tap(s)%s: reclaimed %.0f MB VRAM (now %s)",
      tapCount, msStr, vramDelta, formatMemSummary(curMem)
    ))
  end
end

local function stepBurst(dtReal)
  if state.burstActive then
    state.burstStepTimer = state.burstStepTimer - dtReal
    if state.burstStepTimer > 0 then return true end

    local safe, canvas = isSafeToFlush()
    if not safe then
      state.burstActive = false
      state.cooldownTimer = config.normalCooldownSec
      return true
    end

    -- For multi-tap bursts (> 1), stop early if already reclaimed (when not deferred in quarantine)
    if state.burstTapsDone > 0 and state.burstMaxTaps > 1 then
      local curMem = readGpuMemory("none")
      if curMem then
        local vramDelta = state.burstPreUsedMB - curMem.usedMB
        if vramDelta >= config.minReclaimedMB then
          state.burstActive = false
          state.verifyPending = true
          state.verifyTimer = config.verifyDelaySec
          state.verifyFramesLeft = config.verifyMinFrames
          return true
        end
      end
    end

    if state.burstTapsDone >= state.burstMaxTaps then
      state.burstActive = false
      state.verifyPending = true
      state.verifyTimer = config.verifyDelaySec
      state.verifyFramesLeft = config.verifyMinFrames
      return true
    end

    local t0 = getSystemTimeMS()
    local ok, err = pcall(canvas.repaintUIThrottled, canvas)
    local t1 = getSystemTimeMS()
    local tapMs = nil
    if t0 and t1 and t1 >= t0 then
      state.hasTimingApi = true
      tapMs = t1 - t0
    end

    if not ok then
      log("W", logTag, "repaintUIThrottled call failed: " .. tostring(err))
      apiCache.cachedCanvas = nil
      state.burstActive = false
      state.cooldownTimer = config.backoffCooldownSec
      return true
    end

    -- Detect silent C++ 1/30s (33.3ms) UI throttle no-op on 1-tap flushes and retry once after 60ms
    if state.burstMaxTaps == 1 and tapMs ~= nil and tapMs < config.throttleDetectMs and not state.burstRetryUsed then
      state.burstRetryUsed = true
      state.burstStepTimer = config.throttleRetryDelaySec
      return true
    end

    if tapMs then
      state.burstFlushMs = state.burstFlushMs + tapMs
    end

    state.burstTapsDone = state.burstTapsDone + 1

    -- In multi-tap bursts (e.g. pause menu), if waitIdleAndFreeResources() genuinely ran (>= 20ms),
    -- stop immediately and enter deferred verification so WDDM/VMA counters settle without redundant taps
    if state.burstMaxTaps > 1 and tapMs ~= nil and tapMs >= config.minMenuFlushStopMs then
      state.burstActive = false
      state.verifyPending = true
      state.verifyTimer = config.verifyDelaySec
      state.verifyFramesLeft = config.verifyMinFrames
      return true
    end

    if state.burstTapsDone >= state.burstMaxTaps then
      -- Defer verification briefly so WDDM/VMA counters settle cleanly
      state.burstActive = false
      state.verifyPending = true
      state.verifyTimer = config.verifyDelaySec
      state.verifyFramesLeft = config.verifyMinFrames
    else
      state.burstStepTimer = config.burstStepSec
    end
    return true
  end

  if state.verifyPending then
    if not state.isVulkan or isLoadingInProgress() then
      state.verifyPending = false
      state.verifyFramesLeft = 0
      return false
    end

    state.verifyTimer = state.verifyTimer - dtReal
    if state.verifyFramesLeft > 0 then
      state.verifyFramesLeft = state.verifyFramesLeft - 1
    end
    if state.verifyTimer > 0 or state.verifyFramesLeft > 0 then
      return true
    end
    state.verifyPending = false

    local curMem = readGpuMemory("force")
    local vramDelta = curMem and (state.burstPreUsedMB - curMem.usedMB) or 0
    local swapDelta = (curMem and curMem.hasSwapInfo) and (state.burstPreSwapMB - curMem.swapUsedMB) or 0
    local effective = (vramDelta >= config.minReclaimedMB) or (swapDelta >= config.minSwapReclaimedMB)

    if effective then
      recordEffectiveFlush(curMem, state.burstTapsDone)
    else
      state.lastReclaimedMB = vramDelta
      state.lastSwapReclaimedMB = swapDelta
      state.lastFlushMs = state.burstFlushMs
      state.cooldownTimer = state.currentBackoff
      state.currentBackoff = math_min(config.maxBackoffSec, state.currentBackoff * 1.5)

      -- If waitIdleAndFreeResources genuinely ran, recalibrate VRAM/SWAP/WDDM baselines for current scene
      local waitIdleRan = (state.burstFlushMs >= config.minValidFlushMs)
        or (not state.hasTimingApi and (state.burstMaxTaps == 1 or state.burstTapsDone >= config.maxBurstTaps))
      if waitIdleRan and curMem then
        recalibrateVramFloorAfterFlush(curMem.usedMB)
        if curMem.hasSwapInfo then
          recalibrateSwapFloorAfterFlush(curMem.swapUsedMB)
        end
        if curMem.hasExactBudget then
          recalibrateBudgetPeakAfterFlush(curMem.budgetMB)
        end
      end

      log("I", logTag, str_format(
        "Vulkan pool flush reclaimed only %.0f MB VRAM / %.0f MB SWAP (now %s); backing off for %.0fs",
        vramDelta, swapDelta, formatMemSummary(curMem), state.cooldownTimer
      ))
    end
    return true
  end

  return false
end

local function tryEventCutFlush(reason)
  if not config.enabled or not config.autoFlush or not state.isVulkan then return false end
  if state.burstActive or state.verifyPending or state.cooldownTimer > 0 then
    return false
  end
  if isTransferUploadBusy() then
    return false
  end
  if not isSafeToFlush() then return false end

  local mem = readGpuMemory("none")
  if not mem then return false end
  local ratio = mem.hasExactBudget and mem.vmaBudgetRatio or mem.usedRatio
  local gainEst = getEstimatedReclaimableMB(mem)
  if ratio < config.eventCutVmaBudgetRatio then return false end
  if state.vramFloorMB > 0 and gainEst < config.eventCutMinGainMB and ratio < 0.78 then
    return false
  end

  -- Refresh SWAP right before starting so we know whether C++ guarantees a 1-tap flush
  local fullMem = readGpuMemory("force") or mem
  local fullRatio = fullMem.hasExactBudget and fullMem.vmaBudgetRatio or fullMem.usedRatio
  local hasOneTap = (fullMem.hasExactBudget and fullRatio >= config.activeVmaBudgetRatio)
    or (fullMem.isDedicated and fullMem.hasSwapInfo and fullMem.swapUsedMB >= config.activeSwapHardMB)
  if hasOneTap then
    return startFlushBurst(reason, fullMem, 1)
  end
  return false
end

local function onUpdate(dtReal, dtSim, dtRaw)
  if not config.enabled or not state.isVulkan then return end
  local dt = dtReal or dtRaw or 0.016
  if dt <= 0 or dt > 1.0 then dt = 0.016 end

  if state.cameraGraceTimer > 0 then
    state.cameraGraceTimer = math_max(0, state.cameraGraceTimer - dt)
  end
  if state.spawnGraceTimer > 0 then
    state.spawnGraceTimer = math_max(0, state.spawnGraceTimer - dt)
  end

  if (state.burstActive or state.verifyPending) and stepBurst(dt) then return end

  if state.cooldownTimer > 0 then
    state.cooldownTimer = math_max(0, state.cooldownTimer - dt)
    return
  end

  -- Poll focus/menu transitions at 4 Hz so entering pause/radial/menu or regaining focus is caught fast
  state.uiPollTimer = state.uiPollTimer + dt
  if state.uiPollTimer >= config.uiPollIntervalSec then
    state.uiPollTimer = 0
    local focusedNow = isProgramFocused()
    local inMenuNow = isInInvisibleMenuWindow()
    local enteredMenu = (not state.wasInMenu and inMenuNow)
    local regainedFocusInMenu = (not state.wasFocused and focusedNow and inMenuNow)
    state.wasFocused = focusedNow
    state.wasInMenu = inMenuNow
    if enteredMenu or regainedFocusInMenu then
      state.checkTimer = config.checkIntervalSec
    end
  end

  state.checkTimer = state.checkTimer + dt
  if state.checkTimer < config.checkIntervalSec then return end
  local elapsedSinceCheck = state.checkTimer
  state.checkTimer = 0

  if not config.autoFlush then return end

  local mem = readGpuMemory(state.loggedFirstSample and "lazy" or "force")
  if not mem then return end

  if not state.loggedFirstSample then
    state.loggedFirstSample = true
    if mem.vmaBudgetRatio < 0.70 then
      lowerVramFloorIfNeeded(mem.usedMB)
    end
    if mem.hasSwapInfo and mem.vmaBudgetRatio >= config.swapPollMinSlowVmaRatio and mem.vmaBudgetRatio < 0.70 then
      lowerSwapFloorIfNeeded(mem.swapUsedMB)
    end
    local swapStr = mem.hasSwapInfo
      and str_format(", SWAP=%.0f/%.0f MB, nonLocalUsage=%s, nonLocalBudget=%s",
        mem.swapUsedMB, mem.swapBudgetMB or 0,
        tostring(mem.swapUsedBytes), tostring(mem.swapBudgetBytes))
      or ""
    log("I", logTag, str_format(
      "First GPU memory sample: VMA=%.0f/%.0f MB (%.1f%% budget), Physical=%.0f/%.0f MB (%.1f%%, free %.2f GiB)%s, dedicated=%s, budget=%s, usage=%s, available=%s",
      mem.usedMB, mem.budgetMB, mem.vmaBudgetRatio * 100,
      mem.usedMB, mem.totalMB, mem.usedRatio * 100, mem.availableGB,
      swapStr,
      tostring(mem.raw.dedicatedBytes), tostring(mem.raw.budgetBytes),
      tostring(mem.raw.usageBytes), tostring(mem.raw.availableBytes)
    ))
  else
    lowerVramFloorIfNeeded(mem.usedMB)
    if mem.hasSwapInfo and mem.vmaBudgetRatio >= config.swapPollMinSlowVmaRatio then
      lowerSwapFloorIfNeeded(mem.swapUsedMB)
    end
  end

  -- Avoid evaluating triggers or calling readGpuMemory("force") while Alt-Tabbed or loading
  if not isSafeToFlush() then
    return
  end

  local uploadBusy = isTransferUploadBusy()
  local inMenuNow, menuTag, allowsMultiTap = isInInvisibleMenuWindow()
  local ratio = mem.hasExactBudget and mem.vmaBudgetRatio or mem.usedRatio
  local gainEst = getEstimatedReclaimableMB(mem)
  local swapGainEst = getEstimatedSwapReclaimableMB(mem)
  local inBudgetShrinkZone = mem.hasExactBudget and (mem.budgetShrinkMB >= config.wddmBudgetShrinkMB)

  -- Tier 1: Invisible UI / Menu / Pause window (clean completely out of sight when transfer queue is idle)
  if inMenuNow then
    state.stoppedTime = 0
    state.stoppedSamples = 0
    if uploadBusy then
      return
    end
    local hasSwapMenuExcess = mem.isDedicated and mem.hasSwapInfo
      and mem.swapUsedMB >= config.activeSwapHardMB
      and (swapGainEst >= config.menuMinSwapGainMB or mem.swapUsedMB >= config.activeSwapEscalationMB)
    local isPostReplace = state.pendingPostSpawnClean and (ratio >= config.postReplaceMinVmaRatio)
    local standardMenuReady = false
    if state.vramFloorMB > 0 then
      standardMenuReady = (ratio >= config.menuVmaBudgetRatio and gainEst >= config.menuMinGainMB)
        or (ratio >= config.activeVmaBudgetRatio)
        or (ratio >= config.swapExcessMinVmaRatio and hasSwapMenuExcess)
    else
      standardMenuReady = (ratio >= config.menuFallbackVmaRatio)
        or (ratio >= config.swapExcessMinVmaRatio and hasSwapMenuExcess)
    end
    if standardMenuReady or isPostReplace then
      state.pendingPostSpawnClean = false
      local fullMem = readGpuMemory("force") or mem
      local fullRatio = fullMem.hasExactBudget and fullMem.vmaBudgetRatio or fullMem.usedRatio
      local fullGain = getEstimatedReclaimableMB(fullMem)
      local fullSwapGain = getEstimatedSwapReclaimableMB(fullMem)
      local shouldFlushMenu = standardMenuReady
        or (state.vramFloorMB <= 0)
        or (fullGain >= config.postReplaceMinGainMB)
        or (fullSwapGain >= config.postReplaceMinGainMB)
        or (fullRatio >= config.activeSwapAssistedSoftRatio)
      if shouldFlushMenu then
        local hasOneTap = (fullMem.hasExactBudget and fullRatio >= config.activeVmaBudgetRatio)
          or (fullMem.isDedicated and fullMem.hasSwapInfo and fullMem.swapUsedMB >= config.activeSwapHardMB)
        local reason = (not standardMenuReady and isPostReplace)
          and "vehicle_replace_opportunistic"
          or ((menuTag or "menu") .. "_opportunistic")
        if hasOneTap then
          startFlushBurst(reason, fullMem, 1)
        elseif allowsMultiTap then
          startFlushBurst(reason, fullMem, config.maxBurstTaps)
        end
      end
    end
    return
  end

  -- Tier 2: Deferred post-replace / post-spawn 1-tap cleanup once spawn/camera/texture uploads settle
  if state.pendingPostSpawnClean and not uploadBusy then
    state.pendingPostSpawnClean = false
    if ratio >= config.postReplaceMinVmaRatio then
      local fullMem = readGpuMemory("force") or mem
      local fullRatio = fullMem.hasExactBudget and fullMem.vmaBudgetRatio or fullMem.usedRatio
      local fullGain = getEstimatedReclaimableMB(fullMem)
      local fullSwapGain = getEstimatedSwapReclaimableMB(fullMem)
      local worthClean = (state.vramFloorMB <= 0)
        or (fullGain >= config.postReplaceMinGainMB)
        or (fullSwapGain >= config.postReplaceMinGainMB)
        or (fullRatio >= config.activeSwapAssistedSoftRatio)
      local hasOneTap = (fullMem.hasExactBudget and fullRatio >= config.activeVmaBudgetRatio)
        or (fullMem.isDedicated and fullMem.hasSwapInfo and fullMem.swapUsedMB >= config.activeSwapHardMB)
      if worthClean and hasOneTap then
        startFlushBurst("vehicle_replace_opportunistic", fullMem, 1)
        return
      end
    end
  end

  -- Query player vehicle speed whenever VRAM, WDDM shrink, or SWAP puts us in a flush-eligible zone
  local speedMS = nil
  local needSpeed = (ratio >= config.stoppedVmaBudgetRatio)
    or inBudgetShrinkZone
    or (mem.isDedicated and mem.hasSwapInfo and ratio >= config.swapExcessMinVmaRatio
      and (swapGainEst >= config.swapExcessMinGainMB or mem.swapUsedMB >= config.activeSwapEscalationMB))
  if needSpeed then
    speedMS = getPlayerSpeedMS()
    if speedMS ~= nil and speedMS <= config.stoppedSpeedMaxMS then
      state.stoppedSamples = state.stoppedSamples + 1
      state.stoppedTime = state.stoppedTime + elapsedSinceCheck
    else
      state.stoppedSamples = 0
      state.stoppedTime = 0
    end
  else
    state.stoppedSamples = 0
    state.stoppedTime = 0
  end

  -- Tier 3: Stationary / Stopped window (bus stop, red light, parked) -> 1-tap & transfer-quiet only!
  local stoppedReadyRatio = inBudgetShrinkZone
    and math_min(config.stoppedVmaBudgetRatio, config.wddmShrinkSoftRatio)
    or config.stoppedVmaBudgetRatio
  local hasSwapStoppedExcess = mem.isDedicated and mem.hasSwapInfo
    and mem.swapUsedMB >= config.activeSwapHardMB
    and (swapGainEst >= config.swapExcessMinGainMB or mem.swapUsedMB >= config.activeSwapEscalationMB)
  if not uploadBusy
    and state.stoppedSamples >= config.stoppedMinSamples
    and state.stoppedTime >= config.stoppedMinHoldSec
    and ((ratio >= stoppedReadyRatio and (state.vramFloorMB <= 0 or gainEst >= config.stoppedMinGainMB or ratio >= config.activeSwapAssistedSoftRatio))
      or (ratio >= config.swapExcessMinVmaRatio and hasSwapStoppedExcess)) then
    local checkMem = mem
    if checkMem.isDedicated and (not checkMem.hasSwapInfo or checkMem.swapUsedMB < config.activeSwapHardMB) and state.swapPollTick >= 2 then
      checkMem = readGpuMemory("force") or mem
    end
    local checkRatio = checkMem.hasExactBudget and checkMem.vmaBudgetRatio or checkMem.usedRatio
    local hasOneTap = (checkMem.hasExactBudget and checkRatio >= config.activeVmaBudgetRatio)
      or (checkMem.isDedicated and checkMem.hasSwapInfo and checkMem.swapUsedMB >= config.activeSwapHardMB)
    if hasOneTap then
      startFlushBurst("stopped_opportunistic", checkMem, 1)
      return
    end
  end

  local isEmergency = (mem.hasExactBudget and mem.vmaBudgetRatio >= config.activeEmergencyVmaRatio)
    or (mem.availableGB <= config.activeEmergencyFreeGB)
    or (mem.isDedicated and mem.hasSwapInfo and mem.swapUsedMB >= config.activeSwapEscalationMB)
  if isEmergency then
    startFlushBurst("vram_pressure", mem, 1)
    return
  end

  -- Tier 4A: Guaranteed 1-tap VMA >= 85.2% with Safe-Window Deferral (85.2% -> 89.5%)
  -- Works cleanly even when the C++ layer holds SWAP well below 1032 MB
  if mem.hasExactBudget and mem.vmaBudgetRatio >= config.activeVmaBudgetRatio then
    local hasHardSWAP = mem.isDedicated and mem.hasSwapInfo and (mem.swapUsedMB >= config.activeSwapSafeHardMB)
    local isHardVma = (mem.vmaBudgetRatio >= config.activeHardVmaBudgetRatio)
      or (mem.availableGB <= config.activeMinPhysicalFreeGB)
      or hasHardSWAP

    if isHardVma then
      if uploadBusy and deferForBusyTransfer(elapsedSinceCheck, config.activeHardUploadDeferSec) then
        return
      end
      startFlushBurst("vram_pressure", mem, 1)
      return
    end

    -- 85.2% -> 89.5% safe deferral zone: wait for quiet transferQueue + slowdown up to 12s
    state.softDeferActive = true
    state.softDeferTimer = state.softDeferTimer + elapsedSinceCheck
    if not uploadBusy then
      resetUploadDeferState()
      local isSlow = (speedMS ~= nil and speedMS <= config.activeSlowSpeedMaxMS)
      if isSlow then
        startFlushBurst("slowdown_opportunistic", mem, 1)
        return
      elseif state.softDeferTimer >= config.activeSafeDeferMaxSec then
        startFlushBurst("vram_pressure", mem, 1)
      end
      return
    end

    if deferForBusyTransfer(elapsedSinceCheck, config.maxUploadDeferSec) then
      return
    end
    if state.softDeferTimer >= config.activeSafeDeferMaxSec then
      startFlushBurst("vram_pressure", mem, 1)
    end
    return
  end

  -- Tier 4B-1 & 4B-2: Swap-Excess (< 78% VMA), WDDM-Shrink & Standard Swap-Assisted Zone (>= 1 GiB SWAP @ 0x140F0EEA3)
  if mem.isDedicated and mem.hasExactBudget and mem.hasSwapInfo
    and mem.swapUsedMB >= config.activeSwapHardMB then

    local softVmaRatio = inBudgetShrinkZone and config.wddmShrinkSoftRatio or config.activeSwapAssistedSoftRatio
    local hardVmaRatio = inBudgetShrinkZone and config.wddmShrinkHardRatio or config.activeSwapAssistedHardRatio
    local hasSwapExcess = (mem.vmaBudgetRatio >= config.swapExcessMinVmaRatio)
      and (swapGainEst >= config.swapExcessMinGainMB or mem.swapUsedMB >= config.activeSwapEscalationMB)
    local inSwapVmaZone = (mem.vmaBudgetRatio >= softVmaRatio)

    if inSwapVmaZone or hasSwapExcess then
      local hardSwapExcess = (mem.vmaBudgetRatio >= config.swapExcessMinVmaRatio)
        and (mem.swapUsedMB >= config.activeSwapEscalationMB or swapGainEst >= config.swapExcessImmediateGainMB)
      local pressureReason = (not inSwapVmaZone and "swap_excess_pressure")
        or (inBudgetShrinkZone and "wddm_budget_pressure")
        or "swap_assisted_vram_pressure"

      if mem.vmaBudgetRatio >= hardVmaRatio or hardSwapExcess then
        if uploadBusy and deferForBusyTransfer(elapsedSinceCheck, config.maxUploadDeferSec) then
          return
        end
        startFlushBurst(pressureReason, mem, 1)
        return
      end

      -- Soft deferral zone: wait up to 20s for a slowdown while transferQueue is quiet
      state.softDeferActive = true
      state.softDeferTimer = state.softDeferTimer + elapsedSinceCheck
      if not uploadBusy then
        resetUploadDeferState()
        local isSlow = (speedMS ~= nil and speedMS <= config.activeSlowSpeedMaxMS)
        if isSlow then
          startFlushBurst("slowdown_opportunistic", mem, 1)
          return
        elseif state.softDeferTimer >= config.activeSoftDeferMaxSec then
          startFlushBurst(pressureReason, mem, 1)
        end
        return
      end

      if deferForBusyTransfer(elapsedSinceCheck, config.maxUploadDeferSec) then
        return
      end
      if state.softDeferTimer >= config.activeSoftDeferMaxSec then
        startFlushBurst(pressureReason, mem, 1)
      end
      return
    end
  end

  -- Tier 4C: Fallback when budgetBytes is unavailable
  if not mem.hasExactBudget
    and (mem.usedRatio >= config.activeFallbackUsedRatio or mem.availableGB <= config.activeMinPhysicalFreeGB) then
    if uploadBusy and deferForBusyTransfer(elapsedSinceCheck, config.maxUploadDeferSec) then
      return
    end
    startFlushBurst("vram_pressure", mem)
    return
  end

  -- Reset soft & upload deferral state whenever all triggers are below threshold
  state.softDeferTimer = 0
  state.softDeferActive = false
  resetUploadDeferState()
end

local function onCameraModeChanged(camName)
  if not config.enabled or not state.isVulkan then return end
  state.cameraGraceTimer = math_max(state.cameraGraceTimer, config.cameraGraceSec)
end

local function onVehicleSpawned(vid)
  if not config.enabled or not state.isVulkan then return end
  state.spawnGraceTimer = math_max(state.spawnGraceTimer, config.spawnGraceSec)
end

local function onVehicleReplaced(vehicleID)
  if not config.enabled or not state.isVulkan then return end
  state.spawnGraceTimer = math_max(state.spawnGraceTimer, config.spawnGraceSec)
  local playerVid = getPlayerVehicleIdSafe()
  if not playerVid or vehicleID == playerVid then
    state.pendingPostSpawnClean = true
  end
end

local function onVehicleResetted(vehicleID)
  local playerVid = getPlayerVehicleIdSafe()
  if playerVid and vehicleID == playerVid then
    tryEventCutFlush("vehicle_reset_opportunistic")
  end
end

local function onVehicleSwitched(oid, nid, player)
  if player == 0 and nid and nid ~= oid then
    tryEventCutFlush("vehicle_switch_opportunistic")
  end
end

local function resetSessionState(graceSec)
  state.isVulkan = isVulkanBackend()
  invalidateRuntimeCaches()
  resetPendingFlushState()
  state.currentBackoff = config.backoffCooldownSec
  state.cachedSwap = nil
  state.wasInSwapZone = false
  state.swapSlowPollTick = 0
  state.layerStaleTicks = 0
  state.vramFloorMB = 0
  state.swapFloorMB = 0
  state.budgetPeakMB = 0
  state.pendingPostSpawnClean = false
  state.cooldownTimer = graceSec
end

local function onSettingsChanged()
  resetSessionState(config.settingsGraceSec)
  applyTransientBudget()
end

local function onClientStartMission()
  resetSessionState(config.missionGraceSec)
  state.loggedFirstSample = false
  state.spawnGraceTimer = 0
  state.cameraGraceTimer = 0
  state.uiPollTimer = 0
  state.uploadDeferCount = 0
  state.layerSeq = 0
  state.layerConfirmed = false
  state.loggedLayerDetected = false
  applyTransientBudget()
end

local function onClientEndMission(levelPath)
  resetSessionState(config.settingsGraceSec)
  state.loggedFirstSample = false
  state.spawnGraceTimer = 0
  state.cameraGraceTimer = 0
  state.uiPollTimer = 0
end

local function onExtensionLoaded()
  if setExtensionUnloadMode then
    pcall(setExtensionUnloadMode, M, "manual")
  end
  resolveApiCache(true)
  state.isVulkan = isVulkanBackend()
  applyTransientBudget()
  log("I", logTag, str_format(
    "Loaded v%s (backend=%s, transientPoolBudgetMB=%d, autoFlush=%s, menuVma=%.0f%%(minGain=%dMB), stoppedVma=%.0f%%, safeDeferVma=%.1f%%-%.1f%%(max=%.0fs), texStreamGuard=true, camGrace=%.1fs, spawnGrace=%.1fs, swapHard=%.0fMB, cooldown=%.0fs)",
    config.version,
    state.isVulkan and "Vulkan" or "non-Vulkan",
    config.transientPoolBudgetMB,
    tostring(config.autoFlush),
    config.menuVmaBudgetRatio * 100,
    config.menuMinGainMB,
    config.stoppedVmaBudgetRatio * 100,
    config.activeVmaBudgetRatio * 100,
    config.activeHardVmaBudgetRatio * 100,
    config.activeSafeDeferMaxSec,
    config.cameraGraceSec,
    config.spawnGraceSec,
    config.activeSwapHardMB,
    config.normalCooldownSec
  ))
end

local function status()
  local mem = readGpuMemory("force")
  local varGet = apiCache.fnVarGet
  local curBudget = varGet and varGet("$gfx::transientPoolBudgetMB")
  local inMenuNow, menuTag, allowsMultiTap = isInInvisibleMenuWindow()
  local menuStr = inMenuNow and str_format("%s(multi=%s)", tostring(menuTag), tostring(allowsMultiTap)) or "false"

  local layerStr = "layer=inactive"
  if state.layerConfirmed then
    layerStr = str_format(
      "layer=active(res=%.0fMB,vkLocal=%.0fMB,vkRebar=%.0fMB,vkSwap=%.0fMB,cmdPools=%d,descPools=%d,allocs=%d,boosts=%d)",
      layerStats.dxgiLocalRes / BYTES_PER_MB,
      layerStats.vkLocal / BYTES_PER_MB,
      layerStats.vkRebar / BYTES_PER_MB,
      layerStats.vkNonLocal / BYTES_PER_MB,
      layerStats.liveCmdPools,
      layerStats.liveDescPools,
      layerStats.liveAllocs,
      layerStats.prioBoosts
    )
  end

  local texStr = ""
  local fnTex = apiCache.fnGetTexStreamStats
  if fnTex then
    local ok, ts = pcall(fnTex)
    if ok and type(ts) == "table" and ts.available then
      texStr = str_format(
        " | texStream(ratio=%.1f%%, pending=%s, inPaused=%s, outReq=%s)",
        (tonumber(ts.budgetUsageRatio) or 0) * 100,
        tostring(ts.pendingRequests),
        tostring(ts.streamInPaused),
        tostring(ts.streamOutRequested)
      )
    end
  end

  local info = str_format(
    "[vulkanVramFix v%s] vulkan=%s autoFlush=%s %s transientBudget=%sMB flushes=%d reclaimedVRAM=%.0fMB reclaimedSWAP=%.0fMB last=%.0f/%.0fMB(%.0fms,%s) vramFloor=%.0fMB swapFloor=%.0fMB budgetPeak=%.0fMB inMenu=%s stoppedSamples=%d softDefer=%s(%.1fs) uploadDefer=%d(%.1fs) camGrace=%.1fs spawnGrace=%.1fs | %s%s",
    config.version,
    tostring(state.isVulkan),
    tostring(config.autoFlush),
    layerStr,
    tostring(curBudget),
    state.flushCount,
    state.totalReclaimedMB,
    state.totalSwapReclaimedMB,
    state.lastReclaimedMB,
    state.lastSwapReclaimedMB,
    state.lastFlushMs,
    state.lastFlushReason,
    state.vramFloorMB,
    state.swapFloorMB,
    state.budgetPeakMB,
    menuStr,
    state.stoppedSamples,
    tostring(state.softDeferActive),
    state.softDeferTimer,
    state.uploadDeferCount,
    state.uploadDeferTimer,
    state.cameraGraceTimer,
    state.spawnGraceTimer,
    formatMemSummary(mem),
    texStr
  )
  log("I", logTag, info)
  print(info)
  return info
end

local function flushNow()
  state.isVulkan = isVulkanBackend()
  if not state.isVulkan then
    print("[vulkanVramFix] Not running on Vulkan backend.")
    return false
  end
  state.cooldownTimer = 0
  return startFlushBurst("manual_console", readGpuMemory("force"))
end

local function setBudgetMB(mb)
  local n = tonumber(mb)
  if not n or n < 128 or n > 2048 then
    print("[vulkanVramFix] Budget must be between 128 and 2048 MB.")
    return false
  end
  config.transientPoolBudgetMB = math_floor(n)
  applyTransientBudget()
  return true
end

local function setAutoFlush(enabled)
  config.autoFlush = not not enabled
  log("I", logTag, "autoFlush set to " .. tostring(config.autoFlush))
  return config.autoFlush
end

M.onExtensionLoaded = onExtensionLoaded
M.onSettingsChanged = onSettingsChanged
M.onClientStartMission = onClientStartMission
M.onClientEndMission = onClientEndMission
M.onCameraModeChanged = onCameraModeChanged
M.onVehicleSpawned = onVehicleSpawned
M.onVehicleReplaced = onVehicleReplaced
M.onVehicleResetted = onVehicleResetted
M.onVehicleSwitched = onVehicleSwitched
M.onUpdate = onUpdate
M.status = status
M.flushNow = flushNow
M.setBudgetMB = setBudgetMB
M.setAutoFlush = setAutoFlush

return M
