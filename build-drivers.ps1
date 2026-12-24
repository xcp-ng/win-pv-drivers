[CmdletBinding()]
param (
    [Parameter()]
    [string[]]$Drivers = @("xenbus", "xencons", "xenhid", "xeniface", "xennet", "xenvbd", "xenvif", "xenvkbd"),
    [Parameter()]
    [string]$Target = "Build",
    [Parameter(Mandatory)]
    [ValidateSet("Debug", "Release")]
    [string]$Configuration,
    [Parameter(Mandatory)]
    [ValidateSet("x86", "x64")]
    [string]$Platform,
    [Parameter()]
    [ValidateSet("vs2019", "vs2022")]
    [string]$SolutionDir = "vs2022",
    [Parameter()]
    [ValidateSet("Windows 10")]
    [string]$ConfigurationBase = "Windows 10",
    # Number of parallel MSBuild projects and CodeQL threads.
    [Parameter()]
    [ValidateRange(1, 1024)]
    [int]$Threads = 4,
    [Parameter()]
    [switch]$Kasan,
    # For local test builds only, not for packaging (packaging has a separate signing path based on staging scripts)
    [Parameter()]
    [switch]$Sign,
    # Build with CodeQL, and add the SARIF and DVL files for each driver to the package.
    [Parameter()]
    [switch]$CodeQL,
    [Parameter()]
    [string]$CodeQLPath = "codeql",
    [Parameter()]
    [string]$CodeQLSuite = "microsoft/windows-drivers@1.10.0:windows-driver-suites/recommended.qls",
    [Parameter()]
    [string]$CodeQLDatabaseDir = "$PSScriptRoot\codeql-db",
    # Path of dvl.exe. Defaults to the one of the WDK used by the build.
    [Parameter()]
    [string]$DVL,
    # Fail the build if a complete SBOM cannot be generated (instead of warning).
    [Parameter()]
    [switch]$StrictSbom
)

. $PSScriptRoot\branding.ps1
. $PSScriptRoot\scripts\branding-generic.ps1
. $PSScriptRoot\scripts\sign.ps1

$ErrorActionPreference = "Stop"

# Drivers are ordered by build date first so the Hmm gives you a more granular revision number (down to the minute).
$DriverTime = (Get-Date -Format Hmm).TrimStart('0')

if ($CodeQL -and !$DVL) {
    $Project = $Drivers[0]
    $WDKContentRoot = (msbuild -getProperty:WDKContentRoot `
            "-p:Configuration=$ConfigurationBase $Configuration" `
            "-p:Platform=$Platform" `
        (Resolve-Path "$PSScriptRoot\$Project\$SolutionDir\$Project\$Project.vcxproj"))
    if ($LASTEXITCODE -ne 0) {
        throw "msbuild cannot find WDKContentRoot with error $LASTEXITCODE"
    }
    $DVL = (Join-Path $WDKContentRoot "Tools\dvl\dvl.exe")
    Write-Verbose "Using detected DVL at $DVL"
}

$OutputPath = "$PSScriptRoot\driver-bins"
Remove-Item -Path $OutputPath -Force -Recurse -ErrorAction SilentlyContinue

if ($CodeQL) {
    New-Item -Path $CodeQLDatabaseDir -ItemType Directory -Force | Out-Null
}

foreach ($repo in $Drivers) {
    Push-Location $PSScriptRoot\$repo
    try {
        git clean -fXd

        $DriverConfigShort = "$ConfigurationBase$Configuration".Replace(" ", "")
        $DriverOutput = "$OutputPath\$Platform\$Configuration\$repo"

        if ($CodeQL) {
            $Database = "$CodeQLDatabaseDir\$repo"

            $BuildCommand = @(
                "powershell.exe -File ..\scripts\build-driver.ps1",
                "-Driver $repo",
                "-Target $Target",
                "-Configuration $Configuration",
                "-Platform $Platform",
                "-SolutionDir $SolutionDir",
                "-BuildNumber $DriverTime",
                "-Threads $Threads"
            ) -join " "

            if ($Kasan) {
                $BuildCommand += " -Kasan"
            }

            & $CodeQLPath database create $Database `
                --language=cpp `
                --source-root=. `
                --overwrite `
                --threads=$Threads `
                "--command=$BuildCommand"
            if ($LASTEXITCODE -ne 0) {
                throw "CodeQL database create failed with error $LASTEXITCODE"
            }
        }
        else {
            & $PSScriptRoot\scripts\build-driver.ps1 `
                -Driver $repo `
                -Target $Target `
                -Configuration $Configuration `
                -Platform $Platform `
                -SolutionDir $SolutionDir `
                -ConfigurationBase $ConfigurationBase `
                -BuildNumber $DriverTime `
                -Threads $Threads `
                -Kasan:$Kasan
        }

        New-Item -ItemType Directory -Path $DriverOutput -Force
        Copy-Item -Path .\$SolutionDir\$DriverConfigShort\$Platform\package\* `
            -Destination $DriverOutput\ -Force -Recurse

        if ($CodeQL) {
            & $CodeQLPath database analyze $Database $CodeQLSuite `
                --format=sarifv2.1.0 `
                --threads=$Threads `
                "--output=$DriverOutput\$repo.sarif"
            if ($LASTEXITCODE -ne 0) {
                throw "CodeQL database analyze failed with error $LASTEXITCODE"
            }

            foreach ($Project in (Get-ChildItem $DriverOutput\*.sys).BaseName) {
                Push-Location $SolutionDir\$Project\$DriverConfigShort\$Platform
                try {
                    & $DVL /manualCreate $Project $Platform /sarifPath $DriverOutput
                    if ($LASTEXITCODE -ne 0) {
                        throw "dvl.exe failed with error $LASTEXITCODE"
                    }
                }
                finally {
                    Pop-Location
                }
            }
        }

        if ($Sign) {
            Set-SignerFileSignature $DriverOutput\*.sys, $DriverOutput\*.dll, `
                $DriverOutput\*.exe, $DriverOutput\*.cat
        }

        # Generated last: the SBOM hashes the package files as they will be submitted.
        $SbomArgs = @{
            Driver         = $repo
            PackagePath    = $DriverOutput
            Platform       = $Platform
            OutFile        = "$OutputPath\$Platform\$Configuration\_manifest\$repo.spdx.json"
            MSBuildProject = "$PSScriptRoot\$repo\$SolutionDir\$repo\$repo.vcxproj"
            Configuration  = "$ConfigurationBase $Configuration"
            Strict         = $StrictSbom
        }
        & $PSScriptRoot\scripts\New-DriverSbom.ps1 @SbomArgs
    }
    finally {
        Pop-Location
    }
}
