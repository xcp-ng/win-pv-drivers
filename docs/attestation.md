# Artifact attestation

Artifact attestation helps establish a link between the built binaries and their corresponding source code.
In the context of XCP-ng Windows Guest Tools (WinPV for short), our artifact attestation aims to extend this link to signed binaries (WHQL-signed drivers, EV-signed guest agent, etc.)
With this, even signed binaries benefit from an attested build pipeline.

## How to verify binaries

### Step 1: Obtain attested archives

Each release build produces four attested archives: `drivers.zip`, `xenplus.zip`, `xstdvga.zip` and `components.zip`.
They contain the unsigned binaries and a catalog of these binaries (`catalog.csv`).

Release notes normally link to the GitHub Actions run that built the binaries, for example:

> Original build: https://github.com/xcp-ng/win-pv-drivers/actions/runs/42394548942

Use this link to find the archives and their attestation.
If a release combines drivers from several builds, verify each driver against the archive from its own build.

**Note**: The xstdvga driver in the release installer is built and released separately, and is not attested.
It does not come from the attested `xstdvga.zip`, so the steps below do not apply to it.

### Step 2: Verify archive attestation

Use the GitHub CLI to verify the unextracted archive as downloaded for correspondence with its source code.
For example, for the drivers of release `v9.2.445`:

```
$ gh attestation verify drivers.zip -R xcp-ng/win-pv-drivers --deny-self-hosted-runners --source-ref refs/tags/v9.2.445
Loaded digest sha256:95cb5fba7a9b730ea8430382edbb06f1102c8fcdde84e926ff729feaa9000d8f for file://drivers.zip
Loaded 1 attestation from GitHub API

The following policy criteria will be enforced:
- Predicate type must match:..................... https://slsa.dev/provenance/v1
- Source Repository Owner URI must match:........ https://github.com/xcp-ng
- Source Repository URI must match:.............. https://github.com/xcp-ng/win-pv-drivers
- Source repo ref must match:.................... refs/tags/v9.2.445
- Subject Alternative Name must match regex:..... (?i)^https://github\.com/xcp-ng/win-pv-drivers/
- OIDC Issuer must match:........................ https://token.actions.githubusercontent.com
- Action workflow Runner Environment must match : github-hosted

✓ Verification succeeded!

The following 1 attestation matched the policy criteria

- Attestation #1
  - Build repo:..... xcp-ng/win-pv-drivers
  - Build workflow:. .github/workflows/build-installer.yml@refs/tags/v9.2.445
  - Signer repo:.... xcp-ng/win-pv-drivers
  - Signer workflow: .github/workflows/build-attested.yml@refs/tags/v9.2.445
```

If you have downloaded the attestation bundle, add `-b <bundle>.sigstore.json` to use it instead of fetching the attestation from GitHub.

**Note**: Always pass `--source-ref` to ensure correspondence between the binaries and a specific tag.

### Step 3: Verify final binaries

Extract the verified archive, then use its catalog and the [artifact.psm1](/scripts/artifact.psm1) PowerShell module to verify the signed binaries:

```powershell
Expand-Archive .\drivers.zip -DestinationPath .\drivers
Import-Module .\scripts\artifact.psm1 -Force
Test-ArtifactCatalog -TrustedCatalog (Import-Csv .\drivers\catalog.csv) -ComparePath .\drivers-signed\xenbus -CatalogPrefix .\xenbus -Include *.sys, *.dll, *.exe, *.inf
```

The command prints the differences between the catalog and the signed binaries.
No output means that they match.

**Tip**: You can verify parts of the catalog by choosing `CatalogPrefix` accordingly.

## Implementation details

WinPV's build and attestation machinery is provided by [GitHub Actions](https://docs.github.com/en/actions/security-for-github-actions/using-artifact-attestations/using-artifact-attestations-to-establish-provenance-for-builds).

The main build pipelines (e.g. [build-drivers](/.github/workflows/build-drivers.yml)) provide unsigned binaries.
[build-attested](/.github/workflows/build-attested.yml) runs these pipelines and attests the resulting archives.
[build-installer](/.github/workflows/build-installer.yml) runs build-attested, then provides a complete installer using testsigned binaries.
The installer is not attested.

Here are the general build steps:

1. Inject branding information
2. Execute build script
3. Generate catalog
4. Upload the build and its catalog as one archive
5. Attest the archives
6. Build the testsigned installer

See below for explanations of specific elements of the build steps.

### Branding information and attestation safety

In normal builds, branding is injected via [branding.ps1](/docs/build.md).
However, this route is not secure against malicious instructions injected via the branding file.

To mitigate this issue, we inject branding via a [sanitization script](/scripts/branding-ci.ps1), which verifies that branding variables follow an authorized pattern.
Signing certificates are injected via a [similar script](/scripts/signer-ci.ps1).
Moreover, our production build process is totally secrets-free, allowing anyone to easily rebuild without needing access to a signing token.

### Catalog generation

Standard attestation protects an artifact's flat hash.
Once a binary is attested with GitHub, it cannot be modified whatsoever without breaking the attestation, including re-signing the binary with another certificate.

To extend the attestation to re-signed binaries, we use a *catalog file* (not the same as Windows `.cat` catalogs).
Catalog files are simple CSV files containing the relative path of each artifact and its Authenticode hash.
We use Authenticode hashes instead of flat hashes to avoid breaking the attestation when re-signing.
The catalog file is part of the attested archive.

### Catalog verification

`Test-ArtifactCatalog` provides catalog filtering, prefix stripping and path normalization features.
See `artifact.psm1` for details.
