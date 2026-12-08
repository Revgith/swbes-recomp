# Dev: get in a flyer (retries until boarded), take off, then measure speed / climb / turn with each key held.
# scripts\fly.ps1 [-Map kshk] [-Keys 10,11,57]  (hex VKs, as key.cmd takes them). Reads "ship" from status.txt.
param([string]$Map = "kshk", [string[]]$Keys = @("10", "11"), [int]$HoldMs = 2000, [int]$SpanMs = 1500, [string]$Up = "57", [switch]$Ch)
$run = Join-Path $PSScriptRoot "..\work\run"
function K($s) { Set-Content "$run\key.cmd" $s; $t = 0; while ((Test-Path "$run\key.cmd") -and $t -lt 50) { Start-Sleep -m 10; $t++ } }
function Ship { $l = (Get-Content "$run\status.txt" -EA SilentlyContinue) -match '^ship '; if (!$l) { return $null }
    $a = "$l" -split ' '; [pscustomobject]@{ t = [double]$a[1]; x = [double]$a[2]; y = [double]$a[3]; z = [double]$a[4] } }
function Probe($vk) {
    if ($vk) { K "$vk 1" }; Start-Sleep -m $HoldMs; $a = Ship; Start-Sleep -m $SpanMs; $b = Ship; if ($vk) { K "$vk 0" }
    if (!$a -or !$b -or $b.t -le $a.t) { return "{0,-5} not flying" -f $(if ($vk) { $vk } else { "none" }) }
    $s = ($b.t - $a.t) / 1000; $dx = $b.x - $a.x; $dz = $b.z - $a.z
    "{0,-5} speed {1,6:N1} m/s  climb {2,6:N1} m/s  heading {3,6:N0}" -f $(if ($vk) { $vk } else { "none" }), ([Math]::Sqrt($dx * $dx + $dz * $dz) / $s), (($b.y - $a.y) / $s), ([Math]::Atan2($dx, $dz) * 180 / [Math]::PI)
}
foreach ($try in 1..3) {
    & (Join-Path $PSScriptRoot "play.ps1") -Map $Map -Board 1 | Out-Null
    foreach ($i in 1..40) { if (Ship) { break }; Start-Sleep -m 250 }   # boards a second after spawning
    if (Ship) { break }
    Get-Process swbes -EA SilentlyContinue | % { $_.Kill(); $_.WaitForExit() }
}
if (!(Ship)) { "could not board"; return }
Start-Sleep 1
if ($Ch) {   # -Ch: what each key feeds the ship's mapper (yaw pitch boost throttle+ throttle-), no flying
    foreach ($k in $Keys) { K "$k 1"; Start-Sleep -m 600; $l = "$((Get-Content "$run\status.txt") -match '^shipch ')"; "{0,-5} {1}" -f $k, ($l -replace '^shipch ', ''); K "$k 0"; Start-Sleep -m 400 }
    return }
K "10 1"; Start-Sleep -m 1500; K "$Up 1"; Start-Sleep -m 1500; K "$Up 0"; K "10 0"   # take off: throttle, nose up
foreach ($k in $Keys) { Probe ""; Probe $k }; Probe ""
