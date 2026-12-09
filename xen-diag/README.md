# xen-diag

Read-only diagnostics for Windows guests on Xen. It is a standalone support and
development tool: it is tracked here but not built by `build-components.ps1`
and not shipped in the installer.

> **Not officially supported.** xen-diag is an unofficial developer tool, not
> part of the supported PV tools. Its output, commands and exit codes may change
> or break at any time, and its verdicts are heuristics, not authoritative
> support guidance. Do not base support cases or automation on it.

Every probe only reads. It loads no driver, makes no hypercall, executes no
RDMSR/WRMSR and writes no registry value, so it is safe on production VMs.
XenStore is read through the installed xeniface driver. If xeniface is missing,
or its device refuses an unelevated process, the XenStore values are reported
as unavailable and every other probe still runs.

## Build

Open `xen-diag.vcxproj` in Visual Studio, or:

```
msbuild xen-diag.vcxproj /p:Configuration=Release /p:Platform=x64
```

The output is `x64\Release\xen-diag.exe`, statically linked against the CRT.
The x64 build is the main one. A Win32 build run under WOW64 shows the 32-bit
QPC path, which the `DISABLE_32BIT` bypass flag concerns.

## Commands

```
xen-diag [command] [--iterations N] [--interval MS] [--count N] [--out FILE]
```

| Command | What it does |
|---|---|
| `all` (default) | `info`, then the Viridian, QPC and driver doctors, then a summary |
| `info` | Xen leaves (`XenVMMXenVMM` base, version, time leaf, vCPU and domain id), raw Viridian leaves, Windows build, processors and groups, processors listed in the ACPI MADT, the full boot command line (`SystemStartOptions`) with each `XEN:` option evaluated the way the drivers parse it, and the speculative-execution mitigations the kernel reports (KVA shadow, branch target injection, SSBD, MDS/FB clearing, BHB, and the retbleed, GDS, SRSO, divide-by-zero and RFDS statuses) with the `FeatureSettingsOverride` registry values, and the VM identity: the VM UUID from its three sources (SMBIOS type 1 UUID, SMBIOS type 1 serial number, XenStore `vm` path) with whether they agree, the SMBIOS BIOS and system strings and OEM strings, and the XenStore `name`, `domid` and `memory/*` keys |
| `viridian` | Viridian doctor: the `platform/viridian*` keys as XenStore shows them (read through xeniface), checked against the XCP-ng documentation's recommendations ("Enabling Viridian extensions") with the `xe` command that sets the missing ones (a key with a CPUID sign is judged by it: the hypercall and processor-mask keys by their leaf 0x40000004 bits, `viridian_no_vp_limit` by leaf 0x40000005 EAX being 0xFFFFFFFF or a limit above 64, so a key the host does not apply shows as off); the vCPUs XenStore marks online (`cpu/<n>/availability`) against the processors Windows runs; the Viridian leaves decoded and judged by the Hyper-V TLFS alone |
| `qpc` | QPC doctor: class 124 KernelTransition, `KUSER_SHARED_DATA` QPC fields, the class 197 reference TSC page, cross-checks of the page scale against Xen's guest TSC frequency and of QPC against the page or TSC, timing, and a verdict |
| `bench` | ns/op for QPC, `NtQueryPerformanceCounter`, RDTSC(P), CPUID exits and `GetTickCount64`, plus timer resolution, `Sleep(1)` latency and cross-processor QPC/TSC monotonicity |
| `monitor` | One line per sample of Xen's time leaf, the TSC page, QPC flags and QPC cost, marking fields that changed. Run it across a live migration. |
| `drivers` | WinPV driver doctor: Xen services (start type, state, file version, vendor), Xen and emulated devices with problem codes, phantom devices, the next boot's emulated-device unplug, pending driver reboot requests, `XEN:` boot options, xenfilt's active device, class filters, legacy or mixed-vendor stacks |

The report is plain text. Each section has a title, its values are aligned in
columns, and lists such as CPUID leaves, services and findings print as tables.
`monitor` prints one table row per sample. Each doctor ends with a findings
table. A finding has a level (`OK`, `INFO`, `WARN` or `FAIL`), an id and a
message.

## Emulated device unplug

`drivers` reports what xen.sys will decide at the next boot, using the rules in
`xenbus/src/xen/unplug.c` (`UnplugSetRequest`). It decides separately for disks
and for NICs:

1. If `Services\XEN\ForceUnplug\<TYPE>` is nonzero, the emulated devices are
   unplugged. Nothing else is consulted.
2. Otherwise, if `Services\XEN\Unplug\<TYPE>` is absent or 0, the emulated
   devices are kept.
3. Otherwise, if no subkey of `Enum\XENBUS` has `VBD` (disks) or `VIF` (NICs)
   in its name, the request is vetoed and the emulated devices are kept.
4. Otherwise they are unplugged.

`Unplug\<TYPE>` is a counter, not a pending flag. The xenvbd adapter and each
xenvif PDO increment it when they start and decrement it when they stop.
xen.sys deletes it at boot. A nonzero value at run time is therefore the normal
state of working PV drivers.

`ForceUnplug` is written by INFs built with `FORCE_UNPLUG`. The drivers never
delete it, and XenBootFix removes it during recovery.

`XEN:BOOT_EMULATED=TRUE` in the boot options limits a disk unplug to auxiliary
IDE disks.

QEMU can still refuse a blacklisted driver version. That handshake happens on
I/O ports, so user mode cannot see it.

## QPC verdicts

| Verdict | Rule | Exit |
|---|---|---|
| `FAST_HV_PAGE` | KernelTransition clear, bypass has `ENABLED` and `USE_HV_PAGE`, TscSequence not 0, page scale matches Xen | 0 |
| `FAST_TSC` | KernelTransition clear, bypass enabled without `USE_HV_PAGE` | 0 |
| `SLOW_KERNEL` | KernelTransition set | 1 |
| `INCONSISTENT` | Sources disagree, a cross-check fails, or QPC costs at least half the forced syscall while the flags say fast | 2 |
| `ERROR` | Neither class 124 nor `KUSER_SHARED_DATA` answered | 3 |

Timing never decides the verdict by itself. It can only move a fast verdict to
`INCONSISTENT`.

The cross-checks:

- **scale_matches_xen**: the page's TscScale is within 10 ppm of `2^64 * 10^4 / tsc_khz`,
  the TLFS scale for the guest kHz in Xen's time leaf (reference time counts 100 ns units).
- **qpc_reads_page**: `umulh(tsc, TscScale) + TscOffset + QpcBias` brackets
  `QueryPerformanceCounter()` between two ordered RDTSCs.
- **qpc_reads_tsc**: on the raw TSC path, `(tsc + QpcBias) >> QpcShift` brackets
  `QueryPerformanceCounter()` the same way.

The `KUSER_SHARED_DATA` offsets come from Wine's `include/ddk/wdm.h`. They are
used only when `QpcFrequency` at +0x300 equals `QueryPerformanceFrequency()`.

## Third-party material

The speculation-control information classes, bit masks and status values in
`mitigations.cpp` come from Microsoft's SpeculationControl PowerShell module
(MIT License, Copyright (c) Microsoft Corporation). The license text is kept in
that file's header. The module defines no TSA status field, so neither does
this section.

## Exit codes

| Code | Meaning |
|---|---|
| 0 | ok |
| 1 | warnings (qpc: `SLOW_KERNEL`) |
| 2 | failures (qpc: `INCONSISTENT`) |
| 3 | could not diagnose (qpc: `ERROR`; info: no Xen found) |
| 64 | usage error |
| 74 | output file error |

`all` returns the worst of its doctors. `bench` and `monitor` return 0 unless
`bench` finds a problem.
