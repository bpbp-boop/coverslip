# Installs an MSI, opens pictures with the installed viewer, upgrades it while it's open, and removes it again.
# Needs administrator rights.
param([Parameter(Mandatory)][string]$Older, [Parameter(Mandatory)][string]$Msi)
$ErrorActionPreference = 'Stop'
$Older = (Resolve-Path $Older).Path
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

Installer "/i `"$Older`""
Expect (Test-Path "$folder\coverslip-decoder.exe") 'programs are installed'
Expect (Test-Path "$env:ProgramData\Microsoft\Windows\Start Menu\Programs\Coverslip.lnk") 'Start menu shortcut'
$command = (Get-Item 'HKLM:\Software\Classes\Coverslip.Image\shell\open\command').GetValue('')
Expect ($command -eq "`"$folder\coverslip.exe`" `"%1`"") "opens files with $command"
Expect ((Get-Item 'HKLM:\Software\Classes\.webp\OpenWithProgids').GetValueNames() -contains 'Coverslip.Image') 'offered for WebP'
Expect ((Get-Item 'HKLM:\Software\Coverslip\Capabilities\FileAssociations').GetValue('.jxl') -eq 'Coverslip.Image') 'listed in Default apps'
& "$PSScriptRoot\smoke.ps1" -Exe "$folder\coverslip.exe"
Expect (Test-Path "$env:LOCALAPPDATA\Packages\coverslip.decoder") 'sandbox was used'

New-Item 'HKCU:\Software\Coverslip' -Force | Out-Null
Set-ItemProperty 'HKCU:\Software\Coverslip' UpgradeTest 1
$old = (Get-Item "$folder\coverslip.exe").VersionInfo.FileVersion
$open = Start-Process "$folder\coverslip.exe" -PassThru
Start-Sleep 2
Installer "/i `"$Msi`""
$new = (Get-Item "$folder\coverslip.exe").VersionInfo.FileVersion
if (-not $open.HasExited) { Select-String -Path $log -Pattern 'RESTART MANAGER|MSIRM|MSIRESTART|in use|held in use|reboot' | Select-Object -First 40 | ForEach-Object Line }
Expect ($open.HasExited) 'an open viewer is closed by an upgrade'
Expect ([version]$new -gt [version]$old) "upgraded from $old to $new"
Expect ((Get-ItemProperty 'HKCU:\Software\Coverslip').UpgradeTest -eq 1) 'settings survive an upgrade'
& "$PSScriptRoot\smoke.ps1" -Exe "$folder\coverslip.exe"

Installer "/x `"$Msi`""
Expect (-not (Test-Path $folder)) 'programs are removed'
Expect (-not (Test-Path 'HKLM:\Software\Coverslip')) 'registration is removed'
Expect (-not (Test-Path 'HKLM:\Software\Classes\Coverslip.Image')) 'file type is removed'
Expect (-not (Test-Path 'HKCU:\Software\Coverslip')) 'settings are removed'
Expect (-not (Test-Path "$env:LOCALAPPDATA\Packages\coverslip.decoder")) 'sandbox profile is removed'
