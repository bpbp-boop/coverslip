# Opens each file in build\coverslip.exe and reports time to painted image, memory and decoder sandbox state.
param([string[]]$Files, [int]$Runs = 5, [string]$Shot)
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public static class Probe {
  [DllImport("advapi32", SetLastError=true)] static extern bool OpenProcessToken(IntPtr p, uint a, out IntPtr t);
  [DllImport("advapi32", SetLastError=true)] static extern bool GetTokenInformation(IntPtr t, int c, out int v, int n, out int r);
  [DllImport("advapi32", SetLastError=true)] static extern bool GetTokenInformation(IntPtr t, int c, IntPtr v, int n, out int r);
  [DllImport("kernel32")] static extern bool CloseHandle(IntPtr h);
  [DllImport("user32")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
  [DllImport("user32")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  public struct RECT { public int L, T, R, B; }
  public static string Token(IntPtr process) {
    IntPtr t; if (!OpenProcessToken(process, 8, out t)) return "token unreadable";
    int v, n; GetTokenInformation(t, 29, out v, 4, out n);
    GetTokenInformation(t, 30, IntPtr.Zero, 0, out n); IntPtr b = Marshal.AllocHGlobal(n);
    GetTokenInformation(t, 30, b, n, out n); int caps = Marshal.ReadInt32(b);
    Marshal.FreeHGlobal(b); CloseHandle(t);
    return "appcontainer=" + v + " capabilities=" + caps;
  }
}
"@
$exe = Join-Path $PSScriptRoot '..\build\coverslip.exe'
foreach ($file in $Files) {
  $name = Split-Path $file -Leaf
  $rows = foreach ($i in 1..$Runs) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $p = Start-Process $exe -ArgumentList "`"$file`"" -PassThru
    while ($sw.ElapsedMilliseconds -lt 20000 -and -not $p.HasExited) {
      $p.Refresh(); if ($p.MainWindowTitle.EndsWith('- Coverslip')) { break }; Start-Sleep -Milliseconds 1
    }
    $ms = $sw.Elapsed.TotalMilliseconds
    Start-Sleep -Milliseconds 700
    $p.Refresh()
    $d = Get-Process coverslip-decoder -ErrorAction SilentlyContinue | Select-Object -First 1
    [pscustomobject]@{
      Ms = $ms; Title = $p.MainWindowTitle; App = $p.PrivateMemorySize64 / 1MB; AppWs = $p.WorkingSet64 / 1MB
      Dec = $d.PrivateMemorySize64 / 1MB; DecWs = $d.WorkingSet64 / 1MB; DecPeak = $d.PeakPagedMemorySize64 / 1MB
      Token = if ($d) { [Probe]::Token($d.Handle) } else { 'no decoder' }
    }
    if ($Shot -and $i -eq 1) {
      $r = New-Object Probe+RECT; [void][Probe]::GetWindowRect($p.MainWindowHandle, [ref]$r)
      $bmp = New-Object Drawing.Bitmap ($r.R - $r.L), ($r.B - $r.T); $g = [Drawing.Graphics]::FromImage($bmp)
      $dc = $g.GetHdc(); [void][Probe]::PrintWindow($p.MainWindowHandle, $dc, 2); $g.ReleaseHdc($dc)
      $bmp.Save((Join-Path $Shot "$name.png")); $g.Dispose(); $bmp.Dispose()
    }
    if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit() }
  }
  $m = ($rows | Sort-Object Ms)[[math]::Floor(@($rows).Count / 2)]
  '{0,6:n0} ms | app {1,5:n1} MB private, {2,5:n1} WS | decoder {3,5:n1} private, {4,5:n1} WS, {5,6:n1} peak | {6} | {7}' -f `
    $m.Ms, $m.App, $m.AppWs, $m.Dec, $m.DecWs, $m.DecPeak, $m.Token, $m.Title
}
Start-Sleep -Milliseconds 500  # Windows ends the decoder's job just after the app
if (Get-Process coverslip-decoder -ErrorAction SilentlyContinue) { 'LEAK: decoder outlived the app' }
