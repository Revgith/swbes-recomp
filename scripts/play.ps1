# Dev build: start a match on a chosen map, wait until the player is on foot (or flying),
# optionally make them the team's hero. Leaves the game running hidden and muted; prints its PID.
#   scripts\play.ps1 -Map bspn -Era 0 -Mode 0 -Team 1 -Hero
# Maps: yavn vjun ttne mstf kshk hoth endr deth dant crsc cato bspn (stderr lists them as "qm map").
# Era/Mode are the game's indices; left out, the first valid pair is used.
param([string]$Map = "bspn", [int]$Era = -1, [int]$Mode = -1, [int]$Team = 0, [int]$Cp = -1,
      [switch]$Hero, [string]$Board = "", [int]$Class = 0, [int]$Timeout = 60, [switch]$Show)   # -Class n: n-th class on the spawn list
# -Board tank|turret|1 (any flyer)|<hex vehicle id>: get in a second after spawning.
$r = Split-Path $PSScriptRoot -Parent; $run = "$r\work\run"
Get-Process swbes -EA SilentlyContinue | Stop-Process -Force
Remove-Item "$run\*.cmd","$run\status.txt" -EA SilentlyContinue
foreach ($v in 'SWBES_QM_TEAM','SWBES_QM_CP','SWBES_QM_NOSPAWN','SWBES_QM_CLASS','SWBES_QM_BOARD') { Remove-Item "env:$v" -EA SilentlyContinue }
$env:PSPRECOMP_MUTE = "1"; $env:SWBES_QUICKMATCH = "1"
$env:SWBES_QM_MAP = (@($Map, $Era, $Mode) -join ",")
if ($Team) { $env:SWBES_QM_TEAM = "1" }
if ($Cp -ge 0) { $env:SWBES_QM_CP = "$Cp" }
if ($Board) { $env:SWBES_QM_BOARD = $Board }
if ($Class) { $env:SWBES_QM_CLASS = "$Class" }
$exe = if ($env:SWBES_EXE) { $env:SWBES_EXE } else { "$r\build\swbes.exe" }
$ws = if ($Show) { "Normal" } else { "Hidden" }
$p = Start-Process -WindowStyle $ws $exe -ArgumentList "`"$run\swbes.elf`"" -WorkingDirectory $run `
     -RedirectStandardOutput "$r\work\out.txt" -RedirectStandardError "$r\work\err.txt" -PassThru
function Get-Mode { $s = Get-Content "$run\status.txt" -EA SilentlyContinue; ($s | Where-Object { $_ -like 'mode *' }) -replace '^mode ', '' }
$t = [Diagnostics.Stopwatch]::StartNew(); $m = ""
while ($t.Elapsed.TotalSeconds -lt $Timeout -and !$p.HasExited) {
    $m = Get-Mode; if ($m -eq 'foot' -or $m -eq 'fly') { break }; Start-Sleep -Milliseconds 250 }
if ($m -ne 'foot' -and $m -ne 'fly') { Write-Host "not spawned after $Timeout s (mode '$m'), pid $($p.Id)"; Select-String "$r\work\err.txt" -Pattern 'quickmatch' | ForEach-Object Line; exit 1 }
if ($Hero) {
    Set-Content "$run\console.cmd" "Cheat.MakeHero" -NoNewline
    $t.Restart(); while ((Test-Path "$run\console.cmd") -and $t.Elapsed.TotalSeconds -lt 10) { Start-Sleep -Milliseconds 100 }
    $t.Restart(); do { Start-Sleep -Milliseconds 250; $m = Get-Mode } while ($m -ne 'foot' -and $t.Elapsed.TotalSeconds -lt 20) }
Select-String "$r\work\err.txt" -Pattern '^quickmatch' | ForEach-Object Line
"mode $m, pid $($p.Id)"
