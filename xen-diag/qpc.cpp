// QPC doctor and monitor.
//
// Answers whether QueryPerformanceCounter() stays in user mode, whether the Hyper-V reference TSC page
// is valid and read by QPC, and ties both to Xen's time leaf. Sources, from most to least authoritative:
//   1. SystemQueryPerformanceCounterInformation (class 124), documented by Microsoft;
//   2. KUSER_SHARED_DATA QPC fields (offsets from Wine's include/ddk/wdm.h, validated before use);
//   3. SystemHypervisorSharedPageInformation (class 197), the reference TSC page mapping;
//   4. timing of QPC against the forced NtQueryPerformanceCounter system call.

#include "common.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

//
// Data sources and their layouts
//

constexpr ULONG SystemQueryPerformanceCounterInformation = 124;
constexpr ULONG SystemHypervisorSharedPageInformation = 197;

// Class 124 input and output. The caller sets Version.
struct XdQpcInformation {
    ULONG Version;
    ULONG Flags;
    ULONG ValidFlags; // a bit set here means the same bit of Flags is meaningful
};
constexpr ULONG QPC_INFORMATION_VERSION = 1;
constexpr ULONG QPC_FLAG_KERNEL_TRANSITION = 0x1;

// Class 197 output: the user-mode mapping of the hypervisor reference TSC page, or NULL.
struct XdHypervisorSharedPageInformation {
    PVOID HypervisorSharedUserVa;
};

// KUSER_SHARED_DATA is mapped read-only at this address in every process.
constexpr uintptr_t KUSER_SHARED_DATA_VA = 0x7FFE0000;

// The QPC fields of KUSER_SHARED_DATA, padded to their offsets. The SDK does not declare this part of the
// structure; the offsets are Wine's (include/ddk/wdm.h) and differ across Windows versions in principle, so
// ReadQpcState trusts them only when QpcFrequency equals QueryPerformanceFrequency().
struct XdKuserSharedDataQpc {
    BYTE Reserved0[0x300];
    LONG64 QpcFrequency;
    BYTE Reserved1[0x3B8 - 0x300 - sizeof(LONG64)];
    DWORD64 QpcBias;
    BYTE Reserved2[0x3C6 - 0x3B8 - sizeof(DWORD64)];
    BYTE QpcBypassEnabled; // SHARED_GLOBAL_FLAGS_QPC_BYPASS_* below
    BYTE QpcShift;
};
static_assert(offsetof(XdKuserSharedDataQpc, QpcFrequency) == 0x300, "Wine: QpcFrequency at 0x300");
static_assert(offsetof(XdKuserSharedDataQpc, QpcBias) == 0x3B8, "Wine: QpcBias at 0x3B8");
static_assert(offsetof(XdKuserSharedDataQpc, QpcBypassEnabled) == 0x3C6, "Wine: QpcBypassEnabled at 0x3C6");
static_assert(offsetof(XdKuserSharedDataQpc, QpcShift) == 0x3C7, "Wine: QpcShift at 0x3C7");

// SHARED_GLOBAL_FLAGS_QPC_BYPASS_* bits of QpcBypassEnabled. Zero means QPC enters the kernel.
constexpr uint8_t QPC_BYPASS_ENABLED = 0x01;
constexpr uint8_t QPC_BYPASS_USE_HV_PAGE = 0x02;
constexpr uint8_t QPC_BYPASS_USE_RDTSCP = 0x80;
static const char *const BypassNames[32] = {
    "ENABLED",
    "USE_HV_PAGE",
    "DISABLE_32BIT",
    nullptr,
    "USE_MFENCE",
    "USE_LFENCE",
    "A73_ERRATA",
    "USE_RDTSCP",
};

// What Wine's QPC tests expect from Windows: on the page path, bypass ENABLED|USE_HV_PAGE|USE_RDTSCP, a
// 10 MHz frequency (the reference time counts 100 ns units) and no shift; on the raw TSC path, a shift of 10.
constexpr uint8_t WINE_HV_PAGE_BYPASS = QPC_BYPASS_ENABLED | QPC_BYPASS_USE_HV_PAGE | QPC_BYPASS_USE_RDTSCP;
constexpr uint64_t WINE_HV_PAGE_FREQUENCY = 10000000;
constexpr uint8_t WINE_HV_PAGE_SHIFT = 0;
constexpr uint8_t WINE_RAW_TSC_SHIFT = 10;

// HV_REFERENCE_TSC_PAGE (TLFS, "Partition Reference TSC Mechanism"); the rest of the 4 KiB page is reserved.
// Reference time = ((TSC * TscScale) >> 64) + TscOffset. TscSequence 0 means the page is invalid and the
// guest must use another time source.
struct XdReferenceTscPage {
    DWORD TscSequence;
    DWORD Reserved1;
    DWORD64 TscScale;
    LONG64 TscOffset;
};
static_assert(offsetof(XdReferenceTscPage, TscSequence) == 0, "TLFS: TscSequence at 0");
static_assert(offsetof(XdReferenceTscPage, TscScale) == 8, "TLFS: TscScale at 8");
static_assert(offsetof(XdReferenceTscPage, TscOffset) == 16, "TLFS: TscOffset at 16");

//
// Guarded reads. These functions use SEH, so their locals must be PODs.
//

struct KuserQpc {
    uint64_t frequency;
    uint64_t bias;
    uint8_t bypass;
    uint8_t shift;
};

// Returns 0, or the exception code if the page is not readable.
static DWORD ReadKuserQpc(KuserQpc *out) {
    __try {
        const volatile XdKuserSharedDataQpc *k = (const volatile XdKuserSharedDataQpc *)KUSER_SHARED_DATA_VA;
        out->frequency = (uint64_t)ReadNoFence64(&k->QpcFrequency);
        out->bias = ReadULong64NoFence(&k->QpcBias);
        out->bypass = ReadUCharNoFence(&k->QpcBypassEnabled);
        out->shift = ReadUCharNoFence(&k->QpcShift);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

struct RefTscSnapshot {
    uint32_t sequence;
    uint64_t scale;
    int64_t offset;
    uint32_t retries; // attempts discarded because TscSequence changed during the read
};

constexpr uint32_t REF_TSC_READ_ATTEMPTS = 100;
constexpr DWORD READ_UNSTABLE = 1; // a status no SEH exception code takes

// Reads a consistent snapshot of the reference TSC page. The hypervisor rewrites the page in place and changes
// TscSequence with it, so a snapshot counts only when TscSequence reads the same before and after the other
// fields. Plain loads keep that order: the compiler does not reorder volatile accesses among themselves, and
// x86 does not reorder loads with other loads (Intel SDM vol. 3A, "Memory Ordering in P6 and More Recent
// Processor Families").
// Returns 0, READ_UNSTABLE when every attempt raced an update, or the exception code.
static DWORD ReadRefTscPage(uintptr_t va, RefTscSnapshot *out) {
    __try {
        const volatile XdReferenceTscPage *page = (const volatile XdReferenceTscPage *)va;
        for (uint32_t attempt = 0; attempt < REF_TSC_READ_ATTEMPTS; attempt++) {
            DWORD before = ReadULongNoFence(&page->TscSequence);
            DWORD64 scale = ReadULong64NoFence(&page->TscScale);
            LONG64 offset = ReadNoFence64(&page->TscOffset);
            DWORD after = ReadULongNoFence(&page->TscSequence);
            if (before == after) {
                out->sequence = before;
                out->scale = scale;
                out->offset = offset;
                out->retries = attempt;
                return 0;
            }
        }
        out->retries = REF_TSC_READ_ATTEMPTS;
        return READ_UNSTABLE;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

//
// QPC state
//

struct QpcState {
    ProbeResult c124;
    ULONG c124Length = 0;
    XdQpcInformation c124Out{};
    int kernelTransition = -1; // -1 when class 124 does not report it

    ProbeResult kuser;
    KuserQpc k{};
    bool kTrusted = false; // k matches QueryPerformanceFrequency(), so the offsets hold on this Windows

    ProbeResult c197;
    ULONG c197Length = 0;
    uintptr_t pageVa = 0;
    ProbeResult page;
    RefTscSnapshot ref{};

    bool PageValid() const {
        return page.Ok() && ref.sequence != 0;
    }
};

static void QueryClass124(QpcState &s, PFN_NT_QUERY_SYSTEM_INFORMATION ntqsi) {
    XdQpcInformation info{QPC_INFORMATION_VERSION, 0, 0};
    ULONG length = 0;
    s.c124 = ProbeResult::Status(ntqsi(SystemQueryPerformanceCounterInformation, &info, sizeof(info), &length));
    s.c124Length = length;
    if (!s.c124.Ok())
        return;
    s.c124Out = info;
    if (info.ValidFlags & QPC_FLAG_KERNEL_TRANSITION)
        s.kernelTransition = (info.Flags & QPC_FLAG_KERNEL_TRANSITION) != 0;
}

static void QueryClass197(QpcState &s, PFN_NT_QUERY_SYSTEM_INFORMATION ntqsi) {
    XdHypervisorSharedPageInformation hv{};
    ULONG length = 0;
    s.c197 = ProbeResult::Status(ntqsi(SystemHypervisorSharedPageInformation, &hv, sizeof(hv), &length));
    s.c197Length = length;
    if (!s.c197.Ok()) {
        if (s.c197.code == (uint32_t)XD_STATUS_INVALID_INFO_CLASS)
            s.c197.note = "this Windows lacks class 197";
        return;
    }
    if (length != sizeof(hv))
        s.page = ProbeResult::Unavailable(Format("class 197 returned %lu bytes", length));
    else if (!hv.HypervisorSharedUserVa)
        s.page = ProbeResult::Unavailable("NULL pointer: no hypervisor page");
    else
        s.pageVa = (uintptr_t)hv.HypervisorSharedUserVa;
}

// Queries class 124 and 197, then reads the reference TSC page and the KUSER_SHARED_DATA QPC fields.
static void ReadQpcState(QpcState &s) {
    auto ntqsi = Nt().NtQuerySystemInformation;
    if (ntqsi) {
        QueryClass124(s, ntqsi);
        QueryClass197(s, ntqsi);
    } else {
        s.c124 = ProbeResult::Unavailable("NtQuerySystemInformation not found");
        s.c197 = s.c124;
    }

    if (s.pageVa) {
        DWORD r = ReadRefTscPage(s.pageVa, &s.ref);
        if (r == 0)
            s.page = ProbeResult::Success();
        else if (r == READ_UNSTABLE)
            s.page = ProbeResult::Unavailable(Format("TscSequence kept changing over %u reads", REF_TSC_READ_ATTEMPTS));
        else
            s.page = ProbeResult::Exception(r);
    }

    DWORD exc = ReadKuserQpc(&s.k);
    if (exc) {
        s.kuser = ProbeResult::Exception(exc);
        return;
    }
    s.kuser = ProbeResult::Success();
    s.kTrusted = (int64_t)s.k.frequency == QpcFrequency();
    if (!s.kTrusted)
        s.kuser.note = "QpcFrequency differs from QueryPerformanceFrequency(): offsets untrusted";
}

static const char *KernelTransitionText(int kernelTransition, const char *unknownText) {
    if (kernelTransition < 0)
        return unknownText;
    if (kernelTransition)
        return "set";
    return "clear";
}

//
// Timing
//

double TimeQpcCalls(uint64_t n) {
    LARGE_INTEGER x;
    int64_t t0 = QpcNow();
    for (uint64_t i = 0; i < n; i++)
        QueryPerformanceCounter(&x);
    int64_t t1 = QpcNow();
    return NsPerOp(t1 - t0, n);
}

bool TimeNtQpcCalls(uint64_t n, double *ns, XD_NTSTATUS *status) {
    auto ntqpc = Nt().NtQueryPerformanceCounter;
    *status = XD_STATUS_SUCCESS;
    if (!ntqpc)
        return false;
    LARGE_INTEGER x;
    *status = ntqpc(&x, nullptr);
    if (!XD_NT_SUCCESS(*status))
        return false;
    int64_t t0 = QpcNow();
    for (uint64_t i = 0; i < n; i++)
        ntqpc(&x, nullptr);
    int64_t t1 = QpcNow();
    *ns = NsPerOp(t1 - t0, n);
    return true;
}

struct QpcTiming {
    bool timed = false;
    double qpcNs = 0;
    bool ntOk = false;
    double ntNs = 0;
    XD_NTSTATUS ntStatus = XD_STATUS_SUCCESS;

    // A user-mode QPC costs well under half a system call. When it does not, QPC is not on a user-mode path.
    bool QpcLooksSlow() const {
        return timed && ntOk && qpcNs * 2 >= ntNs;
    }
};

static QpcTiming MeasureTiming(uint64_t iterations) {
    QpcTiming t;
    if (iterations == 0)
        return t;
    t.timed = true;
    t.qpcNs = TimeQpcCalls(iterations);
    t.ntOk = TimeNtQpcCalls(iterations, &t.ntNs, &t.ntStatus);
    return t;
}

//
// Cross-checks
//

enum class CheckState { NotApplicable, Pass, Fail };

struct Check {
    CheckState state = CheckState::NotApplicable;
    std::string detail; // why it does not apply, or what was compared

    void Decide(bool passed) {
        if (passed)
            state = CheckState::Pass;
        else
            state = CheckState::Fail;
    }
    bool Failed() const {
        return state == CheckState::Fail;
    }
};

static const char *CheckStateText(CheckState state) {
    switch (state) {
    case CheckState::Pass:
        return "PASS";
    case CheckState::Fail:
        return "FAIL";
    default:
        return "n/a";
    }
}

struct QpcChecks {
    Check scale;      // the page's scale matches the guest TSC frequency Xen reports
    Check bracket;    // QPC returns page time
    Check tscBracket; // QPC returns scaled raw TSC
};

// Reference time counts 100 ns units and equals (TSC * TscScale) >> 64 plus TscOffset (TLFS), so a TSC
// running at f kHz needs TscScale = 2^64 * 10^4 / f. Local tolerance: Xen reports the guest TSC frequency
// rounded to the kHz and the hypervisor truncates the scale, both well below 1 ppm at TSC frequencies.
constexpr double TSC_SCALE_TOLERANCE_PPM = 10.0;
constexpr double TWO_POW_64 = 18446744073709551616.0;
constexpr double REFERENCE_UNITS_PER_MS = 10000.0;

// The page's scale converts the guest TSC frequency Xen reports into reference time.
static Check CheckScale(const QpcState &s, const XenInfo &xen) {
    Check c;
    if (!s.page.Ok()) {
        c.detail = "no page";
        return c;
    }
    if (!xen.GuestKhz()) {
        c.detail = "no guest TSC kHz from Xen's time leaf";
        return c;
    }
    double expected = TWO_POW_64 * REFERENCE_UNITS_PER_MS / xen.GuestKhz();
    double errorPpm = std::fabs((double)s.ref.scale - expected) / expected * 1e6;
    c.Decide(errorPpm <= TSC_SCALE_TOLERANCE_PPM);
    c.detail = Format(
        "expected about %s from guest_tsc_khz=%u, page has %s (%.3f ppm off, tolerance %.0f ppm)",
        HexString((uint64_t)expected, 16).c_str(),
        xen.GuestKhz(),
        HexString(s.ref.scale, 16).c_str(),
        errorPpm,
        TSC_SCALE_TOLERANCE_PPM);
    return c;
}

constexpr int BRACKET_ROUNDS = 16;

struct BracketResult {
    int passed = 0;
    uint64_t lo = 0, qpc = 0, hi = 0; // the last round
};

// Reads TSC, QPC, TSC, and checks that QPC lies between the two TSC readings converted by tscToQpc.
template <typename TscToQpc>
static BracketResult BracketQpc(TscToQpc tscToQpc) {
    BracketResult r;
    for (int i = 0; i < BRACKET_ROUNDS; i++) {
        uint64_t t0 = RdtscOrdered();
        r.qpc = (uint64_t)QpcNow();
        uint64_t t1 = RdtscOrdered();
        r.lo = tscToQpc(t0);
        r.hi = tscToQpc(t1);
        if (r.lo <= r.qpc && r.qpc <= r.hi)
            r.passed++;
    }
    return r;
}

// QPC reads the page: page time plus QpcBias must bracket QPC (as Wine's test does).
static Check CheckPageBracket(const QpcState &s) {
    Check c;
    if (!s.PageValid()) {
        c.detail = "page missing or invalid";
        return c;
    }
    if (!s.kTrusted) {
        c.detail = "QpcBias unknown (KUSER_SHARED_DATA offsets untrusted)";
        return c;
    }
    BracketResult r =
        BracketQpc([&](uint64_t tsc) { return MulHi64(tsc, s.ref.scale) + (uint64_t)s.ref.offset + s.k.bias; });
    c.Decide(r.passed == BRACKET_ROUNDS);
    c.detail = Format(
        "%d/%d rounds bracketed; last: page %llu <= qpc %llu <= page %llu",
        r.passed,
        BRACKET_ROUNDS,
        (unsigned long long)r.lo,
        (unsigned long long)r.qpc,
        (unsigned long long)r.hi);
    return c;
}

// QPC reads raw TSC: (TSC + QpcBias) >> QpcShift must bracket QPC.
static Check CheckTscBracket(const QpcState &s) {
    Check c;
    bool rawTscPath = s.kTrusted && (s.k.bypass & QPC_BYPASS_ENABLED) && !(s.k.bypass & QPC_BYPASS_USE_HV_PAGE);
    if (!rawTscPath) {
        c.detail = "QPC is not on the raw TSC path";
        return c;
    }
    BracketResult r = BracketQpc([&](uint64_t tsc) { return (tsc + s.k.bias) >> s.k.shift; });
    c.Decide(r.passed == BRACKET_ROUNDS);
    c.detail = Format("%d/%d rounds bracketed with QpcShift=%u", r.passed, BRACKET_ROUNDS, s.k.shift);
    return c;
}

//
// Verdict
//

enum Verdict { FAST_HV_PAGE, FAST_TSC, SLOW_KERNEL, INCONSISTENT, VERDICT_ERROR };

static const char *VerdictName(Verdict v) {
    switch (v) {
    case FAST_HV_PAGE:
        return "FAST_HV_PAGE";
    case FAST_TSC:
        return "FAST_TSC";
    case SLOW_KERNEL:
        return "SLOW_KERNEL";
    case INCONSISTENT:
        return "INCONSISTENT";
    default:
        return "ERROR";
    }
}

static int VerdictExit(Verdict v) {
    switch (v) {
    case FAST_HV_PAGE:
    case FAST_TSC:
        return EXIT_DIAG_OK;
    case SLOW_KERNEL:
        return EXIT_DIAG_WARN;
    case INCONSISTENT:
        return EXIT_DIAG_FAIL;
    default:
        return EXIT_DIAG_ERROR;
    }
}

static bool IsFast(Verdict v) {
    return v == FAST_HV_PAGE || v == FAST_TSC;
}

struct VerdictResult {
    Verdict verdict;
    std::string rule; // the evidence that decided it
};

// Classifies the QPC path once KernelTransition is known (kernelTransition, from source), using the bypass
// flags and the cross-checks for that path.
static VerdictResult ClassifyPath(const QpcState &s, const QpcChecks &c, int kernelTransition, const char *source) {
    if (kernelTransition)
        return {SLOW_KERNEL, Format("KernelTransition set (%s)", source)};

    // Without trusted bypass flags, infer the fast path from the page.
    if (!s.kTrusted) {
        if (s.PageValid()) {
            return {
                FAST_HV_PAGE,
                Format(
                    "KernelTransition clear (%s); bypass flags unreadable, inferred from the page being valid",
                    source)};
        }
        return {
            FAST_TSC,
            Format(
                "KernelTransition clear (%s); bypass flags unreadable, inferred from the page being absent or invalid",
                source)};
    }

    if (!(s.k.bypass & QPC_BYPASS_ENABLED)) {
        return {INCONSISTENT, Format("KernelTransition clear but QpcBypassEnabled=0x%02X lacks ENABLED", s.k.bypass)};
    }

    if (s.k.bypass & QPC_BYPASS_USE_HV_PAGE) {
        if (!s.PageValid()) {
            const char *pageState = "unavailable";
            if (s.page.Ok())
                pageState = "invalid (TscSequence 0)";
            return {
                INCONSISTENT,
                Format("bypass 0x%02X uses the hypervisor page but the page is %s", s.k.bypass, pageState)};
        }
        if (c.scale.Failed())
            return {INCONSISTENT, "page TscScale does not match the guest TSC frequency Xen reports"};
        if (c.bracket.Failed())
            return {INCONSISTENT, "QPC values are not bracketed by page time"};
        const char *scaleState = "not checked";
        if (c.scale.state == CheckState::Pass)
            scaleState = "matches";
        return {
            FAST_HV_PAGE,
            Format(
                "KernelTransition clear, bypass 0x%02X has ENABLED|USE_HV_PAGE, TscSequence=%u, scale %s",
                s.k.bypass,
                s.ref.sequence,
                scaleState)};
    }

    if (c.tscBracket.Failed())
        return {INCONSISTENT, "QPC values are not bracketed by (TSC + QpcBias) >> QpcShift"};
    return {FAST_TSC, Format("KernelTransition clear, bypass 0x%02X enabled without USE_HV_PAGE", s.k.bypass)};
}

// Decides the verdict in three steps: establish KernelTransition from class 124 and the bypass flags, which must
// agree when both are known; classify the path; then demote a fast verdict that the timing contradicts. Timing
// never decides alone.
static VerdictResult DecideVerdict(const QpcState &s, const QpcChecks &c, const QpcTiming &t) {
    int kuserTransition = -1;
    if (s.kTrusted)
        kuserTransition = s.k.bypass == 0;

    if (s.kernelTransition < 0 && kuserTransition < 0)
        return {VERDICT_ERROR, "class 124 gave no KernelTransition and KUSER_SHARED_DATA is untrusted"};
    if (s.kernelTransition >= 0 && kuserTransition >= 0 && s.kernelTransition != kuserTransition) {
        return {
            INCONSISTENT,
            Format(
                "class 124 KernelTransition=%s but QpcBypassEnabled=0x%02X",
                KernelTransitionText(s.kernelTransition, "?"),
                s.k.bypass)};
    }

    VerdictResult r;
    if (s.kernelTransition >= 0)
        r = ClassifyPath(s, c, s.kernelTransition, "class 124");
    else
        r = ClassifyPath(s, c, kuserTransition, "QpcBypassEnabled (class 124 unavailable)");

    if (IsFast(r.verdict) && t.QpcLooksSlow()) {
        return {
            INCONSISTENT,
            Format("flags say fast, but QPC costs %.1f ns/call against %.1f ns for the syscall", t.qpcNs, t.ntNs)};
    }
    return r;
}

//
// Report
//

static void EmitClass124(Writer &w, const QpcState &s) {
    w.Object("class_124_qpc_information");
    EmitProbe(w, "probe", s.c124);
    if (s.c124.Ok()) {
        w.U64("length", s.c124Length);
        w.Hex("flags", s.c124Out.Flags);
        w.Hex("valid_flags", s.c124Out.ValidFlags);
    }
    w.Str("kernel_transition", KernelTransitionText(s.kernelTransition, "not valid"));
    w.Close();
}

static void EmitKuser(Writer &w, const QpcState &s) {
    w.Object("kuser_shared_data");
    EmitProbe(w, "probe", s.kuser);
    if (s.kuser.Ok()) {
        w.U64("qpc_frequency", s.k.frequency);
        w.Bool("offsets_trusted", s.kTrusted);
        if (s.kTrusted) {
            w.Hex("qpc_bias", s.k.bias, 16);
            w.Hex("qpc_bypass_enabled", s.k.bypass, 2);
            w.Str("qpc_bypass_decoded", BitNames(s.k.bypass, BypassNames));
            w.U64("qpc_shift", s.k.shift);
            w.Inline("wine_expectation");
            if (s.k.bypass & QPC_BYPASS_USE_HV_PAGE) {
                w.Str("path", "hv_page");
                w.Bool("bypass_0x83", s.k.bypass == WINE_HV_PAGE_BYPASS);
                w.Bool("frequency_10mhz", s.k.frequency == WINE_HV_PAGE_FREQUENCY);
                w.Bool("shift_0", s.k.shift == WINE_HV_PAGE_SHIFT);
            } else {
                w.Str("path", "raw_tsc");
                w.Bool("shift_10", s.k.shift == WINE_RAW_TSC_SHIFT);
            }
            w.Close();
        }
    }
    w.Close();
}

static void EmitClass197(Writer &w, const QpcState &s) {
    w.Object("class_197_hypervisor_page");
    EmitProbe(w, "probe", s.c197);
    if (s.c197.Ok())
        w.U64("length", s.c197Length);
    if (s.pageVa)
        w.Hex("address", s.pageVa, (int)sizeof(void *) * 2);
    EmitProbe(w, "page_read", s.page);
    if (s.page.Ok()) {
        w.U64("tsc_sequence", s.ref.sequence);
        w.Hex("tsc_scale", s.ref.scale, 16);
        w.I64("tsc_offset", s.ref.offset);
        w.U64("seqlock_retries", s.ref.retries);
        w.Bool("valid", s.ref.sequence != 0);
    }
    w.Close();
}

static void EmitCheck(Writer &w, const char *key, const Check &c) {
    w.Str(key, std::string(CheckStateText(c.state)) + ": " + c.detail);
}

static void EmitCrossChecks(Writer &w, const QpcChecks &c) {
    w.Object("cross_checks");
    EmitCheck(w, "scale_matches_xen", c.scale);
    EmitCheck(w, "qpc_reads_page", c.bracket);
    EmitCheck(w, "qpc_reads_tsc", c.tscBracket);
    w.Close();
}

static void EmitTiming(Writer &w, const QpcTiming &t, uint64_t iterations) {
    w.Object("timing");
    w.U64("iterations", iterations);
    if (t.timed) {
        w.Dbl("qpc_ns_per_call", t.qpcNs);
        if (t.ntOk) {
            w.Dbl("nt_query_performance_counter_ns_per_call", t.ntNs);
        } else if (Nt().NtQueryPerformanceCounter) {
            EmitProbe(w, "nt_query_performance_counter", ProbeResult::Status(t.ntStatus));
        } else {
            EmitProbe(w, "nt_query_performance_counter", ProbeResult::Unavailable("not exported"));
        }
    }
    w.Close();
}

int QpcDoctor(Writer &w, const XenInfo &xen, uint64_t iterations) {
    // Read every source, cross-check them against each other and Xen, time QPC, then decide.
    QpcState s;
    ReadQpcState(s);

    QpcChecks checks;
    checks.scale = CheckScale(s, xen);
    checks.bracket = CheckPageBracket(s);
    checks.tscBracket = CheckTscBracket(s);

    QpcTiming timing = MeasureTiming(iterations);
    VerdictResult verdict = DecideVerdict(s, checks, timing);

    w.Object("qpc_doctor");
    w.I64("query_performance_frequency", QpcFrequency());
    EmitClass124(w, s);
    EmitKuser(w, s);
    EmitClass197(w, s);
    EmitCrossChecks(w, checks);
    EmitTiming(w, timing, iterations);

    w.Object("verdict");
    w.Str("verdict", VerdictName(verdict.verdict));
    w.Str("rule", verdict.rule);
    w.U64("exit_code", VerdictExit(verdict.verdict));
    w.Close();

    w.Close();
    return VerdictExit(verdict.verdict);
}

int CmdQpc(Writer &w, const Options &o) {
    XenInfo xen;
    GatherXen(xen);
    return QpcDoctor(w, xen, o.iterations);
}

//
// Monitor: one line per sample; flags fields that changed since the previous one.
//

constexpr uint64_t MONITOR_QPC_CALLS = 1000;  // QPC calls timed per sample
constexpr uint64_t MONITOR_HEADER_EVERY = 25; // rows between repeated column headers
constexpr uint32_t MONITOR_STOP_POLL_MS = 50; // longest delay before a Ctrl+C ends the wait between samples

// Set by the console control handler thread; read by the sampling loop.
static volatile LONG g_stop = 0;

static BOOL WINAPI CtrlHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        InterlockedExchange(&g_stop, 1);
        return TRUE;
    }
    return FALSE;
}

struct Sample {
    bool xen = false; // the Xen time leaf fields below are valid
    uint32_t vtsc = 0, safe = 0, mode = 0, khz = 0, incarnation = 0;
    int kt = -1;
    bool kTrusted = false;
    uint32_t bypass = 0;
    bool page = false;
    uint32_t seq = 0;
    uint64_t scale = 0;
    int64_t offset = 0;
};

static Sample ReadSample(const XenInfo &xen) {
    Sample cur;
    if (xen.found && xen.maxLeaf >= xen.base + XEN_LEAF_TIME) {
        CpuidRegs t = Cpuid(xen.base + XEN_LEAF_TIME, 0);
        cur.xen = true;
        cur.vtsc = (t.eax & XEN_TIME_TSC_EMULATED) != 0;
        cur.safe = (t.eax & XEN_TIME_HOST_TSC_RELIABLE) != 0;
        cur.mode = t.ebx;
        cur.khz = t.ecx;
        cur.incarnation = t.edx;
    }
    QpcState s;
    ReadQpcState(s);
    cur.kt = s.kernelTransition;
    cur.kTrusted = s.kTrusted;
    cur.bypass = s.k.bypass;
    cur.page = s.page.Ok();
    cur.seq = s.ref.sequence;
    cur.scale = s.ref.scale;
    cur.offset = s.ref.offset;
    return cur;
}

static std::string ChangedFields(const Sample &cur, const Sample &prev) {
    std::string changed;
    auto diff = [&](bool differs, const char *name) {
        if (!differs)
            return;
        if (!changed.empty())
            changed += ",";
        changed += name;
    };
    diff(cur.vtsc != prev.vtsc, "vtsc");
    diff(cur.safe != prev.safe, "tsc_safe");
    diff(cur.mode != prev.mode, "tsc_mode");
    diff(cur.khz != prev.khz, "khz");
    diff(cur.incarnation != prev.incarnation, "incarnation");
    diff(cur.kt != prev.kt, "kt");
    diff(cur.bypass != prev.bypass, "bypass");
    diff(cur.page != prev.page, "page");
    diff(cur.seq != prev.seq, "seq");
    diff(cur.scale != prev.scale, "scale");
    diff(cur.offset != prev.offset, "offset");
    return changed;
}

static void PrintMonitorHeader(FILE *out) {
    fprintf(
        out,
        "\n%-12s %4s %4s %4s %9s %6s %5s %6s %10s %18s %20s %8s  %s\n",
        "time",
        "vtsc",
        "safe",
        "mode",
        "khz",
        "incarn",
        "kt",
        "bypass",
        "seq",
        "scale",
        "offset",
        "qpc ns",
        "changed");
}

static void PrintSample(FILE *out, const Sample &cur, double qpcNs, const std::string &changed) {
    auto xenField = [&](uint32_t v) {
        if (!cur.xen)
            return std::string("-");
        return Format("%u", v);
    };

    std::string bypass = "?";
    if (cur.kTrusted)
        bypass = Format("0x%02X", cur.bypass);

    std::string seq = "no page";
    std::string scale = "-";
    std::string offset = "-";
    if (cur.page) {
        seq = Format("%u", cur.seq);
        scale = HexString(cur.scale, 16);
        offset = Format("%lld", (long long)cur.offset);
    }

    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(
        out,
        "%02u:%02u:%02u.%03u %4s %4s %4s %9s %6s %5s %6s %10s %18s %20s %8.1f  %s\n",
        st.wHour,
        st.wMinute,
        st.wSecond,
        st.wMilliseconds,
        xenField(cur.vtsc).c_str(),
        xenField(cur.safe).c_str(),
        xenField(cur.mode).c_str(),
        xenField(cur.khz).c_str(),
        xenField(cur.incarnation).c_str(),
        KernelTransitionText(cur.kt, "?"),
        bypass.c_str(),
        seq.c_str(),
        scale.c_str(),
        offset.c_str(),
        qpcNs,
        changed.c_str());
    fflush(out);
}

int CmdMonitor(FILE *out, const Options &o) {
    SetConsoleCtrlHandler(CtrlHandler, TRUE);
    XenInfo xen;
    GatherXen(xen);

    std::string duration = "; Ctrl+C to stop";
    if (o.count)
        duration = Format(", %llu samples", (unsigned long long)o.count);
    fprintf(
        out,
        "Sampling every %u ms%s. A change in incarnation means the VM was migrated or restored.\n",
        o.intervalMs,
        duration.c_str());
    if (!xen.found)
        fputs("Xen time leaf not found: Xen columns show '-'.\n", out);

    // Sample, print the row with the fields that changed, then wait for the interval in short slices so
    // Ctrl+C stops promptly.
    Sample prev{};
    for (uint64_t n = 0; !g_stop && (o.count == 0 || n < o.count); n++) {
        Sample cur = ReadSample(xen);
        double qpcNs = TimeQpcCalls(MONITOR_QPC_CALLS);

        std::string changed;
        if (n > 0)
            changed = ChangedFields(cur, prev);
        if (n % MONITOR_HEADER_EVERY == 0)
            PrintMonitorHeader(out);
        PrintSample(out, cur, qpcNs, changed);

        prev = cur;
        if (o.count && n + 1 >= o.count)
            break;
        for (uint32_t slept = 0; slept < o.intervalMs && !g_stop; slept += MONITOR_STOP_POLL_MS)
            Sleep(std::min<uint32_t>(MONITOR_STOP_POLL_MS, o.intervalMs - slept));
    }
    return EXIT_DIAG_OK;
}
