# Generates a crisp multi-resolution Windows .ico (16, 24, 32, 48, 64, 128, 256 px)
# featuring Heartbeat's Obsidian & Crimson emblem.
param(
    [string]$OutPath = "assets\heartbeat.ico"
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

function New-RoundedRectPath([float]$x, [float]$y, [float]$w, [float]$h, [float]$r) {
    $path = New-Object System.Drawing.Drawing2D.GraphicsPath
    $d = $r * 2.0
    $path.AddArc($x, $y, $d, $d, 180, 90)
    $path.AddArc($x + $w - $d, $y, $d, $d, 270, 90)
    $path.AddArc($x + $w - $d, $y + $h - $d, $d, $d, 0, 90)
    $path.AddArc($x, $y + $h - $d, $d, $d, 90, 90)
    $path.CloseFigure()
    return $path
}

function Render-IconPng([int]$size) {
    $bmp = New-Object System.Drawing.Bitmap($size, $size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g.Clear([System.Drawing.Color]::Transparent)

    $s = [float]$size
    $pad = $s * 0.05
    $bw = $s - $pad * 2.0
    $rad = $s * 0.22

    # Dark obsidian rounded square background with subtle gradient
    $bgRect = New-Object System.Drawing.RectangleF($pad, $pad, $bw, $bw)
    $bgPath = New-RoundedRectPath $pad $pad $bw $bw $rad
    $bgBrush = New-Object System.Drawing.Drawing2D.LinearGradientBrush(
        (New-Object System.Drawing.PointF(0, 0)),
        (New-Object System.Drawing.PointF($s, $s)),
        [System.Drawing.Color]::FromArgb(255, 24, 14, 18),
        [System.Drawing.Color]::FromArgb(255, 10, 10, 14)
    )
    $g.FillPath($bgBrush, $bgPath)

    # Crimson circular badge inside
    $cPad = $s * 0.14
    $cDim = $s - $cPad * 2.0
    $cMax = $s - $cPad
    $cBrush = New-Object System.Drawing.Drawing2D.LinearGradientBrush(
        (New-Object System.Drawing.PointF($cPad, $cPad)),
        (New-Object System.Drawing.PointF($cMax, $cMax)),
        [System.Drawing.Color]::FromArgb(255, 255, 36, 84),
        [System.Drawing.Color]::FromArgb(255, 198, 12, 48)
    )
    $g.FillEllipse($cBrush, $cPad, $cPad, $cDim, $cDim)

    # Subtle outer crimson rim on rounded square
    $rimPen = New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(110, 255, 42, 92), [Math]::Max(1.0, $s * 0.032))
    $g.DrawPath($rimPen, $bgPath)

    # Crisp white Play triangle (centered optically)
    $cx = $s * 0.50
    $cy = $s * 0.50
    $triW = $s * 0.27
    $triH = $s * 0.30
    $pts = [System.Drawing.PointF[]]@(
        (New-Object System.Drawing.PointF(($cx - $triW * 0.42), ($cy - $triH * 0.50))),
        (New-Object System.Drawing.PointF(($cx + $triW * 0.62), $cy)),
        (New-Object System.Drawing.PointF(($cx - $triW * 0.42), ($cy + $triH * 0.50)))
    )
    $wBrush = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(255, 252, 250, 252))
    $g.FillPolygon($wBrush, $pts)

    # Subtle crimson heartbeat ECG pulse line across lower badge on >= 32px icons
    if ($size -ge 32) {
        $pulsePen = New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(225, 255, 255, 255), [Math]::Max(1.5, $s * 0.035))
        $pulsePen.StartCap = [System.Drawing.Drawing2D.LineCap]::Round
        $pulsePen.EndCap = [System.Drawing.Drawing2D.LineCap]::Round
        $pulsePen.LineJoin = [System.Drawing.Drawing2D.LineJoin]::Round
        $py = $s * 0.78
        $pulsePts = [System.Drawing.PointF[]]@(
            (New-Object System.Drawing.PointF(($s * 0.22), $py)),
            (New-Object System.Drawing.PointF(($s * 0.38), $py)),
            (New-Object System.Drawing.PointF(($s * 0.44), ($py - $s * 0.08))),
            (New-Object System.Drawing.PointF(($s * 0.50), ($py + $s * 0.06))),
            (New-Object System.Drawing.PointF(($s * 0.56), ($py - $s * 0.04))),
            (New-Object System.Drawing.PointF(($s * 0.62), $py)),
            (New-Object System.Drawing.PointF(($s * 0.78), $py))
        )
        $g.DrawLines($pulsePen, $pulsePts)
        $pulsePen.Dispose()
    }

    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    $bytes = $ms.ToArray()

    $ms.Dispose()
    $wBrush.Dispose()
    $rimPen.Dispose()
    $cBrush.Dispose()
    $bgBrush.Dispose()
    $bgPath.Dispose()
    $g.Dispose()
    $bmp.Dispose()
    return $bytes
}

$sizes = @(16, 24, 32, 48, 64, 128, 256)
$frames = @()
foreach ($sz in $sizes) {
    $frames += ,@($sz, (Render-IconPng $sz))
}

$outDir = Split-Path -Parent $OutPath
if ($outDir -and -not (Test-Path $outDir)) {
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
}

$fs = [System.IO.File]::Create($OutPath)
$bw = New-Object System.IO.BinaryWriter($fs)

# ICONDIR header: reserved=0, type=1 (ICO), count=N
$bw.Write([uint16]0)
$bw.Write([uint16]1)
$bw.Write([uint16]$frames.Count)

$offset = 6 + (16 * $frames.Count)
foreach ($f in $frames) {
    $sz = [int]$f[0]
    $png = [byte[]]$f[1]
    $dimByte = if ($sz -ge 256) { [byte]0 } else { [byte]$sz }
    $bw.Write($dimByte)         # bWidth
    $bw.Write($dimByte)         # bHeight
    $bw.Write([byte]0)          # bColorCount
    $bw.Write([byte]0)          # bReserved
    $bw.Write([uint16]1)        # wPlanes
    $bw.Write([uint16]32)       # wBitCount
    $bw.Write([uint32]$png.Length)
    $bw.Write([uint32]$offset)
    $offset += $png.Length
}
foreach ($f in $frames) {
    $bw.Write([byte[]]$f[1])
}

$bw.Flush()
$bw.Dispose()
$fs.Dispose()

Write-Output "Generated $OutPath ($((Get-Item $OutPath).Length) bytes, $($frames.Count) sizes)"
