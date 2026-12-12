# Builds only the game module (mgtt_game.dll) from a disc image or main.dol: extract the
# executable, analyze, recompile, compile. This is the step the first start performs on the player's
# machine; the runtime (ToadstoolReTour.exe) is not rebuilt.
# A release carries its own tools (tools/bundle_windows_tools.py: tools/python and tools/zig.zip), so
# the player needs no Python, Visual Studio or Windows SDK; the compiler is unpacked into the work
# folder for the build and removed after. Without them (a development checkout) it uses Python 3 and
# clang-cl + ninja (Visual Studio's or LLVM's).
#   powershell -ExecutionPolicy Bypass -File tools/make_module.ps1 [-Disc <iso>] [-Dol <main.dol>] [-Out <dll>]
param(
  [string]$Disc = "Mario Golf: Toadstool Tour (USA).iso",
  [string]$Dol = "",
  [string]$Out = "build/windows-clang/mgtt_game.dll",
  [string]$Work = "build/module"
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location -LiteralPath $root  # -LiteralPath: install folders may contain [ ]
$standalone = Test-Path -LiteralPath "$PSScriptRoot\bundled-tools.txt"
$bundledZig = Join-Path $PSScriptRoot "zig.zip"
$bundledPython = Join-Path $PSScriptRoot "python\python.exe"
$useZig = Test-Path -LiteralPath $bundledZig
if ($standalone -and -not ($useZig -and (Test-Path -LiteralPath $bundledPython))) {
  Write-Error "Files of the game are missing (tools\zig.zip or tools\python). Unpack the full release ZIP again."
  exit 1
}
if (-not $useZig -and (-not (Get-Command clang-cl -ErrorAction SilentlyContinue) -or -not (Get-Command ninja -ErrorAction SilentlyContinue))) {
  . "$PSScriptRoot\vsenv.ps1"
}

# Python 3: the bundled one, else the py launcher or python on PATH (not the Microsoft Store stub).
$py = @()
if (Test-Path -LiteralPath $bundledPython) { $py = @($bundledPython) }
else {
  $cmd = Get-Command py.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
  if ($cmd) { $py = @($cmd.Source, "-3") }
  else {
    $cmd = Get-Command python.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($cmd) { $py = @($cmd.Source) }
  }
}
if ($py.Count) { & $py[0] $py[1..9] -c "import sys; sys.exit(sys.version_info < (3, 8))" 2>$null; if ($LASTEXITCODE) { $py = @() } }
if (-not $py.Count) { Write-Error "Python 3.8 or newer is required (python.org)."; exit 1 }
function Invoke-Python { & $py[0] $py[1..9] -I @args }

# The recompiler rewrites every chunk; chunks left by another version must not be compiled in.
if (Test-Path -LiteralPath "$Work/gen") { Remove-Item -LiteralPath "$Work/gen" -Recurse -Force }
New-Item -ItemType Directory -Force "$Work/gen" | Out-Null
if (-not $Dol) {
  Invoke-Python tools/gcdisc.py $Disc $Work --dol-only; if ($LASTEXITCODE) { exit 1 }
  $Dol = "$Work/main.dol"
}
# The disc's configuration: config (USA) or config/eu.
$cfg = Invoke-Python tools/recomp/dol.py $Dol; if ($LASTEXITCODE) { exit 1 }
Invoke-Python tools/recomp/analyze.py $Dol "$Work/functions.json"; if ($LASTEXITCODE) { exit 1 }
# Code modules (overlays): the first start copies them from the disc next to the DOL (files/A/T/J ...).
$ovl = @()
$files = Join-Path (Split-Path -Parent $Dol) "files"
if (-not (Test-Path -LiteralPath $files)) { $files = "orig/files" }  # development tree
if (Test-Path -LiteralPath $files) { $ovl = @("$cfg/overlays.txt", $files) }
Invoke-Python tools/recomp/recomp.py $Dol "$Work/functions.json" "$cfg/sdk_symbols.txt,$cfg/symbols.txt" "$cfg/hooks.txt" "$Work/gen" @ovl
if ($LASTEXITCODE) { exit 1 }

# A small ninja file: parallel and incremental (unchanged chunks are not recompiled). Ninja sees only
# paths relative to the work folder: it opens files with the ANSI code page, so an install folder such as
# "Toadstool ReTour [Test] <non-ASCII>" cannot appear in it. The module-side runtime sources are copied
# next to the generated code, and the DLL is linked there and then copied to its destination.
$workAbs = if ([IO.Path]::IsPathRooted($Work)) { $Work } else { [IO.Path]::Combine($root, $Work) }
$workAbs = [IO.Path]::GetFullPath($workAbs)
$rtDir = [IO.Path]::Combine($workAbs, 'rt')
[IO.Directory]::CreateDirectory($rtDir) | Out-Null
foreach ($f in 'ctx.h', 'func_table.h', 'module_abi.h', 'module_rt.cpp') {
  [IO.File]::Copy([IO.Path]::Combine($root, 'src', 'runtime', $f), [IO.Path]::Combine($rtDir, $f), $true)
}
if (-not [IO.Path]::IsPathRooted($Out)) { $Out = [IO.Path]::Combine($root, $Out) }
$outAbs = [IO.Path]::GetFullPath($Out)
if ($useZig) {
  # The bundled Zig (clang) for x86_64-windows-gnu: the module's interface is plain C (module_abi.h), so
  # the DLL loads into the clang-cl-built runtime. compile_module.py runs the jobs and prints the
  # progress ("# Compiling N files", "compiled <file>"); the objects and the unpacked compiler go after.
  $zigDir = [IO.Path]::Combine($workAbs, 'zig')
  if (Test-Path -LiteralPath $zigDir) { Remove-Item -LiteralPath $zigDir -Recurse -Force }
  Write-Host "# Preparing the included compiler"
  Invoke-Python -m zipfile -e $bundledZig $zigDir
  if ($LASTEXITCODE) { Write-Error "Could not unpack the included compiler (tools\zig.zip). Unpack the release ZIP again."; exit 1 }
  $zig = Get-ChildItem -LiteralPath $zigDir -Recurse -Filter zig.exe | Select-Object -First 1
  if (-not $zig) { Write-Error "The included compiler is incomplete. Unpack the release ZIP again."; exit 1 }
  $env:PATH = $zig.DirectoryName + ";" + $env:PATH
  $env:ZIG_GLOBAL_CACHE_DIR = [IO.Path]::Combine($workAbs, 'zig-cache')
  $env:ZIG_LOCAL_CACHE_DIR = $env:ZIG_GLOBAL_CACHE_DIR
  $env:CXX = "zig c++ -target x86_64-windows-gnu"
  $env:CXXFLAGS = "-std=c++20 -O2 -DNDEBUG -DWIN32 -D_WINDOWS -w"
  $env:RT = $rtDir; $env:GEN = [IO.Path]::Combine($workAbs, 'gen'); $env:OBJ = [IO.Path]::Combine($workAbs, 'obj')
  if (Test-Path -LiteralPath $env:OBJ) { Remove-Item -LiteralPath $env:OBJ -Recurse -Force }
  [IO.Directory]::CreateDirectory($env:OBJ) | Out-Null
  $srcs = @([IO.Directory]::GetFiles($env:GEN, '*.cpp')) + [IO.Path]::Combine($rtDir, 'module_rt.cpp')
  Invoke-Python tools/compile_module.py compile @srcs
  if ($LASTEXITCODE) { Write-Error "Compiling the game code failed."; exit 1 }
  Write-Host "# Linking"
  Set-Location -LiteralPath $workAbs
  $rsp = [IO.Path]::Combine($workAbs, 'link.rsp')
  [IO.File]::WriteAllLines($rsp, [string[]](Get-ChildItem -LiteralPath $env:OBJ -Filter *.o | ForEach-Object { '"' + ('obj/' + $_.Name) + '"' }))
  & zig c++ -target x86_64-windows-gnu -shared -s -o mgtt_game.dll "@link.rsp"
  if ($LASTEXITCODE) { Write-Error "Linking the game code failed."; exit 1 }
  [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($outAbs)) | Out-Null
  [IO.File]::Copy([IO.Path]::Combine($workAbs, 'mgtt_game.dll'), $outAbs, $true)
  Set-Location -LiteralPath $root
  # The generated source (~30 MB) is rewritten by every build: a player's install keeps only the DLL.
  foreach ($d in $zigDir, $env:ZIG_GLOBAL_CACHE_DIR, $env:OBJ, $env:GEN, $rtDir) {
    if (Test-Path -LiteralPath $d) { Remove-Item -LiteralPath $d -Recurse -Force -ErrorAction SilentlyContinue }
  }
  Remove-Item -LiteralPath $rsp, ([IO.Path]::Combine($workAbs, 'mgtt_game.dll')) -Force -ErrorAction SilentlyContinue
  Get-ChildItem -LiteralPath $workAbs -Filter *.lib | Remove-Item -Force -ErrorAction SilentlyContinue  # the linker's import library
  Write-Host "built $outAbs"
  exit 0
}
$lines = @(
  "cxxflags = /nologo /DWIN32 /D_WINDOWS /EHsc /O2 /Ob1 /DNDEBUG -std:c++20 -MD -Irt -Igen -Wno-unused-label -Wno-unused-variable -Wno-unreachable-code -Wno-parentheses-equality -Wno-tautological-compare",
  "rule cxx",
  "  command = clang-cl `$cxxflags /showIncludes -c `$in /Fo`$out",
  "  deps = msvc",
  "  description = CXX `$out",
  "rule dll",
  "  command = lld-link /nologo /DLL /OUT:`$out `$in",
  "  description = LINK `$out"
)
$objs = @()
$sources = @([IO.Directory]::GetFiles([IO.Path]::Combine($workAbs, 'gen'), '*.cpp') |
             ForEach-Object { 'gen/' + [IO.Path]::GetFileName($_) }) + 'rt/module_rt.cpp'
foreach ($src in $sources) {
  $obj = "obj/" + [IO.Path]::GetFileNameWithoutExtension($src) + ".obj"
  $lines += "build ${obj}: cxx $src"
  $objs += $obj
}
$lines += "build mgtt_game.dll: dll $($objs -join ' ')"
[IO.File]::WriteAllLines([IO.Path]::Combine($workAbs, 'build.ninja'), [string[]]$lines)
# Run in the work folder (set through the wide API), not ninja -C: a non-ASCII user name would not survive ANSI.
Set-Location -LiteralPath $workAbs
ninja
if ($LASTEXITCODE) { exit $LASTEXITCODE }
[IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($outAbs)) | Out-Null
[IO.File]::Copy([IO.Path]::Combine($workAbs, 'mgtt_game.dll'), $outAbs, $true)
Write-Host "built $outAbs"
exit 0
