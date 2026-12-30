# Draws app\coverslip.ico: a drop of blood under a square of glass.
Add-Type -AssemblyName System.Drawing
$images = foreach ($size in 16, 20, 24, 32, 48, 64, 128, 256) {
    $bitmap = New-Object Drawing.Bitmap $size, $size
    $g = [Drawing.Graphics]::FromImage($bitmap)
    $g.SmoothingMode = 'AntiAlias'
    $g.PixelOffsetMode = 'HighQuality'
    $g.ScaleTransform($size / 256, $size / 256)
    # The drop, pressed flat.
    $drop = New-Object Drawing.Drawing2D.GraphicsPath
    $drop.AddClosedCurve([Drawing.PointF[]]@('64,120', '96,66', '150,58', '196,96', '200,150', '160,196', '104,198', '66,168' | ForEach-Object { $x, $y = $_ -split ','; New-Object Drawing.PointF $x, $y }), 0.55)
    $blood = New-Object Drawing.Drawing2D.LinearGradientBrush (New-Object Drawing.PointF 60, 50), (New-Object Drawing.PointF 200, 210), ([Drawing.Color]::FromArgb(232, 38, 52)), ([Drawing.Color]::FromArgb(138, 8, 24))
    $g.FillPath($blood, $drop)
    # The glass.
    $glass = New-Object Drawing.Drawing2D.GraphicsPath
    $r = 36; $a = 16; $b = 240 - $r
    $glass.AddArc($a, $a, $r, $r, 180, 90); $glass.AddArc($b, $a, $r, $r, 270, 90); $glass.AddArc($b, $b, $r, $r, 0, 90); $glass.AddArc($a, $b, $r, $r, 90, 90); $glass.CloseFigure()
    $g.FillPath((New-Object Drawing.SolidBrush ([Drawing.Color]::FromArgb(70, 170, 215, 240))), $glass)
    $g.SetClip($glass)
    $shine = [Drawing.PointF[]]@((New-Object Drawing.PointF 16, 120), (New-Object Drawing.PointF 120, 16), (New-Object Drawing.PointF 172, 16), (New-Object Drawing.PointF 16, 172))
    $g.FillPolygon((New-Object Drawing.SolidBrush ([Drawing.Color]::FromArgb(90, 255, 255, 255))), $shine)
    $g.ResetClip()
    $width = [math]::Max(14, 256 / $size * 1.4)
    $g.DrawPath((New-Object Drawing.Pen ([Drawing.Color]::FromArgb(255, 120, 178, 210)), $width), $glass)
    $g.Dispose()
    $memory = New-Object IO.MemoryStream
    if ($size -eq 256) {
        $bitmap.Save($memory, [Drawing.Imaging.ImageFormat]::Png)
    } else {  # some programs only read PNG at 256
        $w = New-Object IO.BinaryWriter $memory
        $w.Write([uint32]40); $w.Write([int]$size); $w.Write([int]($size * 2)); $w.Write([uint16]1); $w.Write([uint16]32)
        1..6 | ForEach-Object { $w.Write([uint32]0) }
        foreach ($y in ($size - 1)..0) { foreach ($x in 0..($size - 1)) { $w.Write([int]$bitmap.GetPixel($x, $y).ToArgb()) } }
        $w.Write((New-Object byte[] ([math]::Ceiling($size / 32) * 4 * $size)))
    }
    [pscustomobject]@{ Size = $size; Bytes = $memory.ToArray() }
}
$out = New-Object IO.MemoryStream
$writer = New-Object IO.BinaryWriter $out
$writer.Write([uint16]0); $writer.Write([uint16]1); $writer.Write([uint16]$images.Count)
$offset = 6 + 16 * $images.Count
foreach ($i in $images) {
    $writer.Write([byte]($i.Size % 256)); $writer.Write([byte]($i.Size % 256)); $writer.Write([uint16]0)
    $writer.Write([uint16]1); $writer.Write([uint16]32); $writer.Write([uint32]$i.Bytes.Length); $writer.Write([uint32]$offset)
    $offset += $i.Bytes.Length
}
foreach ($i in $images) { $writer.Write($i.Bytes) }
[IO.File]::WriteAllBytes((Join-Path (Split-Path $PSScriptRoot) 'app\coverslip.ico'), $out.ToArray())
