# Check that an installer of the given build type can be built from the staging tree. Stop at the first problem.
#
# This script does not depend on how the staging tree was created, so it also detects files that were changed after
# staging.

[CmdletBinding()]
param (
    [Parameter(Mandatory)]
    [ValidateSet("Debug", "Release")]
    [string]$Configuration,
    [Parameter(Mandatory)]
    [ValidateSet("x86", "x64")]
    [string]$Platform,
    # Unsigned: signatures are not checked.
    # TestSigned: each driver is signed by Microsoft or with the certificate in $Env:SIGNER.
    # Production: each driver is signed by Microsoft, and all files are from attested builds.
    [Parameter(Mandatory)]
    [ValidateSet("Unsigned", "TestSigned", "Production")]
    [string]$BuildType,
    # The GitHub repository that must have created the attestations.
    [Parameter()]
    [string]$Repository = "xcp-ng/win-pv-drivers",
    [Parameter()]
    [string]$StagingRoot = "$PSScriptRoot\..\staging"
)

$ErrorActionPreference = "Stop"

. $PSScriptRoot\..\branding.ps1
. $PSScriptRoot\sign.ps1
Import-Module $PSScriptRoot\artifact.psm1

# Windows Hardware Driver Verification
$DriverVerificationOid = "1.3.6.1.4.1.311.10.3.5"

$ConfigurationDir = Join-Path $StagingRoot "$Platform\$Configuration"
$LocalSigner = Get-SignerObject
if ($BuildType -ne "Unsigned" -and !$LocalSigner) {
    throw "-BuildType $BuildType needs a certificate in `$Env:SIGNER"
}

function Get-CommonSigner {
    # Return the signer of the given files: "none", "local", or the subject of another certificate. Stop if the files have
    # different signers. Only the primary signature of each file is considered.
    param (
        [Parameter(Mandatory)]
        [string[]]$Path
    )

    $signers = foreach ($file in $Path) {
        $signature = Get-AuthenticodeSignature -LiteralPath $file
        if ($signature.Status -eq "HashMismatch") {
            throw "'$file' was changed after it was signed"
        }

        # Windows also finds signatures in the catalogs installed on this machine. They are not part of the staging tree.
        if (!$signature.SignerCertificate -or $signature.SignatureType -eq "Catalog") {
            "none"
        }
        elseif ($signature.SignerCertificate.Thumbprint -eq $Script:LocalSigner.Thumbprint) {
            "local"
        }
        else {
            $signature.SignerCertificate.Subject
        }
    }

    $signers = @($signers | Sort-Object -Unique)
    if ($signers.Count -ne 1) {
        throw "these files have different signers ($($signers -join '; ')): $($Path -join ', ')"
    }
    return $signers[0]
}

function Test-BuildCatalog {
    # Compare a folder with the CSV catalog of its build, and check the attestation of the catalog for Production. Local
    # builds have no catalog, so it is optional for the other types.
    param (
        [Parameter(Mandatory)]
        [string]$Name,
        [Parameter(Mandatory)]
        [string]$Path
    )

    $catalog = "$Path\$Name.csv"
    if ($Script:BuildType -ne "Production" -and !(Test-Path -LiteralPath $catalog)) {
        return
    }

    $differences = Test-ArtifactCatalog `
        -TrustedCatalog @(Import-Csv -LiteralPath $catalog) `
        -ComparePath $Path `
        -CatalogPrefix .\ `
        -Include *.sys, *.dll, *.exe, *.inf
    if ($differences) {
        $files = $differences.Path | Sort-Object -Unique
        throw "these files do not match '$catalog': $($files -join ', ')"
    }

    if ($Script:BuildType -eq "Production") {
        $source = gh.exe attestation verify $catalog `
            --repo $Script:Repository `
            --deny-self-hosted-runners `
            --format json `
            --jq ".[].verificationResult.signature.certificate | .sourceRepositoryRef, .sourceRepositoryDigest"
        if ($LASTEXITCODE -ne 0) {
            throw "'$catalog' is not attested"
        }
        Write-Host "${Name}: built from $source"
    }
}

function Test-DriverReadiness {
    param (
        [Parameter(Mandatory)]
        [string]$Name,
        [Parameter(Mandatory)]
        [string]$Path,
        [Parameter(Mandatory)]
        [string]$Sbom
    )

    $catalog = "$Path\$Name.cat"
    $inf = "$Path\$Name.inf"
    $binaries = Get-ChildItem -LiteralPath $Path -File | `
        Where-Object Extension -in ".sys", ".dll", ".exe"
    $symbols = $binaries | ForEach-Object { "$Path\$($_.BaseName).pdb" }
    $missing = @($catalog, $inf, $Sbom) + $symbols | Where-Object { !(Test-Path -LiteralPath $_) }
    if ($missing) {
        throw "driver '$Name' needs these files: $($missing -join ', ')"
    }

    if ($Script:BuildType -ne "Unsigned") {
        # Compress-DriverCabinet.ps1 does not submit xencontrol.dll to Microsoft.
        $signedBinaries = $binaries | Where-Object Name -ne "xencontrol.dll"
        $signer = Get-CommonSigner (@($catalog) + $signedBinaries.FullName)
        Write-Host "${Name}: signer is $signer"

        if ($Script:BuildType -eq "Production" -or $signer -ne "local") {
            signtool.exe verify /q /kp /u $Script:DriverVerificationOid /c $catalog $inf $signedBinaries.FullName
            if ($LASTEXITCODE -ne 0) {
                throw "driver '$Name' has no valid Microsoft signature. Its signer is '$signer'"
            }
        }
    }

    Test-BuildCatalog -Name $Name -Path $Path
}

function Test-ApplicationReadiness {
    param (
        [Parameter(Mandatory)]
        [string]$Name,
        # The files that stage-prebuilt.ps1 signs.
        [Parameter(Mandatory)]
        [string[]]$SignedFiles
    )

    $path = "$Script:ConfigurationDir\$Name"
    $files = Get-ChildItem $path -File -Recurse -Include $SignedFiles
    if (!$files) {
        throw "'$path' doesn't contain $($SignedFiles -join ', ')"
    }

    if ($Script:BuildType -ne "Unsigned") {
        $signer = Get-CommonSigner $files.FullName
        Write-Host "${Name}: signer is $signer"
        if ($signer -eq "none") {
            throw "'$Name' is not signed"
        }
    }

    Test-BuildCatalog -Name $Name -Path $path
}

Write-Host "Build type: $BuildType"
foreach ($name in "xenbus", "xencons", "xenhid", "xeniface", "xennet", "xenvbd", "xenvif", "xenvkbd") {
    Test-DriverReadiness `
        -Name $name `
        -Path "$ConfigurationDir\drivers\$name" `
        -Sbom "$ConfigurationDir\drivers\_manifest\$name.spdx.json"
}
Test-DriverReadiness `
    -Name xstdvga `
    -Path "$ConfigurationDir\xstdvga" `
    -Sbom "$ConfigurationDir\xstdvga\_manifest\xstdvga.spdx.json"
Test-ApplicationReadiness -Name xenplus -SignedFiles *.exe
Test-ApplicationReadiness -Name components -SignedFiles xeninst.CA.dll, XenClean.exe, XenBootFix.exe

if ($BuildType -eq "Production") {
    Write-Host "Check that each driver was built from the intended commit. Builds of any branch can be attested."
}
