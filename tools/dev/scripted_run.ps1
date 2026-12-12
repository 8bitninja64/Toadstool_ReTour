param([string]$Name, [string]$Keys, [string]$Shots, [int]$Wait = 90, [switch]$FreshCard, [string]$Env = "", [string]$CardFrom = "", [string]$Set = "", [string]$Textures = "", [string]$Disc = "Mario Golf - Toadstool Tour (USA).rvz")
# Isolated scripted test run. Game output stays local in build/runs/<Name> (git-ignored): its own working dir
# (MGTT_SHOT writes build/shots there) and its own APPDATA (a copy of your save, settings and shader caches,
# unless -FreshCard or -CardFrom <Card A folder>), so several runs can go side by side. Windowed 960x540.
#   powershell -ExecutionPolicy Bypass -File tools/dev/scripted_run.ps1 -Name t1 -Keys "900:START,1000:START,..." `
#     -Shots "2000-4000/200" [-Wait 90] [-Env "MGTT_POKE=8022A3CE=FFFF/16;MGTT_WATCHDOG=30"]
#     [-Set "lod_bias=-1,force_anisotropy=off"]   (settings for this run, appended to MGTT_SET; , separated)
#   python -I tools/dev/contact_sheet.py build/runs/t1   (sheet.png with frame numbers)
# Menus ignore input during their opening animations (wall-clock based); long putts need A every <= 40 frames.
# Prints module loads, errors and the screenshots taken.
$proj = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$root = Join-Path $proj "build\runs\$Name"
if (Test-Path -LiteralPath $root) { Remove-Item -LiteralPath $root -Recurse -Force }
$region = if ($Disc -like "*Europe*") { "EUR" } else { "USA" }  # the card folder Aurora picks by the disc
New-Item -ItemType Directory -Force "$root\build\shots", "$root\appdata\Toadstool ReTour\$region" | Out-Null
$card = if ($CardFrom) { $CardFrom } else { "$env:APPDATA\Toadstool ReTour\$region\Card A" }
if (-not $FreshCard -and (Test-Path -LiteralPath $card)) { Copy-Item -Recurse -LiteralPath $card "$root\appdata\Toadstool ReTour\$region\Card A" }
foreach ($f in 'settings.ini', 'dawn_cache.db', 'dawn_cache.db-wal', 'dawn_cache.db-shm', 'pipeline_cache.db', 'pipeline_cache.db-wal', 'pipeline_cache.db-shm', 'shader_cache.stamp') {
  $src = "$env:APPDATA\Toadstool ReTour\$f"
  if (Test-Path -LiteralPath $src) { Copy-Item -LiteralPath $src "$root\appdata\Toadstool ReTour\$f" }
}
# -Textures <folder>: a texture pack (Dolphin layout, e.g. %APPDATA%\Toadstool ReTour\Textures\GFTE01) for this run, copied as Textures\<its folder name>
if ($Textures) { Copy-Item -Recurse -LiteralPath $Textures "$root\appdata\Toadstool ReTour\Textures\$(Split-Path -Leaf $Textures)" }
$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = "$proj\build\windows-clang\ToadstoolReTour.exe"
$psi.Arguments = "--disc `"$proj\$Disc`""
$psi.WorkingDirectory = $root
$psi.UseShellExecute = $false; $psi.RedirectStandardError = $true; $psi.RedirectStandardOutput = $true
$psi.EnvironmentVariables["APPDATA"] = "$root\appdata"
$psi.EnvironmentVariables["MGTT_INPUT"] = $Keys
$psi.EnvironmentVariables["MGTT_SHOT"] = $Shots
$psi.EnvironmentVariables["MGTT_SET"] = "window_width=960;window_height=540;fullscreen=off;update_check=off;msaa=1" + $(if ($Set) { ";" + ($Set -replace ",", ";") } else { "" })
foreach ($kv in ($Env -split ";" | Where-Object { $_ })) { $k, $v = $kv -split "=", 2; $psi.EnvironmentVariables[$k] = $v }
# Keep the display on during the run: with the display asleep the presentation is throttled (~20 fps)
# and every timing is off. Per-process request, no setting changes.
Add-Type -Namespace MgttRun -Name Power -MemberDefinition '[DllImport("kernel32.dll")] public static extern uint SetThreadExecutionState(uint f);' -ErrorAction SilentlyContinue
[void][MgttRun.Power]::SetThreadExecutionState([uint32]2147483651)  # ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED
$p = [System.Diagnostics.Process]::Start($psi)
$e = $p.StandardError.ReadToEndAsync(); $o = $p.StandardOutput.ReadToEndAsync()
if (-not $p.WaitForExit($Wait * 1000)) { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue }
[void][MgttRun.Power]::SetThreadExecutionState([uint32]2147483648)
$log = $e.Result + $o.Result
[IO.File]::WriteAllText("$root\log.txt", $log)
$exited = if ($p.HasExited -and $p.ExitCode -ne -1) { "exit code $($p.ExitCode)" } else { "killed after $Wait s" }
"[$Name] $exited"
$log -split "`n" | Select-String -Pattern "code module|FATAL|panic|error\]|Error|presented" | ForEach-Object { "[$Name] " + $_.Line.Trim() } | Select-Object -Last 25
"[$Name] shots: " + ((Get-ChildItem "$root\build\shots\frame_*.png" | Where-Object { $_.Name -notlike "*alpha*" } | ForEach-Object { $_.BaseName -replace 'frame_','' } | Sort-Object { [int]($_ -replace '_.*','') }, { $_ }) -join ",")
