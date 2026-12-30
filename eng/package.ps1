# Makes the MSI and the portable ZIP in dist from the programs in build.
param([string]$Version = '0.0.0')
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$build = Join-Path $root 'build'
$payload = Join-Path $build 'payload'
$dist = Join-Path $root 'dist'
Remove-Item $payload, $dist -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $payload, $dist | Out-Null
Copy-Item "$build\coverslip.exe", "$build\coverslip-decoder.exe", "$build\vcruntime140.dll" $payload
Copy-Item "$root\LICENSE" "$payload\LICENSE.txt"
Copy-Item "$root\THIRD-PARTY-NOTICES.txt" $payload

# The file types to register come from the viewer's own list, so the two can't drift apart.
$source = Get-Content "$root\app\files.blood" -Raw
if ($source -notmatch '(?s)const EXTENSIONS:[^\n]*?=\s*\[(.*?)\]') { throw 'No EXTENSIONS in app\files.blood.' }
$extensions = [regex]::Matches($Matches[1], '"(\w+)"') | ForEach-Object { $_.Groups[1].Value }
if ($extensions.Count -lt 20) { throw "Only $($extensions.Count) file types found." }
$values = foreach ($extension in $extensions) {
    "      <RegistryValue Root=`"HKLM`" Key=`"Software\Classes\.$extension\OpenWithProgids`" Name=`"Coverslip.Image`" Value=`"`" Type=`"string`" />"
    "      <RegistryValue Root=`"HKLM`" Key=`"Software\Coverslip\Capabilities\FileAssociations`" Name=`".$extension`" Value=`"Coverslip.Image`" Type=`"string`" />"
}
New-Item -ItemType Directory -Force "$build\obj" | Out-Null
Set-Content "$build\obj\FileTypes.wxs" @"
<Wix xmlns="http://wixtoolset.org/schemas/v4/wxs">
  <Fragment>
    <Component Id="FileTypes" Directory="INSTALLFOLDER" Guid="5F0C8B1E-7B0B-4C57-9C1D-6C2B1E0A9D42">
      <RegistryValue Root="HKLM" Key="Software\Coverslip" Name="FileTypes" Value="1" Type="integer" KeyPath="yes" />
$($values -join "`n")
    </Component>
  </Fragment>
</Wix>
"@ -Encoding ascii

$name = "coverslip-$Version-windows-x64"
dotnet build "$root\installer\Coverslip.wixproj" --configuration Release --nologo "-p:ProductVersion=$Version" "-p:OutputName=$name" "-p:OutputPath=$dist\"
if ($LASTEXITCODE) { throw 'The installer did not build.' }
if (-not (Test-Path "$dist\$name.msi")) { throw "No $name.msi was made." }
Compress-Archive -Path "$payload\*" -DestinationPath "$dist\$name-portable.zip" -CompressionLevel Optimal
Get-ChildItem $dist | Select-Object Name, Length
