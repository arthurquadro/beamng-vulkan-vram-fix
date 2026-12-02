param(
  [string]$UserDir = (Join-Path $env:LOCALAPPDATA "BeamNG\BeamNG.drive\current")
)

$ErrorActionPreference = "Stop"
$srcDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$dstDir = Join-Path $UserDir "vk_layer_beamng_vram_opt"
New-Item -ItemType Directory -Path $dstDir -Force | Out-Null

Copy-Item -LiteralPath (Join-Path $srcDir "VkLayer_beamng_vram_opt.dll") -Destination (Join-Path $dstDir "VkLayer_beamng_vram_opt.dll") -Force
Copy-Item -LiteralPath (Join-Path $srcDir "VkLayer_beamng_vram_opt.json") -Destination (Join-Path $dstDir "VkLayer_beamng_vram_opt.json") -Force

$regPath = "HKCU:\SOFTWARE\Khronos\Vulkan\ImplicitLayers"
if (-not (Test-Path $regPath)) {
  New-Item -Path $regPath -Force | Out-Null
} else {
  $item = Get-Item -Path $regPath -ErrorAction SilentlyContinue
  if ($item) {
    foreach ($propName in @($item.GetValueNames())) {
      if ($propName -like "*\VkLayer_beamng_vram_opt.json" -or $propName -eq "VkLayer_beamng_vram_opt.json") {
        Remove-ItemProperty -Path $regPath -Name $propName -ErrorAction SilentlyContinue
      }
    }
  }
}

foreach ($legacyNative in @(
  (Join-Path $UserDir "mods\unpacked\vulkan_bus_vram_fix\native"),
  (Join-Path $UserDir "mods\unpacked\beamng_vulkan_vram_fix\native")
)) {
  if (Test-Path -LiteralPath $legacyNative) {
    Remove-Item -LiteralPath $legacyNative -Recurse -Force -ErrorAction SilentlyContinue
  }
}

$jsonReg = Join-Path $dstDir "VkLayer_beamng_vram_opt.json"
New-ItemProperty -Path $regPath -Name $jsonReg -Value 0 -PropertyType DWord -Force | Out-Null
Write-Host "Installed Vulkan Layer manifest at: $jsonReg (HKCU ImplicitLayers=0)"
