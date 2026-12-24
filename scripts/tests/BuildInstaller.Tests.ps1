#Requires -Modules @{ ModuleName = "Pester"; ModuleVersion = "5.0" }

# Tests of build-installer.ps1 with the archives of New-MockArchives.ps1. A fake msbuild.exe replaces the installer build.

param (
    [Parameter()]
    [string]$MockDir = "$PSScriptRoot\..\..\input\mock"
)

BeforeAll {
    $Root = Join-Path $TestDrive "root"
    & $PSScriptRoot\New-MockBuildRoot.ps1 -Path $Root -MockDir $MockDir
    $Tree = "$Root\staging\x64\Release"

    # The exit code of the fake msbuild.exe, and the arguments of its last call. This is a hashtable because $Script: in
    # msbuild.exe refers to build-installer.ps1, which calls it.
    $MSBuild = @{}

    function msbuild.exe {
        # Record the arguments, and create the output files of the installer project.
        $MSBuild.Arguments = $args
        $bin = "$Root\installer\bin\x64\Release\en-US"
        New-Item $bin -ItemType Directory -Force | Out-Null
        Set-Content "$bin\XenTools-x64.msi" "mock"
        Set-Content "$bin\XenTools-x64.wixpdb" "mock"
        $global:LASTEXITCODE = $MSBuild.ExitCode
    }

    # Stage a tree of each type once. The testsigned one has only local signatures.
    foreach ($type in "Unsigned", "TestSigned", "Production") {
        $release = Import-PowerShellDataFile "$MockDir\releases\release.psd1"
        if ($type -eq "TestSigned") {
            $release.Remove("DriversSigned")
            $release.Remove("XstdvgaSigned")
        }
        & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType $type -StagingRoot "$TestDrive\$type" 6>&1 | Out-Null
    }

    $Common = @{ Configuration = "Release"; Platform = "x64" }
}

Describe "build-installer.ps1" {
    BeforeEach {
        $MSBuild.Arguments = $null
        $MSBuild.ExitCode = 0
        Remove-Item "$Root\staging", "$Root\output", "$Root\installer\bin" -Recurse -ErrorAction Ignore
    }

    Context "Build types" {
        It "builds <Type> as <Tag>, SignInstaller=<Sign>" -TestCases @(
            @{ Type = "Unsigned"; Tag = "xcpng-winpv-0.0.1.0-Release-x64-unsigned"; Sign = "False" }
            @{ Type = "TestSigned"; Tag = "xcpng-winpv-0.0.1.0-Release-x64-testsigned"; Sign = "True" }
            @{ Type = "Production"; Tag = "xcpng-winpv-0.0.1.0-Release-x64"; Sign = "True" }
        ) {
            if ($Type -eq "Production") {
                . $PSScriptRoot\FakeTools.ps1
            }
            Copy-Item "$TestDrive\$Type" "$Root\staging" -Recurse
            & "$Root\build-installer.ps1" @Common -BuildType $Type 3>&1 6>&1 | Out-Null
            (Get-ChildItem "$Root\output").Name | Should -Be $Tag
            $MSBuild.Arguments | Should -Contain "/p:SignInstaller=$Sign"
            "$Root\output\$Tag\package\XenTools-x64.msi" | Should -Exist
            "$Root\output\$Tag\package\XenTools-x64.wixpdb" | Should -Not -Exist
            "$Root\output\$Tag\package\XenClean\XenClean.exe" | Should -Exist
            "$Root\output\$Tag\package\XenBootFix\XenBootFix.exe" | Should -Exist
        }

        It "does not start the build if the staging tree is not ready" {
            Copy-Item "$TestDrive\Unsigned" "$Root\staging" -Recurse
            Remove-Item "$Tree\drivers\xenvif\xenvif.pdb"
            { & "$Root\build-installer.ps1" @Common -BuildType Unsigned 3>&1 6>&1 } | `
                Should -Throw "driver 'xenvif' needs*"
            $MSBuild.Arguments | Should -BeNullOrEmpty
            "$Root\output" | Should -Not -Exist
        }

        It "stops if msbuild.exe fails" {
            Copy-Item "$TestDrive\Unsigned" "$Root\staging" -Recurse
            $MSBuild.ExitCode = 1
            { & "$Root\build-installer.ps1" @Common -BuildType Unsigned 3>&1 6>&1 } | `
                Should -Throw "MSBuild failed with error 1"
            "$Root\output" | Should -Not -Exist
        }

        It "rejects -StageLocal with -NoBuild" {
            { & "$Root\build-installer.ps1" @Common -BuildType Unsigned -StageLocal -NoBuild 3>&1 6>&1 } | `
                Should -Throw "-StageLocal*"
        }
    }

    Context "Exports" {
        BeforeAll {
            $Output = "$Root\output\test"
        }

        It "exports the unmodified CSV catalog of each package" {
            Copy-Item "$TestDrive\Unsigned" "$Root\staging" -Recurse
            & "$Root\build-installer.ps1" @Common -BuildType Unsigned -ExportCatalog -ReleaseTag test 3>&1 6>&1 | Out-Null
            $exported = (Get-ChildItem "$Output\catalogs" | Get-FileHash).Hash | Sort-Object
            $exported.Count | Should -Be 11
            $exported | Should -Be ((Get-ChildItem $Tree -Recurse -Filter *.csv | Get-FileHash).Hash | Sort-Object)
        }

        It "stops if a CSV catalog is missing" {
            Copy-Item "$TestDrive\Unsigned" "$Root\staging" -Recurse
            Remove-Item "$Tree\drivers\xenvif\xenvif.csv"
            { & "$Root\build-installer.ps1" @Common -BuildType Unsigned -ExportCatalog -ReleaseTag test 3>&1 6>&1 } | `
                Should -Throw "*xenvif.csv*"
        }

        It "exports the symbols of each component" {
            Copy-Item "$TestDrive\Unsigned" "$Root\staging" -Recurse
            & "$Root\build-installer.ps1" @Common -BuildType Unsigned -ExportSymbols -ReleaseTag test 3>&1 6>&1 | Out-Null
            (Get-ChildItem "$Output\symbols" -Directory).Name | Sort-Object | Should -Be @(
                "DriverInstallCustomAction", "drivers", "XenBootFix", "XenClean", "xenplus", "xstdvga")
            $staged = (Get-ChildItem "$Tree\drivers\*\*.pdb").Name | Sort-Object
            (Get-ChildItem "$Output\symbols\drivers").Name | Sort-Object | Should -Be $staged
        }

        It "exports the certificate that signed the files" {
            Copy-Item "$TestDrive\TestSigned" "$Root\staging" -Recurse
            & "$Root\build-installer.ps1" @Common -BuildType TestSigned -ExportCertificate -ReleaseTag test 3>&1 6>&1 | Out-Null
            $thumbprint = (Get-PfxCertificate "$MockDir\certificates\local.pfx").Thumbprint
            "$Output\testsign\$thumbprint.crt" | Should -Exist
            "$Output\testsign\install.ps1" | Should -Exist
        }

        It "creates a .zip file with the release folder" {
            Copy-Item "$TestDrive\Unsigned" "$Root\staging" -Recurse
            & "$Root\build-installer.ps1" @Common -BuildType Unsigned -Zip -ReleaseTag test 3>&1 6>&1 | Out-Null
            & "$([System.Environment]::SystemDirectory)\tar.exe" -tf "$Root\output\test.zip" | `
                Should -Contain "test/package/XenTools-x64.msi"
        }
    }

    Context "Local builds" {
        It "stages the build outputs of the working tree with -StageLocal" {
            $tar = "$([System.Environment]::SystemDirectory)\tar.exe"
            $outputs = @{
                "combined\drivers-1.zip" = "driver-bins\x64\Release"
                "build-1\components.zip" = "components\x64\Release"
                "build-1\xenplus.zip"    = "xenplus\bin\publish\x64\Release"
                "build-1\xstdvga.zip"    = "xstdvga\vs2022\x64\Release\xstdvga"
            }
            foreach ($archive in $outputs.Keys) {
                $folder = "$Root\$($outputs[$archive])"
                New-Item $folder -ItemType Directory -Force | Out-Null
                & $tar -xf "$MockDir\$archive" -C $folder
            }

            Push-Location $Root
            try {
                & "$Root\build-installer.ps1" @Common -BuildType TestSigned -StageLocal 3>&1 6>&1 | Out-Null
            }
            finally {
                Pop-Location
            }
            "$Root\output\xcpng-winpv-0.0.1.0-Release-x64-testsigned\package\XenTools-x64.msi" | Should -Exist
        }
    }
}
