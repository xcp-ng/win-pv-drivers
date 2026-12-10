// xen-diag: read-only diagnostics for Windows guests on Xen.
//
// Not part of the release; tracked here as a support and development tool.

#include "common.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static void Usage(FILE *f) {
    fputs(
        "xen-diag - diagnostics for Windows guests on Xen\n"
        "\n"
        "usage: xen-diag [command] [options]\n"
        "\n"
        "commands:\n"
        "  all        info, then every doctor (default)\n"
        "  info       hypervisor info: Xen and Viridian CPUID leaves, Windows, processors, firmware MADT,\n"
        "             VM identity (SMBIOS and XenStore UUIDs, name, domid, memory)\n"
        "  viridian   Viridian doctor: XenStore platform/viridian* keys, TLFS-decoded features and checks\n"
        "  qpc        QPC doctor: user-mode QPC, reference TSC page, cross-checks with Xen, verdict\n"
        "  bench      time-source and VM-exit benchmarks, cross-processor QPC/TSC monotonicity\n"
        "  monitor    sample Xen's time leaf, the TSC page and QPC flags; flag changes (live migration)\n"
        "  drivers    WinPV driver doctor: services, devices, unplug, active device, vendor mix\n"
        "\n"
        "options:\n"
        "  --iterations N   calls per timing loop for qpc and bench (default 1000000; 0 skips qpc timing)\n"
        "  --interval MS    monitor sampling interval (default 1000)\n"
        "  --count N        monitor samples, 0 = until Ctrl+C (default 0)\n"
        "  --out FILE       write the report to FILE instead of stdout\n"
        "  -h, --help       this help\n"
        "\n"
        "exit codes: 0 ok, 1 warnings (qpc: SLOW_KERNEL), 2 failures (qpc: INCONSISTENT),\n"
        "            3 could not diagnose (qpc: ERROR), 64 usage, 74 output error.\n"
        "Every probe only reads: no drivers loaded, no hypercalls, MSRs or registry writes.\n"
        "XenStore is read through xeniface when its device is accessible.\n",
        f);
}

// --interval is clamped to this range: from 10 ms to one hour.
constexpr uint64_t MIN_INTERVAL_MS = 10;
constexpr uint64_t MAX_INTERVAL_MS = 3600000;

static bool ParseU64(const char *s, uint64_t *out) {
    if (!s || !*s)
        return false;
    char *end = nullptr;
    unsigned long long v = strtoull(s, &end, 0);
    if (*end)
        return false;
    *out = v;
    return true;
}

static int CmdAll(Writer &w, const Options &o) {
    EnvInfo env;
    XenInfo xen;
    ViridianInfo v;
    GatherEnv(env);
    GatherXen(xen);
    GatherViridian(v);

    EmitEnv(w, env);
    EmitBootOptions(w, ReadBootOptions());
    EmitMitigations(w);
    EmitXen(w, xen);
    EmitVm(w, xen);
    EmitViridianRaw(w, v);
    int viridian = ViridianDoctor(w, env, xen, v);
    int qpc = QpcDoctor(w, xen, o.iterations);
    int drivers = DriversDoctor(w, xen);

    w.Object("summary");
    w.U64("viridian", viridian);
    w.U64("qpc", qpc);
    w.U64("drivers", drivers);
    w.Close();
    return std::max({viridian, qpc, drivers});
}

int main(int argc, char **argv) {
    // Restrict later DLL loads to System32 so a planted DLL in the current or application directory is never
    // picked up. The link-time /DEPENDENTLOADFLAG covers the imports resolved before main runs.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);

    Options o;
    const char *command = nullptr;
    const char *outPath = nullptr;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        auto value = [&](uint64_t *dst) {
            if (i + 1 >= argc || !ParseU64(argv[i + 1], dst)) {
                fprintf(stderr, "xen-diag: %s needs a number\n", a);
                exit(EXIT_DIAG_USAGE);
            }
            i++;
        };
        if (!strcmp(a, "-h") || !strcmp(a, "--help") || !strcmp(a, "/?")) {
            Usage(stdout);
            return EXIT_DIAG_OK;
        } else if (!strcmp(a, "--iterations")) {
            value(&o.iterations);
        } else if (!strcmp(a, "--interval")) {
            uint64_t ms;
            value(&ms);
            o.intervalMs = (uint32_t)std::clamp(ms, MIN_INTERVAL_MS, MAX_INTERVAL_MS);
        } else if (!strcmp(a, "--count")) {
            value(&o.count);
        } else if (!strcmp(a, "--out")) {
            if (i + 1 >= argc) {
                fputs("xen-diag: --out needs a file name\n", stderr);
                return EXIT_DIAG_USAGE;
            }
            outPath = argv[++i];
        } else if (a[0] == '-') {
            fprintf(stderr, "xen-diag: unknown option %s\n", a);
            Usage(stderr);
            return EXIT_DIAG_USAGE;
        } else if (!command) {
            command = a;
        } else {
            fprintf(stderr, "xen-diag: unexpected argument %s\n", a);
            return EXIT_DIAG_USAGE;
        }
    }
    if (!command)
        command = "all";

    // Report commands; monitor streams its own lines instead and is handled apart.
    struct ReportCommand {
        const char *name;
        int (*fn)(Writer &, const Options &);
    };
    static const ReportCommand ReportCommands[] = {
        {"all", CmdAll},
        {"info", CmdInfo},
        {"viridian", CmdViridian},
        {"qpc", CmdQpc},
        {"bench", CmdBench},
        {"drivers", CmdDrivers},
    };
    int (*fn)(Writer &, const Options &) = nullptr;
    for (const auto &c : ReportCommands) {
        if (!strcmp(command, c.name))
            fn = c.fn;
    }
    bool monitor = !strcmp(command, "monitor");
    if (!fn && !monitor) {
        fprintf(stderr, "xen-diag: unknown command %s\n", command);
        Usage(stderr);
        return EXIT_DIAG_USAGE;
    }

    FILE *out = stdout;
    if (outPath) {
        if (fopen_s(&out, outPath, "w") != 0 || !out) {
            fprintf(stderr, "xen-diag: cannot open %s\n", outPath);
            return EXIT_DIAG_IO;
        }
    }

    int rc;
    if (monitor) {
        rc = CmdMonitor(out, o);
    } else {
        fprintf(out, "xen-diag  [%s]\n", command);
        Writer w(out);
        w.Begin();
        rc = fn(w, o);
        w.End();
        fprintf(out, "exit code %d\n", rc);
    }

    if (out != stdout && fclose(out) != 0)
        return EXIT_DIAG_IO;
    return rc;
}
