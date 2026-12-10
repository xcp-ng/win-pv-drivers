#include "common.hpp"

#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>

const NtApi &Nt() {
    static NtApi api = [] {
        NtApi a{};
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll) {
            a.NtQuerySystemInformation =
                (PFN_NT_QUERY_SYSTEM_INFORMATION)GetProcAddress(ntdll, "NtQuerySystemInformation");
            a.NtQueryPerformanceCounter =
                (PFN_NT_QUERY_PERFORMANCE_COUNTER)GetProcAddress(ntdll, "NtQueryPerformanceCounter");
            a.NtQueryTimerResolution = (PFN_NT_QUERY_TIMER_RESOLUTION)GetProcAddress(ntdll, "NtQueryTimerResolution");
            a.RtlGetVersion = (PFN_RTL_GET_VERSION)GetProcAddress(ntdll, "RtlGetVersion");
        }
        return a;
    }();
    return api;
}

CpuidRegs Cpuid(uint32_t leaf, uint32_t subleaf) {
    int regs[4];
    __cpuidex(regs, (int)leaf, (int)subleaf);
    return {(uint32_t)regs[0], (uint32_t)regs[1], (uint32_t)regs[2], (uint32_t)regs[3]};
}

std::string CpuidSignature(const CpuidRegs &r) {
    char sig[13];
    static_assert(sizeof(sig) == 3 * sizeof(uint32_t) + 1, "three registers and a terminator");
    memcpy(&sig[0], &r.ebx, sizeof(r.ebx));
    memcpy(&sig[4], &r.ecx, sizeof(r.ecx));
    memcpy(&sig[8], &r.edx, sizeof(r.edx));
    sig[12] = '\0';

    // The signature comes from whatever hypervisor runs us; keep the report printable.
    for (int i = 0; i < 12; i++) {
        if (sig[i] != '\0' && (sig[i] < ' ' || sig[i] > '~'))
            sig[i] = '?';
    }
    return sig;
}

bool HypervisorPresent() {
    return (Cpuid(1).ecx & CPUID_1_ECX_HYPERVISOR) != 0;
}

bool CpuHasRdtscp() {
    CpuidRegs max = Cpuid(0x80000000);
    if (max.eax < 0x80000001)
        return false;
    return (Cpuid(0x80000001).edx & CPUID_80000001_EDX_RDTSCP) != 0;
}

uint64_t RdtscOrdered() {
    _mm_lfence();
    uint64_t t = __rdtsc();
    _mm_lfence();
    return t;
}

uint64_t MulHi64(uint64_t a, uint64_t b) {
#if defined(_M_X64)
    return __umulh(a, b);
#else
    // Schoolbook 64x64 multiplication on 32-bit halves, keeping only the high 64 bits.
    uint64_t aLo = (uint32_t)a;
    uint64_t aHi = a >> 32;
    uint64_t bLo = (uint32_t)b;
    uint64_t bHi = b >> 32;
    uint64_t p0 = aLo * bLo;
    uint64_t p1 = aLo * bHi;
    uint64_t p2 = aHi * bLo;
    uint64_t p3 = aHi * bHi;
    uint64_t mid = (p0 >> 32) + (uint32_t)p1 + (uint32_t)p2;
    return p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
#endif
}

std::string ProbeText(const ProbeResult &r) {
    std::string s;
    switch (r.kind) {
    case ProbeKind::NotRun:
        s = "not run";
        break;
    case ProbeKind::Ok:
        s = "ok";
        break;
    case ProbeKind::NtStatus:
        s = Format("failed, NTSTATUS 0x%08X", r.code);
        break;
    case ProbeKind::Win32:
        s = Format("failed, Win32 error %u", r.code);
        break;
    case ProbeKind::Exception:
        if (r.code == EXCEPTION_ACCESS_VIOLATION)
            s = "access violation";
        else
            s = Format("exception 0x%08X", r.code);
        break;
    case ProbeKind::Unavailable:
        s = "unavailable";
        break;
    }
    if (!r.note.empty())
        s += " (" + r.note + ")";
    return s;
}

void EmitProbe(Writer &w, const char *key, const ProbeResult &r) {
    w.Str(key, ProbeText(r));
}

const char *LevelName(Level level) {
    switch (level) {
    case Level::Ok:
        return "ok";
    case Level::Info:
        return "info";
    case Level::Warn:
        return "warn";
    case Level::Fail:
        return "fail";
    }
    return "?";
}

Level Findings::Worst() const {
    Level worst = Level::Ok;
    for (const auto &f : items) {
        if (f.level > worst)
            worst = f.level;
    }
    return worst;
}

int Findings::ExitCode() const {
    switch (Worst()) {
    case Level::Warn:
        return EXIT_DIAG_WARN;
    case Level::Fail:
        return EXIT_DIAG_FAIL;
    default:
        return EXIT_DIAG_OK;
    }
}

void EmitFindings(Writer &w, const Findings &f) {
    w.Array("findings");
    for (const auto &item : f.items) {
        std::string level = LevelName(item.level);
        for (auto &c : level)
            c = (char)toupper((unsigned char)c);
        w.Inline(nullptr);
        w.Str("level", level);
        w.Str("id", item.id);
        w.Str("message", item.message);
        w.Close();
    }
    w.Close();
}

std::string Format(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return buf;
}

std::string HexString(uint64_t v, int digits) {
    return Format("0x%0*llX", digits, (unsigned long long)v);
}

std::string Narrow(const wchar_t *w) {
    if (!w || !*w)
        return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1)
        return {};
    // len counts the terminator, which std::string keeps on its own.
    std::string s((size_t)len - 1, '\0');
    // &s[0] is writable in every C++ standard, unlike data() before C++17. The terminator lands on s[size()],
    // which already holds '\0'.
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], len, nullptr, nullptr);
    return s;
}

std::string Narrow(const std::wstring &w) {
    return Narrow(w.c_str());
}

std::string BitNames(uint32_t value, const char *const names[32], uint32_t onlyMask) {
    uint32_t shown = value & onlyMask;
    std::string out;
    for (int bit = 0; bit < 32; bit++) {
        if (!(shown & (1u << bit)))
            continue;
        if (!out.empty())
            out += ",";
        if (names && names[bit])
            out += names[bit];
        else
            out += Format("bit%d", bit);
    }
    if (out.empty())
        return "none";
    return out;
}

int64_t QpcNow() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

int64_t QpcFrequency() {
    static int64_t freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    return freq;
}

double NsPerOp(int64_t ticks, uint64_t ops) {
    if (!ops || QpcFrequency() <= 0)
        return 0.0;
    return (double)ticks * 1e9 / (double)QpcFrequency() / (double)ops;
}
