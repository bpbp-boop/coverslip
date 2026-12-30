# Signs and timestamps files with the certificate that Connect-SimplySign.ps1 found.
param([Parameter(Mandatory)][string[]]$Files)
$ErrorActionPreference = 'Stop'
if (-not $env:CERTUM_CERT_THUMBPRINT) { throw 'No signing certificate is connected.' }
$signTool = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\*\x64\signtool.exe" |
    Sort-Object FullName -Descending | Select-Object -First 1
if (-not $signTool) { throw 'SignTool was not found.' }
foreach ($file in $Files) {
    & $signTool.FullName sign /sha1 $env:CERTUM_CERT_THUMBPRINT /fd sha256 /tr http://time.certum.pl /td sha256 $file
    if ($LASTEXITCODE) { throw "Signing $file failed." }
    & $signTool.FullName verify /pa /all $file
    if ($LASTEXITCODE) { throw "The signature of $file is not valid." }
}
