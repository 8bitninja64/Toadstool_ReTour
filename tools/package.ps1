# Assembles a distributable folder (dist/ToadstoolReTour) WITHOUT any game code: the runtime and its
# libraries plus the files the first start needs to compile the game module from the player's own
# disc (recompiler, configuration, module headers). Build the runtime first (tools/build.ps1).
#   powershell -ExecutionPolicy Bypass -File tools/package.ps1 [-Out dist/ToadstoolReTour] [-Zip]
#   (-Zip also writes <Out>-windows-x64.zip, the release archive: ~17 MB)
# -NoBundle: leave out the first start's own Python and compiler (tools/bundle_windows_tools.py, ~90 MB);
# the package then needs Python 3 and Visual Studio's clang on the player's PC.
param([string]$Out = "dist/ToadstoolReTour", [switch]$Zip, [switch]$NoBundle)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root
$bin = "build/windows-clang"
if (-not (Test-Path "$bin/ToadstoolReTour.exe")) { throw "build ToadstoolReTour.exe first (tools/build.ps1 -Target mgtt)" }
if (Test-Path $Out) { Remove-Item -Recurse -Force $Out }

function Put($src, $dst) {
  $d = Join-Path $Out $dst
  New-Item -ItemType Directory -Force (Split-Path -Parent $d) | Out-Null
  Copy-Item $src $d
}

Put "$bin/ToadstoolReTour.exe" "ToadstoolReTour.exe"
Put "assets/initial_pipeline_cache.db" "initial_pipeline_cache.db"  # shaders built before play
Get-ChildItem "$bin/*.dll" | Where-Object { $_.Name -notlike "mgtt_game*.dll" } | ForEach-Object { Put $_.FullName $_.Name }
foreach ($f in "tools/make_module.ps1", "tools/vsenv.ps1", "tools/compile_module.py", "tools/gcdisc.py",
               "tools/recomp/analyze.py", "tools/recomp/dol.py", "tools/recomp/ppc.py", "tools/recomp/recomp.py",
               "tools/recomp/mgmodule.py", "config/overlays.txt", "config/code_ranges.txt",
               "config/hooks.txt", "config/sdk_symbols.txt", "config/symbols.txt",
               "config/eu/overlays.txt", "config/eu/code_ranges.txt", "config/eu/hooks.txt",
               "config/eu/sdk_symbols.txt", "config/eu/symbols.txt",
               "src/runtime/ctx.h", "src/runtime/func_table.h", "src/runtime/module_abi.h", "src/runtime/module_rt.cpp",
               "README.md", "recomplauncher.json") {
  Put $f $f
}
# Third-party notices for the libraries in the runtime.
Put "extern/aurora/LICENSE" "licenses/aurora.txt"
$deps = "$bin/_deps"
foreach ($pair in @(("imgui-src/LICENSE.txt", "imgui.txt"), ("fmt-src/LICENSE", "fmt.txt"), ("xxhash-src/LICENSE", "xxhash.txt"),
                    ("zlib-src/LICENSE.md", "zlib.txt"), ("png-src/LICENSE", "libpng.txt"), ("zstd-src/LICENSE", "zstd.txt"),
                    ("abseil-cpp-src/LICENSE", "abseil.txt"), ("freetype-src/LICENSE.TXT", "freetype.txt"))) {
  if (Test-Path "$deps/$($pair[0])") { Put "$deps/$($pair[0])" "licenses/$($pair[1])" }
}
if (Test-Path "$deps/sdl3_prebuilt-src/licenses") {
  Get-ChildItem "$deps/sdl3_prebuilt-src/licenses" -File | ForEach-Object { Put $_.FullName "licenses/sdl3-$($_.Name)" }
}
# The first start's own tools: an embeddable Python and the Zig compiler, pinned by SHA-256 (downloaded
# once into build/standalone-tools). With them the player needs no Python or Visual Studio.
if (-not $NoBundle) {
  $launcher = Get-Command py.exe -ErrorAction SilentlyContinue
  $pyCmd = if ($launcher) { @($launcher.Source, "-3", "-I") } else { @((Get-Command python.exe -ErrorAction Stop).Source, "-I") }
  & $pyCmd[0] $pyCmd[1..9] tools/bundle_windows_tools.py "$Out/tools"
  if ($LASTEXITCODE) { throw "bundling the first start's tools failed" }
}
# Nothing translated from the game may be in the package.
$bad = Get-ChildItem -Recurse $Out | Where-Object { $_.Name -match '^(mgtt_game.*\.dll|recomp_\d+\.cpp|main\.dol)$' -or $_.Extension -in ".iso", ".rvz" }
if ($bad) { throw "game data in the package: $($bad.FullName -join ', ')" }
Write-Host "packaged $Out ($([math]::Round((Get-ChildItem -Recurse $Out | Measure-Object Length -Sum).Sum / 1MB)) MB)"
if ($Zip) {
  $zipPath = "$Out-windows-x64.zip"
  if (Test-Path $zipPath) { Remove-Item -Force $zipPath }
  Compress-Archive -Path $Out -DestinationPath $zipPath
  Write-Host "zipped $zipPath ($([math]::Round((Get-Item $zipPath).Length / 1MB, 1)) MB)"
}
