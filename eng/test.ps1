param(
    [string]$Blood = "$PSScriptRoot\..\.tools\blood\bin\blood.exe",
    [string]$Clang = "$PSScriptRoot\..\.tools\llvm\bin\clang.exe"
)
$ErrorActionPreference = 'Stop'
$env:BLOOD_CC = (Resolve-Path $Clang).Path
$compiler = (Resolve-Path $Blood).Path
Push-Location (Split-Path $PSScriptRoot)
try {
    & $compiler test --frozen
    if ($LASTEXITCODE) { throw 'Blood tests failed.' }
} finally { Pop-Location }
