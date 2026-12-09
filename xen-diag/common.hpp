#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <intrin.h>

#include <cstdint>
#include <string>
#include <vector>

#include "writer.hpp"

#if !defined(_M_IX86) && !defined(_M_X64)
#error "xen-diag supports x86 and x64 only"
#endif

//
// Exit codes. Doctors return the worst finding level; the QPC doctor returns its verdict code (same range).
//
constexpr int EXIT_DIAG_OK = 0;
constexpr int EXIT_DIAG_WARN = 1;
constexpr int EXIT_DIAG_FAIL = 2;
constexpr int EXIT_DIAG_ERROR = 3;
constexpr int EXIT_DIAG_USAGE = 64;
constexpr int EXIT_DIAG_IO = 74;

//
// NT definitions, declared here rather than taken from winternl.h/ntstatus.h.
//
typedef LONG XD_NTSTATUS;
constexpr XD_NTSTATUS XD_STATUS_SUCCESS = 0;
constexpr XD_NTSTATUS XD_STATUS_INFO_LENGTH_MISMATCH = (XD_NTSTATUS)0xC0000004L;
constexpr XD_NTSTATUS XD_STATUS_INVALID_INFO_CLASS = (XD_NTSTATUS)0xC0000003L;
#define XD_NT_SUCCESS(s) ((XD_NTSTATUS)(s) >= 0)

typedef XD_NTSTATUS(NTAPI *PFN_NT_QUERY_SYSTEM_INFORMATION)(ULONG, PVOID, ULONG, PULONG);
typedef XD_NTSTATUS(NTAPI *PFN_NT_QUERY_PERFORMANCE_COUNTER)(LARGE_INTEGER *, LARGE_INTEGER *);
typedef XD_NTSTATUS(NTAPI *PFN_NT_QUERY_TIMER_RESOLUTION)(PULONG, PULONG, PULONG);
typedef XD_NTSTATUS(NTAPI *PFN_RTL_GET_VERSION)(OSVERSIONINFOEXW *);

// ntdll exports resolved once at first use. A member is NULL when this Windows does not export it.
struct NtApi {
    PFN_NT_QUERY_SYSTEM_INFORMATION NtQuerySystemInformation;
    PFN_NT_QUERY_PERFORMANCE_COUNTER NtQueryPerformanceCounter;
    PFN_NT_QUERY_TIMER_RESOLUTION NtQueryTimerResolution;
    PFN_RTL_GET_VERSION RtlGetVersion;
};
const NtApi &Nt();

//
// CPUID.
//

// CPUID 1 ECX bit 31: set by hypervisors, reserved (zero) on bare metal (Intel SDM, AMD APM CPUID 1).
constexpr uint32_t CPUID_1_ECX_HYPERVISOR = 1u << 31;
// CPUID 0x80000001 EDX bit 27: RDTSCP is available.
constexpr uint32_t CPUID_80000001_EDX_RDTSCP = 1u << 27;

// The hypervisor CPUID range starts here; Xen's leaves may sit higher (see GatherXen).
constexpr uint32_t HV_CPUID_BASE = 0x40000000;

// Xen leaves, as offsets from the base where "XenVMMXenVMM" was found
// (xen/include/public/arch-x86/cpuid.h, XEN_CPUID_LEAF(i)).
constexpr uint32_t XEN_LEAF_VERSION = 1;
constexpr uint32_t XEN_LEAF_HYPERCALL = 2;
constexpr uint32_t XEN_LEAF_TIME = 3;
constexpr uint32_t XEN_LEAF_HVM = 4;

// Xen time leaf subleaves: 0 = flags, mode, guest kHz, incarnation; 1 = vtsc scaling; 2 = host kHz.
constexpr uint32_t XEN_TIME_SUBLEAVES = 3;

// Time leaf subleaf 0 EAX (cpuid.h: XEN_CPUID_TSC_EMULATED, XEN_CPUID_HOST_TSC_RELIABLE,
// XEN_CPUID_RDTSCP_INSTR_AVAIL).
constexpr uint32_t XEN_TIME_TSC_EMULATED = 1u << 0;
constexpr uint32_t XEN_TIME_HOST_TSC_RELIABLE = 1u << 1;
constexpr uint32_t XEN_TIME_RDTSCP_AVAILABLE = 1u << 2;

// HVM leaf EAX (cpuid.h: XEN_HVM_CPUID_VCPU_ID_PRESENT, XEN_HVM_CPUID_DOMID_PRESENT): EBX holds the vCPU ID
// and ECX the domain ID only when these bits are set.
constexpr uint32_t XEN_HVM_VCPU_ID_PRESENT = 1u << 3;
constexpr uint32_t XEN_HVM_DOMID_PRESENT = 1u << 4;

struct CpuidRegs {
    uint32_t eax, ebx, ecx, edx;
};
CpuidRegs Cpuid(uint32_t leaf, uint32_t subleaf = 0);
std::string CpuidSignature(const CpuidRegs &r); // EBX:ECX:EDX as 12 chars, non-printable bytes as '?'
bool HypervisorPresent();
bool CpuHasRdtscp();
uint64_t RdtscOrdered(); // RDTSC fenced on both sides with LFENCE
uint64_t MulHi64(uint64_t a, uint64_t b);

//
// How a probe ended.
//
enum class ProbeKind { NotRun, Ok, NtStatus, Win32, Exception, Unavailable };
struct ProbeResult {
    ProbeKind kind = ProbeKind::NotRun;
    uint32_t code = 0; // NTSTATUS, Win32 error or exception code, per kind
    std::string note;  // shown after the result; the reason for Unavailable

    bool Ok() const {
        return kind == ProbeKind::Ok;
    }
    static ProbeResult Success() {
        return {ProbeKind::Ok, 0, {}};
    }
    static ProbeResult Status(XD_NTSTATUS s) {
        if (XD_NT_SUCCESS(s))
            return {ProbeKind::Ok, (uint32_t)s, {}};
        return {ProbeKind::NtStatus, (uint32_t)s, {}};
    }
    static ProbeResult Win32Error(DWORD e) {
        return {ProbeKind::Win32, e, {}};
    }
    static ProbeResult Exception(DWORD c) {
        return {ProbeKind::Exception, c, {}};
    }
    static ProbeResult Unavailable(const std::string &why) {
        return {ProbeKind::Unavailable, 0, why};
    }
};
std::string ProbeText(const ProbeResult &r);
void EmitProbe(Writer &w, const char *key, const ProbeResult &r);

//
// Doctor findings.
//
enum class Level { Ok, Info, Warn, Fail };
struct Finding {
    Level level;
    std::string id;
    std::string message;
};
struct Findings {
    std::vector<Finding> items;
    void Add(Level level, const char *id, const std::string &message) {
        items.push_back({level, id, message});
    }
    Level Worst() const;
    int ExitCode() const;
};
void EmitFindings(Writer &w, const Findings &f);
const char *LevelName(Level level);

//
// Strings.
//
std::string Format(const char *fmt, ...); // truncates at 1023 characters
std::string HexString(uint64_t v, int digits = 8);
std::string Narrow(const std::wstring &w);
std::string Narrow(const wchar_t *w);
// Comma-separated names of the bits set in value & onlyMask; "bitN" when names (or its entry) is NULL.
std::string BitNames(uint32_t value, const char *const names[32], uint32_t onlyMask = 0xFFFFFFFF);

//
// Timing helpers (QPC based).
//
double NsPerOp(int64_t ticks, uint64_t ops);
int64_t QpcNow();
int64_t QpcFrequency();
double TimeQpcCalls(uint64_t n);
// Times n NtQueryPerformanceCounter calls. Returns false, with *status set when the call failed, if the
// export is missing or a first call fails.
bool TimeNtQpcCalls(uint64_t n, double *ns, XD_NTSTATUS *status);

//
// Collected data shared between commands.
//
struct EnvInfo {
    bool versionOk = false;
    DWORD major = 0, minor = 0, build = 0;
    WORD spMajor = 0;
    WORD productType = 0;
    std::string processArch;
    int wow64 = -1; // -1 unknown
    USHORT nativeMachine = 0;
    DWORD activeProcessors = 0;
    WORD activeGroups = 0;
    std::vector<DWORD> perGroup;
    ProbeResult madt;
    uint32_t madtLapicTotal = 0, madtLapicEnabled = 0;
    uint32_t madtX2Total = 0, madtX2Enabled = 0;

    uint32_t FirmwareEnabled() const {
        return madtLapicEnabled + madtX2Enabled;
    }
    uint32_t FirmwareTotal() const {
        return madtLapicTotal + madtX2Total;
    }
    // Best guess of the VM's vCPU count as seen from inside: the larger of the active processor count and
    // the enabled MADT entries.
    uint32_t VcpuEstimate() const;
};
void GatherEnv(EnvInfo &env);
void EmitEnv(Writer &w, const EnvInfo &env);

// HKLM\SYSTEM\CurrentControlSet\Control\SystemStartOptions, parsed the way xenbus does
// (RegistryQuerySystemStartOption): space-separated tokens, case-sensitive prefix match, first match wins.
struct BootOptions {
    bool ok = false; // false when the value could not be read
    std::string raw;
    std::vector<std::string> tokens;

    // Finds the first token starting with prefix and stores the rest of it in *value, when value is not NULL.
    bool Find(const char *prefix, std::string *value) const;
};
BootOptions ReadBootOptions();
void EmitBootOptions(Writer &w, const BootOptions &b);
// Adds a finding for each XEN: option that is malformed, unknown, repeated or not at its default, and one for
// safe mode.
void CheckBootOptions(const BootOptions &b, Findings &findings);

// Speculative-execution mitigations the kernel reports (classes 196 and 201) and the registry override.
void EmitMitigations(Writer &w);

struct CpuidLeaf {
    uint32_t leaf, subleaf;
    CpuidRegs r;
};
void EmitLeaves(Writer &w, const char *key, const std::vector<CpuidLeaf> &leaves);

struct XenInfo {
    bool hvPresent = false;
    std::string firstSignature; // at HV_CPUID_BASE, whoever it is
    bool found = false;
    uint32_t base = 0;
    uint32_t maxLeaf = 0;
    uint32_t major = 0, minor = 0;
    std::vector<CpuidLeaf> leaves;
    bool hasLeaf2 = false;
    uint32_t hypercallPages = 0, msrBase = 0;
    bool hasTime = false;
    CpuidRegs time0{}, time1{}, time2{}; // time leaf subleaves 0..2
    bool hasHvm = false;
    CpuidRegs hvm{};

    bool Vtsc() const {
        return hasTime && (time0.eax & XEN_TIME_TSC_EMULATED);
    }
    bool HostTscSafe() const {
        return hasTime && (time0.eax & XEN_TIME_HOST_TSC_RELIABLE);
    }
    uint32_t GuestKhz() const {
        if (!hasTime)
            return 0;
        return time0.ecx;
    }
};
void GatherXen(XenInfo &xen);
void EmitXen(Writer &w, const XenInfo &xen);

// VM identity: SMBIOS BIOS and system information (UUID, serial number, OEM strings) and this domain's
// XenStore keys (vm, name, domid, memory), with the domain ID from xen's HVM leaf when present.
void EmitVm(Writer &w, const XenInfo &xen);

struct ViridianInfo {
    bool hvPresent = false;
    bool present = false;
    std::string signature;
    uint32_t maxLeaf = 0;
    std::vector<CpuidLeaf> leaves;
    CpuidRegs Leaf(uint32_t leaf) const; // zeros if absent
};
void GatherViridian(ViridianInfo &v);
void EmitViridianRaw(Writer &w, const ViridianInfo &v);

//
// Commands. Each returns its exit code.
//
struct Options {
    uint64_t iterations = 1000000; // calls per timing loop; 0 skips the QPC doctor's timing
    uint32_t intervalMs = 1000;    // monitor sampling interval
    uint64_t count = 0;            // monitor samples; 0 samples until Ctrl+C
};
int CmdInfo(Writer &w, const Options &o);
int CmdViridian(Writer &w, const Options &o);
int CmdQpc(Writer &w, const Options &o);
int CmdBench(Writer &w, const Options &o);
int CmdMonitor(FILE *out, const Options &o);
int CmdDrivers(Writer &w, const Options &o);

// Doctors over already gathered hypervisor data. Each emits its section, ending with its findings or verdict,
// and returns its exit code.
int ViridianDoctor(Writer &w, const EnvInfo &env, const XenInfo &xen, const ViridianInfo &v);
// iterations: calls per timing loop; 0 skips timing, so the verdict rests on flags and cross-checks only.
int QpcDoctor(Writer &w, const XenInfo &xen, uint64_t iterations);
int DriversDoctor(Writer &w, const XenInfo &xen);
