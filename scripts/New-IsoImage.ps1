<#
.SYNOPSIS
Creates an ISO image from a directory using IMAPI2.

.DESCRIPTION
The image is built in a child Windows PowerShell process. This guarantees that
all IMAPI objects and file handles are released when the build finishes, and
that an IMAPI crash cannot take down the caller.

.PARAMETER Path
Directory whose contents become the root of the image.

.PARAMETER ImageFilePath
Output ISO file. Overwritten if it exists.

.PARAMETER VolumeLabel
Volume label. Each file system truncates it to its own length limit.

.PARAMETER FileSystem
File systems to create. Joliet requires ISO9660. Default: UDF.

.PARAMETER UdfRevision
UDF revision. Default: IMAPI's choice (1.02 for UDF-only images).

.PARAMETER Iso9660Level
ISO9660 interchange level (1 = 8.3 names, 2 = up to 31 characters).

.PARAMETER BiosBootImage
El Torito boot image for BIOS systems (e.g. etfsboot.com). Becomes the default boot entry.

.PARAMETER BiosBootEmulation
Emulation mode for the BIOS boot image. Default: None.

.PARAMETER EfiBootImage
El Torito boot image for UEFI systems: a FAT image containing \EFI\BOOT\BOOT<arch>.EFI (e.g. efisys.bin).

.PARAMETER IncludeBaseDirectory
Put the directory itself at the root of the image instead of only its contents.

.EXAMPLE
.\New-IsoImage.ps1 -Path .\out -ImageFilePath tools.iso -VolumeLabel TOOLS -FileSystem ISO9660,Joliet,UDF

.EXAMPLE
.\New-IsoImage.ps1 -Path .\media -ImageFilePath boot.iso -FileSystem ISO9660,UDF -UdfRevision 2.01 `
    -BiosBootImage .\boot\etfsboot.com -EfiBootImage .\efi\microsoft\boot\efisys.bin
#>
[CmdletBinding(DefaultParameterSetName = "Default")]
param(
    [Parameter(Mandatory, Position = 0, ParameterSetName = "Default")]
    [string]$Path,
    [Parameter(Mandatory, Position = 1, ParameterSetName = "Default")]
    [string]$ImageFilePath,
    [Parameter(Position = 2, ParameterSetName = "Default")]
    [string]$VolumeLabel,
    [Parameter(ParameterSetName = "Default")]
    [ValidateSet("ISO9660", "Joliet", "UDF")]
    [string[]]$FileSystem = @("UDF"),
    [Parameter(ParameterSetName = "Default")]
    [ValidateSet("1.02", "1.50", "2.00", "2.01", "2.50")]
    [string]$UdfRevision,
    [Parameter(ParameterSetName = "Default")]
    [ValidateSet(1, 2)]
    [int]$Iso9660Level,
    [Parameter(ParameterSetName = "Default")]
    [string]$BiosBootImage,
    [Parameter(ParameterSetName = "Default")]
    [ValidateSet("None", "Floppy1.2M", "Floppy1.44M", "Floppy2.88M", "HardDisk")]
    [string]$BiosBootEmulation = "None",
    [Parameter(ParameterSetName = "Default")]
    [string]$EfiBootImage,
    [Parameter(ParameterSetName = "Default")]
    [switch]$IncludeBaseDirectory,

    # Internal: base64-encoded JSON build configuration, used by the child process.
    [Parameter(Mandatory, ParameterSetName = "Child", DontShow)]
    [string]$ChildConfig
)

$ErrorActionPreference = "Stop"

if ($PSCmdlet.ParameterSetName -eq "Default") {
    function Resolve-InputFile([string]$p, [string]$name) {
        if (-not (Test-Path -LiteralPath $p -PathType Leaf)) {
            throw "${name}: file not found: $p"
        }
        return (Resolve-Path -LiteralPath $p).ProviderPath
    }

    if (-not (Test-Path -LiteralPath $Path -PathType Container)) {
        throw "Path: directory not found: $Path"
    }
    if ($FileSystem -contains "Joliet" -and $FileSystem -notcontains "ISO9660") {
        throw "FileSystem: Joliet requires ISO9660"
    }
    if ($UdfRevision -and $FileSystem -notcontains "UDF") {
        throw "UdfRevision requires the UDF file system"
    }
    if ($Iso9660Level -and $FileSystem -notcontains "ISO9660") {
        throw "Iso9660Level requires the ISO9660 file system"
    }
    if ($PSBoundParameters.ContainsKey("BiosBootEmulation") -and -not $BiosBootImage) {
        throw "BiosBootEmulation requires BiosBootImage"
    }

    $config = [ordered]@{
        Path                 = (Resolve-Path -LiteralPath $Path).ProviderPath
        ImageFilePath        = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($ImageFilePath)
        VolumeLabel          = $VolumeLabel
        FileSystem           = @($FileSystem)
        UdfRevision          = $UdfRevision
        Iso9660Level         = $Iso9660Level
        BiosBootImage        = if ($BiosBootImage) { Resolve-InputFile $BiosBootImage "BiosBootImage" } else { $null }
        BiosBootEmulation    = $BiosBootEmulation
        EfiBootImage         = if ($EfiBootImage) { Resolve-InputFile $EfiBootImage "EfiBootImage" } else { $null }
        IncludeBaseDirectory = [bool]$IncludeBaseDirectory
        Verbose              = $VerbosePreference -ne "SilentlyContinue"
    }
    $encoded = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes(($config | ConvertTo-Json -Compress)))

    # IMAPI and the interop code below are only known to work in Windows PowerShell 5.1.
    $powershell = Join-Path $env:SystemRoot "System32\WindowsPowerShell\v1.0\powershell.exe"
    & $powershell -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $PSCommandPath -ChildConfig $encoded
    if ($LASTEXITCODE -ne 0) {
        throw ("ISO image creation failed (child process exit code 0x{0:X8})" -f $LASTEXITCODE)
    }
    return
}

# Child process: build the image. All COM objects are released at process exit.

$config = [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($ChildConfig)) | ConvertFrom-Json
if ($config.Verbose) {
    $VerbosePreference = "Continue"
}

Add-Type -TypeDefinition @"
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.ComTypes;

namespace XenTools {
    public static class IsoImage {
        [DllImport("shlwapi.dll", CharSet = CharSet.Unicode, PreserveSig = false)]
        static extern void SHCreateStreamOnFileEx(
            string pszFile,
            uint grfMode,
            uint dwAttributes,
            bool fCreate,
            IntPtr pstmTemplate,
            out IStream ppstm);

        const uint STGM_READ = 0;
        const uint STGM_SHARE_DENY_WRITE = 0x20;

        public static object OpenFileStream(string filePath) {
            IStream stream;
            SHCreateStreamOnFileEx(filePath, STGM_READ | STGM_SHARE_DENY_WRITE, 0, false, IntPtr.Zero, out stream);
            return stream;
        }

        // Assigning a PowerShell array to BootImageOptionsArray fails with E_NOINTERFACE;
        // the elements must be marshaled as VT_DISPATCH.
        public static void SetBootImageOptionsArray(object fileSystemImage, object[] bootOptions) {
            var array = new object[bootOptions.Length];
            for (int i = 0; i < bootOptions.Length; i++) {
                array[i] = new DispatchWrapper(bootOptions[i]);
            }
            fileSystemImage.GetType().InvokeMember(
                "BootImageOptionsArray",
                System.Reflection.BindingFlags.SetProperty,
                null,
                fileSystemImage,
                new object[] { array });
        }

        public static void WriteStream(object o, string filePath) {
            var stream = (IStream)o;
            var buffer = new byte[65536];
            IntPtr pcbRead = Marshal.AllocHGlobal(sizeof(int));
            try {
                using (var fileStream = File.Open(filePath, FileMode.Create, FileAccess.Write, FileShare.None)) {
                    while (true) {
                        stream.Read(buffer, buffer.Length, pcbRead);
                        int cbRead = Marshal.ReadInt32(pcbRead);
                        if (cbRead == 0) {
                            break;
                        }
                        fileStream.Write(buffer, 0, cbRead);
                    }
                }
            }
            finally {
                Marshal.FreeHGlobal(pcbRead);
            }
        }
    }
}
"@

$fileSystemFlags = @{ ISO9660 = 1; Joliet = 2; UDF = 4 }
$udfRevisions = @{ "1.02" = 0x102; "1.50" = 0x150; "2.00" = 0x200; "2.01" = 0x201; "2.50" = 0x250 }
$emulationTypes = @{ "None" = 0; "Floppy1.2M" = 1; "Floppy1.44M" = 2; "Floppy2.88M" = 3; "HardDisk" = 4 }
$PlatformX86 = 0
$PlatformEfi = 0xEF

$fsi = New-Object -ComObject IMAPI2FS.MsftFileSystemImage
$fsMask = 0
foreach ($fs in $config.FileSystem) {
    $fsMask = $fsMask -bor $fileSystemFlags[$fs]
}
$fsi.FileSystemsToCreate = $fsMask
$fsi.FreeMediaBlocks = 0
if ($config.UdfRevision) {
    $fsi.UDFRevision = $udfRevisions[$config.UdfRevision]
}
if ($config.Iso9660Level) {
    $fsi.ISO9660InterchangeLevel = $config.Iso9660Level
}
if ($config.VolumeLabel) {
    $fsi.VolumeName = $config.VolumeLabel
}

# BIOS first: the first entry becomes the El Torito default entry.
$bootOptions = @()
foreach ($boot in @(
        @{ Image = $config.BiosBootImage; Platform = $PlatformX86; Emulation = $emulationTypes[$config.BiosBootEmulation] },
        @{ Image = $config.EfiBootImage; Platform = $PlatformEfi; Emulation = 0 })) {
    if (-not $boot.Image) {
        continue
    }
    Write-Verbose "Adding boot image $($boot.Image) (platform 0x$('{0:X2}' -f $boot.Platform))"
    $options = New-Object -ComObject IMAPI2FS.BootOptions
    $options.PlatformId = $boot.Platform
    $options.Emulation = $boot.Emulation
    $options.AssignBootImage([XenTools.IsoImage]::OpenFileStream($boot.Image))
    $bootOptions += $options.psobject.BaseObject
}
if ($bootOptions.Count -eq 1) {
    $fsi.BootImageOptions = $bootOptions[0]
}
elseif ($bootOptions.Count -gt 1) {
    [XenTools.IsoImage]::SetBootImageOptionsArray($fsi.psobject.BaseObject, [object[]]$bootOptions)
}

Write-Verbose "Adding $($config.Path)"
$fsi.Root.AddTree($config.Path, $config.IncludeBaseDirectory)

$resultImage = $fsi.CreateResultImage()
if ($null -eq $resultImage) {
    throw "Cannot get result image"
}
Write-Verbose "Writing $($config.ImageFilePath)"
[XenTools.IsoImage]::WriteStream($resultImage.ImageStream, $config.ImageFilePath)
