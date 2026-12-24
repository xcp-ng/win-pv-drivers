#Requires -Modules @{ ModuleName = "Pester"; ModuleVersion = "5.0" }

# Check that the archives of New-MockArchives.ps1 contain everything that an installer build reads. If a file is added to
# the installer sources, add it to New-MockArchives.ps1 too.

param (
    [Parameter()]
    [string]$MockDir = "$PSScriptRoot\..\..\input\mock"
)

BeforeAll {
    $Root = Join-Path $TestDrive "root"
    & $PSScriptRoot\New-MockBuildRoot.ps1 -Path $Root -MockDir $MockDir
    $release = Import-PowerShellDataFile "$MockDir\releases\release.psd1"
    & "$Root\scripts\stage-prebuilt.ps1" @release -BuildType Unsigned 6>&1 | Out-Null
    $Tree = "$Root\staging\x64\Release"
}

Describe "Mock archives" {
    It "contain each driver file of the installer" {
        $count = 0
        foreach ($source in Get-ChildItem "$Root\installer\Drivers\*.wxs") {
            $folder = if ($source.BaseName -eq "Xstdvga") { "$Tree\xstdvga" } else { "$Tree\drivers\$($source.BaseName)" }
            $files = ([xml](Get-Content -Raw $source.FullName)).GetElementsByTagName("File")
            foreach ($file in $files) {
                "$folder\$($file.Name)" | Should -Exist
                $count++
            }
        }
        $count | Should -BeGreaterThan 0
    }

    It "contain each file that the installer reads from a bind path" {
        $bindPaths = @{}
        $project = [xml](Get-Content -Raw "$Root\installer\XenDrivers.wixproj")
        foreach ($bindPath in $project.GetElementsByTagName("BindPath")) {
            $bindPaths[$bindPath.BindName] = $bindPath.Include.
            Replace('$(ProjectDir)', "$Root\installer\").
            Replace('$(Platform)', "x64").
            Replace('$(Configuration)', "Release")
        }

        $references = Get-ChildItem "$Root\installer\*.wxs" | `
            Select-String -Pattern '!\(bindpath\.([\w-]+)\)\\([\w.]+)' -AllMatches | `
            ForEach-Object { $_.Matches }
        $references | Should -Not -BeNullOrEmpty
        foreach ($reference in $references) {
            "$($bindPaths[$reference.Groups[1].Value])\$($reference.Groups[2].Value)" | Should -Exist
        }
    }

    It "have files with different hashes in the two builds" {
        $tar = "$([System.Environment]::SystemDirectory)\tar.exe"
        foreach ($build in "1", "2") {
            New-Item "$TestDrive\xenbus-$build" -ItemType Directory | Out-Null
            & $tar -xf "$MockDir\build-$build\xenbus.zip" -C "$TestDrive\xenbus-$build"
        }
        $first = Import-Csv "$TestDrive\xenbus-1\xenbus\xenbus.csv"
        $second = Import-Csv "$TestDrive\xenbus-2\xenbus\xenbus.csv"
        $first.Path | Should -Be $second.Path
        $first.AuthenticodeHash | Where-Object { $_ -in $second.AuthenticodeHash } | Should -BeNullOrEmpty
    }
}
