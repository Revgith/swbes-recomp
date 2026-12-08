# Dev build, after play.ps1: freeze the AI, then for each nearby soldier teleport next to it, face it
# and read the soft lock with aim assist on and off. Prints one line per soldier.
#   scripts\play.ps1 -Map hoth; scripts\aimlock.ps1
param([int]$Count = 8)
$run = "$(Split-Path $PSScriptRoot -Parent)\work\run"
function Con($c) { Set-Content "$run\console.cmd" $c -NoNewline; $t = 0; while ((Test-Path "$run\console.cmd") -and $t -lt 100) { Start-Sleep -m 50; $t++ }; Start-Sleep -m 200 }
function Lock { ([string]((Get-Content "$run\status.txt" -EA SilentlyContinue) -match '^lock ') -split ' ')[1] }
Con "freeze 1"; Con "soldiers"
for ($n = 0; $n -lt $Count; $n++) {
    Con "tp $n"; Start-Sleep -m 700; Con "soldiers"; Con "face 0"   # after the teleport it is the nearest
    Con "assist 1"; Start-Sleep -m 1200; $on = Lock
    Con "assist 0"; Start-Sleep -m 1200; $off = Lock
    "soldier $n  assist on: $on  off: $off"
}
Con "face -1"; Con "assist 1"; Con "freeze 0"
