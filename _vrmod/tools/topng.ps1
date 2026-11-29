param([string]$src, [string]$dst, [int]$w = 900)
Add-Type -AssemblyName System.Drawing
$b = [System.Drawing.Bitmap]::FromFile($src)
$h = [int]($b.Height * $w / $b.Width)
$o = New-Object System.Drawing.Bitmap $w, $h
$g = [System.Drawing.Graphics]::FromImage($o)
$g.Clear([System.Drawing.Color]::FromArgb(255, 40, 40, 40))
$g.DrawImage($b, 0, 0, $w, $h)
$o.Save($dst, [System.Drawing.Imaging.ImageFormat]::Png)
$g.Dispose(); $o.Dispose(); $b.Dispose()
