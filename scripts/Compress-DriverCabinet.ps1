param (
    [Parameter()]
    [string]$Path = "staging/x64/Release/drivers",
    [Parameter()]
    $OutPath = "output",
    [Parameter()]
    $OutName = "drivers.cab",
    [Parameter()]
    [string[]]$Exclude = @("*.csv", "*.map", "*.pdb", "*.lib", "*.sarif", "*.DVL.XML", "xencontrol.dll")
)

$ErrorActionPreference = "Stop"

$OutPath = Convert-Path $OutPath

$CabinetTemplate = @(
    ".OPTION EXPLICIT"
    ".Set DiskDirectoryTemplate=$OutPath"
    ".Set CabinetFileCountThreshold=0"
    ".Set FolderFileCountThreshold=0"
    ".Set FolderSizeThreshold=0"
    ".Set MaxCabinetSize=0"
    ".Set MaxDiskFileCount=0"
    ".Set MaxDiskSize=0"
    ".Set CompressionType=MSZIP"
    ".Set Cabinet=on"
    ".Set Compress=on"
)

# _manifest holds the driver SBOMs, which are submitted separately from the driver packages.
Get-ChildItem -Directory $Path | Where-Object Name -ne "_manifest" | ForEach-Object {
    $subdir = $_.Name
    $CabinetTemplate += @(".Set DestinationDir=$subdir")
    Get-ChildItem $_.FullName -Recurse -File -Exclude $Exclude | ForEach-Object {
        $CabinetTemplate += @($_.FullName)
    }
}

try {
    $TemplateFile = New-TemporaryFile
    Set-Content -Path $TemplateFile -Value $CabinetTemplate

    makecab.exe /F $TemplateFile /D CabinetNameTemplate=$OutName
}
finally {
    Remove-Item $TemplateFile
    Remove-Item setup.inf, setup.rpt
}
