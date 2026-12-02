param(
  [string]$UserDir = (Join-Path $env:LOCALAPPDATA "BeamNG\BeamNG.drive\current")
)

$ErrorActionPreference = "Stop"
$regPath = "HKCU:\SOFTWARE\Khronos\Vulkan\ImplicitLayers"

if (Test-Path $regPath) {
  $item = Get-Item -Path $regPath -ErrorAction SilentlyContinue
  if ($item) {
    foreach ($propName in @($item.GetValueNames())) {
      if ($propName -like "*\VkLayer_beamng_vram_opt.json" -or $propName -eq "VkLayer_beamng_vram_opt.json") {
        Remove-ItemProperty -Path $regPath -Name $propName -ErrorAction SilentlyContinue
      }
    }
  }
}

foreach ($dirPath in @(
  (Join-Path $UserDir "vk_layer_beamng_vram_opt"),
  (Join-Path $UserDir "mods\unpacked\vulkan_bus_vram_fix\native"),
  (Join-Path $UserDir "mods\unpacked\beamng_vulkan_vram_fix\native")
)) {
  if (Test-Path -LiteralPath $dirPath) {
    Remove-Item -LiteralPath $dirPath -Recurse -Force
  }
}

Write-Host "Uninstalled VK_LAYER_BEAMNG_vram_opt cleanly."
