# Builds the viewer and its AppContainer decoder. Run eng/get-tools.ps1 first.
param(
    [ValidatePattern('^\d+\.\d+\.\d+$')][string]$Version = '0.1.0',
    [string]$Blood = "$PSScriptRoot\.tools\blood\bin\blood.exe",
    [string]$Clang = "$PSScriptRoot\.tools\llvm\bin\clang.exe"
)
$ErrorActionPreference = 'Stop'
$compiler = (Resolve-Path $Blood).Path
$env:BLOOD_CC = (Resolve-Path $Clang).Path
$out = Join-Path $PSScriptRoot 'build'
$src = Join-Path $out 'obj\blood'

# Blood embeds the package version and icon. Generate versioned manifests outside the source tree.
if (Test-Path $src) { Remove-Item $src -Recurse -Force }
New-Item -ItemType Directory -Force $src | Out-Null
Copy-Item "$PSScriptRoot\workspace.blood", "$PSScriptRoot\package.lock" $src
$utf8 = [Text.UTF8Encoding]::new($false)
foreach ($member in 'shared', 'app', 'codec', 'photo', 'tools\bench', 'tools\compare') {
    $dir = Join-Path $src $member
    New-Item -ItemType Directory -Force $dir | Out-Null
    foreach ($file in Get-ChildItem "$PSScriptRoot\$member\*" -Include *.blood,*.ico -File) {
        $destination = Join-Path $dir $file.Name
        if ($file.Name -eq 'package.blood') {
            $text = [IO.File]::ReadAllText($file.FullName) -replace 'version: "[\d.]+"', "version: `"$Version`""
            [IO.File]::WriteAllText($destination, $text, $utf8)
        } else {
            New-Item -ItemType HardLink -Path $destination -Target $file.FullName | Out-Null
        }
    }
}
Push-Location $src
try {
    # Frozen builds never populate Blood's package cache on a fresh checkout.
    & $compiler pkg fetch
    if ($LASTEXITCODE) { throw 'Fetching locked Blood dependencies failed.' }
    # Type checking cannot prove arithmetic over Win32 messages. Gate viewer
    # builds on the app's boundary tests, before replacing a working executable.
    & $compiler test --frozen app
    if ($LASTEXITCODE) { throw 'Viewer input checks failed.' }
    & $compiler build coverslip.main --release --frozen -o "$out\coverslip.exe"
    if ($LASTEXITCODE) { throw 'Building the viewer failed.' }
    & $compiler build coverslip_codec.main --release --frozen -o "$out\coverslip-decoder.exe"
    if ($LASTEXITCODE) { throw 'Building the decoder failed.' }
} finally { Pop-Location }

# Merge visual styles into Blood's own manifest (DPI, long paths, UTF-8 and asInvoker).
$kits = (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots').KitsRoot10
$mt = Get-ChildItem "$kits\bin\*\x64\mt.exe" | Sort-Object FullName -Descending | Select-Object -First 1
if (-not $mt) { throw 'Windows SDK manifest tool not found.' }
$manifest = "$src\controls.manifest"
Set-Content $manifest -Encoding ascii -Value @'
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <dependency>
    <dependentAssembly>
      <assemblyIdentity type="win32" name="Microsoft.Windows.Common-Controls" version="6.0.0.0"
                        processorArchitecture="amd64" publicKeyToken="6595b64144ccf1df" language="*" />
    </dependentAssembly>
  </dependency>
</assembly>
'@
& $mt.FullName -nologo "-inputresource:$out\coverslip.exe;#1" -manifest $manifest "-outputresource:$out\coverslip.exe;#1"
if ($LASTEXITCODE) { throw 'Embedding Windows visual styles failed.' }

# Clang links the Microsoft runtime; it isn't included on every Windows installation.
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
$runtime = Get-ChildItem "$vs\VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT\vcruntime140.dll" |
    Sort-Object { $_.VersionInfo.FileVersionRaw } -Descending | Select-Object -First 1
if (-not $runtime) { throw 'The Microsoft x64 runtime was not found.' }
Copy-Item $runtime.FullName $out -Force
