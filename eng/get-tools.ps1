# Downloads the pinned Blood compiler and the parts of LLVM it needs into .tools.
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$tools = Join-Path (Split-Path $PSScriptRoot) '.tools'

$packages = @(
    @{
        Name = 'blood'; Version = '0.0.26'; Test = 'bin\blood.exe'
        Url = 'https://github.com/anomalyco/blood/releases/download/v0.0.26/blood-0.0.26-windows-x86_64.zip'
        Sha256 = '99ce754484151e748bb0a02d67c5e2889c25ba56f1b1a805a28bc4d96d3f3cbb'
        Files = @(); Strip = 0
    }
    @{
        Name = 'llvm'; Version = '23.1.7'; Test = 'bin\clang.exe'
        Url = 'https://github.com/llvm/llvm-project/releases/download/llvmorg-23.1.7/clang%2Bllvm-23.1.7-x86_64-pc-windows-msvc.tar.xz'
        Sha256 = '3e54d03209f260e806a303304766ce1c8451b931f846fbfb94938416c632eac0'
        Files = '*/bin/clang.exe', '*/bin/lld-link.exe', '*/bin/llvm-lib.exe', '*/bin/llvm-ar.exe', '*/lib/clang/*'
        Strip = 1
    }
)

foreach ($package in $packages) {
    $folder = Join-Path $tools $package.Name
    $stamp = Join-Path $folder 'version.txt'
    if ((Test-Path $stamp) -and (Get-Content $stamp) -eq $package.Version) { continue }
    Remove-Item $folder -Recurse -Force -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force $folder | Out-Null
    $archive = Join-Path $tools "$($package.Name).download"

    Write-Host "Downloading $($package.Name) $($package.Version)"
    & "$env:SystemRoot\System32\curl.exe" --fail --location --silent --show-error --retry 3 --output $archive $package.Url
    if ($LASTEXITCODE) { throw "Downloading $($package.Name) failed." }
    $stream = [IO.File]::OpenRead($archive)
    try { $hash = [BitConverter]::ToString([Security.Cryptography.SHA256]::Create().ComputeHash($stream)).Replace('-', '').ToLowerInvariant() }
    finally { $stream.Dispose() }
    if ($hash -ne $package.Sha256) { throw "$($package.Name) has SHA-256 $hash, not the expected $($package.Sha256)." }

    # Windows' own tar also unpacks ZIP files.
    & "$env:SystemRoot\System32\tar.exe" -xf $archive -C $folder "--strip-components=$($package.Strip)" @($package.Files)
    if ($LASTEXITCODE) { throw "Unpacking $($package.Name) failed." }
    Remove-Item $archive
    if (-not (Test-Path (Join-Path $folder $package.Test))) { throw "$($package.Name) has no $($package.Test)." }
    Set-Content $stamp $package.Version
}
