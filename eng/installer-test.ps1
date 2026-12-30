# Installs the MSI in dist, opens pictures with the installed viewer and removes it again. Needs administrator rights.
param([Parameter(Mandatory)][string]$Msi)
$ErrorActionPreference = 'Stop'
$Msi = (Resolve-Path $Msi).Path
$log = Join-Path ([IO.Path]::GetTempPath()) 'coverslip-installer.log'
$folder = "$env:ProgramFiles\Coverslip"

function Installer([string]$arguments) {
    $process = Start-Process msiexec.exe -ArgumentList "$arguments /quiet /norestart /l*v `"$log`"" -Wait -PassThru
    if ($process.ExitCode) { Get-Content $log -Tail 60; throw "msiexec $arguments failed with exit code $($process.ExitCode)." }
}
function Expect([bool]$condition, [string]$what) {
    if (-not $condition) { throw "Failed: $what" }
    "ok: $what"
}

Installer "/i `"$Msi`""
Expect (Test-Path "$folder\coverslip-decoder.exe") 'programs are installed'
Expect (Test-Path "$env:ProgramData\Microsoft\Windows\Start Menu\Programs\Coverslip.lnk") 'Start menu shortcut'
$command = (Get-Item 'HKLM:\Software\Classes\Coverslip.Image\shell\open\command').GetValue('')
Expect ($command -eq "`"$folder\coverslip.exe`" `"%1`"") "opens files with $command"
Expect ((Get-Item 'HKLM:\Software\Classes\.webp\OpenWithProgids').GetValueNames() -contains 'Coverslip.Image') 'offered for WebP'
Expect ((Get-Item 'HKLM:\Software\Coverslip\Capabilities\FileAssociations').GetValue('.jxl') -eq 'Coverslip.Image') 'listed in Default apps'
& "$PSScriptRoot\smoke.ps1" -Exe "$folder\coverslip.exe"
Expect (Test-Path "$env:LOCALAPPDATA\Packages\coverslip.decoder") 'sandbox was used'

Installer "/x `"$Msi`""
Expect (-not (Test-Path $folder)) 'programs are removed'
Expect (-not (Test-Path 'HKLM:\Software\Coverslip')) 'registration is removed'
Expect (-not (Test-Path 'HKLM:\Software\Classes\Coverslip.Image')) 'file type is removed'
Expect (-not (Test-Path 'HKCU:\Software\Coverslip')) 'settings are removed'
Expect (-not (Test-Path "$env:LOCALAPPDATA\Packages\coverslip.decoder")) 'sandbox profile is removed'
