# Dev build, after play.ps1: do bolts bend toward a target? Freezes the AI, stands $Dist away from an
# enemy, aims $Off degrees beside it, fires for $Fire seconds and prints its health before and after,
# alternating aim assist off/on.   scripts\play.ps1 -Map bspn; scripts\bolts.ps1 -Off 4
param([float]$Off = 4, [float]$Dist = 12, [float]$Fire = 2, [int]$Trials = 4, [int[]]$Modes = @(0, 1), [switch]$Free, [switch]$Live)
$run = "$(Split-Path $PSScriptRoot -Parent)\work\run"; $err = "$(Split-Path $PSScriptRoot -Parent)\work\err.txt"
function Con($c) { Set-Content "$run\console.cmd" $c -NoNewline; $t = 0; while ((Test-Path "$run\console.cmd" -EA SilentlyContinue) -and $t -lt 100) { Start-Sleep -m 50; $t++ }; Start-Sleep -m 200 }
function List { $k = @(Get-Content $err).Count; Con "soldiers"; @(Get-Content $err | Select-Object -Skip $k | Where-Object { $_ -match '^soldier ' -and $_ -notmatch 'inf' } | Sort-Object { [float](($_ -split ' d ')[1] -split ' ')[0] }) }
function Hp($id) { [float]((((List) | Where-Object { ($_ -split ' ')[1] -eq $id }) -split ' uhp ')[1]) }
function Lock { ([string]((Get-Content "$run\status.txt" -EA SilentlyContinue) -match '^lock ') -split ' ')[1] }
if (-not $Live) { Con "freeze 1" }; $l = List; $me = ($l | Where-Object { $_ -match '\*' }) -replace '.* team (\d).*', '$1'
$enemies = @($l | Where-Object { $_ -notmatch '\*' -and $_ -notmatch " team $me " -and $_ -notmatch 'uhp 0\.0' } | ForEach-Object { ($_ -split ' ')[1] })
if (!$enemies.Count) { "no enemies in range"; exit 1 }
for ($i = 0; $i -lt $Trials; $i++) {
    $id = $enemies[$i % $enemies.Count]; $assist = $Modes[$i % $Modes.Count]
    $mine = (List) | Where-Object { $_ -match '\*' }; if (!$mine) { "player dead: stop"; break }   # launch with SWBES_GOD=1
    $s = (List) | Where-Object { ($_ -split ' ')[1] -eq $id }; if (!$s) { "enemy $id gone ($(@(List).Count) listed)"; continue }
    $p = ($s -split ' at ')[1] -split ' '; $q = (((List) | Where-Object { $_ -match '\*' }) -split ' at ')[1] -split ' '
    $dx = [float]$q[0] - [float]$p[0]; $dz = [float]$q[2] - [float]$p[2]; $dl = [Math]::Sqrt($dx * $dx + $dz * $dz)
    if ($dl -gt $Dist) { Con "tp $([float]$p[0] + $dx / $dl * $Dist) $($p[1]) $([float]$p[2] + $dz / $dl * $Dist)"; Start-Sleep -m 600 }   # toward where we stand: keeps line of sight
    Con "face @$id $Off"; Con "assist $assist"; Start-Sleep -m 800; if ($Free) { Con "face -1" }; $h0 = Hp $id   # -Free: let go of the facing before firing
    Set-Content "$run\key.cmd" "1 1"; Start-Sleep -m ([int]($Fire * 1000)); $lk = Lock; Set-Content "$run\key.cmd" "1 0"; Start-Sleep -m 500
    $fd = ([string]((Get-Content "$run\status.txt") -match '^lock ') -split ' ')[4]
    "assist $assist  aim $Off deg off at $fd m  lock $lk  enemy $id hp $h0 -> $(Hp $id)"
}
Con "face -1"; Con "assist 1"; Con "freeze 0"
