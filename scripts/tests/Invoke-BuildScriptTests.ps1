#Requires -Modules @{ ModuleName = "Pester"; ModuleVersion = "5.0" }

# Create mock archives in a temporary folder, and run the tests of the build scripts with them.
#
# The tests run in PowerShell 7 and in Windows PowerShell, because the build uses both. Each test file runs in its own
# process, in parallel. Both need Pester 5 or later. Some tests need signtool.exe from the Windows SDK.

[CmdletBinding(DefaultParameterSetName = "All")]
param (
    # The PowerShell programs that run the tests.
    [Parameter(ParameterSetName = "All")]
    [ValidateSet("pwsh.exe", "powershell.exe")]
    [string[]]$Shell = @("pwsh.exe", "powershell.exe"),
    # Used by this script for the processes that it starts: run one test file in the current process.
    [Parameter(Mandatory, ParameterSetName = "Single")]
    [string]$TestFile,
    [Parameter(Mandatory, ParameterSetName = "Single")]
    [string]$MockDir
)

$ErrorActionPreference = "Stop"

# PowerShell 7 normally loads AppLocker through a Windows PowerShell session. That fails in a sandbox without remoting.
if ($PSVersionTable.PSEdition -eq "Core") {
    Import-Module AppLocker -SkipEditionCheck
}

if ($PSCmdlet.ParameterSetName -eq "Single") {
    # The Windows SDK does not add signtool.exe to the path.
    $signtool = Get-ChildItem "${Env:ProgramFiles(x86)}\Windows Kits\10\bin\10.*\x64\signtool.exe" -ErrorAction Ignore | `
        Sort-Object { [version]$_.Directory.Parent.Name } | `
        Select-Object -Last 1
    if ($signtool) {
        $Env:PATH += ";$($signtool.DirectoryName)"
    }

    $configuration = New-PesterConfiguration
    $configuration.Run.Container = New-PesterContainer -Path $TestFile -Data @{ MockDir = $MockDir }
    $configuration.Run.PassThru = $true
    $configuration.Output.Verbosity = "Detailed"
    $configuration.Output.RenderMode = "Plaintext"
    # The tests do not use TestRegistry, and a sandbox can deny access to its registry key.
    $configuration.TestRegistry.Enabled = $false
    $result = Invoke-Pester -Configuration $configuration
    exit [int]($result.Result -ne "Passed")
}

$tempDir = Join-Path ([System.IO.Path]::GetTempPath()) "build-script-tests-$([guid]::NewGuid())"
$modulePath = $Env:PSModulePath
$runs = @()
try {
    New-Item -Path $tempDir -ItemType Directory | Out-Null
    & $PSScriptRoot\New-MockArchives.ps1 -OutDir "$tempDir\mock"

    # Each program sets its own default module path. Windows PowerShell cannot use the one of PowerShell 7.
    $Env:PSModulePath = $null
    foreach ($program in $Shell) {
        foreach ($file in Get-ChildItem $PSScriptRoot\*.Tests.ps1) {
            $name = "$program $($file.Name)"
            $log = Join-Path $tempDir "$name.log"
            $process = Start-Process $program -PassThru -NoNewWindow `
                -RedirectStandardOutput $log `
                -RedirectStandardError "$log.err" `
                -ArgumentList @(
                "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass"
                "-File", "`"$PSCommandPath`""
                "-TestFile", "`"$($file.FullName)`""
                "-MockDir", "`"$tempDir\mock`""
            )
            # Without a cached handle, Windows PowerShell does not return the exit code.
            $process.Handle | Out-Null
            $runs += [PSCustomObject]@{ Name = $name; Process = $process; Log = $log }
        }
    }

    $failed = @()
    foreach ($run in $runs) {
        $run.Process.WaitForExit()
        Write-Host "=== $($run.Name)"
        Get-Content -LiteralPath $run.Log, "$($run.Log).err" | Out-Host
        if ($run.Process.ExitCode -ne 0) {
            $failed += $run.Name
        }
    }
}
finally {
    $Env:PSModulePath = $modulePath
    # Processes are still running only if this script was interrupted.
    $runs.Process | Where-Object { $_ -and !$_.HasExited } | Stop-Process -Force
    Remove-Item -LiteralPath $tempDir -Recurse -Force -ErrorAction SilentlyContinue
}

if ($failed) {
    throw "these tests failed: $($failed -join ', ')"
}
Write-Host "All tests passed"
