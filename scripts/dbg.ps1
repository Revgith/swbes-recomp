# Dev build, game running: send console commands and print what the game wrote back to err.txt.
#   scripts\dbg.ps1 "peek s+0x108 4"
#   scripts\dbg.ps1 "ret 2797FC 0 p" "calls 2D0A88 5"
#   scripts\dbg.ps1 -Wait 5 "shotlog 1"        # keep printing new err.txt lines for 5 s
# Commands: see the debug-kit comment above con_run in games\swbes\host.c, plus the game's own console table.
[CmdletBinding(PositionalBinding = $false)]
param([Parameter(Position = 0, ValueFromRemainingArguments)][string[]]$Cmd, [double]$Wait = 0.4)
$run = "$(Split-Path $PSScriptRoot -Parent)\work\run"; $err = "$(Split-Path $PSScriptRoot -Parent)\work\err.txt"
foreach ($c in $Cmd) {
    $k = @(Get-Content $err).Count
    Set-Content "$run\console.cmd" $c -NoNewline; $t = 0
    while ((Test-Path "$run\console.cmd") -and $t -lt 100) { Start-Sleep -m 50; $t++ }
    if ($t -ge 100) { "(${c}: not picked up - game not running or menu open?)"; continue }
    Start-Sleep -m ([int]($Wait * 1000)); Get-Content $err | Select-Object -Skip $k
}
