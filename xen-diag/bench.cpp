// Micro-benchmarks for time sources and VM exits, plus cross-processor monotonicity of QPC and TSC.

#include "common.hpp"

#include <algorithm>
#include <climits>
#include <iterator>

// Each benchmark runs in this many batches and reports the median and fastest batch.
constexpr int BATCHES = 5;
// A warm-up run of a tenth of a batch faults in code and data before timing.
constexpr uint64_t WARMUP_DIVISOR = 10;
// CPUID exits to the hypervisor and costs orders of magnitude more than a QPC call: run a twentieth as many.
constexpr uint64_t VM_EXIT_DIVISOR = 20;
// Timer resolutions come in 100 ns units.
constexpr double HUNDRED_NS_PER_MS = 10000.0;
constexpr int SLEEP_SAMPLES = 20;
constexpr int CROSS_CPU_ROUNDS = 3;

struct BenchResult {
    bool ran = false;
    double medianNs = 0, minNs = 0;
};

// Runs op(count) in BATCHES batches totalling about total operations; op performs count operations.
template <typename F>
static BenchResult RunBench(uint64_t total, F op) {
    BenchResult r;
    uint64_t per = std::max<uint64_t>(total / BATCHES, 1);
    op(std::max<uint64_t>(per / WARMUP_DIVISOR, 1));
    double ns[BATCHES];
    for (int b = 0; b < BATCHES; b++) {
        int64_t t0 = QpcNow();
        op(per);
        int64_t t1 = QpcNow();
        ns[b] = NsPerOp(t1 - t0, per);
    }
    std::sort(std::begin(ns), std::end(ns));
    r.ran = true;
    r.medianNs = ns[BATCHES / 2];
    r.minNs = ns[0];
    return r;
}

// note: optional; shown in its own column when not NULL.
static void EmitBench(Writer &w, const char *name, uint64_t ops, const BenchResult &r, const char *note = nullptr) {
    w.Inline(nullptr);
    w.Str("name", name);
    if (r.ran) {
        w.U64("ops", ops);
        w.Dbl("median_ns", r.medianNs);
        w.Dbl("min_ns", r.minNs);
    }
    if (note)
        w.Str("note", note);
    w.Close();
}

struct CrossCpu {
    uint32_t hops = 0, failedHops = 0;
    uint32_t qpcBackwards = 0, tscBackwards = 0;
    uint64_t qpcMaxBack = 0, tscMaxBack = 0;
};

// Hops the current thread across every active processor, reading QPC and TSC after each hop, and counts the
// readings lower than the previous processor's. Restores the thread's affinity before returning.
static CrossCpu CrossCpuCheck(int rounds) {
    CrossCpu c;
    HANDLE thread = GetCurrentThread();
    GROUP_AFFINITY saved{};
    GetThreadGroupAffinity(thread, &saved);

    bool first = true;
    uint64_t prevQpc = 0;
    uint64_t prevTsc = 0;
    WORD groups = GetActiveProcessorGroupCount();
    for (int round = 0; round < rounds; round++) {
        for (WORD g = 0; g < groups; g++) {
            DWORD n = GetActiveProcessorCount(g);
            for (DWORD p = 0; p < n && p < sizeof(KAFFINITY) * CHAR_BIT; p++) {
                GROUP_AFFINITY a{};
                a.Group = g;
                a.Mask = (KAFFINITY)1 << p;
                if (!SetThreadGroupAffinity(thread, &a, nullptr)) {
                    c.failedHops++;
                    continue;
                }
                PROCESSOR_NUMBER pn;
                GetCurrentProcessorNumberEx(&pn);
                if (pn.Group != g || pn.Number != p) {
                    c.failedHops++;
                    continue;
                }
                uint64_t qpc = (uint64_t)QpcNow();
                uint64_t tsc = RdtscOrdered();
                if (!first) {
                    if (qpc < prevQpc) {
                        c.qpcBackwards++;
                        c.qpcMaxBack = std::max(c.qpcMaxBack, prevQpc - qpc);
                    }
                    if (tsc < prevTsc) {
                        c.tscBackwards++;
                        c.tscMaxBack = std::max(c.tscMaxBack, prevTsc - tsc);
                    }
                }
                first = false;
                prevQpc = qpc;
                prevTsc = tsc;
                c.hops++;
            }
        }
    }
    SetThreadGroupAffinity(thread, &saved, nullptr);
    return c;
}

static void EmitTimeSourceBenchmarks(Writer &w, uint64_t n, uint64_t nExit, BenchResult *qpc, BenchResult *ntqpc) {
    w.Array("results");

    *qpc = RunBench(n, [](uint64_t k) {
        LARGE_INTEGER x;
        for (uint64_t i = 0; i < k; i++)
            QueryPerformanceCounter(&x);
    });
    EmitBench(w, "QueryPerformanceCounter", n, *qpc);

    auto ntqpcFn = Nt().NtQueryPerformanceCounter;
    LARGE_INTEGER probe;
    if (ntqpcFn && XD_NT_SUCCESS(ntqpcFn(&probe, nullptr))) {
        *ntqpc = RunBench(n, [ntqpcFn](uint64_t k) {
            LARGE_INTEGER x;
            for (uint64_t i = 0; i < k; i++)
                ntqpcFn(&x, nullptr);
        });
        EmitBench(w, "NtQueryPerformanceCounter", n, *ntqpc, "forced system call");
    } else {
        EmitBench(w, "NtQueryPerformanceCounter", 0, *ntqpc, "unavailable");
    }

    // The sink keeps the compiler from dropping reads whose results are otherwise unused.
    volatile uint64_t sink = 0;
    BenchResult rdtsc = RunBench(n, [&sink](uint64_t k) {
        for (uint64_t i = 0; i < k; i++)
            sink = sink + __rdtsc();
    });
    EmitBench(w, "rdtsc", n, rdtsc);

    if (CpuHasRdtscp()) {
        BenchResult rdtscp = RunBench(n, [&sink](uint64_t k) {
            unsigned aux;
            for (uint64_t i = 0; i < k; i++)
                sink = sink + __rdtscp(&aux);
        });
        EmitBench(w, "rdtscp", n, rdtscp);
    } else {
        EmitBench(w, "rdtscp", 0, BenchResult{}, "not supported");
    }

    BenchResult cpuid0 = RunBench(nExit, [](uint64_t k) {
        int r[4];
        for (uint64_t i = 0; i < k; i++)
            __cpuidex(r, 0, 0);
    });
    EmitBench(w, "cpuid_0x0", nExit, cpuid0, "VM exit");

    BenchResult cpuidHv = RunBench(nExit, [](uint64_t k) {
        int r[4];
        for (uint64_t i = 0; i < k; i++)
            __cpuidex(r, (int)HV_CPUID_BASE, 0);
    });
    EmitBench(w, "cpuid_0x40000000", nExit, cpuidHv, "VM exit, hypervisor leaf");

    BenchResult tick = RunBench(n, [&sink](uint64_t k) {
        for (uint64_t i = 0; i < k; i++)
            sink = sink + GetTickCount64();
    });
    EmitBench(w, "GetTickCount64", n, tick);

    w.Close();
}

// "coarsest" is the default tick, "current" the resolution some process asked for.
static void EmitTimerResolution(Writer &w, Findings &findings) {
    w.Object("timer_resolution");
    if (!Nt().NtQueryTimerResolution) {
        EmitProbe(w, "probe", ProbeResult::Unavailable("NtQueryTimerResolution not exported"));
        w.Close();
        return;
    }
    ULONG coarsest = 0;
    ULONG finest = 0;
    ULONG current = 0;
    XD_NTSTATUS st = Nt().NtQueryTimerResolution(&coarsest, &finest, &current);
    EmitProbe(w, "probe", ProbeResult::Status(st));
    if (XD_NT_SUCCESS(st)) {
        w.Dbl("coarsest_ms", coarsest / HUNDRED_NS_PER_MS, 4);
        w.Dbl("finest_ms", finest / HUNDRED_NS_PER_MS, 4);
        w.Dbl("current_ms", current / HUNDRED_NS_PER_MS, 4);
        if (current < coarsest) {
            findings.Add(
                Level::Info,
                "timer-raised",
                Format("A process raised the timer resolution to %.4f ms.", current / HUNDRED_NS_PER_MS));
        }
    }
    w.Close();
}

static void EmitSleepLatency(Writer &w) {
    double total = 0;
    double worst = 0;
    for (int i = 0; i < SLEEP_SAMPLES; i++) {
        int64_t t0 = QpcNow();
        Sleep(1);
        double ms = NsPerOp(QpcNow() - t0, 1) / 1e6;
        total += ms;
        worst = std::max(worst, ms);
    }
    w.Inline("sleep_1ms");
    w.U64("samples", SLEEP_SAMPLES);
    w.Dbl("mean_ms", total / SLEEP_SAMPLES, 3);
    w.Dbl("max_ms", worst, 3);
    w.Close();
}

int CmdBench(Writer &w, const Options &o) {
    Findings findings;
    XenInfo xen;
    GatherXen(xen);

    uint64_t n = std::max<uint64_t>(o.iterations, BATCHES);
    uint64_t nExit = std::max<uint64_t>(n / VM_EXIT_DIVISOR, BATCHES);

    w.Object("bench");
    w.I64("query_performance_frequency", QpcFrequency());

    BenchResult qpc;
    BenchResult ntqpc;
    EmitTimeSourceBenchmarks(w, n, nExit, &qpc, &ntqpc);
    EmitTimerResolution(w, findings);
    EmitSleepLatency(w);

    CrossCpu c = CrossCpuCheck(CROSS_CPU_ROUNDS);
    w.Object("cross_cpu_monotonic");
    w.U64("hops", c.hops);
    w.U64("failed_hops", c.failedHops);
    w.U64("qpc_backwards", c.qpcBackwards);
    w.U64("qpc_max_back_ticks", c.qpcMaxBack);
    w.U64("tsc_backwards", c.tscBackwards);
    w.U64("tsc_max_back_cycles", c.tscMaxBack);
    w.Close();

    if (c.qpcBackwards) {
        findings.Add(
            Level::Fail,
            "qpc-backwards",
            Format(
                "QPC went backwards %u times across processors (up to %llu ticks).",
                c.qpcBackwards,
                (unsigned long long)c.qpcMaxBack));
    }
    if (c.tscBackwards) {
        // With vtsc the readings come from Xen's RDTSC emulation, not the hardware TSC: report, do not warn.
        Level level = Level::Warn;
        if (xen.Vtsc())
            level = Level::Info;
        const char *safeNote = "";
        if (xen.HostTscSafe())
            safeNote = " although Xen reports the host TSC safe";
        findings.Add(
            level,
            "tsc-backwards",
            Format(
                "TSC went backwards %u times across processors (up to %llu cycles)%s.",
                c.tscBackwards,
                (unsigned long long)c.tscMaxBack,
                safeNote));
    }
    if (ntqpc.ran && qpc.medianNs * 2 >= ntqpc.medianNs) {
        findings.Add(
            Level::Warn,
            "qpc-slow",
            Format(
                "QPC costs %.1f ns against %.1f ns for the forced system call: QPC is not on a user-mode path.",
                qpc.medianNs,
                ntqpc.medianNs));
    }
    if (findings.items.empty())
        findings.Add(Level::Ok, "bench-ok", "No timing problems found.");
    EmitFindings(w, findings);

    w.Close();
    return findings.ExitCode();
}
