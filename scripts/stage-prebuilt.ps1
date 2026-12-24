# Create the staging tree of the installer from build archives.
#
# The unsigned archives determine which build each driver comes from. The signed archives only replace the files of a
# driver with signed versions of the same build.

[CmdletBinding()]
param (
    [Parameter(Mandatory)]
    [ValidateSet("Debug", "Release")]
    [string]$Configuration,
    [Parameter(Mandatory)]
    [ValidateSet("x86", "x64")]
    [string]$Platform,
    # Unsigned: sign nothing and ignore the signed archives.
    # TestSigned: use the signed archives, and sign all other drivers locally.
    # Production: stop if a driver is not in the signed archives.
    # xenplus and components are signed locally for TestSigned and Production.
    [Parameter(Mandatory)]
    [ValidateSet("Unsigned", "TestSigned", "Production")]
    [string]$BuildType,
    # Unsigned driver archives. If several archives contain the same driver, the last one is used.
    [Parameter()]
    [string[]]$Drivers = @(
        "$PSScriptRoot\..\input\xenbus.zip",
        "$PSScriptRoot\..\input\xencons.zip",
        "$PSScriptRoot\..\input\xenhid.zip",
        "$PSScriptRoot\..\input\xeniface.zip",
        "$PSScriptRoot\..\input\xennet.zip",
        "$PSScriptRoot\..\input\xenvbd.zip",
        "$PSScriptRoot\..\input\xenvif.zip",
        "$PSScriptRoot\..\input\xenvkbd.zip"
    ),
    # Driver archives signed by Microsoft. They need the unsigned archives of the same builds in -Drivers.
    [Parameter()]
    [string[]]$DriversSigned,
    [Parameter()]
    [string]$Xenplus = "$PSScriptRoot\..\input\xenplus.zip",
    [Parameter()]
    [string]$Xstdvga = "$PSScriptRoot\..\input\xstdvga.zip",
    [Parameter()]
    [string]$XstdvgaSigned,
    [Parameter()]
    [string]$Components = "$PSScriptRoot\..\input\components.zip",
    # The expected SHA-256 hash of each archive, by file name. If omitted, the hashes are only printed.
    [Parameter()]
    [hashtable]$ArchiveHash,
    [Parameter()]
    [string]$StagingRoot = "$PSScriptRoot\..\staging"
)

$ErrorActionPreference = "Stop"

. $PSScriptRoot\..\branding.ps1
. $PSScriptRoot\sign.ps1
Import-Module $PSScriptRoot\artifact.psm1

# specifically use the Windows bsdtar
$tar = Join-Path ([System.Environment]::SystemDirectory) "tar.exe"

$ConfigurationDir = Join-Path $StagingRoot "$Platform\$Configuration"
$DriversDir = Join-Path $ConfigurationDir "drivers"
$XstdvgaDir = Join-Path $ConfigurationDir "xstdvga"
$XenplusDir = Join-Path $ConfigurationDir "xenplus"
$ComponentsDir = Join-Path $ConfigurationDir "components"
$TempDir = Join-Path ([System.IO.Path]::GetTempPath()) "stage-prebuilt-$([guid]::NewGuid())"

function Test-ArchiveHash {
    # Print the hash of an archive. Stop if it is not the one in $ArchiveHash.
    param (
        [Parameter(Mandatory)]
        [string]$Archive
    )

    $name = Split-Path -Leaf $Archive
    $hash = (Get-FileHash -LiteralPath $Archive -Algorithm SHA256).Hash
    Write-Host "$hash  $name"
    if ($Script:ArchiveHash -and $Script:ArchiveHash[$name] -ne $hash) {
        throw "-ArchiveHash has the hash '$($Script:ArchiveHash[$name])' for '$name' instead of '$hash'"
    }
}

function Expand-Artifact {
    # Extract an archive to an empty folder.
    param (
        [Parameter(Mandatory)]
        [string]$Archive,
        [Parameter(Mandatory)]
        [string]$Destination
    )

    if (!(Test-Path -LiteralPath $Archive -PathType Leaf)) {
        throw "Artifact '$Archive' doesn't exist"
    }
    Test-ArchiveHash $Archive

    if (Test-Path -LiteralPath $Destination) {
        Remove-Item -LiteralPath $Destination -Recurse -Force
    }
    New-Item -Path $Destination -ItemType Directory -Force | Out-Null
    & $Script:tar -xf $Archive -C $Destination
    if ($LASTEXITCODE -ne 0) {
        throw "extracting '$Archive' failed with error $LASTEXITCODE"
    }
}

function Copy-SignedDriver {
    # Copy the signed files in the folder of $Catalog over the staged driver, if both are from the same build.
    # Return the staged .cat file, or nothing if the builds differ.
    param (
        [Parameter(Mandatory)]
        [System.IO.FileInfo]$Catalog
    )

    # Microsoft renames the driver folders in some signed archives, so find the driver by the name of its .cat file.
    $staged = @(Get-ChildItem -LiteralPath $Script:ConfigurationDir -File -Recurse -Filter $Catalog.Name)
    if ($staged.Count -ne 1) {
        throw "found $($staged.Count) staged drivers instead of 1 for the signed file '$($Catalog.Name)'"
    }
    $destination = $staged[0].DirectoryName

    # Compare only the files in the signed archive, because not all binaries are submitted to Microsoft. Signing replaces
    # the .cat file, but does not change the hashes of the binaries and the INF.
    $files = Get-ChildItem -LiteralPath $Catalog.DirectoryName -File | `
        Where-Object Extension -in ".sys", ".dll", ".exe", ".inf", ".cat"
    $sameBuild = Compare-Artifact `
        -TrustedPath $destination `
        -ComparePath $Catalog.DirectoryName `
        -Include $files.Name `
        -Exclude *.cat
    if (!$sameBuild) {
        Write-Warning "The signed files of '$($Catalog.BaseName)' are not used, because they are from another build"
        return
    }

    $files | Copy-Item -Destination $destination -Force
    return $staged[0]
}

if ($BuildType -ne "Unsigned" -and !(Get-SignerObject)) {
    throw "-BuildType $BuildType needs a certificate in `$Env:SIGNER"
}

# Delete the old tree first. If a later step fails, the installer cannot be built from old files.
if (Test-Path -LiteralPath $ConfigurationDir) {
    Remove-Item -LiteralPath $ConfigurationDir -Recurse -Force
}
New-Item -Path $DriversDir -ItemType Directory -Force | Out-Null

Write-Host "Build type: $BuildType"
$signedCatalogs = @()
try {
    foreach ($archive in $Drivers) {
        Expand-Artifact -Archive $archive -Destination $TempDir
        $folders = Get-ChildItem -LiteralPath $TempDir -Directory

        # Replace whole drivers, so that no files of an earlier archive remain.
        $folders | `
            Where-Object Name -ne "_manifest" | `
            ForEach-Object { "$DriversDir\$($_.Name)", "$DriversDir\_manifest\$($_.Name).spdx.json" } | `
            Where-Object { Test-Path -LiteralPath $_ } | `
            Remove-Item -Recurse -Force
        $folders | Copy-Item -Destination $DriversDir -Recurse -Force
    }
    if ($Xstdvga) {
        Expand-Artifact -Archive $Xstdvga -Destination $XstdvgaDir
    }

    if ($BuildType -ne "Unsigned") {
        foreach ($archive in @($DriversSigned) + $XstdvgaSigned | Where-Object { $_ }) {
            Expand-Artifact -Archive $archive -Destination $TempDir
            $signedCatalogs += Get-ChildItem -LiteralPath $TempDir -File -Recurse -Filter *.cat | `
                ForEach-Object { Copy-SignedDriver $_ }
        }
    }
}
finally {
    if (Test-Path -LiteralPath $TempDir) {
        Remove-Item -LiteralPath $TempDir -Recurse -Force
    }
}

$unsignedCatalogs = Get-ChildItem -LiteralPath $ConfigurationDir -File -Recurse -Filter *.cat | `
    Where-Object FullName -notin $signedCatalogs.FullName
if ($unsignedCatalogs -and $BuildType -eq "Production") {
    throw "no signed files for these drivers: $($unsignedCatalogs.BaseName -join ', ')"
}
if ($unsignedCatalogs -and $BuildType -eq "TestSigned") {
    Write-Host "Drivers to sign locally: $($unsignedCatalogs.BaseName -join ', ')"
    $files = Get-ChildItem -LiteralPath $unsignedCatalogs.DirectoryName -File | `
        Where-Object Extension -in ".sys", ".dll", ".exe", ".cat"
    Set-SignerFileSignature $files.FullName
}

if ($Xenplus) {
    Expand-Artifact -Archive $Xenplus -Destination $XenplusDir
    if ($BuildType -ne "Unsigned") {
        $files = Get-ChildItem $XenplusDir -File -Recurse -Include *.exe
        Set-SignerFileSignature $files.FullName
    }
}

if ($Components) {
    Expand-Artifact -Archive $Components -Destination $ComponentsDir
    if ($BuildType -ne "Unsigned") {
        $files = Get-ChildItem $ComponentsDir -File -Recurse -Include xeninst.CA.dll, XenClean.exe, XenBootFix.exe
        Set-SignerFileSignature $files.FullName
    }
}
