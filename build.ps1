# Builds coverslip.exe, coverslip-decoder.exe and pic.dll in build, with the C runtime pic.dll needs.
# Run eng\get-tools.ps1 once before, or pass the paths of a Blood compiler and Clang.
param(
    [string]$Version = '0.0.0',
    [string]$Blood = "$PSScriptRoot\.tools\blood\bin\blood.exe",
    [string]$Clang = "$PSScriptRoot\.tools\llvm\bin\clang.exe"
)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$out = Join-Path $root 'build'
$obj = Join-Path $out 'obj'
New-Item -ItemType Directory -Force "$obj\app", "$obj\decoder" | Out-Null

function Run([string]$exe, [string[]]$arguments) {
    & $exe @arguments
    if ($LASTEXITCODE) { throw "$exe failed with exit code $LASTEXITCODE" }
}

$env:BLOOD_CC = $Clang
Push-Location (Join-Path $root 'codec')
try { Run $Blood @('build', 'coverslip_codec', '--emit', 'cdylib', '--emit-header', "$obj\pic.h", '-o', "$out\pic.dll") }
finally { Pop-Location }
Move-Item -Force "$out\pic.lib" "$obj\pic.lib"

if (-not $env:VSCMD_VER) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
        if ($_ -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] }
    }
}

# Blood links to this, and a new Windows doesn't have it.
Copy-Item (Get-Item "$env:VCToolsRedistDir\x64\Microsoft.VC*.CRT\vcruntime140.dll") $out -Force

# Icon and version details. The viewer's icon is resource 1, which registration refers to as well.
function Resource([string]$name, [string]$description, [string]$icon) {
    $numbers = "$Version.0" -replace '\.', ','
    $text = @"
$icon
1 VERSIONINFO
FILEVERSION $numbers
PRODUCTVERSION $numbers
FILEOS 0x40004
FILETYPE 1
{
  BLOCK "StringFileInfo"
  {
    BLOCK "040904b0"
    {
      VALUE "CompanyName", "Coverslip"
      VALUE "ProductName", "Coverslip"
      VALUE "FileDescription", "$description"
      VALUE "FileVersion", "$Version"
      VALUE "ProductVersion", "$Version"
      VALUE "LegalCopyright", "MIT License"
      VALUE "OriginalFilename", "$name.exe"
    }
  }
  BLOCK "VarFileInfo" { VALUE "Translation", 0x409, 1200 }
}
"@
    Set-Content "$obj\$name.rc" $text -Encoding ascii
    Run 'rc' @('/nologo', "/fo$obj\$name.res", "$obj\$name.rc")
}
Resource 'coverslip' 'Coverslip image viewer' "1 ICON `"$($root -replace '\\', '\\')\\app\\coverslip.ico`""
Resource 'coverslip-decoder' 'Coverslip sandboxed decoder' ''

$compile = '/nologo', '/std:c++20', '/utf-8', '/W4', '/WX', '/O2', '/GL', '/Gy', '/MP', '/MT', '/EHsc', '/guard:cf',
    '/sdl', '/DUNICODE', '/D_UNICODE', '/DNOMINMAX', '/DWIN32_LEAN_AND_MEAN', "/I$obj"
$link = '/link', '/LTCG', '/OPT:REF', '/OPT:ICF', '/guard:cf', '/CETCOMPAT', '/SUBSYSTEM:WINDOWS', '/MANIFEST:EMBED'

$decoder = "$obj\coverslip-decoder.res", "$obj\pic.lib", 'windowscodecs.lib', 'ole32.lib', 'oleaut32.lib', 'uuid.lib'
Run 'cl' ($compile + "/Fo$obj\decoder\" + (Get-ChildItem "$root\decoder\*.cpp").FullName +
    "/Fe$out\coverslip-decoder.exe" + $link + $decoder)

# Only what the first picture needs is loaded at the start.
$app = "$obj\coverslip.res", 'user32.lib', 'gdi32.lib', 'advapi32.lib', 'uuid.lib', 'delayimp.lib'
foreach ($library in 'shell32', 'shlwapi', 'ole32', 'userenv', 'dwmapi', 'comctl32') {
    $app += "$library.lib", "/DELAYLOAD:$library.dll"
}
Run 'cl' ($compile + "/Fo$obj\app\" + (Get-ChildItem "$root\app\*.cpp").FullName + "/Fe$out\coverslip.exe" + $link + $app)
