# Create small input archives that replace the real build archives in tests of the build scripts.
#
# The archives have the layouts and file names of the real ones, and contain every file that staging, the readiness check
# and the installer build read. The binaries are valid PE files that do nothing. They can be hashed and signed, but not
# installed or loaded. All binaries are x64.
#
# The archives come from two mock builds, 1 and 2, whose files all have different hashes. README.md describes the output.

[CmdletBinding()]
param (
    # An existing folder is replaced if this script created it.
    [Parameter()]
    [string]$OutDir = "$PSScriptRoot\..\..\input\mock"
)

$ErrorActionPreference = "Stop"

Import-Module $PSScriptRoot\..\artifact.psm1

# specifically use the Windows bsdtar
$tar = Join-Path ([System.Environment]::SystemDirectory) "tar.exe"

# The binaries of each driver package. The INF, .cat file, symbols and other files are derived from them.
$DriverBinaries = [ordered]@{
    xenbus   = "xen.sys", "xenbus.sys", "xenfilt.sys", "xenbus_monitor.exe"
    xencons  = "xencons.sys", "xencons_monitor.exe", "xencons_tty.exe"
    xenhid   = , "xenhid.sys"
    xeniface = "xeniface.sys", "xenagent.exe", "xencontrol.dll"
    xennet   = , "xennet.sys"
    xenvbd   = "xenvbd.sys", "xencrsh.sys"
    xenvif   = , "xenvif.sys"
    xenvkbd  = , "xenvkbd.sys"
    xstdvga  = , "xstdvga.sys"
}
# The drivers whose projects create .map files.
$DriversWithMaps = "xenbus", "xeniface", "xennet", "xenvbd", "xenvif"
$XenDrivers = @($DriverBinaries.Keys | Where-Object { $_ -ne "xstdvga" })

$ApplicationFiles = @{
    xenplus    = @(
        "appsettings.dist.json"
        "xenplus.exe"
        "xenplus.pdb"
        "xenplus_lib.pdb"
        "xenplus_session.exe"
        "xenplus_session.pdb"
    )
    components = @(
        "DriverInstallCustomAction\Copy-XenVifSettings.ps1"
        "DriverInstallCustomAction\CustomAction.config"
        "DriverInstallCustomAction\System.Buffers.dll"
        "DriverInstallCustomAction\System.Memory.dll"
        "DriverInstallCustomAction\System.Numerics.Vectors.dll"
        "DriverInstallCustomAction\System.Runtime.CompilerServices.Unsafe.dll"
        "DriverInstallCustomAction\WixToolset.Dtf.WindowsInstaller.dll"
        "DriverInstallCustomAction\xdutils.dll"
        "DriverInstallCustomAction\xdutils.pdb"
        "DriverInstallCustomAction\xeninst.CA.dll"
        "DriverInstallCustomAction\xeninst.dll"
        "DriverInstallCustomAction\xeninst.pdb"
        "XenBootFix\XenBootFix.exe"
        "XenBootFix\XenBootFix.pdb"
        "XenClean\xdutils.pdb"
        "XenClean\XenClean.exe"
        "XenClean\XenClean.pdb"
        "XenDriverUtils\System.Buffers.dll"
        "XenDriverUtils\System.Memory.dll"
        "XenDriverUtils\System.Numerics.Vectors.dll"
        "XenDriverUtils\System.Runtime.CompilerServices.Unsafe.dll"
        "XenDriverUtils\xdutils.dll"
        "XenDriverUtils\xdutils.pdb"
    )
}

function New-MockCertificate {
    # Create a self-signed code signing certificate in a .pfx file without a password. The certificate stores of the user
    # are not changed.
    param (
        [Parameter(Mandatory)]
        [string]$Subject,
        [Parameter(Mandatory)]
        [string]$Path
    )

    $key = [System.Security.Cryptography.RSACng]::new(2048)
    try {
        $request = [System.Security.Cryptography.X509Certificates.CertificateRequest]::new(
            [System.Security.Cryptography.X509Certificates.X500DistinguishedName]::new($Subject),
            $key,
            [System.Security.Cryptography.HashAlgorithmName]::SHA256,
            [System.Security.Cryptography.RSASignaturePadding]::Pkcs1)

        # Set-AuthenticodeSignature rejects certificates without the code signing usage.
        $usages = [System.Security.Cryptography.OidCollection]::new()
        $usages.Add([System.Security.Cryptography.Oid]::new("1.3.6.1.5.5.7.3.3")) | Out-Null
        $request.CertificateExtensions.Add(
            [System.Security.Cryptography.X509Certificates.X509EnhancedKeyUsageExtension]::new($usages, $false))

        $now = [System.DateTimeOffset]::Now
        $certificate = $request.CreateSelfSigned($now.AddDays(-1), $now.AddYears(1))
        [System.IO.File]::WriteAllBytes($Path, $certificate.Export("Pfx"))
        $certificate.Dispose()
    }
    finally {
        $key.Dispose()
    }
}

function New-MockBinary {
    # Create a PE32+ file with one section. The section contains code that returns an error, followed by $Identity.
    # Different identities give different Authenticode hashes.
    param (
        [Parameter(Mandatory)]
        [string]$Path,
        [Parameter(Mandatory)]
        [string]$Identity
    )

    $peOffset = 0x80
    $optionalHeader = $peOffset + 24
    $sectionHeader = $optionalHeader + 240
    $sectionAlignment = 0x1000
    $fileAlignment = 0x200

    $characteristics = 0x22 # EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE
    $subsystem = 3 # WINDOWS_CUI
    switch ([System.IO.Path]::GetExtension($Path)) {
        ".dll" {
            $characteristics = $characteristics -bor 0x2000 # DLL
        }
        ".sys" {
            $subsystem = 1 # NATIVE
        }
    }

    $image = [byte[]]::new(2 * $fileAlignment)
    $writer = [System.IO.BinaryWriter]::new([System.IO.MemoryStream]::new($image))
    $write = {
        param ($Offset, $Value)
        $writer.BaseStream.Position = $Offset
        $writer.Write($Value)
    }

    # IMAGE_DOS_HEADER
    & $write 0 ([uint16]0x5A4D) # e_magic
    & $write 0x3C ([uint32]$peOffset) # e_lfanew

    # IMAGE_FILE_HEADER, after the PE signature
    & $write $peOffset ([uint32]0x4550)
    & $write ($peOffset + 4) ([uint16]34404) # Machine: AMD64
    & $write ($peOffset + 6) ([uint16]1) # NumberOfSections
    & $write ($peOffset + 20) ([uint16]240) # SizeOfOptionalHeader
    & $write ($peOffset + 22) ([uint16]$characteristics)

    # IMAGE_OPTIONAL_HEADER64. The checksum and the data directories stay 0, signing sets the ones it needs.
    & $write $optionalHeader ([uint16]0x20B) # Magic
    & $write ($optionalHeader + 4) ([uint32]$fileAlignment) # SizeOfCode
    & $write ($optionalHeader + 16) ([uint32]$sectionAlignment) # AddressOfEntryPoint
    & $write ($optionalHeader + 20) ([uint32]$sectionAlignment) # BaseOfCode
    & $write ($optionalHeader + 24) ([uint64]0x140000000) # ImageBase
    & $write ($optionalHeader + 32) ([uint32]$sectionAlignment)
    & $write ($optionalHeader + 36) ([uint32]$fileAlignment)
    & $write ($optionalHeader + 40) ([uint16]10) # MajorOperatingSystemVersion
    & $write ($optionalHeader + 48) ([uint16]10) # MajorSubsystemVersion
    & $write ($optionalHeader + 56) ([uint32](2 * $sectionAlignment)) # SizeOfImage
    & $write ($optionalHeader + 60) ([uint32]$fileAlignment) # SizeOfHeaders
    & $write ($optionalHeader + 68) ([uint16]$subsystem)
    & $write ($optionalHeader + 72) ([uint64]0x100000) # SizeOfStackReserve
    & $write ($optionalHeader + 80) ([uint64]0x1000) # SizeOfStackCommit
    & $write ($optionalHeader + 88) ([uint64]0x100000) # SizeOfHeapReserve
    & $write ($optionalHeader + 96) ([uint64]0x1000) # SizeOfHeapCommit
    & $write ($optionalHeader + 108) ([uint32]16) # NumberOfRvaAndSizes

    # IMAGE_SECTION_HEADER
    & $write $sectionHeader ([System.Text.Encoding]::ASCII.GetBytes(".text"))
    & $write ($sectionHeader + 8) ([uint32]$fileAlignment) # VirtualSize
    & $write ($sectionHeader + 12) ([uint32]$sectionAlignment) # VirtualAddress
    & $write ($sectionHeader + 16) ([uint32]$fileAlignment) # SizeOfRawData
    & $write ($sectionHeader + 20) ([uint32]$fileAlignment) # PointerToRawData
    & $write ($sectionHeader + 36) ([uint32]0x60000020) # CNT_CODE | MEM_EXECUTE | MEM_READ

    # mov eax, 0xC00000BB (STATUS_NOT_SUPPORTED); ret
    & $write $fileAlignment ([byte[]](0xB8, 0xBB, 0x00, 0x00, 0xC0, 0xC3))
    & $write ($fileAlignment + 0x10) ([System.Text.Encoding]::ASCII.GetBytes("Mock file, $Identity"))

    $writer.Dispose()
    [System.IO.File]::WriteAllBytes($Path, $image)
}

function New-MockFile {
    # Create a mock binary, or a text file for all other file types.
    param (
        [Parameter(Mandatory)]
        [string]$Path,
        [Parameter(Mandatory)]
        [string]$Build
    )

    New-Item -Path (Split-Path $Path) -ItemType Directory -Force | Out-Null
    $identity = "build $Build, $(Split-Path -Leaf $Path)"
    switch ([System.IO.Path]::GetExtension($Path)) {
        { $_ -in ".sys", ".dll", ".exe" } {
            New-MockBinary -Path $Path -Identity $identity
        }
        ".json" {
            Set-Content -LiteralPath $Path -Value "{ `"comment`": `"$identity`" }"
        }
        default {
            Set-Content -LiteralPath $Path -Value $identity
        }
    }
}

function New-MockDriver {
    # Create an unsigned driver package in $Path, and its SBOM in $ManifestDir.
    param (
        [Parameter(Mandatory)]
        [string]$Name,
        [Parameter(Mandatory)]
        [string]$Build,
        [Parameter(Mandatory)]
        [string]$Path,
        [Parameter(Mandatory)]
        [string]$ManifestDir
    )

    $binaries = $Script:DriverBinaries[$Name]
    if ($Name -eq "xeniface" -and $Build -eq "1") {
        # Newer builds of xeniface do not contain this file. It shows whether staging mixes files of two builds.
        $binaries += "xenagent.dll"
    }
    foreach ($binary in $binaries) {
        New-MockFile -Path "$Path\$binary" -Build $Build
    }

    # The hardware ID does not exist, so Windows never selects the driver for a device.
    Set-Content -LiteralPath "$Path\$Name.inf" -Value @"
; Mock file, build $Build
[Version]
Signature="`$Windows NT`$"
Class=System
ClassGuid={4d36e97d-e325-11ce-bfc1-08002be10318}
Provider="win-pvdrivers mock build"
CatalogFile=$Name.cat
DriverVer=01/01/2026,0.0.$Build.0

[Manufacturer]
"win-pvdrivers mock build"=Mock,NTamd64

[Mock.NTamd64]
"Mock $Name"=Mock_Inst,MOCK\WINPV_$Name

[Mock_Inst]
"@

    # Create the .cat file outside of the package, because it would otherwise list itself.
    $catalog = Join-Path $Script:TempDir "$Name.cat"
    New-FileCatalog -Path $Path -CatalogFilePath $catalog -CatalogVersion 2.0 | Out-Null
    Move-Item -LiteralPath $catalog -Destination "$Path\$Name.cat"

    New-MockFile -Path "$Path\$Name.sarif" -Build $Build
    foreach ($binary in $binaries) {
        $baseName = [System.IO.Path]::GetFileNameWithoutExtension($binary)
        New-MockFile -Path "$Path\$baseName.pdb" -Build $Build
        if ($Name -in $Script:DriversWithMaps) {
            New-MockFile -Path "$Path\$baseName.map" -Build $Build
        }
        if ($binary -like "*.sys") {
            New-MockFile -Path "$Path\$baseName.DVL.XML" -Build $Build
        }
    }
    if ($Name -eq "xeniface") {
        New-MockFile -Path "$Path\xencontrol.lib" -Build $Build
    }
    New-MockFile -Path "$ManifestDir\$Name.spdx.json" -Build $Build

    # Create the CSV catalog in the same way as the workflows.
    Get-ArtifactCatalog -Path $Path -Include *.sys, *.dll, *.exe, *.inf | `
        Export-Csv -NoTypeInformation -LiteralPath "$Path\$Name.csv"
}

function Compress-MockArchive {
    # Create a .zip file with the contents of a folder, in the same way as prestage.ps1.
    param (
        [Parameter(Mandatory)]
        [string]$Path,
        [Parameter(Mandatory)]
        [string]$Archive
    )

    New-Item -Path (Split-Path $Archive) -ItemType Directory -Force | Out-Null
    $entries = (Get-ChildItem -LiteralPath $Path).Name
    & $Script:tar --format zip -cf $Archive -C $Path $entries
    if ($LASTEXITCODE -ne 0) {
        throw "archiving '$Archive' failed with error $LASTEXITCODE"
    }
}

function New-MockBuild {
    # Create the unsigned archives of a build, and signed copies of its drivers in $TempDir\signed-$Build.
    param (
        [Parameter(Mandatory)]
        [string]$Build
    )

    $buildDir = Join-Path $Script:TempDir "build-$Build"
    $signedDir = Join-Path $Script:TempDir "signed-$Build"
    $combinedDir = Join-Path $Script:TempDir "combined-$Build"

    foreach ($name in $Script:DriverBinaries.Keys) {
        # xstdvga.zip has the driver in the root of the archive. The other archives have a folder for the driver.
        $archiveDir = "$buildDir\$name"
        $packageDir = if ($name -eq "xstdvga") { $archiveDir } else { "$archiveDir\$name" }
        New-MockDriver -Name $name -Build $Build -Path $packageDir -ManifestDir "$archiveDir\_manifest"
        Compress-MockArchive -Path $archiveDir -Archive "$Script:OutDir\build-$Build\$name.zip"

        if ($name -ne "xstdvga") {
            New-Item -Path $combinedDir -ItemType Directory -Force | Out-Null
            Copy-Item -Path "$archiveDir\*" -Destination $combinedDir -Recurse -Force
        }

        # Compress-DriverCabinet.ps1 does not submit xencontrol.dll, so signed archives do not contain it.
        New-Item -Path "$signedDir\$name" -ItemType Directory -Force | Out-Null
        Get-ChildItem -LiteralPath $packageDir -File | `
            Where-Object Extension -in ".sys", ".dll", ".exe", ".inf", ".cat" | `
            Where-Object Name -ne "xencontrol.dll" | `
            Copy-Item -Destination "$signedDir\$name"
    }

    # Old archives with all drivers also have a CSV catalog in the root.
    Get-ArtifactCatalog -Path $combinedDir -Include *.sys, *.dll, *.exe, *.inf | `
        Export-Csv -NoTypeInformation -LiteralPath "$combinedDir\catalog.csv"
    Compress-MockArchive -Path $combinedDir -Archive "$Script:OutDir\combined\drivers-$Build.zip"

    $files = Get-ChildItem -LiteralPath $signedDir -File -Recurse | Where-Object Extension -ne ".inf"
    $signatures = Set-AuthenticodeSignature `
        -FilePath $files.FullName `
        -Certificate (Get-PfxCertificate -FilePath "$Script:OutDir\certificates\vendor.pfx") `
        -HashAlgorithm SHA256
    if ($signatures.Count -ne $files.Count -or !$signatures.SignerCertificate) {
        throw "signing the mock drivers of build $Build failed"
    }

    foreach ($name in $Script:ApplicationFiles.Keys) {
        foreach ($file in $Script:ApplicationFiles[$name]) {
            New-MockFile -Path "$buildDir\$name\$file" -Build $Build
        }
        # Create the CSV catalog in the same way as the workflows.
        Get-ArtifactCatalog -Path "$buildDir\$name" -Include *.sys, *.dll, *.exe, *.inf | `
            Export-Csv -NoTypeInformation -LiteralPath "$buildDir\$name\$name.csv"
        Compress-MockArchive -Path "$buildDir\$name" -Archive "$Script:OutDir\build-$Build\$name.zip"
    }
}

function New-MockSignedArchive {
    # Create a signed archive that contains the given drivers of a build.
    param (
        [Parameter(Mandatory)]
        [string]$Build,
        [Parameter(Mandatory)]
        [string[]]$Name,
        # Name: drivers\<name>\, as in the attestation-signed archive of 9.2.445.
        # Guid: drivers\<GUID>\, as in the WHQL-signed archive of xstdvga 0.1.211.1039.
        [Parameter(Mandatory)]
        [ValidateSet("Name", "Guid")]
        [string]$Layout,
        [Parameter(Mandatory)]
        [string]$Archive
    )

    $archiveDir = Join-Path $Script:TempDir ([guid]::NewGuid())
    New-Item -Path "$archiveDir\drivers" -ItemType Directory -Force | Out-Null
    foreach ($driver in $Name) {
        $folder = if ($Layout -eq "Name") { $driver } else { [guid]::NewGuid() }
        Copy-Item -LiteralPath "$Script:TempDir\signed-$Build\$driver" -Destination "$archiveDir\drivers\$folder" -Recurse
    }
    Compress-MockArchive -Path $archiveDir -Archive $Archive
}

function New-MockBrokenArchive {
    # Create a copy of the xenvif package of build 1, and change it with a script block. The block gets the folder of the
    # archive contents.
    param (
        [Parameter(Mandatory)]
        [string]$Name,
        [Parameter(Mandatory)]
        [scriptblock]$Change
    )

    $archiveDir = Join-Path $Script:TempDir $Name
    Copy-Item -LiteralPath "$Script:TempDir\build-1\xenvif" -Destination $archiveDir -Recurse
    & $Change $archiveDir
    Compress-MockArchive -Path $archiveDir -Archive "$Script:OutDir\broken\$Name.zip"
}

function Export-MockRelease {
    # Write the archive parameters of stage-prebuilt.ps1 to a .psd1 file. All values are paths below $OutDir.
    param (
        [Parameter(Mandatory)]
        [string]$Name,
        [Parameter(Mandatory)]
        [System.Collections.IDictionary]$Archives
    )

    $quote = { "'$($args[0].Replace("'", "''"))'" }
    $lines = @("@{", "    Configuration = 'Release'", "    Platform = 'x64'")
    foreach ($parameter in $Archives.Keys) {
        $paths = $Archives[$parameter] | ForEach-Object { & $quote "$Script:OutDir\$_" }
        $lines += "    $parameter = $($paths -join ', ')"
    }
    $lines += "    ArchiveHash = @{"
    foreach ($archive in $Archives.Values | ForEach-Object { $_ }) {
        $hash = (Get-FileHash -LiteralPath "$Script:OutDir\$archive" -Algorithm SHA256).Hash
        $lines += "        $(& $quote (Split-Path -Leaf $archive)) = '$hash'"
    }
    $lines += "    }", "}"

    New-Item -Path "$Script:OutDir\releases" -ItemType Directory -Force | Out-Null
    Set-Content -LiteralPath "$Script:OutDir\releases\$Name.psd1" -Value $lines -Encoding UTF8
}

$OutDir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutDir)
$MarkerPath = Join-Path $OutDir "mock-archives.txt"
if (Test-Path -LiteralPath $OutDir) {
    # The marker file shows that this script created the folder. Do not delete anything else, for example real archives.
    if (!(Test-Path -LiteralPath $MarkerPath) -and (Get-ChildItem -LiteralPath $OutDir -Force)) {
        throw "'$OutDir' was not created by this script. Use an empty or a new folder"
    }
    Remove-Item -LiteralPath $OutDir -Recurse -Force
}
New-Item -Path "$OutDir\certificates" -ItemType Directory -Force | Out-Null
Set-Content -LiteralPath $MarkerPath -Value "Created by New-MockArchives.ps1, which deletes this folder when it runs again."

$TempDir = Join-Path $OutDir "temp"
New-Item -Path $TempDir -ItemType Directory | Out-Null
try {
    New-MockCertificate -Subject "CN=win-pvdrivers mock local signer" -Path "$OutDir\certificates\local.pfx"
    New-MockCertificate -Subject "CN=win-pvdrivers mock vendor signer" -Path "$OutDir\certificates\vendor.pfx"

    New-MockBuild -Build 1
    New-MockBuild -Build 2

    New-MockSignedArchive -Build 1 -Name $XenDrivers -Layout Name -Archive "$OutDir\signed\Signed_drivers-1.zip"
    New-MockSignedArchive -Build 2 -Name $XenDrivers -Layout Guid -Archive "$OutDir\signed\Signed_drivers-2.zip"
    foreach ($build in "1", "2") {
        New-MockSignedArchive `
            -Build $build `
            -Name xstdvga `
            -Layout Guid `
            -Archive "$OutDir\signed\Signed_xstdvga-$build.zip"
    }

    New-MockBrokenArchive -Name xenvif-no-symbols -Change { Remove-Item "$($args[0])\xenvif\xenvif.pdb" }
    New-MockBrokenArchive -Name xenvif-no-sbom -Change { Remove-Item "$($args[0])\_manifest" -Recurse }
    New-MockBrokenArchive -Name xenvif-no-csv -Change { Remove-Item "$($args[0])\xenvif\xenvif.csv" }
    New-MockBrokenArchive -Name xenvif-wrong-csv -Change {
        Copy-Item -LiteralPath "$TempDir\build-2\xenvif\xenvif\xenvif.csv" -Destination "$($args[0])\xenvif" -Force
    }

    # Change a byte of the identity string of a signed file.
    $tampered = "$TempDir\signed-1\xenvif\xenvif.sys"
    $bytes = [System.IO.File]::ReadAllBytes($tampered)
    $bytes[0x210] = $bytes[0x210] -bxor 0x20
    [System.IO.File]::WriteAllBytes($tampered, $bytes)
    New-MockSignedArchive -Build 1 -Name xenvif -Layout Name -Archive "$OutDir\broken\Signed_xenvif-tampered.zip"

    $common = [ordered]@{
        Xstdvga       = "build-1\xstdvga.zip"
        XstdvgaSigned = "signed\Signed_xstdvga-1.zip"
        Xenplus       = "build-1\xenplus.zip"
        Components    = "build-1\components.zip"
    }
    Export-MockRelease -Name release -Archives (
        [ordered]@{
            Drivers       = $XenDrivers | ForEach-Object { "build-1\$_.zip" }
            DriversSigned = "signed\Signed_drivers-1.zip"
        } + $common)
    Export-MockRelease -Name new-driver -Archives (
        [ordered]@{
            Drivers       = "combined\drivers-1.zip", "build-2\xenvif.zip"
            DriversSigned = "signed\Signed_drivers-1.zip"
        } + $common)
    Export-MockRelease -Name two-builds -Archives (
        [ordered]@{
            Drivers       = "combined\drivers-1.zip", "build-2\xenvif.zip"
            DriversSigned = "signed\Signed_drivers-1.zip", "signed\Signed_drivers-2.zip"
        } + $common)
}
finally {
    Remove-Item -LiteralPath $TempDir -Recurse -Force
}

Write-Output "Created mock archives in $OutDir"
