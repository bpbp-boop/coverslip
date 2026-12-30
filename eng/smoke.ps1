# Exercise the actual viewer with fresh files; the same check runs on the ZIP and installed copies.
param([string]$Exe = "$PSScriptRoot\..\build\coverslip.exe")
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
if (-not ('CoverslipSmoke' -as [type])) {
    Add-Type @"
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
public static class CoverslipSmoke {
    [DllImport("user32", SetLastError=true)]
    public static extern bool PostMessageW(IntPtr hwnd, uint msg, IntPtr wp, IntPtr lp);
    [DllImport("advapi32", SetLastError=true)]
    static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);
    [DllImport("advapi32", SetLastError=true)]
    static extern bool GetTokenInformation(IntPtr token, int kind, IntPtr data, int len, out int size);
    [DllImport("kernel32")] static extern bool CloseHandle(IntPtr handle);
    static int Read(IntPtr token, int kind) {
        int size;
        GetTokenInformation(token, kind, IntPtr.Zero, 0, out size);
        var data = Marshal.AllocHGlobal(size);
        try {
            if (!GetTokenInformation(token, kind, data, size, out size)) throw new Win32Exception();
            return Marshal.ReadInt32(data);
        } finally { Marshal.FreeHGlobal(data); }
    }
    public static bool Sandboxed(IntPtr process) {
        IntPtr token;
        if (!OpenProcessToken(process, 8, out token)) throw new Win32Exception();
        try { return Read(token, 29) == 1 && Read(token, 30) == 0; }
        finally { CloseHandle(token); }
    }
}
"@
}
function Wait-Picture($Process, [string]$Expected) {
    $watch = [Diagnostics.Stopwatch]::StartNew()
    do {
        Start-Sleep -Milliseconds 50
        $Process.Refresh()
        if ($Process.HasExited) { throw "Coverslip exited with code $($Process.ExitCode)." }
        if ($Process.MainWindowTitle -eq $Expected) { "ok: $Expected"; return }
    } while ($watch.ElapsedMilliseconds -lt 10000)
    throw "Expected '$Expected', got '$($Process.MainWindowTitle)'."
}
$Exe = (Resolve-Path $Exe).Path
$folder = Join-Path ([IO.Path]::GetTempPath()) "coverslip smoke $PID"
New-Item -ItemType Directory $folder | Out-Null
try {
    $picture = New-Object Drawing.Bitmap 640, 400
    $graphics = [Drawing.Graphics]::FromImage($picture)
    $graphics.Clear([Drawing.Color]::Crimson)
    $graphics.FillEllipse([Drawing.Brushes]::White, 100, 50, 300, 300)
    $graphics.Dispose()
    foreach ($format in 'Png', 'Jpeg', 'Tiff') {
        $name = "smoke.$($format.ToLowerInvariant())"
        $file = Join-Path $folder $name
        $picture.Save($file, [Drawing.Imaging.ImageFormat]::$format)
        $viewer = Start-Process $Exe -ArgumentList "`"$file`"" -PassThru
        try {
            Wait-Picture $viewer "$name - 640 x 400 - Coverslip"
            if ($format -eq 'Jpeg') {
                # The caption button goes through DefWindowProc, which sends WM_CLOSE
                # synchronously. Posting WM_CLOSE directly would miss a reentrancy bug.
                [void][CoverslipSmoke]::PostMessageW($viewer.MainWindowHandle, 0x112, [IntPtr]0xf060, [IntPtr]0)
                if (-not $viewer.WaitForExit(5000) -or $viewer.ExitCode -ne 0) {
                    throw 'The window Close command did not exit cleanly.'
                }
                'ok: window Close command'
            }
            if ($format -eq 'Png') {
                $child = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($viewer.Id) AND Name='coverslip-decoder.exe'"
                if (-not $child) { throw 'Expected a running decoder.' }
                $decoder = Get-Process -Id $child.ProcessId
                try {
                    if (-not [CoverslipSmoke]::Sandboxed($decoder.Handle)) {
                        throw 'Expected a decoder in an AppContainer with no capabilities.'
                    }
                    'ok: decoder in AppContainer, zero capabilities'
                    if (-not $decoder.WaitForExit(6000)) { throw 'Idle decoder did not exit.' }
                    'ok: idle decoder exited; editing the still-visible picture'
                } finally { $decoder.Dispose() }
                [void][CoverslipSmoke]::PostMessageW($viewer.MainWindowHandle, 0x100, [IntPtr]82, [IntPtr]0)
                Wait-Picture $viewer "*$name - 400 x 640 - Coverslip"
                [void][CoverslipSmoke]::PostMessageW($viewer.MainWindowHandle, 0x100, [IntPtr]76, [IntPtr]0)
                Wait-Picture $viewer "$name - 640 x 400 - Coverslip"
            }
        } finally {
            if (-not $viewer.HasExited) { $viewer.Kill(); $viewer.WaitForExit() }
            $viewer.Dispose()
        }
    }
} finally {
    if ($picture) { $picture.Dispose() }
    Remove-Item $folder -Recurse -Force
}
