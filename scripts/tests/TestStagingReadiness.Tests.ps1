#Requires -Modules @{ ModuleName = "Pester"; ModuleVersion = "5.0" }

# Tests of Test-StagingReadiness.ps1 with staging trees made from the archives of New-MockArchives.ps1.

param (
    [Parameter()]
    [string]$MockDir = "$PSScriptRoot\..\..\input\mock"
)

BeforeAll {
    $Root = Join-Path $TestDrive "root"
    & $PSScriptRoot\New-MockBuildRoot.ps1 -Path $Root -MockDir $MockDir

    # Stage each tree once. Tests that change a tree use a copy of it.
    $Trees = Join-Path $TestDrive "trees"
    foreach ($type in "Unsigned", "TestSigned", "Production") {
        $release = Import-PowerShellDataFile "$MockDir\releases\release.psd1"
        if ($type -eq "TestSigned") {
            $release.Remove("DriversSigned")
            $release.Remove("XstdvgaSigned")
        }
        & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType $type -StagingRoot "$Trees\$type" 6>&1 | Out-Null
    }

    $Common = @{ Configuration = "Release"; Platform = "x64" }
}

Describe "Trees of each type" {
    It "accepts the <_> tree as Unsigned" -TestCases "Unsigned", "TestSigned", "Production" {
        { & "$Root\scripts\Test-StagingReadiness.ps1" @Common -BuildType Unsigned -StagingRoot "$Trees\$_" 6>&1 } | `
            Should -Not -Throw
    }

    It "accepts local signatures as TestSigned" {
        { & "$Root\scripts\Test-StagingReadiness.ps1" @Common -BuildType TestSigned -StagingRoot "$Trees\TestSigned" 6>&1 } | `
            Should -Not -Throw
    }

    It "accepts a production tree, but only if its CSV catalogs are attested" {
        . $PSScriptRoot\FakeTools.ps1
        { & "$Root\scripts\Test-StagingReadiness.ps1" @Common -BuildType Production -StagingRoot "$Trees\Production" 6>&1 } | `
            Should -Not -Throw

        function gh.exe {
            $global:LASTEXITCODE = 1
        }
        { & "$Root\scripts\Test-StagingReadiness.ps1" @Common -BuildType Production -StagingRoot "$Trees\Production" 6>&1 } | `
            Should -Throw "*xenbus.csv' is not attested"
    }
}

Describe "Real signtool.exe" {
    It "rejects the <Tree> tree as <Type>" -TestCases @(
        @{ Tree = "Unsigned"; Type = "TestSigned" }
        @{ Tree = "Unsigned"; Type = "Production" }
        @{ Tree = "TestSigned"; Type = "Production" }
        # The vendor of the mock archives is not Microsoft.
        @{ Tree = "Production"; Type = "TestSigned" }
        @{ Tree = "Production"; Type = "Production" }
    ) {
        { & "$Root\scripts\Test-StagingReadiness.ps1" @Common -BuildType $Type -StagingRoot "$Trees\$Tree" 6>&1 } | `
            Should -Throw "driver 'xenbus' has no valid Microsoft signature*"
    }
}

Describe "Unsigned tree with xenvif from a broken archive" {
    BeforeEach {
        $Copy = Join-Path $TestDrive ([guid]::NewGuid())
        Copy-Item "$Trees\Unsigned" $Copy -Recurse
        Remove-Item "$Copy\x64\Release\drivers\xenvif", "$Copy\x64\Release\drivers\_manifest\xenvif.spdx.json" -Recurse
    }

    It "rejects <Archive>" -TestCases @(
        @{ Archive = "xenvif-no-symbols"; Message = "driver 'xenvif' needs*xenvif.pdb" }
        @{ Archive = "xenvif-no-sbom"; Message = "driver 'xenvif' needs*xenvif.spdx.json" }
        @{ Archive = "xenvif-wrong-csv"; Message = "these files do not match*xenvif.csv*" }
    ) {
        Expand-Archive "$MockDir\broken\$Archive.zip" "$Copy\x64\Release\drivers" -Force
        { & "$Root\scripts\Test-StagingReadiness.ps1" @Common -BuildType Unsigned -StagingRoot $Copy 6>&1 } | `
            Should -Throw $Message
    }

    It "accepts a package without a CSV catalog if the build is not a production build" {
        Expand-Archive "$MockDir\broken\xenvif-no-csv.zip" "$Copy\x64\Release\drivers" -Force
        { & "$Root\scripts\Test-StagingReadiness.ps1" @Common -BuildType Unsigned -StagingRoot $Copy 6>&1 } | `
            Should -Not -Throw
    }
}

Describe "Changed unsigned tree" {
    BeforeEach {
        $Copy = Join-Path $TestDrive ([guid]::NewGuid())
        Copy-Item "$Trees\Unsigned" $Copy -Recurse
    }

    It "is rejected without <_>" -TestCases "drivers\xenvkbd", "xenplus", "components" {
        Remove-Item "$Copy\x64\Release\$_" -Recurse
        { & "$Root\scripts\Test-StagingReadiness.ps1" @Common -BuildType Unsigned -StagingRoot $Copy 6>&1 } | `
            Should -Throw "*$(Split-Path $_ -Leaf)*"
    }

    It "is rejected with a changed INF" {
        Add-Content "$Copy\x64\Release\drivers\xenvif\xenvif.inf" "; changed"
        { & "$Root\scripts\Test-StagingReadiness.ps1" @Common -BuildType Unsigned -StagingRoot $Copy 6>&1 } | `
            Should -Throw "these files do not match*xenvif.inf"
    }

    It "is rejected with two swapped files of a driver" {
        $xenbus = "$Copy\x64\Release\drivers\xenbus"
        Move-Item "$xenbus\xen.sys" "$xenbus\swap"
        Move-Item "$xenbus\xenfilt.sys" "$xenbus\xen.sys"
        Move-Item "$xenbus\swap" "$xenbus\xenfilt.sys"
        { & "$Root\scripts\Test-StagingReadiness.ps1" @Common -BuildType Unsigned -StagingRoot $Copy 6>&1 } | `
            Should -Throw "these files do not match*xenbus.csv*"
    }
}

Describe "Changed testsigned tree" {
    BeforeEach {
        $Copy = Join-Path $TestDrive ([guid]::NewGuid())
        Copy-Item "$Trees\TestSigned" $Copy -Recurse
    }

    It "is rejected with a binary that was changed after it was signed" {
        $path = "$Copy\x64\Release\drivers\xenvif\xenvif.sys"
        $bytes = [System.IO.File]::ReadAllBytes($path)
        # Change a byte of the identity string of the mock binary.
        $bytes[0x210] = $bytes[0x210] -bxor 0x20
        [System.IO.File]::WriteAllBytes($path, $bytes)
        { & "$Root\scripts\Test-StagingReadiness.ps1" @Common -BuildType TestSigned -StagingRoot $Copy 6>&1 } | `
            Should -Throw "*xenvif.sys' was changed after it was signed"
    }

    It "is rejected with files of different signers in a driver" {
        Copy-Item "$Trees\Production\x64\Release\drivers\xenbus\xen.sys" "$Copy\x64\Release\drivers\xenbus" -Force
        { & "$Root\scripts\Test-StagingReadiness.ps1" @Common -BuildType TestSigned -StagingRoot $Copy 6>&1 } | `
            Should -Throw "these files have different signers*"
    }
}

Describe "Build without a certificate" {
    BeforeAll {
        Add-Content "$Root\branding.ps1" '$Env:SIGNER = ""'
    }

    It "is rejected as <_>" -TestCases "TestSigned", "Production" {
        { & "$Root\scripts\Test-StagingReadiness.ps1" @Common -BuildType $_ -StagingRoot "$Trees\Production" 6>&1 } | `
            Should -Throw "*needs a certificate*"
    }
}
