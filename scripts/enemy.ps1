# Dev build, after play.ps1: walk the player toward the farthest live soldier until the game's
# soft lock picks a target, then stop and keep facing it. Prints the lock line; exit 1 if none.
#   scripts\play.ps1 -Map hoth; scripts\enemy.ps1
# Console commands it uses: soldiers, face <n> / face -1, assist <0|1>. status.txt "lock" line:
# soft-lock target (3E7 = none), faced soldier, its distance, length of the recent-targets list.
param([int]$Timeout = 60)
$run = "$(Split-Path $PSScriptRoot -Parent)\work\run"; $err = "$(Split-Path $PSScriptRoot -Parent)\work\err.txt"
function Con($c) { Set-Content "$run\console.cmd" $c -NoNewline; $t = 0; while ((Test-Path "$run\console.cmd") -and $t -lt 100) { Start-Sleep -m 50; $t++ } }
function Lock { [string]((Get-Content "$run\status.txt" -EA SilentlyContinue) -match '^lock ') }
Con "assist 1"; Con "soldiers"; Start-Sleep -m 500
$live = @(Select-String $err -Pattern '^soldier .* d ' | ForEach-Object Line | Select-Object -Last 128 | Where-Object { $_ -notmatch 'd inf' -and $_ -notmatch '\*' } | Sort-Object -Unique)
if (!$live.Count) { "no live soldiers"; exit 1 }
Con "face $($live.Count - 1)"; Set-Content "$run\key.cmd" "57 1"   # W
$sw = [Diagnostics.Stopwatch]::StartNew(); $l = ""
while ($sw.Elapsed.TotalSeconds -lt $Timeout) { Start-Sleep -m 250; $l = Lock; if ($l -and $l -notmatch 'lock 000003E7') { break } }
Set-Content "$run\key.cmd" "57 0"
$l; if ($l -match 'lock 000003E7' -or !$l) { exit 1 }
