# Runs the tests that need no window. Run build.ps1 first.
param(
    [string]$Blood = "$PSScriptRoot\..\.tools\blood\bin\blood.exe",
    [string]$Clang = "$PSScriptRoot\..\.tools\llvm\bin\clang.exe"
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$env:BLOOD_CC = (Resolve-Path $Clang).Path
$compiler = (Resolve-Path $Blood).Path
Push-Location (Join-Path $root 'codec')
try { & $compiler test } finally { Pop-Location }
if ($LASTEXITCODE) { throw 'Codec tests failed.' }

if (-not $env:VSCMD_VER) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
        if ($_ -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] }
    }
}
$obj = Join-Path $root 'build\obj'
cl /nologo /std:c++20 /O2 /EHsc /W3 "/Fo$obj\edit_test.obj" "/Fe$obj\edit_test.exe" "$root\tools\edit_test.cpp"
if ($LASTEXITCODE) { throw 'The edit test did not compile.' }
& "$obj\edit_test.exe"
if ($LASTEXITCODE) { throw 'Edit tests failed.' }
