#Requires -Modules @{ ModuleName = "Pester"; ModuleVersion = "5.0" }

# Tests of stage-prebuilt.ps1 with the archives of New-MockArchives.ps1.

param (
    [Parameter()]
    [string]$MockDir = "$PSScriptRoot\..\..\input\mock"
)

BeforeAll {
    $Root = Join-Path $TestDrive "root"
    & $PSScriptRoot\New-MockBuildRoot.ps1 -Path $Root -MockDir $MockDir
    $Tree = "$Root\staging\x64\Release"

    $Local = "CN=win-pvdrivers mock local signer"
    $Vendor = "CN=win-pvdrivers mock vendor signer"

    function Get-Signer {
        # Return the signers of all .sys and .cat files in a folder.
        param ([string]$Path)

        Get-ChildItem $Path -Recurse -Include *.sys, *.cat | `
            ForEach-Object { "$((Get-AuthenticodeSignature -LiteralPath $_.FullName).SignerCertificate.Subject)" } | `
            Sort-Object -Unique
    }

    # The hashes of the files that signing does not change, to compare them with other build types.
    $UnchangedFiles = @{ Path = $Tree; Recurse = $true; Include = "*.inf", "*.pdb", "*.json", "*.csv" }
    $release = Import-PowerShellDataFile "$MockDir\releases\release.psd1"
    & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Unsigned 3>&1 6>&1 | Out-Null
    $UnsignedHashes = (Get-ChildItem @UnchangedFiles | Get-FileHash).Hash
}

Describe "<_> build of a release" -ForEach "TestSigned", "Production" {
    BeforeAll {
        $release = Import-PowerShellDataFile "$MockDir\releases\release.psd1"
        & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType $_ 3>&1 6>&1 | Out-Null
    }

    It "uses the vendor signatures of the drivers" {
        Get-Signer $Tree | Should -Be $Vendor
    }

    It "signs <_> locally" -TestCases @(
        "xenplus\xenplus.exe"
        "xenplus\xenplus_session.exe"
        "components\XenClean\XenClean.exe"
        "components\XenBootFix\XenBootFix.exe"
        "components\DriverInstallCustomAction\xeninst.CA.dll"
    ) {
        (Get-AuthenticodeSignature "$Tree\$_").SignerCertificate.Subject | Should -Be $Local
    }

    It "uses the unsigned xencontrol.dll, which signed archives do not contain" {
        (Get-AuthenticodeSignature "$Tree\drivers\xeniface\xencontrol.dll").SignerCertificate | Should -BeNullOrEmpty
    }

    It "stages the same INFs, symbols, SBOMs and CSV catalogs as an unsigned build" {
        (Get-ChildItem @UnchangedFiles | Get-FileHash).Hash | Should -Be $UnsignedHashes
    }
}

Describe "Unsigned build from one archive with all drivers" {
    BeforeAll {
        $release = Import-PowerShellDataFile "$MockDir\releases\release.psd1"
        $release.Drivers = "$MockDir\combined\drivers-1.zip"
        $release.Remove("ArchiveHash")
        & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Unsigned 3>&1 6>&1 | Out-Null
    }

    It "does not sign files" {
        Get-ChildItem $Tree -Recurse -Include *.sys, *.exe, *.dll, *.cat | `
            Where-Object { (Get-AuthenticodeSignature -LiteralPath $_.FullName).SignerCertificate } | `
            Should -BeNullOrEmpty
    }

    It "stages the same files as from one archive for each driver" {
        (Get-ChildItem @UnchangedFiles | Get-FileHash).Hash | Should -Be $UnsignedHashes
    }

    It "does not stage files from the root of the archive" {
        "$Tree\drivers\catalog.csv" | Should -Not -Exist
    }
}

Describe "Build without signed archives" {
    BeforeAll {
        $release = Import-PowerShellDataFile "$MockDir\releases\release.psd1"
        $release.Remove("DriversSigned")
        $release.Remove("XstdvgaSigned")
    }

    It "signs all drivers of a testsigned build locally" {
        & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType TestSigned 3>&1 6>&1 | Out-Null
        Get-Signer $Tree | Should -Be $Local
    }

    It "stops a production build, and names the drivers" {
        { & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Production 3>&1 6>&1 } | Should -Throw (
            "no signed files for these drivers: " +
            "xenbus, xencons, xenhid, xeniface, xennet, xenvbd, xenvif, xenvkbd, xstdvga")
    }
}

Describe "Drivers from two builds" {
    It "signs a new driver locally, and takes all files of a driver from the same build" {
        $release = Import-PowerShellDataFile "$MockDir\releases\new-driver.psd1"
        $output = & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType TestSigned 3>&1 6>&1 | Out-String

        $output | Should -Match "'xenvif' are not used"
        Get-Signer "$Tree\xstdvga" | Should -Be $Vendor
        foreach ($driver in Get-ChildItem "$Tree\drivers" -Directory -Exclude _manifest) {
            $expected = if ($driver.Name -eq "xenvif") { $Local } else { $Vendor }
            Get-Signer $driver.FullName | Should -Be $expected -Because $driver.Name
        }
        foreach ($file in Get-ChildItem "$Tree\drivers" -Recurse -Include *.inf, *.pdb, *.json) {
            $expected = if ($file.Name -like "xenvif.*") { "build 2" } else { "build 1" }
            $file.FullName | Should -FileContentMatch $expected
        }
    }

    It "stops a production build if a driver has no signed files from its build, and names only that driver" {
        $release = Import-PowerShellDataFile "$MockDir\releases\new-driver.psd1"
        { & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Production 3>&1 6>&1 } | `
            Should -Throw "no signed files for these drivers: xenvif"
    }

    It "accepts signed archives of both builds, reversed: <_>" -TestCases $false, $true {
        $release = Import-PowerShellDataFile "$MockDir\releases\two-builds.psd1"
        if ($_) {
            [array]::Reverse($release.DriversSigned)
        }
        & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Production 3>&1 6>&1 | Out-Null

        Get-Signer $Tree | Should -Be $Vendor
        "$Tree\drivers\xenvif\xenvif.inf" | Should -FileContentMatch "build 2"
        "$Tree\drivers\xenbus\xenbus.inf" | Should -FileContentMatch "build 1"
    }

    It "replaces all files of a driver with the ones of a later archive" {
        $release = Import-PowerShellDataFile "$MockDir\releases\release.psd1"
        $release.Remove("ArchiveHash")

        # Only build 1 contains xenagent.dll.
        $release.Drivers = "$MockDir\combined\drivers-2.zip", "$MockDir\combined\drivers-1.zip"
        & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Unsigned 3>&1 6>&1 | Out-Null
        "$Tree\drivers\xeniface\xenagent.dll" | Should -Exist

        [array]::Reverse($release.Drivers)
        & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Unsigned 3>&1 6>&1 | Out-Null
        "$Tree\drivers\xeniface\xenagent.dll" | Should -Not -Exist
        foreach ($file in Get-ChildItem "$Tree\drivers" -Recurse -Include *.inf, *.pdb, *.json) {
            $file.FullName | Should -FileContentMatch "build 2"
        }
    }
}

Describe "Rejected input" {
    BeforeEach {
        $release = Import-PowerShellDataFile "$MockDir\releases\release.psd1"
    }

    It "does not use a signed file that was changed" {
        $release.Drivers = "$MockDir\build-1\xenvif.zip"
        $release.DriversSigned = "$MockDir\broken\Signed_xenvif-tampered.zip"
        $release.Remove("ArchiveHash")

        { & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Production 3>&1 6>&1 } | `
            Should -Throw "no signed files for these drivers: xenvif"
        & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType TestSigned 3>&1 6>&1 | Out-String | `
            Should -Match "xenvif\.sys"
        Get-Signer "$Tree\drivers\xenvif" | Should -Be $Local
    }

    It "keeps the intact signed files if a later archive has changed ones" {
        $release.DriversSigned = $release.DriversSigned, "$MockDir\broken\Signed_xenvif-tampered.zip"
        $release.Remove("ArchiveHash")

        & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Production 3>&1 6>&1 | Out-Null
        Get-Signer "$Tree\drivers\xenvif" | Should -Be $Vendor
    }

    It "stops if an archive has a different hash" {
        $release.ArchiveHash["xenvif.zip"] = "0" * 64
        { & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Unsigned 3>&1 6>&1 } | `
            Should -Throw "*'xenvif.zip'*"
    }

    It "stops if -ArchiveHash has no entry for an archive" {
        $release.ArchiveHash.Remove("components.zip")
        { & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Unsigned 3>&1 6>&1 } | `
            Should -Throw "*'components.zip'*"
    }

    It "stops if an archive does not exist" {
        $release.Drivers = "$MockDir\build-1\missing.zip"
        { & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Unsigned 3>&1 6>&1 } | `
            Should -Throw "*missing.zip' doesn't exist"
    }

    It "stops if the unsigned archive of a signed driver is not given" {
        $release.Xstdvga = $null
        { & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Production 3>&1 6>&1 } | `
            Should -Throw "*'xstdvga.cat'*"
    }
}

Describe "Old staging tree" {
    BeforeEach {
        $release = Import-PowerShellDataFile "$MockDir\releases\release.psd1"
        & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Unsigned 3>&1 6>&1 | Out-Null
    }

    It "is removed before staging" {
        Set-Content "$Tree\drivers\xenbus\old.txt" "old"
        $release.Xstdvga = $null
        & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Unsigned 3>&1 6>&1 | Out-Null

        "$Tree\drivers\xenbus\xenbus.sys" | Should -Exist
        "$Tree\drivers\xenbus\old.txt" | Should -Not -Exist
        "$Tree\xstdvga" | Should -Not -Exist
    }

    It "is removed if staging fails" {
        $release = Import-PowerShellDataFile "$MockDir\releases\new-driver.psd1"
        { & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Production 3>&1 6>&1 } | Should -Throw
        "$Tree\xenplus" | Should -Not -Exist
    }
}

Describe "Build without a certificate" {
    BeforeAll {
        Add-Content "$Root\branding.ps1" '$Env:SIGNER = ""'
    }

    It "stops for <_>" -TestCases "TestSigned", "Production" {
        $release = Import-PowerShellDataFile "$MockDir\releases\release.psd1"
        { & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType $_ 3>&1 6>&1 } | `
            Should -Throw "*needs a certificate*"
    }
}
