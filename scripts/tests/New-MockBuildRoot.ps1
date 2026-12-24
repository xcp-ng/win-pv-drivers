# Copy the build scripts and the installer sources to a new folder, with a mock branding.ps1.
#
# branding.ps1 sets the certificate, and XenDrivers.wixproj always reads the staging folder next to it. A separate folder
# is therefore needed to build from mock archives without changing the staging and output folders of the repository, and
# without using its certificate.

[CmdletBinding()]
param (
    [Parameter(Mandatory)]
    [string]$Path,
    # The output folder of New-MockArchives.ps1, which contains the certificate.
    [Parameter()]
    [string]$MockDir = "$PSScriptRoot\..\..\input\mock"
)

$ErrorActionPreference = "Stop"

$repository = Convert-Path "$PSScriptRoot\..\.."
$signer = Convert-Path "$MockDir\certificates\local.pfx"
$Path = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path)
if (Test-Path -LiteralPath $Path) {
    throw "'$Path' already exists"
}

New-Item -Path "$Path\scripts", "$Path\installer" -ItemType Directory -Force | Out-Null
Copy-Item `
    -Path "$repository\build-installer.ps1", "$repository\Directory.Packages.props", "$repository\global.json" `
    -Destination $Path
Copy-Item -Path "$repository\scripts\*.ps1", "$repository\scripts\*.psm1" -Destination "$Path\scripts"
Copy-Item -LiteralPath "$repository\extras", "$repository\testsign" -Destination $Path -Recurse

# genfiles.ps1 creates Branding.wxi from branding.ps1.
Copy-Item `
    -Path "$repository\installer\*.wxs", "$repository\installer\*.wxl", "$repository\installer\*.wxi", `
    "$repository\installer\XenDrivers.wixproj" `
    -Exclude Branding.wxi `
    -Destination "$Path\installer"
foreach ($folder in "branding", "Drivers", "scripts", "UI") {
    Copy-Item -LiteralPath "$repository\installer\$folder" -Destination "$Path\installer" -Recurse
}

# Use the WiX packages of the repository instead of copying them.
$nuget = Get-Content -Raw -LiteralPath "$repository\nuget.config"
Set-Content -LiteralPath "$Path\nuget.config" -Value $nuget.Replace(".\deps\wix", "$repository\deps\wix")

# The upgrade codes differ from the ones of real installers, so that Windows does not treat them as the same product.
Set-Content -LiteralPath "$Path\branding.ps1" -Encoding UTF8 -Value @"
`$Env:VENDOR_KEY = 'MockBuild'
`$Env:VENDOR_PREFIX = 'MK'
`$Env:VENDOR_DEVICE_ID = ''
`$Env:VENDOR_NAME = 'win-pvdrivers mock build'
`$Env:PRODUCT_NAME = 'Mock build, do not install'
`$Env:COPYRIGHT = 'Mock build'
`$PackageVersions = @{
    Product = '0.0.1.0'
    xstdvga = '0.0.1.0'
}
`$Env:MSI_UPGRADE_CODE_X86 = '{2B0E6B0E-5D0C-4E0B-9B57-6C0B8E7E3A11}'
`$Env:MSI_UPGRADE_CODE_X64 = '{8A4F0C52-91D3-4B7E-A6F5-3D1C2E9B7F22}'
`$Env:TIMESTAMP_SERVER = ''
`$Env:SIGNER = '$($signer.Replace("'", "''"))'
"@
