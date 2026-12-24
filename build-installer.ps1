[CmdletBinding()]
param (
    [Parameter()]
    [string]$Target = "Rebuild",
    [Parameter(Mandatory)]
    [ValidateSet("Debug", "Release")]
    [string]$Configuration,
    [Parameter(Mandatory)]
    [ValidateSet("x86", "x64")]
    [string]$Platform,
    # The type of the staged files, as given to stage-prebuilt.ps1. The MSI is signed unless the type is Unsigned.
    [Parameter(Mandatory)]
    [ValidateSet("Unsigned", "TestSigned", "Production")]
    [string]$BuildType,
    [Parameter()]
    [switch]$StageLocal,
    [Parameter()]
    [string]$OutDir = "$PSScriptRoot\output",
    [Parameter()]
    [switch]$ExportCertificate,
    [Parameter()]
    [switch]$ExportSymbols,
    [Parameter()]
    [switch]$ExportExtras,
    [Parameter()]
    [string]$ReleaseTag,
    [Parameter()]
    [switch]$NoBuild,
    [Parameter()]
    [switch]$Sbom,
    [Parameter()]
    [switch]$ExportCatalog,
    [Parameter()]
    [switch]$Zip,
    [Parameter()]
    [switch]$Iso
)

$ErrorActionPreference = "Stop"

if ($StageLocal -and $NoBuild) {
    throw "-StageLocal replaces the staged files that the existing installer was built from, so it can't be used with -NoBuild"
}

. $PSScriptRoot\branding.ps1
. $PSScriptRoot\scripts\branding-generic.ps1
. $PSScriptRoot\scripts\sign.ps1

$Script:StagingDir = "$PSScriptRoot\staging\$Platform\$Configuration"
$Script:DriversDir = "$StagingDir\drivers"
$Script:ComponentsDir = "$StagingDir\components"
$Script:XenplusDir = "$StagingDir\xenplus"
$Script:XstdvgaDir = "$StagingDir\xstdvga"

function Export-Package {
    New-Item -Path $Script:PackageDir -ItemType Directory -Force
    Copy-Item `
        -Path "$PSScriptRoot\installer\bin\$Script:Platform\$Script:Configuration\en-US\*" `
        -Exclude *.wixpdb `
        -Destination $Script:PackageDir\ `
        -Force
}

function Export-XenClean {
    $XenCleanDir = "$Script:PackageDir\XenClean"
    New-Item -Path $XenCleanDir -ItemType Directory -Force
    Copy-Item `
        -Path "$Script:ComponentsDir\XenClean\*" `
        -Include *.exe `
        -Destination $XenCleanDir\ `
        -Force
}

function Export-XenBootFix {
    $XenBootFixDir = "$Script:PackageDir\XenBootFix"
    New-Item -Path $XenBootFixDir -ItemType Directory -Force
    Copy-Item `
        -Path "$Script:ComponentsDir\XenBootFix\*" `
        -Include *.exe `
        -Destination $XenBootFixDir\ `
        -Force
}

function Export-Sbom {
    $SbomDir = "$Script:VersionDir\sbom"
    New-Item -Path $SbomDir -ItemType Directory -Force | Out-Null

    # SBOMs of the Xen drivers are produced by build-drivers.ps1 and staged in _manifest with the drivers.
    # Each one is named after the INF of its driver.
    foreach ($Inf in Get-ChildItem -Path "$Script:DriversDir\*\*.inf") {
        Copy-Item -LiteralPath "$Script:DriversDir\_manifest\$($Inf.BaseName).spdx.json" -Destination $SbomDir\ -Force
    }

    # SBOMs of prebuilt inputs that may not provide one.
    $OptionalSboms = [ordered]@{
        "xstdvga.spdx.json" = "$Script:XstdvgaDir\_manifest\xstdvga.spdx.json"
        "wix.spdx.json"     = "$PSScriptRoot\deps\wix\_manifest\spdx_2.2\manifest.spdx.json"
    }
    foreach ($entry in $OptionalSboms.GetEnumerator()) {
        if (Test-Path -LiteralPath $entry.Value -PathType Leaf) {
            Copy-Item -LiteralPath $entry.Value -Destination "$SbomDir\$($entry.Key)" -Force
        }
        else {
            Write-Warning "$($entry.Value) doesn't exist, skipping $($entry.Key)"
        }
    }

    $SbomComponents = @(
        [PSCustomObject]@{
            ComponentName = "XenDriverUtils"
            SourcePath    = "$PSScriptRoot\XenDriverUtils"
            BinaryPath    = "$Script:ComponentsDir\XenDriverUtils"
            Version       = (Get-PackageVersion Product)
        }
        [PSCustomObject]@{
            ComponentName = "XenClean"
            SourcePath    = "$PSScriptRoot\XenClean"
            BinaryPath    = "$Script:ComponentsDir\XenClean"
            Version       = (Get-PackageVersion XenClean)
        }
        [PSCustomObject]@{
            ComponentName = "XenBootFix"
            SourcePath    = "$PSScriptRoot\XenBootFix"
            BinaryPath    = "$Script:ComponentsDir\XenBootFix"
            Version       = (Get-PackageVersion XenBootFix)
        }
        [PSCustomObject]@{
            ComponentName = "xenplus"
            SourcePath    = "$PSScriptRoot\xenplus"
            BinaryPath    = $Script:XenplusDir
            Version       = (Get-PackageVersion xenplus)
        }
        [PSCustomObject]@{
            ComponentName = "DriverInstallCustomAction"
            SourcePath    = "$PSScriptRoot\DriverInstallCustomAction"
            BinaryPath    = "$Script:ComponentsDir\DriverInstallCustomAction"
            Version       = (Get-PackageVersion Product)
        }
        [PSCustomObject]@{
            ComponentName = "win-pv-drivers-installer"
            SourcePath    = "$PSScriptRoot\installer"
            BinaryPath    = "$PSScriptRoot\installer\bin\$Script:Platform\$Script:Configuration\en-US"
            Version       = (Get-PackageVersion Product)
        }
    )

    foreach ($component in $SbomComponents) {
        $SbomPath = "$SbomDir\$($component.ComponentName).spdx.json"
        $ManifestDir = "$SbomDir\$($component.ComponentName)"
        $GeneratedSbomPath = "$ManifestDir\_manifest\spdx_2.2\manifest.spdx.json"
        Remove-Item -Path $SbomPath -Force -ErrorAction SilentlyContinue
        Remove-Item -Path $ManifestDir -Recurse -Force -ErrorAction SilentlyContinue
        New-Item -Path $ManifestDir -ItemType Directory -Force | Out-Null

        $sbomArgs = @(
            "generate",
            "-b", $component.BinaryPath,
            "-bc", $component.SourcePath,
            "-m", $ManifestDir,
            "-D", "true",
            "-ps", $Env:VENDOR_NAME,
            "-pn", $component.ComponentName,
            "-pv", $component.Version,
            "-V", "error"
        )

        try {
            & sbom.exe @sbomArgs
            if ($LASTEXITCODE -ne 0) {
                throw "sbom-tool for $($component.ComponentName) failed with error $LASTEXITCODE"
            }
            if (-not (Test-Path -LiteralPath $GeneratedSbomPath -PathType Leaf)) {
                throw "sbom-tool did not produce $GeneratedSbomPath"
            }
            Copy-Item -LiteralPath $GeneratedSbomPath -Destination $SbomPath -Force
        }
        finally {
            Remove-Item -Path $ManifestDir -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

function Export-Catalog {
    $CatalogDir = "$Script:VersionDir\catalogs"
    New-Item -Path $CatalogDir -ItemType Directory -Force | Out-Null

    # Catalogs are created by the GitHub Actions builds.
    # The attestation covers the exact file contents, so copy the catalogs unmodified.

    # The catalog of each driver is next to its INF and has the same name.
    foreach ($Inf in Get-ChildItem -Path "$Script:DriversDir\*\*.inf") {
        Copy-Item -LiteralPath "$($Inf.DirectoryName)\$($Inf.BaseName).csv" -Destination $CatalogDir\ -Force
    }
    Copy-Item -LiteralPath "$Script:XstdvgaDir\xstdvga.csv" -Destination $CatalogDir\ -Force
    Copy-Item -LiteralPath "$Script:XenplusDir\xenplus.csv" -Destination $CatalogDir\ -Force
    Copy-Item -LiteralPath "$Script:ComponentsDir\components.csv" -Destination $CatalogDir\ -Force
}

function Export-Symbols {
    $SymbolDir = "$Script:VersionDir\symbols"
    New-Item -Path $SymbolDir -ItemType Directory -Force

    Copy-Item `
        -Path "$PSScriptRoot\installer\bin\$Script:Platform\$Script:Configuration\en-US\*" `
        -Filter *.wixpdb `
        -Destination $SymbolDir\ `
        -Force

    $DriversSymbolDir = "$Script:VersionDir\symbols\drivers"
    New-Item -Path $DriversSymbolDir -ItemType Directory -Force
    Copy-Item `
        -Path "$Script:DriversDir\*\*" `
        -Filter *.pdb `
        -Destination $DriversSymbolDir\ `
        -Force

    $CustomActionSymbolDir = "$SymbolDir\DriverInstallCustomAction"
    New-Item -Path $CustomActionSymbolDir -ItemType Directory -Force
    Copy-Item `
        -Path "$Script:ComponentsDir\DriverInstallCustomAction\*" `
        -Filter *.pdb `
        -Destination $CustomActionSymbolDir\ `
        -Force

    $XenCleanSymbolDir = "$SymbolDir\XenClean"
    New-Item -Path $XenCleanSymbolDir -ItemType Directory -Force
    Copy-Item `
        -Path "$Script:ComponentsDir\XenClean\*" `
        -Filter *.pdb `
        -Destination $XenCleanSymbolDir\ `
        -Force

    $XenBootFixSymbolDir = "$SymbolDir\XenBootFix"
    New-Item -Path $XenBootFixSymbolDir -ItemType Directory -Force
    Copy-Item `
        -Path "$Script:ComponentsDir\XenBootFix\*" `
        -Include *.pdb `
        -Destination $XenBootFixSymbolDir\ `
        -Force

    $XenplusSymbolDir = "$SymbolDir\xenplus"
    New-Item -Path $XenplusSymbolDir -ItemType Directory -Force
    Copy-Item `
        -Path "$Script:XenplusDir\*" `
        -Include *.pdb `
        -Destination $XenplusSymbolDir\ `
        -Force

    $XstdvgaSymbolDir = "$SymbolDir\xstdvga"
    New-Item -Path $XstdvgaSymbolDir -ItemType Directory -Force
    Copy-Item `
        -Path "$Script:XstdvgaDir\*" `
        -Include *.pdb `
        -Destination $XstdvgaSymbolDir\ `
        -Force

    # Copying *.pdb succeeds even if there are none.
    foreach ($Dir in Get-ChildItem -LiteralPath $SymbolDir -Directory) {
        if (!(Get-ChildItem -LiteralPath $Dir.FullName -Filter *.pdb)) {
            throw "No symbols were staged for $($Dir.Name)"
        }
    }
}

function Export-Extras {
    $ExtrasDir = "$Script:VersionDir\extras"
    New-Item -Path $ExtrasDir -ItemType Directory -Force
    Copy-Item -Path "$PSScriptRoot\extras\*" -Destination $ExtrasDir\ -Force
}

function Export-TestCertificate {
    $TestsignDir = "$Script:VersionDir\testsign"

    New-Item -Path $TestsignDir -ItemType Directory -Force
    Copy-Item -Path "$PSScriptRoot\testsign\install.ps1" -Destination $TestsignDir\ -Force
    Export-SignerCertificate -OutDir $TestsignDir
}

function Export-Zip {
    # Compress-Archive (and .NET zip support in general) has a bug that causes path separators to be non-compliant:
    # https://learn.microsoft.com/en-us/dotnet/framework/migration-guide/mitigation-ziparchiveentry-fullname-path-separator
    # So use Windows's bsdtar instead.
    $tar = Join-Path ([System.Environment]::SystemDirectory) "tar.exe"
    Push-Location $Script:OutDir
    try {
        & $tar --format zip -cf "$Script:OutDir\$Script:ReleaseTag.zip" $Script:ReleaseTag
        if ($LASTEXITCODE -ne 0) {
            throw "tar failed with error $LASTEXITCODE"
        }
    }
    finally {
        Pop-Location
    }
}

function Export-Iso {
    & "$PSScriptRoot\scripts\New-IsoImage.ps1" `
        -Path $Script:VersionDir `
        -ImageFilePath "$Script:OutDir\$Script:ReleaseTag.iso" `
        -VolumeLabel $Script:ReleaseTag
}

if ($StageLocal) {
    & "$PSScriptRoot\scripts\prestage.ps1" -Configuration $Configuration -Platform $Platform
    & "$PSScriptRoot\scripts\stage-prebuilt.ps1" `
        -Configuration $Configuration `
        -Platform $Platform `
        -BuildType $BuildType `
        -Drivers .\input\local-drivers.zip `
        -Components .\input\local-components.zip `
        -Xenplus .\input\local-xenplus.zip `
        -Xstdvga .\input\local-xstdvga.zip
}

if (!$NoBuild) {
    & "$PSScriptRoot\scripts\Test-StagingReadiness.ps1" `
        -Configuration $Configuration `
        -Platform $Platform `
        -BuildType $BuildType

    msbuild.exe `
        "$PSScriptRoot\installer\XenDrivers.wixproj" `
        /restore `
        /p:Configuration=$Configuration `
        /p:Platform=$Platform `
        /p:SignInstaller=$($BuildType -ne "Unsigned")
    if ($LASTEXITCODE -ne 0) {
        throw "MSBuild failed with error $LASTEXITCODE"
    }
}

if ([string]::IsNullOrEmpty($ReleaseTag)) {
    $Script:ReleaseTag = "xcpng-winpv-$(Get-PackageVersion Product)-$Configuration-$Platform"
    if ($BuildType -ne "Production") {
        $Script:ReleaseTag += "-$($BuildType.ToLowerInvariant())"
    }
}
if ($Env:GITHUB_ACTIONS) {
    Add-Content -Path $Env:GITHUB_OUTPUT -Value "ReleaseTag=$ReleaseTag" -Force
    Add-Content -Path $Env:GITHUB_STEP_SUMMARY -Value "ReleaseTag: ``$ReleaseTag``" -Force
}

$Script:VersionDir = "$OutDir\$ReleaseTag"
Remove-Item -Path $VersionDir -Force -Recurse -ErrorAction SilentlyContinue
if ($Target -ine "Clean") {
    $Script:PackageDir = "$VersionDir\package"

    Export-Package
    Export-XenClean
    Export-XenBootFix

    if ($Sbom) {
        Export-Sbom
    }

    if ($ExportCatalog) {
        Export-Catalog
    }

    if ($ExportExtras) {
        Export-Extras
    }

    if ($ExportCertificate) {
        Export-TestCertificate
    }

    if ($ExportSymbols) {
        Export-Symbols
    }

    if ($Zip) {
        Export-Zip
    }

    if ($Iso) {
        Export-Iso
    }
}
