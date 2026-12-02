# Dev build: grab the game's framebuffer (fbdump.cmd) and save it as PNG.   scripts\shot.ps1 out.png
param([string]$Out = "shot.png")
$run = "$(Split-Path $PSScriptRoot -Parent)\work\run"; $ppm = "$run\fbgl_04000000.ppm"
Remove-Item $ppm -EA SilentlyContinue; Set-Content "$run\fbdump.cmd" "" -NoNewline
$t = 0; while (!(Test-Path $ppm) -and $t -lt 100) { Start-Sleep -m 100; $t++ }; Start-Sleep -m 300
Add-Type -AssemblyName System.Drawing
$b = [IO.File]::ReadAllBytes($ppm); $i = 0; $f = @()
while ($f.Count -lt 4) { $s = ""; while ([char]$b[$i] -match '\s') { $i++ }; while ([char]$b[$i] -notmatch '\s') { $s += [char]$b[$i]; $i++ }; $f += $s }
$i++; $w = [int]$f[1]; $h = [int]$f[2]
$bmp = New-Object Drawing.Bitmap $w, $h, ([Drawing.Imaging.PixelFormat]::Format24bppRgb)
$d = $bmp.LockBits((New-Object Drawing.Rectangle 0, 0, $w, $h), 'WriteOnly', $bmp.PixelFormat)
$row = New-Object byte[] ($w * 3)
for ($y = 0; $y -lt $h; $y++) { [Array]::Copy($b, $i + $y * $w * 3, $row, 0, $w * 3)
    for ($x = 0; $x -lt $w * 3; $x += 3) { $r = $row[$x]; $row[$x] = $row[$x + 2]; $row[$x + 2] = $r }
    [Runtime.InteropServices.Marshal]::Copy($row, 0, [IntPtr]($d.Scan0.ToInt64() + $y * $d.Stride), $w * 3) }
$bmp.UnlockBits($d); $bmp.Save($Out, [Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose(); $Out
