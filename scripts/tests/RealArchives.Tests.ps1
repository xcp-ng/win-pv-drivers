#Requires -Modules @{ ModuleName = "Pester"; ModuleVersion = "5.0" }

# Tests with drivers that are signed by Microsoft, and the real signtool.exe.

param (
    [Parameter()]
    [string]$MockDir = "$PSScriptRoot\..\..\input\mock"
)

Describe "Drivers signed by Microsoft" {
    BeforeAll {
        $Root = Join-Path $TestDrive "root"
        & $PSScriptRoot\New-MockBuildRoot.ps1 -Path $Root -MockDir $MockDir

        # xenhid and xstdvga are real. The other drivers are mock drivers with local signatures.
        $Release = @{
            Configuration = "Release"
            Platform      = "x64"
            BuildType     = "TestSigned"
            Drivers       = "$MockDir\combined\drivers-1.zip", "$PSScriptRoot\assets\xenhid.zip"
            DriversSigned = "$PSScriptRoot\assets\Signed_xenhid.zip"
            Xstdvga       = "$PSScriptRoot\assets\xstdvga.zip"
            XstdvgaSigned = "$PSScriptRoot\assets\Signed_xstdvga.zip"
            Xenplus       = "$MockDir\build-1\xenplus.zip"
            Components    = "$MockDir\build-1\components.zip"
        }
        $Readiness = @{
            Configuration = "Release"
            Platform      = "x64"
            BuildType     = "TestSigned"
        }
    }

    BeforeEach {
        & "$Root\scripts\stage-prebuilt.ps1" @Release 6>&1 | Out-Null
    }

    It "accepts an attestation-signed xenhid and a WHQL-signed xstdvga" {
        $output = & "$Root\scripts\Test-StagingReadiness.ps1" @Readiness 6>&1 | Out-String
        $output | Should -Match "xenhid: signer is CN=Microsoft Windows Hardware Compatibility Publisher"
        $output | Should -Match "xstdvga: signer is CN=Microsoft Windows Hardware Compatibility Publisher"
        $output | Should -Match "xenvif: signer is local"
    }

    It "rejects a <Name> INF that the .cat file does not cover" -TestCases @(
        @{ Name = "xenhid"; Folder = "drivers\xenhid" }
        @{ Name = "xstdvga"; Folder = "xstdvga" }
    ) {
        Add-Content "$Root\staging\x64\Release\$Folder\$Name.inf" "; changed"
        { & "$Root\scripts\Test-StagingReadiness.ps1" @Readiness 6>&1 } | `
            Should -Throw "driver '$Name' has no valid Microsoft signature*"
    }
}
