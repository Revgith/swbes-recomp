# Dev build, after play.ps1 (SWBES_GOD=1): repeatable aim test. Every trial puts you on the same spot and
# heading, one frozen enemy at $Dist m and $Deg degrees off the crosshair, everyone else 60 m behind,
# refills its health, fires for $Fire s and prints the game's own shot measurements.
#   powershell -Command "& scripts\lab.ps1 -Dist 2,5,12 -Deg 0,8,20 -Modes 2,1,0"
param([float[]]$Dist = @(3), [float[]]$Deg = @(10), [int[]]$Modes = @(2, 1), [float]$Fire = 1.5, [string]$Spot = "", [int]$Repeat = 1)
$run = "$(Split-Path $PSScriptRoot -Parent)\work\run"; $err = "$(Split-Path $PSScriptRoot -Parent)\work\err.txt"
function Con($c) { $k = @(Get-Content $err).Count; Set-Content "$run\console.cmd" $c -NoNewline; $t = 0
    while ((Test-Path "$run\console.cmd" -EA SilentlyContinue) -and $t -lt 100) { Start-Sleep -m 50; $t++ }; Start-Sleep -m 150
    @(Get-Content $err | Select-Object -Skip $k) }
$o = if ($Spot) { Con "lab at $Spot" } else { Con "lab here" }
$o | Where-Object { $_ -match '^lab' }
foreach ($m in $Modes) { foreach ($d in $Dist) { foreach ($g in $Deg) { for ($r = 0; $r -lt $Repeat; $r++) {
    Con "assist $m" | Out-Null
    for ($w = 0; $w -lt 15; $w++) { $p = Con "lab go $d $g" | Where-Object { $_ -match '^lab' }; if ($p -notmatch 'no enemy') { break }; Start-Sleep 2 }   # soldiers spawn a few s in
    Start-Sleep -m 1200   # heading settles (mouse turns over ~90 frames)
    if ($p -match 'no enemy|NOT MOVED') { "$p"; continue }
    Con "lab go $d $g" | Out-Null; Start-Sleep -m 300   # again: the turn may have nudged it
    Set-Content "$run\key.cmd" "1 1"; Start-Sleep -m ([int]($Fire * 1000)); Set-Content "$run\key.cmd" "1 0"; Start-Sleep -m 300
    $s = Con "lab stat" | Where-Object { $_ -match '^lab stat' }
    "dist {0,4} deg {1,4}  {2}" -f $d, $g, ($s -replace '^lab stat: ', '')
} } } }
Con "lab off" | Out-Null; Con "assist 1" | Out-Null
