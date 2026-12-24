# Build guide

## Prerequisites

* Visual Studio 2026 with the following features:
    * Desktop development with C++ workload
    * .NET desktop development workload
    * .NET Framework 4.6.2 targeting pack
    * .NET 10.0 Runtime
    * C++ Spectre-mitigated libraries for x64/x86 (Latest MSVC)
    * Windows Driver Kit extensions for Visual Studio (listed simply as "Windows Driver Kit" in the Visual Studio Installer)
* .NET 10.0 SDK (the latest installed 10.0.x is selected by [global.json](/global.json); previews and newer major versions are not used)
* Windows SDK for Windows 11 (tested with 10.0.28000)
* Windows Driver Kit matching your Windows SDK
* Git for Windows
* [GitHub CLI](https://cli.github.com/) for verifying build attestations
* [CodeQL CLI](https://github.com/github/codeql-cli-binaries) installed into PATH, with the necessary CodeQL packs
* [Microsoft SBOM Tool](https://github.com/microsoft/sbom-tool) available as `sbom.exe` in PATH (installable via WinGet)
* The correct version of [wix.zip](https://github.com/xcp-ng/wix-builder) extracted into `deps\wix` (see [build-installer.yml](/.github/workflows/build-installer.yml))

Windows SDK and WDK downloads can be found on [Microsoft Learn](https://learn.microsoft.com/en-us/windows-hardware/drivers/other-wdk-downloads).

## Branding and configuration

You customize the driver and installer package by creating `branding.ps1` inside the repository root.

See below for an example of the `branding.ps1` file.

```powershell
# Warning: VENDOR_KEY and VENDOR_PREFIX are persistent installer and driver
# identities. VENDOR_KEY is used for installer paths and component registry
# entries and must stay stable after publishing to prevent upgrade and
# uninstallation issues. VENDOR_PREFIX is used in driver hardware IDs and
# service names; changing it requires a migration path for existing installs.
$Env:VENDOR_KEY = 'XenProject'
$Env:VENDOR_PREFIX = 'XP'

$Env:VENDOR_NAME = 'Xen Project'
$Env:PRODUCT_NAME = 'Xen'
$Env:COPYRIGHT = 'Copyright (c) Xen Project.'

# These are WinPV driver-specific settings recommended for use with the XCP-ng
# WinPV tools.
$Env:FORCE_ACTIVATE = '1'
$Env:FORCE_UNPLUG = '1'

# Do not set these values. They are currently not supported.
# $Env:VENDOR_DEVICE_ID = '...'
# $Env:OBJECT_PREFIX = '...'

# These version numbers are used in multiple places.
# You must have at least 2 version components (major.minor).
# The third and fourth components will be 0-filled if absent, except in drivers
# where the revision will be the build time prefixed with "1".
# For compatibility reasons, it's not recommended to have any version component
# exceed 255.255.65535.65535.
$PackageVersions = @{
    Product         = '9.0.9000.0'
    xenbus          = '9.0.9001.0'  # defaults to product version
    xencons         = '9.0.9002.0'  # defaults to product version
    xenhid          = '9.0.9003.0'  # defaults to product version
    xeniface        = '9.0.9004.0'  # defaults to product version
    xennet          = '9.0.9005.0'  # defaults to product version
    xenvbd          = '9.0.9006.0'  # defaults to product version
    xenvif          = '9.0.9007.0'  # defaults to product version
    xenvkbd         = '9.0.9008.0'  # defaults to product version
    XenClean        = '9.0.9009.0'  # defaults to product version
    XenBootFix      = '9.0.9010.0'  # defaults to product version
    xenplus         = '9.0.9011.0'  # defaults to product version
    xstdvga         = '9.0.9012.0'  # defaults to product version
}

# These variables influence the UpgradeCode property of generated MSI packages.
# To avoid conflict between installers of different vendors, you must change
# these values to a random GUID if building your own installer.
$Env:MSI_UPGRADE_CODE_X86 = '{GUIDHERE-GUID-HERE-GUID-HEREGUIDHERE}'
$Env:MSI_UPGRADE_CODE_X64 = '{GUIDHERE-GUID-HERE-GUID-HEREGUIDHERE}'

$Env:SIGNER = "<signer certificate thumbprint or PFX path>"

# URL to be shown in the xenplus_session About box.
# Also the contact URL of the vendor in driver SBOMs.
$Env:PRODUCT_URL = "<put your branding URL here>"

# Root of the element identifiers (IRIs) in driver SBOMs. It must be a namespace
# owned by the vendor; it does not need to resolve, and is unrelated to PRODUCT_URL.
# Required by driver builds, which generate the driver SBOMs.
$Env:SBOM_NAMESPACE = "<put your SBOM namespace URL here>"
```

Specify `$Env:SIGNER` in `branding.ps1` to choose a specific signing certificate thumbprint or PFX path.

## Building drivers

Using the Developer PowerShell for VS, navigate to this repository and build the drivers:

```powershell
.\build-drivers.ps1 -Configuration Release -Platform x64
```

Output drivers will be collected in `driver-bins\<platform>\<configuration>`.

Specify `-CodeQL` to analyze the drivers with CodeQL during the build.
This adds a SARIF file (`<driver>.sarif`) and one Driver Verification Log for each `.sys` file (`<name>.DVL.XML`) to each driver package.
The Static Tools Logo Test of the HLK requires the Driver Verification Logs.

If you sign the drivers externally (for example through Microsoft attestation signing), pass the returned archive to `stage-prebuilt.ps1` using `-DriversSigned`, together with the unsigned archive of the same build in `-Drivers`.
Signed drivers are only used if they match the unsigned build.

## Building XenPlus

Run the command:

```powershell
.\build-xenplus.ps1 -Configuration Release -Platform x64
```

The binaries are located at `xenplus\bin\publish\<platform>\<configuration>`.

## Building the XSTDVGA driver

Run the command:

```powershell
.\build-xstdvga.ps1 -Configuration Release -Platform x64
```

The binaries are located at `xstdvga\<VS version>\<platform>\<configuration>\xstdvga`.

## Building the installer components

Run the command:

```powershell
.\build-components.ps1 -Configuration Release -Platform x64
```

The collected binaries are located at `components\<platform>\<configuration>`.

## Building the installer and release package

Run the command:

```powershell
.\build-installer.ps1 -Configuration Release -Platform x64 -BuildType TestSigned -StageLocal
```

`-BuildType` selects how the staged files are signed:

- `Unsigned`: Nothing is signed.
- `TestSigned`: Drivers without a Microsoft signature are signed with the certificate in `$Env:SIGNER`.
- `Production`: All drivers must have a Microsoft signature. Local builds have none, so this type cannot be used with `-StageLocal`.

The other binaries and the MSI are signed with the certificate in `$Env:SIGNER`, unless the type is `Unsigned`.
To use other archives than the local builds, run `scripts\stage-prebuilt.ps1` with the same `-BuildType` first, and omit `-StageLocal`.

`build-installer.ps1` runs `scripts\Test-StagingReadiness.ps1` first, and stops if the staged files do not have the given type.

By default, output files will be dropped in the `output\xcpng-winpv-<version>-<configuration>-<platform>` directory. The name of unsigned and testsigned builds ends with `-unsigned` or `-testsigned`.
You may specify `-ExportSymbols` or `-ExportCertificate` to include the debug symbols and signer certificate (along with testsigning scripts) in your output package respectively.
Specify `-ExportCatalog` to include the catalogs of the staged binaries. This option requires artifacts from GitHub Actions, since local builds have no catalog.
