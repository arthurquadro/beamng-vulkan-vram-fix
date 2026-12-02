$ErrorActionPreference = "Stop"
$dir = Split-Path -Parent $MyInvocation.MyCommand.Path
Push-Location $dir
try {
  $outDll = Join-Path $dir "VkLayer_beamng_vram_opt.dll"
  & g++ -std=c++20 -O3 -march=x86-64 -mtune=generic -flto -fno-exceptions -fno-rtti -fno-threadsafe-statics -Wall -Wextra -shared -s -o $outDll "vk_layer_beamng_vram.cpp" "VkLayer_beamng_vram_opt.def" "-Wl,--kill-at" -lkernel32 -lole32
  if ($LASTEXITCODE -ne 0) {
    throw "g++ build failed with exit code $LASTEXITCODE"
  }
  Write-Host "Built: $outDll ($((Get-Item $outDll).Length) bytes)"
} finally {
  Pop-Location
}
