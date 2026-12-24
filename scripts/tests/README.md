# Mock builds and tests of the build scripts

`New-MockArchives.ps1` creates small archives that replace the real build archives in `input`.
They can be staged, checked and built into an installer without building the drivers, xenplus or components.

> [!WARNING]
> Never install an MSI made from these archives. Its drivers, services and custom actions do not work.

## Mock archives

```powershell
.\scripts\tests\New-MockArchives.ps1
```

The default output folder is `input\mock`, which git ignores. Every run creates new certificates and archives.

| Path | Content |
|---|---|
| `build-1\`, `build-2\` | The 11 unsigned archives of a build, with the names, layouts and files of the CI archives |
| `combined\drivers-<build>.zip` | All drivers of a build in one archive, with `catalog.csv` in the root |
| `signed\Signed_drivers-1.zip` | Signed drivers in `drivers\<name>\`, as from attestation signing |
| `signed\Signed_drivers-2.zip` | Signed drivers in `drivers\<GUID>\`. The WHQL archive of xstdvga has this layout. For an archive with several drivers, it is an assumption |
| `signed\Signed_xstdvga-<build>.zip` | Signed xstdvga in `drivers\<GUID>\` |
| `broken\` | Variants of xenvif from build 1 with one defect each, named after the defect |
| `releases\*.psd1` | Parameters for `stage-prebuilt.ps1`, including `-ArchiveHash` |
| `certificates\` | `local.pfx` replaces `$Env:SIGNER`, and `vendor.pfx` replaces the signature of Microsoft. They have no password |
| `mock-archives.txt` | Marks the folder as created by the script, which refuses to replace other folders |

All files of the two builds have different hashes. Text files, INFs and binaries contain the number of their build.
Only the xeniface package of build 1 contains `xenagent.dll`, so that files left over from another build can be detected.

| Release | Drivers | `TestSigned` | `Production` |
|---|---|---|---|
| `release` | All from build 1 | All signed by the vendor | All signed by the vendor |
| `new-driver` | xenvif from build 2, without signed files | xenvif signed locally | Stops, names xenvif |
| `two-builds` | xenvif from build 2, signed archives of both builds | All signed by the vendor | All signed by the vendor |

All of them can be staged as `Unsigned`.

## Building a mock installer

```powershell
.\scripts\tests\New-MockBuildRoot.ps1 -Path C:\mock-build

$Release = Import-PowerShellDataFile .\input\mock\releases\release.psd1
C:\mock-build\scripts\stage-prebuilt.ps1 @Release -BuildType Unsigned
C:\mock-build\build-installer.ps1 -Configuration Release -Platform x64 -BuildType Unsigned -ExportSymbols -ExportCatalog
```

`New-MockBuildRoot.ps1` copies the scripts and the installer sources, and creates a mock `branding.ps1`.
The build then does not change `staging` and `output` of the repository, and does not use your certificate.
Use a path without spaces, because `XenDrivers.wixproj` does not quote the paths of its scripts.
`-Sbom` does not work, because the sources of the components are not copied.

For a testsigned build with only local signatures, call `$Release.Remove("DriversSigned")` and `$Release.Remove("XstdvgaSigned")`, and use `-BuildType TestSigned`.

`signtool.exe` rejects the vendor signatures of the mock archives, because they are not from Microsoft. `gh.exe` rejects the CSV catalogs, because they are not from GitHub Actions.
Production builds, and testsigned builds with vendor signatures, therefore need fakes of these programs.
Use a separate PowerShell window for such a build, and dot-source `FakeTools.ps1` in it first:

```powershell
. .\scripts\tests\FakeTools.ps1
```

## Tests

```powershell
.\scripts\tests\Invoke-BuildScriptTests.ps1
```

The script runs all tests in PowerShell 7 and Windows PowerShell, with new mock archives in a temporary folder.
Both need Pester 5 or later. Windows only includes Pester 3, so install it in each of them:

```powershell
Install-Module Pester -MinimumVersion 5.0 -Scope CurrentUser -SkipPublisherCheck
```

The `test-build-scripts` workflow runs the script for each pull request.

To run one test file with the archives in `input\mock`, use `Invoke-Pester`:

```powershell
Invoke-Pester .\scripts\tests\StagePrebuilt.Tests.ps1
```

| File | Tests | Not real |
|---|---|---|
| `StagePrebuilt.Tests.ps1` | Build types, drivers from several builds, rejected archives, old staging trees | Archives |
| `TestStagingReadiness.Tests.ps1` | Trees of each type, incomplete packages, files changed after staging | Archives. `signtool.exe` and `gh.exe` in the test that accepts a production tree |
| `BuildInstaller.Tests.ps1` | Names, options, exports, `-StageLocal` | Archives and `msbuild.exe`. `signtool.exe` and `gh.exe` for the production build |
| `RealArchives.Tests.ps1` | An attestation-signed xenhid and a WHQL-signed xstdvga | All other archives |
| `MockArchives.Tests.ps1` | The mock archives contain every file that the installer sources use | Archives |

Use fakes only if the real program cannot run or cannot accept the mock archives.

Tests with the real `signtool.exe` need the Windows SDK. `Invoke-BuildScriptTests.ps1` finds it, but for `Invoke-Pester` it must be in the path.
The tests do not check real attestations or the MSI.

`assets\` contains the real drivers of `RealArchives.Tests.ps1`:

| Archives | Source |
|---|---|
| `xenhid.zip`, `Signed_xenhid.zip` | xenhid 9.2.445, before and after attestation signing |
| `xstdvga.zip`, `Signed_xstdvga.zip` | xstdvga 0.1.211.1039, before and after WHQL signing |

The archives contain only the binary, INF and `.cat` file of each driver. The symbols and SBOMs in the unsigned archives are placeholders.
