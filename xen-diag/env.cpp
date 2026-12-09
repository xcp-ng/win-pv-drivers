#include "common.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>

typedef BOOL(WINAPI *PFN_IS_WOW64_PROCESS2)(HANDLE, USHORT *, USHORT *);

//
// Firmware MADT
//

// GetSystemFirmwareTable provider 'ACPI' and table 'APIC' (MADT), as the DWORDs the API expects.
constexpr DWORD FIRMWARE_ACPI = 'ACPI';
constexpr DWORD ACPI_TABLE_MADT = 'CIPA';

// ACPI 6.5, 5.2.6 "System Description Table Header" and 5.2.12 "Multiple APIC Description Table (MADT)".
#pragma pack(push, 1)
struct AcpiTableHeader {
    char Signature[4];
    uint32_t Length; // whole table, header included
    uint8_t Revision;
    uint8_t Checksum;
    char OemId[6];
    char OemTableId[8];
    uint32_t OemRevision;
    uint32_t CreatorId;
    uint32_t CreatorRevision;
};
struct AcpiMadt {
    AcpiTableHeader Header;
    uint32_t LocalApicAddress;
    uint32_t Flags;
    // Interrupt controller structures follow, each starting with AcpiMadtEntry.
};
struct AcpiMadtEntry {
    uint8_t Type;
    uint8_t Length; // whole entry, this header included
};
struct AcpiMadtLocalApic { // type 0, 5.2.12.2
    AcpiMadtEntry Entry;
    uint8_t AcpiProcessorUid;
    uint8_t ApicId;
    uint32_t Flags;
};
struct AcpiMadtLocalX2Apic { // type 9, 5.2.12.12
    AcpiMadtEntry Entry;
    uint16_t Reserved;
    uint32_t X2ApicId;
    uint32_t Flags;
    uint32_t AcpiProcessorUid;
};
#pragma pack(pop)
static_assert(sizeof(AcpiTableHeader) == 36, "ACPI: table header is 36 bytes");
static_assert(sizeof(AcpiMadt) == 44, "ACPI: interrupt controller structures start at offset 44");
static_assert(offsetof(AcpiMadtLocalApic, Flags) == 4, "ACPI: Local APIC flags at offset 4");
static_assert(sizeof(AcpiMadtLocalApic) == 8, "ACPI: Local APIC entry is 8 bytes");
static_assert(offsetof(AcpiMadtLocalX2Apic, Flags) == 8, "ACPI: Local x2APIC flags at offset 8");
static_assert(sizeof(AcpiMadtLocalX2Apic) == 16, "ACPI: Local x2APIC entry is 16 bytes");

constexpr uint8_t MADT_TYPE_LOCAL_APIC = 0;
constexpr uint8_t MADT_TYPE_LOCAL_X2APIC = 9;
constexpr uint32_t MADT_LAPIC_ENABLED = 0x1; // Local APIC Flags bit 0, shared by both entry types

// Copies the structure at offset in buf when the entry is long enough to hold it.
template <typename T>
static bool ReadEntry(const std::vector<uint8_t> &buf, uint32_t offset, uint8_t entryLength, T *out) {
    if (entryLength < sizeof(T))
        return false;
    memcpy(out, &buf[offset], sizeof(T));
    return true;
}

// Counts the processor entries of the MADT. The table is firmware data: its length is clamped to what the API
// returned and each entry's length is checked against the table before the entry is read.
static void ParseMadt(EnvInfo &env) {
    UINT size = GetSystemFirmwareTable(FIRMWARE_ACPI, ACPI_TABLE_MADT, nullptr, 0);
    if (!size) {
        env.madt = ProbeResult::Win32Error(GetLastError());
        return;
    }
    std::vector<uint8_t> buf(size);
    if (GetSystemFirmwareTable(FIRMWARE_ACPI, ACPI_TABLE_MADT, buf.data(), size) != size) {
        env.madt = ProbeResult::Win32Error(GetLastError());
        return;
    }

    AcpiMadt madt;
    if (size < sizeof(madt)) {
        env.madt = ProbeResult::Unavailable("table is not a MADT");
        return;
    }
    memcpy(&madt, buf.data(), sizeof(madt));
    if (memcmp(madt.Header.Signature, "APIC", sizeof(madt.Header.Signature)) != 0) {
        env.madt = ProbeResult::Unavailable("table is not a MADT");
        return;
    }
    uint32_t length = std::min<uint32_t>(madt.Header.Length, size);

    for (uint32_t off = sizeof(AcpiMadt); off + sizeof(AcpiMadtEntry) <= length;) {
        AcpiMadtEntry entry;
        memcpy(&entry, &buf[off], sizeof(entry));
        if (entry.Length < sizeof(entry) || off + entry.Length > length)
            break;

        AcpiMadtLocalApic lapic;
        AcpiMadtLocalX2Apic x2apic;
        if (entry.Type == MADT_TYPE_LOCAL_APIC && ReadEntry(buf, off, entry.Length, &lapic)) {
            env.madtLapicTotal++;
            if (lapic.Flags & MADT_LAPIC_ENABLED)
                env.madtLapicEnabled++;
        } else if (entry.Type == MADT_TYPE_LOCAL_X2APIC && ReadEntry(buf, off, entry.Length, &x2apic)) {
            env.madtX2Total++;
            if (x2apic.Flags & MADT_LAPIC_ENABLED)
                env.madtX2Enabled++;
        }
        off += entry.Length;
    }
    env.madt = ProbeResult::Success();
}

void GatherEnv(EnvInfo &env) {
    if (Nt().RtlGetVersion) {
        OSVERSIONINFOEXW vi{};
        vi.dwOSVersionInfoSize = sizeof(vi);
        if (XD_NT_SUCCESS(Nt().RtlGetVersion(&vi))) {
            env.versionOk = true;
            env.major = vi.dwMajorVersion;
            env.minor = vi.dwMinorVersion;
            env.build = vi.dwBuildNumber;
            env.spMajor = vi.wServicePackMajor;
            env.productType = vi.wProductType;
        }
    }

#if defined(_M_X64)
    env.processArch = "x64";
#else
    env.processArch = "x86";
#endif

    // IsWow64Process2 needs Windows 10 1511; older systems only answer whether this process is WOW64.
    auto isWow64Process2 = (PFN_IS_WOW64_PROCESS2)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2");
    if (isWow64Process2) {
        USHORT process = 0;
        USHORT native = 0;
        if (isWow64Process2(GetCurrentProcess(), &process, &native)) {
            env.wow64 = process != IMAGE_FILE_MACHINE_UNKNOWN;
            env.nativeMachine = native;
        }
    } else {
        BOOL wow = FALSE;
        if (IsWow64Process(GetCurrentProcess(), &wow))
            env.wow64 = wow != FALSE;
    }

    env.activeProcessors = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    env.activeGroups = GetActiveProcessorGroupCount();
    for (WORD g = 0; g < env.activeGroups; g++)
        env.perGroup.push_back(GetActiveProcessorCount(g));

    ParseMadt(env);
}

uint32_t EnvInfo::VcpuEstimate() const {
    if (!madt.Ok())
        return activeProcessors;
    return std::max<uint32_t>(activeProcessors, FirmwareEnabled());
}

//
// Boot options
//

BootOptions ReadBootOptions() {
    BootOptions b;
    // Leave room for a terminator RegGetValueW may have to add.
    wchar_t buf[4096] = {};
    DWORD size = sizeof(buf) - sizeof(wchar_t);
    LSTATUS st = RegGetValueW(
        HKEY_LOCAL_MACHINE,
        L"SYSTEM\\CurrentControlSet\\Control",
        L"SystemStartOptions",
        RRF_RT_REG_SZ,
        nullptr,
        buf,
        &size);
    if (st != ERROR_SUCCESS)
        return b;
    b.ok = true;
    b.raw = Narrow(buf);

    size_t pos = 0;
    while (pos < b.raw.size()) {
        size_t start = b.raw.find_first_not_of(' ', pos);
        if (start == std::string::npos)
            break;
        size_t end = b.raw.find(' ', start);
        if (end == std::string::npos)
            end = b.raw.size();
        b.tokens.push_back(b.raw.substr(start, end - start));
        pos = end;
    }
    return b;
}

bool BootOptions::Find(const char *prefix, std::string *value) const {
    size_t n = strlen(prefix);
    for (const auto &t : tokens) {
        if (t.compare(0, n, prefix) == 0) {
            if (value)
                *value = t.substr(n);
            return true;
        }
    }
    return false;
}

constexpr char XEN_OPTION_PREFIX[] = "XEN:";

enum class OptKind { Switch, Seconds };

// Options read by xen.sys and xenbus.sys (xenbus/README.md), with the drivers' parsing. A Switch accepts
// exactly onValue or offValue; anything else makes the driver warn and use the default.
struct XenOption {
    const char *prefix;
    const char *defaultValue;
    OptKind kind;
    const char *onValue;
    const char *offValue;
    const char *meaning;
};
static const XenOption XenOptions[] = {
    {"XEN:DBG_PRINT=", "ON", OptKind::Switch, "ON", "OFF", "log DbgPrint output prefixed XEN"},
    {"XEN:BOOT_EMULATED=",
     "FALSE",
     OptKind::Switch,
     "TRUE",
     "FALSE",
     "keep the first emulated IDE disk when unplugging disks"},
    {"XEN:BALLOON=", "ON", OptKind::Switch, "ON", "OFF", "xenbus balloon thread"},
    {"XEN:WATCHDOG=",
     "0",
     OptKind::Seconds,
     nullptr,
     nullptr,
     "domain watchdog time-out in seconds (0 = off, minimum 10)"},
};

// xenbus FdoSetWatchdog() rounds a nonzero time-out below this up to it.
constexpr unsigned long WATCHDOG_MIN_SECONDS = 10;

struct OptionRow {
    std::string option, given, effective, note;
    Level level = Level::Ok;
};

static void EvaluateSwitch(const XenOption &opt, bool given, const std::string &value, OptionRow &row) {
    if (!given) {
        row.effective = opt.defaultValue;
        return;
    }
    if (value == opt.onValue || value == opt.offValue) {
        row.effective = value;
        return;
    }
    row.effective = opt.defaultValue;
    row.note = Format("unrecognized value: the driver warns and uses %s", opt.defaultValue);
    row.level = Level::Warn;
}

// Parses like xenbus: strtoul with base 0, so a malformed value reads as its numeric prefix or 0.
static void EvaluateSeconds(bool given, const std::string &value, OptionRow &row) {
    unsigned long seconds = 0;
    if (given)
        seconds = strtoul(value.c_str(), nullptr, 0);
    if (seconds && seconds < WATCHDOG_MIN_SECONDS) {
        row.note = Format("%lu s is rounded up to %lu s", seconds, WATCHDOG_MIN_SECONDS);
        seconds = WATCHDOG_MIN_SECONDS;
    }
    row.effective = Format("%lu", seconds);
}

// One row per known option with its effective value, then one row per unknown or repeated XEN: option.
static std::vector<OptionRow> EvaluateXenOptions(const BootOptions &b) {
    std::vector<OptionRow> rows;
    for (const auto &opt : XenOptions) {
        OptionRow row;
        row.option = std::string(opt.prefix, strlen(opt.prefix) - 1); // without the '='
        std::string value;
        bool given = b.Find(opt.prefix, &value);
        if (given)
            row.given = value;
        else
            row.given = "(not set)";

        switch (opt.kind) {
        case OptKind::Switch:
            EvaluateSwitch(opt, given, value, row);
            break;
        case OptKind::Seconds:
            EvaluateSeconds(given, value, row);
            break;
        }

        if (row.note.empty())
            row.note = opt.meaning;
        if (given && row.level == Level::Ok && row.effective != opt.defaultValue)
            row.level = Level::Info;
        rows.push_back(row);
    }

    // Only the first occurrence of an option counts (BootOptions::Find), so later ones are ignored.
    std::vector<std::string> seen;
    for (const auto &t : b.tokens) {
        if (t.compare(0, strlen(XEN_OPTION_PREFIX), XEN_OPTION_PREFIX) != 0)
            continue;
        const XenOption *known = nullptr;
        for (const auto &opt : XenOptions) {
            if (t.compare(0, strlen(opt.prefix), opt.prefix) == 0)
                known = &opt;
        }
        if (!known) {
            rows.push_back({t, "", "ignored", "unknown option", Level::Warn});
            continue;
        }
        if (std::find(seen.begin(), seen.end(), known->prefix) != seen.end())
            rows.push_back({t, "", "ignored", "repeated option: only the first occurrence counts", Level::Warn});
        else
            seen.push_back(known->prefix);
    }
    return rows;
}

void EmitBootOptions(Writer &w, const BootOptions &b) {
    w.Object("boot_options");
    if (!b.ok) {
        w.Str("system_start_options", "unreadable");
        w.Close();
        return;
    }
    if (b.raw.empty())
        w.Str("system_start_options", "(empty)");
    else
        w.Str("system_start_options", b.raw);
    w.Bool("safe_mode", b.Find("SAFEBOOT:", nullptr));
    w.Array("xen_options");
    for (const auto &row : EvaluateXenOptions(b)) {
        w.Inline(nullptr);
        w.Str("option", row.option);
        w.Str("given", row.given);
        w.Str("effective", row.effective);
        w.Str("note", row.note);
        w.Close();
    }
    w.Close();
    w.Close();
}

void CheckBootOptions(const BootOptions &b, Findings &findings) {
    if (!b.ok)
        return;
    for (const auto &row : EvaluateXenOptions(b)) {
        std::string message;
        switch (row.level) {
        case Level::Ok:
            continue;
        case Level::Info:
            message =
                Format("Boot option %s=%s is in effect (%s).", row.option.c_str(), row.given.c_str(), row.note.c_str());
            break;
        default:
            message = Format("Boot option %s: %s.", row.option.c_str(), row.note.c_str());
            break;
        }
        findings.Add(row.level, "boot-option", message);
    }
    if (b.Find("SAFEBOOT:", nullptr))
        findings.Add(Level::Info, "safe-mode", "Windows is in safe mode: the Xen drivers run in a reduced mode.");
}

static const char *MachineName(USHORT m) {
    switch (m) {
    case IMAGE_FILE_MACHINE_AMD64:
        return "x64";
    case IMAGE_FILE_MACHINE_I386:
        return "x86";
    case IMAGE_FILE_MACHINE_ARM64:
        return "arm64";
    default:
        return "unknown";
    }
}

void EmitEnv(Writer &w, const EnvInfo &env) {
    w.Object("environment");
    if (env.versionOk) {
        w.Str("windows", Format("%lu.%lu.%lu", env.major, env.minor, env.build));
        w.U64("build", env.build);
        w.Str("product_type", env.productType == VER_NT_WORKSTATION ? "workstation" : "server");
    } else {
        w.Null("windows");
    }
    w.Str("process", env.processArch);
    w.Tri("wow64", env.wow64);
    if (env.nativeMachine)
        w.Str("native_machine", MachineName(env.nativeMachine));
    w.U64("active_processors", env.activeProcessors);
    w.U64("processor_groups", env.activeGroups);
    w.Array("processors_per_group");
    for (DWORD n : env.perGroup)
        w.U64(nullptr, n);
    w.Close();

    w.Object("firmware_madt");
    EmitProbe(w, "probe", env.madt);
    if (env.madt.Ok()) {
        w.U64("lapic_entries", env.madtLapicTotal);
        w.U64("lapic_enabled", env.madtLapicEnabled);
        w.U64("x2apic_entries", env.madtX2Total);
        w.U64("x2apic_enabled", env.madtX2Enabled);
        w.U64("processors_enabled", env.FirmwareEnabled());
    }
    w.Close();
    w.Close();
}
