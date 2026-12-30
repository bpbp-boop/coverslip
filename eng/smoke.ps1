# Opens generated pictures in a built or installed Coverslip, and checks that its sandboxed decoder shows them.
param([string]$Exe = "$PSScriptRoot\..\build\coverslip.exe")
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$Exe = (Resolve-Path $Exe).Path
$folder = Join-Path ([IO.Path]::GetTempPath()) "coverslip-smoke-$PID"
New-Item -ItemType Directory $folder | Out-Null
try {
    $picture = New-Object Drawing.Bitmap 640, 400
    $graphics = [Drawing.Graphics]::FromImage($picture)
    $graphics.Clear([Drawing.Color]::Crimson)
    $graphics.FillEllipse([Drawing.Brushes]::White, 100, 50, 300, 300)
    # One decoded by Blood alone, one with metadata read by Windows, one by Blood and streamed formats' reader.
    foreach ($format in 'Png', 'Jpeg', 'Tiff') {
        $file = Join-Path $folder "smoke.$($format.ToLowerInvariant())"
        $picture.Save($file, [Drawing.Imaging.ImageFormat]::$format)
        $process = Start-Process $Exe -ArgumentList "`"$file`"" -PassThru
        $title = ''
        for ($i = 0; $i -lt 200 -and $title -notmatch '- Coverslip$'; $i++) {
            Start-Sleep -Milliseconds 100
            $process.Refresh()
            if ($process.HasExited) { throw "Coverslip exited with code $($process.ExitCode)." }
            $title = $process.MainWindowTitle
        }
        $process.Kill()
        $process.WaitForExit()
        if ($title -notmatch '640 x 400') { throw "$format was not shown. Window title: '$title'." }
        "ok: $title"
    }
}
finally {
    Start-Sleep -Milliseconds 300
    Remove-Item $folder -Recurse -Force
}
