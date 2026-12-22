[CmdletBinding()]
param (
    [Parameter()]
    [string[]]$Drivers = @("xenbus", "xencons", "xenhid", "xeniface", "xennet", "xenvbd", "xenvif", "xenvkbd"),
    [Parameter(Mandatory)]
    [ValidateSet("Debug", "Release")]
    [string]$Configuration,
    [Parameter(Mandatory)]
    [ValidateSet("x86", "x64")]
    [string]$Platform,
    [Parameter()]
    [string]$OutputPath = "$PSScriptRoot\..\driver-bins",
    [Parameter()]
    [string]$DriverRequirementsBuild,
    [Parameter()]
    [string]$RuleVersion,
    # Print the errors of this mode and fail if a driver doesn't pass it.
    [Parameter()]
    [ValidateSet("", "WHQL", "Universal", "Windows")]
    [string]$Require,
    [Parameter()]
    [switch]$Detailed
)

$ErrorActionPreference = 'Stop'

$result = @{}
$output = @{}

$Modes = @{
    WHQL      = "/h"
    Universal = "/u"
    Windows   = "/w"
}

foreach ($driver in $Drivers) {
    foreach ($mode in @("/h", "/u", "/w")) {
        $inf = "$OutputPath\$Platform\$Configuration\$driver\$driver.inf"

        if ($null -eq $result[$driver]) {
            $result[$driver] = @{}
        }
        if ($null -eq $output[$driver]) {
            $output[$driver] = @{}
        }

        if (!(Test-Path $inf)) {
            throw "Inf '$inf' doesn't exist"
        }

        $params = @()
        if ($DriverRequirementsBuild) {
            $params += @("/wbuild", $DriverRequirementsBuild)
        }
        if ($RuleVersion) {
            $params += @("/rulever", $RuleVersion)
        }
        if ($Detailed) {
            $params += @("/v")
        }

        $output[$driver][$mode] = (& "${Env:WindowsSdkDir}Tools\${Env:WindowsSDKLibVersion}\$Platform\infverif.exe" $mode $inf @params)
        $result[$driver][$mode] = $LASTEXITCODE
    }
}

$Drivers | ForEach-Object {
    $row = [ordered]@{ Driver = $_ }
    foreach ($name in "WHQL", "Universal", "Windows") {
        $row[$name] = if ($result[$_][$Modes[$name]] -eq 0) { "Pass" } else { "Fail" }
    }
    [PSCustomObject]$row
} | Format-Table -AutoSize | Out-Host

if ($Require) {
    $mode = $Modes[$Require]
    $failed = $Drivers | Where-Object { $result[$_][$mode] -ne 0 }
    foreach ($driver in $failed) {
        Write-Host "InfVerif failures for ${driver}:"
        $output[$driver][$mode] | Write-Host
        Write-Host
    }
    if ($failed) {
        throw "INFs don't pass the $Require requirements: $($failed -join ', ')"
    }
}
