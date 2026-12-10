// WinPV driver doctor: services, devices, emulated-device unplug, active platform device, vendor mix.
// Read-only: SCM queries, SetupAPI/CfgMgr enumeration, registry reads, file version resources.

#include "common.hpp"

#include <initguid.h>
#include <devpkey.h>
#include <setupapi.h>
#include <cfgmgr32.h>

#include <algorithm>
#include <cwctype>
#include <map>
#include <set>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "advapi32.lib")

// Registry key names are at most 255 characters (Microsoft, "Registry element size limits").
constexpr DWORD MAX_KEY_NAME_CHARS = 256;

template <size_t N>
static constexpr size_t PrefixLength(const wchar_t (&)[N]) {
    return N - 1;
}

static bool StartsWithI(const std::wstring &s, const wchar_t *prefix) {
    size_t n = wcslen(prefix);
    return s.size() >= n && _wcsnicmp(s.c_str(), prefix, n) == 0;
}

static std::wstring Lower(std::wstring s) {
    for (auto &c : s)
        c = towlower(c);
    return s;
}

//
// Services
//

struct KnownService {
    const wchar_t *name;
    DWORD expectedStart; // SERVICE_*_START, or MAXDWORD for "don't check"
    bool core;
};

// Start types from the driver INFs.
static const KnownService KnownServices[] = {
    {L"xenbus", SERVICE_BOOT_START, true},
    {L"xenfilt", SERVICE_BOOT_START, true},
    {L"xenvbd", SERVICE_BOOT_START, false},
    {L"xenvif", SERVICE_DEMAND_START, false},
    {L"xennet", SERVICE_DEMAND_START, false},
    {L"xeniface", SERVICE_DEMAND_START, false},
    {L"xencons", SERVICE_DEMAND_START, false},
    {L"xenvkbd", SERVICE_DEMAND_START, false},
    {L"xenhid", SERVICE_DEMAND_START, false},
    {L"xenbus_monitor", SERVICE_AUTO_START, false},
    {L"xencons_monitor", SERVICE_AUTO_START, false},
    {L"xenagent", SERVICE_AUTO_START, false},
};

// Services of older or foreign Xen PV driver stacks (GPLPV, Citrix 6.x and earlier).
static const wchar_t *const LegacyServices[] = {
    L"xenpci",
    L"xenevtchn",
    L"xenutil",
    L"xennet6",
    L"xenv4v",
    L"xenvss",
    L"xenusb",
    L"xenscsi",
    L"xenconfig",
    L"xensvc",
};

struct ServiceInfo {
    std::wstring name;
    DWORD type = 0, state = 0, startType = MAXDWORD;
    std::wstring binaryPath, filePath;
    std::string fileVersion, company, product;
    ProbeResult config, file;
    const KnownService *known = nullptr;
    bool legacy = false;
};

static const char *StartName(DWORD s) {
    switch (s) {
    case SERVICE_BOOT_START:
        return "boot";
    case SERVICE_SYSTEM_START:
        return "system";
    case SERVICE_AUTO_START:
        return "auto";
    case SERVICE_DEMAND_START:
        return "demand";
    case SERVICE_DISABLED:
        return "disabled";
    default:
        return "unknown";
    }
}

static const char *StateName(DWORD s) {
    switch (s) {
    case SERVICE_STOPPED:
        return "stopped";
    case SERVICE_START_PENDING:
        return "start_pending";
    case SERVICE_STOP_PENDING:
        return "stop_pending";
    case SERVICE_RUNNING:
        return "running";
    case SERVICE_CONTINUE_PENDING:
        return "continue_pending";
    case SERVICE_PAUSE_PENDING:
        return "pause_pending";
    case SERVICE_PAUSED:
        return "paused";
    default:
        return "unknown";
    }
}

static const wchar_t NtPathPrefix[] = L"\\??\\";
static const wchar_t SystemRootPrefix[] = L"\\SystemRoot\\";
static const wchar_t System32Prefix[] = L"System32\\";
static const wchar_t ExeArgumentsMarker[] = L".exe ";

// Turns an SCM binary path into a file path this process can open: strips quotes or arguments and the NT
// path prefix, resolves \SystemRoot and relative System32 paths, expands environment variables, and redirects
// a 32-bit process to the real System32 through Sysnative.
static std::wstring ResolveImagePath(std::wstring path) {
    if (path.empty())
        return path;
    if (path[0] == L'"') {
        size_t end = path.find(L'"', 1);
        if (end == std::wstring::npos)
            path = path.substr(1);
        else
            path = path.substr(1, end - 1);
    } else {
        size_t exe = Lower(path).find(ExeArgumentsMarker);
        if (exe != std::wstring::npos)
            path = path.substr(0, exe + PrefixLength(ExeArgumentsMarker) - 1); // keep ".exe", drop the space
    }
    if (StartsWithI(path, NtPathPrefix))
        path = path.substr(PrefixLength(NtPathPrefix));

    wchar_t windir[MAX_PATH];
    GetWindowsDirectoryW(windir, MAX_PATH);
    if (StartsWithI(path, SystemRootPrefix))
        path = std::wstring(windir) + L"\\" + path.substr(PrefixLength(SystemRootPrefix));
    else if (StartsWithI(path, System32Prefix))
        path = std::wstring(windir) + L"\\" + path;

    wchar_t expanded[MAX_PATH * 2];
    if (ExpandEnvironmentStringsW(path.c_str(), expanded, ARRAYSIZE(expanded)))
        path = expanded;

    // A 32-bit process sees SysWOW64 through System32; Sysnative reaches the real one.
    BOOL wow64 = FALSE;
    IsWow64Process(GetCurrentProcess(), &wow64);
    std::wstring sys32 = std::wstring(windir) + L"\\System32\\";
    if (wow64 && StartsWithI(path, sys32.c_str()))
        path = std::wstring(windir) + L"\\Sysnative\\" + path.substr(sys32.size());
    return path;
}

// Reads the file version and the CompanyName and ProductName strings of the first translation.
static void ReadFileVersion(ServiceInfo &s) {
    if (s.filePath.empty()) {
        s.file = ProbeResult::Unavailable("no image path");
        return;
    }
    DWORD handle = 0;
    DWORD size = GetFileVersionInfoSizeW(s.filePath.c_str(), &handle);
    if (!size) {
        s.file = ProbeResult::Win32Error(GetLastError());
        return;
    }
    std::vector<uint8_t> buf(size);
    if (!GetFileVersionInfoW(s.filePath.c_str(), 0, size, buf.data())) {
        s.file = ProbeResult::Win32Error(GetLastError());
        return;
    }

    VS_FIXEDFILEINFO *ffi = nullptr;
    UINT len = 0;
    if (VerQueryValueW(buf.data(), L"\\", (void **)&ffi, &len) && ffi && len >= sizeof(*ffi)) {
        s.fileVersion = Format(
            "%u.%u.%u.%u",
            HIWORD(ffi->dwFileVersionMS),
            LOWORD(ffi->dwFileVersionMS),
            HIWORD(ffi->dwFileVersionLS),
            LOWORD(ffi->dwFileVersionLS));
    }

    struct Translation {
        WORD lang, codepage;
    } *tr = nullptr;
    if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", (void **)&tr, &len) && tr && len >= sizeof(*tr)) {
        auto query = [&](const wchar_t *field) {
            wchar_t key[128];
            swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\%s", tr->lang, tr->codepage, field);
            wchar_t *value = nullptr;
            UINT vlen = 0;
            if (VerQueryValueW(buf.data(), key, (void **)&value, &vlen) && value && vlen)
                return Narrow(value);
            return std::string();
        };
        s.company = query(L"CompanyName");
        s.product = query(L"ProductName");
    }
    s.file = ProbeResult::Success();
}

// A service is reported when it is a known or legacy Xen service, starts with "xen", or is xstdvga.
static bool IsInteresting(const std::wstring &name, const KnownService **known, bool *legacy) {
    *known = nullptr;
    *legacy = false;
    for (const auto &k : KnownServices) {
        if (_wcsicmp(name.c_str(), k.name) == 0)
            *known = &k;
    }
    for (const auto *l : LegacyServices) {
        if (_wcsicmp(name.c_str(), l) == 0)
            *legacy = true;
    }
    return *known || *legacy || StartsWithI(name, L"xen") || _wcsicmp(name.c_str(), L"xstdvga") == 0;
}

static void QueryServiceDetails(SC_HANDLE scm, ServiceInfo &s) {
    SC_HANDLE svc = OpenServiceW(scm, s.name.c_str(), SERVICE_QUERY_CONFIG);
    if (!svc) {
        s.config = ProbeResult::Win32Error(GetLastError());
        return;
    }
    DWORD size = 0;
    QueryServiceConfigW(svc, nullptr, 0, &size);
    std::vector<uint8_t> cfgBuf(std::max<size_t>(size, sizeof(QUERY_SERVICE_CONFIGW)));
    auto *cfg = (QUERY_SERVICE_CONFIGW *)cfgBuf.data();
    if (QueryServiceConfigW(svc, cfg, (DWORD)cfgBuf.size(), &size)) {
        s.config = ProbeResult::Success();
        s.startType = cfg->dwStartType;
        if (cfg->lpBinaryPathName)
            s.binaryPath = cfg->lpBinaryPathName;
        s.filePath = ResolveImagePath(s.binaryPath);
        ReadFileVersion(s);
    } else {
        s.config = ProbeResult::Win32Error(GetLastError());
    }
    CloseServiceHandle(svc);
}

// The SCM asks for a bigger buffer through ERROR_MORE_DATA; grow by at least this much each time.
constexpr size_t ENUM_SERVICES_GROWTH = 4096;

// Lists the interesting drivers and services, then reads each one's configuration and file version. Sorted by
// name.
static ProbeResult EnumerateServices(std::vector<ServiceInfo> &out) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_ENUMERATE_SERVICE);
    if (!scm)
        return ProbeResult::Win32Error(GetLastError());

    DWORD needed = 0;
    DWORD count = 0;
    DWORD resume = 0;
    std::vector<uint8_t> buf;
    ProbeResult result = ProbeResult::Success();
    for (;;) {
        BOOL ok = EnumServicesStatusExW(
            scm,
            SC_ENUM_PROCESS_INFO,
            SERVICE_DRIVER | SERVICE_WIN32,
            SERVICE_STATE_ALL,
            buf.empty() ? nullptr : buf.data(),
            (DWORD)buf.size(),
            &needed,
            &count,
            &resume,
            nullptr);
        DWORD err = ERROR_SUCCESS;
        if (!ok)
            err = GetLastError();
        if (!ok && err != ERROR_MORE_DATA) {
            result = ProbeResult::Win32Error(err);
            break;
        }

        auto *entries = (ENUM_SERVICE_STATUS_PROCESSW *)buf.data();
        for (DWORD i = 0; i < count && entries; i++) {
            ServiceInfo s;
            s.name = entries[i].lpServiceName;
            if (!IsInteresting(s.name, &s.known, &s.legacy))
                continue;
            s.type = entries[i].ServiceStatusProcess.dwServiceType;
            s.state = entries[i].ServiceStatusProcess.dwCurrentState;
            out.push_back(s);
        }
        if (ok)
            break;
        buf.resize(std::max<size_t>(needed, buf.size() + ENUM_SERVICES_GROWTH));
        count = 0;
    }

    for (auto &s : out)
        QueryServiceDetails(scm, s);
    CloseServiceHandle(scm);

    std::sort(out.begin(), out.end(), [](const ServiceInfo &a, const ServiceInfo &b) {
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    return result;
}

//
// Devices
//

struct DeviceCategory {
    const wchar_t *prefix;
    const char *category;
};

// Categories whose name starts with XEN_CATEGORY_PREFIX belong to the PV stack.
static const char XEN_CATEGORY_PREFIX[] = "xen";
static const DeviceCategory Categories[] = {
    {L"PCI\\VEN_5853&", "xen_platform"},
    {L"XENBUS\\", "xenbus_child"},
    {L"XENVIF\\", "xenvif_child"},
    {L"XENVKBD\\", "xenvkbd_child"},
    {L"PCI\\VEN_10EC&DEV_8139", "emulated_nic"},
    {L"PCI\\VEN_8086&DEV_100E", "emulated_nic"},
    {L"IDE\\DISK", "emulated_disk"},
    {L"PCI\\VEN_8086&DEV_7010", "emulated_ide"},
    {L"PCI\\VEN_8086&DEV_7111", "emulated_ide"},
    {L"PCI\\VEN_1234&DEV_1111", "std_vga"},
};

static bool IsXenCategory(const char *category) {
    return strncmp(category, XEN_CATEGORY_PREFIX, sizeof(XEN_CATEGORY_PREFIX) - 1) == 0;
}

struct DeviceInfo {
    std::wstring instanceId;
    const char *category = nullptr; // from Categories; never NULL once enumerated
    std::string description, service, driverVersion, driverProvider;
    ULONG status = 0, problem = 0;
    CONFIGRET cr = CR_SUCCESS;

    bool HasProblem() const {
        return cr == CR_SUCCESS && (status & DN_HAS_PROBLEM);
    }
    bool Started() const {
        return cr == CR_SUCCESS && (status & DN_STARTED);
    }
};

static const char *Categorize(const std::wstring &instanceId) {
    for (const auto &c : Categories) {
        if (StartsWithI(instanceId, c.prefix))
            return c.category;
    }
    return nullptr;
}

// Reads a string property, keeping a terminator even when the value fills the buffer.
static std::string RegProperty(HDEVINFO set, SP_DEVINFO_DATA *data, DWORD prop) {
    wchar_t buf[512];
    DWORD type = 0;
    if (SetupDiGetDeviceRegistryPropertyW(set, data, prop, &type, (PBYTE)buf, sizeof(buf) - sizeof(wchar_t), nullptr) &&
        (type == REG_SZ || type == REG_MULTI_SZ)) {
        buf[ARRAYSIZE(buf) - 1] = L'\0';
        return Narrow(buf);
    }
    return {};
}

static std::string DevProperty(HDEVINFO set, SP_DEVINFO_DATA *data, const DEVPROPKEY *key) {
    wchar_t buf[512];
    DEVPROPTYPE type = 0;
    if (SetupDiGetDevicePropertyW(set, data, key, &type, (PBYTE)buf, sizeof(buf) - sizeof(wchar_t), nullptr, 0) &&
        type == DEVPROP_TYPE_STRING) {
        buf[ARRAYSIZE(buf) - 1] = L'\0';
        return Narrow(buf);
    }
    return {};
}

// Lists the categorized devices: present ones only, or every one known to PnP when present is false.
static ProbeResult EnumerateDevices(bool present, std::vector<DeviceInfo> &out) {
    DWORD flags = DIGCF_ALLCLASSES;
    if (present)
        flags |= DIGCF_PRESENT;
    HDEVINFO set = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, flags);
    if (set == INVALID_HANDLE_VALUE)
        return ProbeResult::Win32Error(GetLastError());

    SP_DEVINFO_DATA data{};
    data.cbSize = sizeof(data);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &data); i++) {
        wchar_t id[MAX_DEVICE_ID_LEN];
        if (!SetupDiGetDeviceInstanceIdW(set, &data, id, ARRAYSIZE(id), nullptr))
            continue;
        DeviceInfo d;
        d.instanceId = id;
        d.category = Categorize(d.instanceId);
        if (!d.category)
            continue;
        d.description = RegProperty(set, &data, SPDRP_FRIENDLYNAME);
        if (d.description.empty())
            d.description = RegProperty(set, &data, SPDRP_DEVICEDESC);
        d.service = RegProperty(set, &data, SPDRP_SERVICE);
        d.driverVersion = DevProperty(set, &data, &DEVPKEY_Device_DriverVersion);
        d.driverProvider = DevProperty(set, &data, &DEVPKEY_Device_DriverProvider);
        d.cr = CM_Get_DevNode_Status(&d.status, &d.problem, data.DevInst, 0);
        out.push_back(d);
    }
    SetupDiDestroyDeviceInfoList(set);
    return ProbeResult::Success();
}

//
// Inventory: the services and devices the doctor judges.
//

struct DriverInventory {
    std::vector<ServiceInfo> services;
    ProbeResult servicesProbe;
    std::vector<DeviceInfo> devices; // present only
    ProbeResult devicesProbe;
    std::map<std::string, unsigned> phantoms; // non-present devices per category

    const ServiceInfo *FindService(const wchar_t *name) const {
        for (const auto &s : services) {
            if (_wcsicmp(s.name.c_str(), name) == 0)
                return &s;
        }
        return nullptr;
    }

    // Counts present devices of a category; idContains, when not NULL, also filters on the instance ID.
    unsigned CountPresent(const char *category, const wchar_t *idContains = nullptr) const {
        unsigned n = 0;
        for (const auto &d : devices) {
            if (strcmp(d.category, category) != 0)
                continue;
            if (idContains && Lower(d.instanceId).find(Lower(idContains)) == std::wstring::npos)
                continue;
            n++;
        }
        return n;
    }
};

static void GatherInventory(DriverInventory &inv) {
    inv.servicesProbe = EnumerateServices(inv.services);
    inv.devicesProbe = EnumerateDevices(true, inv.devices);

    // A phantom is a device PnP remembers but that is not present now.
    std::vector<DeviceInfo> all;
    EnumerateDevices(false, all);
    std::set<std::wstring> presentIds;
    for (const auto &d : inv.devices)
        presentIds.insert(Lower(d.instanceId));
    for (const auto &d : all) {
        if (!presentIds.count(Lower(d.instanceId)))
            inv.phantoms[d.category]++;
    }
}

static void EmitServices(Writer &w, const DriverInventory &inv) {
    w.Object("services");
    EmitProbe(w, "probe", inv.servicesProbe);
    w.Array("list");
    for (const auto &s : inv.services) {
        w.Inline(nullptr);
        w.Str("name", Narrow(s.name));
        if (s.type & SERVICE_DRIVER)
            w.Str("kind", "driver");
        else
            w.Str("kind", "service");
        w.Str("start", StartName(s.startType));
        w.Str("state", StateName(s.state));
        if (!s.fileVersion.empty())
            w.Str("version", s.fileVersion);
        if (!s.company.empty())
            w.Str("company", s.company);
        if (s.file.kind == ProbeKind::Win32)
            w.Str("file", Format("error %u", s.file.code));
        else if (!s.file.Ok() && s.file.kind != ProbeKind::NotRun)
            w.Str("file", s.file.note);
        if (s.legacy)
            w.Str("note", "legacy/foreign PV stack");
        w.Close();
    }
    w.Close();
    w.Close();
}

static void EmitDevice(Writer &w, const DeviceInfo &d) {
    w.Object(nullptr);
    if (d.description.empty())
        w.Str("description", Narrow(d.instanceId));
    else
        w.Str("description", d.description);
    w.Str("category", d.category);
    w.Str("instance", Narrow(d.instanceId));
    if (d.service.empty())
        w.Str("service", "(none)");
    else
        w.Str("service", d.service);
    if (!d.driverVersion.empty()) {
        std::string driver = d.driverVersion;
        if (!d.driverProvider.empty())
            driver += " (" + d.driverProvider + ")";
        w.Str("driver", driver);
    }
    if (d.cr != CR_SUCCESS)
        w.Str("status", Format("CM error %lu", d.cr));
    else if (d.HasProblem())
        w.Str("status", Format("problem %lu", d.problem));
    else if (d.Started())
        w.Str("status", "started");
    else
        w.Str("status", "not started");
    w.Close();
}

static void EmitDevices(Writer &w, const DriverInventory &inv) {
    w.Object("devices");
    EmitProbe(w, "probe", inv.devicesProbe);
    w.Array("present");
    for (const auto &d : inv.devices)
        EmitDevice(w, d);
    w.Close();
    w.Array("phantoms");
    for (const auto &p : inv.phantoms) {
        w.Inline(nullptr);
        w.Str("category", p.first);
        w.U64("count", p.second);
        w.Close();
    }
    w.Close();
    w.Close();
}

//
// Registry
//

static bool RegDword(const wchar_t *key, const wchar_t *value, DWORD *out) {
    DWORD size = sizeof(*out);
    return RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_DWORD, nullptr, out, &size) == ERROR_SUCCESS;
}

// Reads a REG_SZ or REG_MULTI_SZ value; MULTI_SZ entries are joined with commas. *found reports whether the
// value exists.
static std::string RegString(const wchar_t *key, const wchar_t *value, bool *found) {
    wchar_t buf[1024];
    // The zeroed tail leaves room for the two terminators of a MULTI_SZ even when the data lacks them.
    DWORD size = sizeof(buf) - 2 * sizeof(wchar_t);
    memset(buf, 0, sizeof(buf));
    LSTATUS st = RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ | RRF_RT_REG_MULTI_SZ, nullptr, buf, &size);
    *found = st == ERROR_SUCCESS;
    if (!*found)
        return {};
    std::string out;
    for (const wchar_t *p = buf; *p; p += wcslen(p) + 1) {
        if (!out.empty())
            out += ",";
        out += Narrow(p);
    }
    return out;
}

//
// Emulated device unplug (xenbus/src/xen/unplug.c, UnplugSetRequest()).
//
// At boot xen.sys decides, for DISKS and for NICS:
//   1. Services\XEN\ForceUnplug\<TYPE> nonzero: unplug. Nothing below is consulted.
//   2. Services\XEN\Unplug\<TYPE> absent or 0: keep the emulated devices.
//   3. No subkey of Enum\XENBUS has VBD (disks) or VIF (nics) in its name: veto, keep them.
//   4. Otherwise: unplug.
// xen.sys then deletes Unplug\<TYPE>. That value is a counter, not a one-shot flag: every frontend (the
// xenvbd adapter, each xenvif PDO) increments it when it starts and decrements it when it stops, so at
// run time it counts the frontends asking for the next boot's unplug. ForceUnplug is written by INFs
// built with FORCE_UNPLUG and is never deleted by the drivers. XEN:BOOT_EMULATED=TRUE in the boot options
// narrows a disk unplug to auxiliary IDE disks. QEMU can still refuse a blacklisted driver version; that
// handshake happens on I/O ports and is invisible from user mode.
//

static const wchar_t *const UnplugKey = L"SYSTEM\\CurrentControlSet\\Services\\XEN\\Unplug";
static const wchar_t *const ForceUnplugKey = L"SYSTEM\\CurrentControlSet\\Services\\XEN\\ForceUnplug";

struct UnplugType {
    const char *name;             // report name
    const char *valueName;        // value under Unplug and ForceUnplug
    const wchar_t *enumTag;       // what xen.sys looks for in Enum\XENBUS subkey names
    const wchar_t *pvInstanceTag; // instance ID part of the PV frontend's XENBUS child device
    const char *pvKind;           // "storage" / "network", for messages
    const char *emulatedCategory; // device category of the emulated devices
    bool disks;
};
static const UnplugType UnplugTypes[] = {
    {"disks", "DISKS", L"VBD", L"&DEV_VBD", "storage", "emulated_disk", true},
    {"nics", "NICS", L"VIF", L"&DEV_VIF", "network", "emulated_nic", false},
};

// Whether Enum\XENBUS shows that a PV device of a type was ever enumerated (step 3 above).
enum class EnumEvidence { Unreadable, Absent, Present };

struct UnplugState {
    const UnplugType *type = nullptr;
    bool forceSet = false, countSet = false;
    DWORD force = 0, count = 0;
    EnumEvidence enumHas = EnumEvidence::Unreadable;

    bool Forced() const {
        return forceSet && force != 0;
    }
    // What xen.sys will decide at the next boot, treating an unreadable Enum\XENBUS as no veto.
    bool Unplugs() const {
        return Forced() || (countSet && count != 0 && enumHas != EnumEvidence::Absent);
    }
    std::string NextBoot(bool bootEmulated) const {
        std::string s;
        if (Forced())
            s = "unplug (forced)";
        else if (!countSet)
            s = "keep emulated (no request)";
        else if (count == 0)
            s = "keep emulated (request count 0)";
        else if (enumHas == EnumEvidence::Absent)
            s = Format(
                "keep emulated (vetoed: no XENBUS\\*%s device was ever enumerated)",
                Narrow(type->enumTag).c_str());
        else if (enumHas == EnumEvidence::Unreadable)
            s = "unplug, unless vetoed (Enum\\XENBUS unreadable)";
        else
            s = "unplug";
        if (bootEmulated && Unplugs() && type->disks)
            s += ", auxiliary IDE disks only (XEN:BOOT_EMULATED=TRUE)";
        return s;
    }
};

static EnumEvidence EnumXenbusHas(const wchar_t *tag) {
    HKEY key;
    LSTATUS st =
        RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\XENBUS", 0, KEY_ENUMERATE_SUB_KEYS, &key);
    if (st == ERROR_FILE_NOT_FOUND)
        return EnumEvidence::Absent;
    if (st != ERROR_SUCCESS)
        return EnumEvidence::Unreadable;
    EnumEvidence found = EnumEvidence::Absent;
    wchar_t name[MAX_KEY_NAME_CHARS];
    for (DWORD i = 0;; i++) {
        DWORD len = ARRAYSIZE(name);
        if (RegEnumKeyExW(key, i, name, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
            break;
        if (wcsstr(name, tag)) {
            found = EnumEvidence::Present;
            break;
        }
    }
    RegCloseKey(key);
    return found;
}

static UnplugState GatherUnplug(const UnplugType &type) {
    UnplugState u;
    u.type = &type;
    std::wstring value(type.valueName, type.valueName + strlen(type.valueName));
    u.forceSet = RegDword(ForceUnplugKey, value.c_str(), &u.force);
    u.countSet = RegDword(UnplugKey, value.c_str(), &u.count);
    u.enumHas = EnumXenbusHas(type.enumTag);
    return u;
}

static bool BootEmulated(const BootOptions &b) {
    std::string value;
    return b.Find("XEN:BOOT_EMULATED=", &value) && value == "TRUE";
}

static const char *EnumEvidenceText(EnumEvidence e) {
    switch (e) {
    case EnumEvidence::Present:
        return "yes";
    case EnumEvidence::Absent:
        return "no";
    default:
        return "unknown";
    }
}

static std::string OptionalDword(bool set, DWORD value) {
    if (!set)
        return "unset";
    return Format("%lu", value);
}

static void EmitUnplug(Writer &w, const std::vector<UnplugState> &unplug, bool bootEmulated) {
    w.Object("emulated_device_unplug");
    for (const auto &u : unplug) {
        w.Object(u.type->name);
        w.Str("ForceUnplug", OptionalDword(u.forceSet, u.force));
        w.Str("Unplug (request count)", OptionalDword(u.countSet, u.count));
        w.Str(Format("Enum\\XENBUS has *%s", Narrow(u.type->enumTag).c_str()).c_str(), EnumEvidenceText(u.enumHas));
        w.Str("next boot", u.NextBoot(bootEmulated));
        w.Close();
    }
    w.Bool("boot_emulated", bootEmulated);
    w.Str(
        "note",
        "Unplug counts running frontends that ask for the next boot's unplug; xen.sys consumes it at boot. "
        "A nonzero ForceUnplug overrides it. QEMU can still refuse a blacklisted driver.");
    w.Close();
}

//
// Reboot requests (xenbus/src/xen/config.c, ConfigRequestReboot()): a driver whose Parameters key has a
// RequestKey value creates the volatile subkey <RequestKey>\<module> with Reboot=1; the monitor service
// watches that key and prompts the user.
//

struct RebootRequest {
    std::string requestKey;
    std::string module;
    DWORD reboot = 0;
};

static std::vector<RebootRequest> GatherRebootRequests(const std::vector<ServiceInfo> &services) {
    std::set<std::string> keys;
    for (const auto &s : services) {
        std::wstring params = L"SYSTEM\\CurrentControlSet\\Services\\" + s.name + L"\\Parameters";
        bool found = false;
        std::string requestKey = RegString(params.c_str(), L"RequestKey", &found);
        if (found && !requestKey.empty())
            keys.insert(requestKey);
    }

    std::vector<RebootRequest> out;
    for (const auto &k : keys) {
        std::wstring wk(k.begin(), k.end());
        HKEY key;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, wk.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS)
            continue;
        wchar_t name[MAX_KEY_NAME_CHARS];
        for (DWORD i = 0;; i++) {
            DWORD len = ARRAYSIZE(name);
            if (RegEnumKeyExW(key, i, name, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
                break;
            RebootRequest r;
            r.requestKey = k;
            r.module = Narrow(name);
            DWORD size = sizeof(r.reboot);
            RegGetValueW(key, name, L"Reboot", RRF_RT_REG_DWORD, nullptr, &r.reboot, &size);
            out.push_back(r);
        }
        RegCloseKey(key);
    }
    return out;
}

static void EmitRebootRequests(Writer &w, const std::vector<RebootRequest> &reboots, Findings &findings) {
    w.Array("reboot_requests");
    for (const auto &r : reboots) {
        w.Inline(nullptr);
        w.Str("module", r.module);
        w.U64("reboot", r.reboot);
        w.Str("request_key", r.requestKey);
        w.Close();
        if (r.reboot) {
            findings.Add(
                Level::Warn,
                "reboot-pending",
                Format("A reboot is pending, requested by %s.", r.module.c_str()));
        }
    }
    w.Close();
}

//
// Active platform device and class filters
//

static const wchar_t *const XenfiltParameters = L"SYSTEM\\CurrentControlSet\\Services\\XENFILT\\Parameters";

// Emits the platform device xenfilt recorded as active; returns whether ActiveDeviceID exists.
static bool EmitActiveDevice(Writer &w) {
    bool activeFound = false;
    bool found = false;
    w.Object("active_device");
    std::string activeDevice = RegString(XenfiltParameters, L"ActiveDeviceID", &activeFound);
    if (activeFound)
        w.Str("device_id", activeDevice);
    else
        w.Str("device_id", "unset");
    w.Str("instance_id", RegString(XenfiltParameters, L"ActiveInstanceID", &found));
    w.Str("location", RegString(XenfiltParameters, L"ActiveLocationInformation", &found));
    w.Close();
    return activeFound;
}

static void EmitClassUpperFilters(Writer &w) {
    bool found = false;
    w.Object("class_upper_filters");
    w.Str(
        "system",
        RegString(
            L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e97d-e325-11ce-bfc1-08002be10318}",
            L"UpperFilters",
            &found));
    w.Str(
        "hdc",
        RegString(
            L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e96a-e325-11ce-bfc1-08002be10318}",
            L"UpperFilters",
            &found));
    w.Close();
}

//
// Checks
//

// The PV stack is installed, running, and bound to a healthy platform device.
static void CheckInstallation(const XenInfo &xen, const DriverInventory &inv, bool activeFound, Findings &findings) {
    const ServiceInfo *xenbus = inv.FindService(L"xenbus");
    unsigned platform = inv.CountPresent("xen_platform");

    if (!xen.found)
        findings.Add(Level::Info, "not-xen", "Not running on Xen: device expectations are relaxed.");

    if (!xenbus) {
        findings.Add(
            xen.found ? Level::Fail : Level::Info,
            "not-installed",
            "The xenbus service is absent: WinPV drivers are not installed.");
    } else if (xenbus->state != SERVICE_RUNNING && platform) {
        findings.Add(Level::Fail, "xenbus-stopped", "xenbus is installed but not running.");
    }

    if (xen.found && !platform) {
        findings.Add(
            Level::Fail,
            "no-platform-device",
            "No Xen platform PCI device (PCI\\VEN_5853): PV devices cannot start. Check the VM's platform device.");
    }
    for (const auto &d : inv.devices) {
        if (strcmp(d.category, "xen_platform") == 0 && d.Started() && _stricmp(d.service.c_str(), "xenbus") != 0) {
            findings.Add(
                Level::Warn,
                "platform-foreign-driver",
                Format("%s is driven by \"%s\", not xenbus.", Narrow(d.instanceId).c_str(), d.service.c_str()));
        }
        if (IsXenCategory(d.category) && d.HasProblem()) {
            findings.Add(
                Level::Fail,
                "device-problem",
                Format(
                    "%s (%s) has problem code %lu.",
                    d.description.c_str(),
                    Narrow(d.instanceId).c_str(),
                    d.problem));
        }
    }
    if (platform && xenbus && !activeFound) {
        findings.Add(
            Level::Warn,
            "no-active-device",
            "XENFILT\\Parameters has no ActiveDeviceID: xenbus has not claimed a platform device.");
    }
}

// Per type: what this boot shows against what the next boot will do.
static void
CheckUnplug(const DriverInventory &inv, const std::vector<UnplugState> &unplug, bool bootEmulated, Findings &findings) {
    bool xenbusInstalled = inv.FindService(L"xenbus") != nullptr;
    for (const auto &u : unplug) {
        const UnplugType &type = *u.type;
        unsigned pvCount = inv.CountPresent("xenbus_child", type.pvInstanceTag);
        unsigned emuCount = inv.CountPresent(type.emulatedCategory);
        std::string next = u.NextBoot(bootEmulated);

        if (u.Forced()) {
            std::string message = Format(
                "ForceUnplug\\%s=%lu: emulated %s are unplugged at every boot, without the request count or the "
                "Enum\\XENBUS veto.",
                type.valueName,
                u.force,
                type.name);
            if (type.disks)
                message += " If xenvbd cannot start, the VM has no boot disk (XenBootFix deletes this key).";
            findings.Add(Level::Info, "force-unplug", message);

            // Losing the emulated disks leaves the VM unbootable; losing the NICs only disconnects it.
            if (!pvCount) {
                Level level = Level::Warn;
                if (type.disks)
                    level = Level::Fail;
                findings.Add(
                    level,
                    "force-unplug-without-pv",
                    Format(
                        "ForceUnplug\\%s is set but no PV %s device is present: once xen.sys loads, the emulated %s "
                        "are removed with nothing to replace them.",
                        type.valueName,
                        type.pvKind,
                        type.name));
            }
        } else if (u.count && !pvCount) {
            findings.Add(
                Level::Warn,
                "stale-unplug-request",
                Format(
                    "Unplug\\%s counts %lu request(s) but no PV %s device is present. Next boot: %s.",
                    type.valueName,
                    u.count,
                    type.pvKind,
                    next.c_str()));
        } else if (pvCount && !u.Unplugs()) {
            findings.Add(
                Level::Warn,
                "no-unplug-next-boot",
                Format(
                    "PV %s devices are present but the next boot keeps the emulated %s: %s.",
                    type.pvKind,
                    type.name,
                    next.c_str()));
        }

        if (pvCount && emuCount) {
            findings.Add(
                Level::Warn,
                "emulated-present",
                Format(
                    "%u emulated %s still present beside %u PV device(s): they were not unplugged at this boot. Next "
                    "boot: %s.",
                    emuCount,
                    type.name,
                    pvCount,
                    next.c_str()));
        } else if (!pvCount && emuCount && xenbusInstalled && !type.disks) {
            findings.Add(
                Level::Info,
                "emulated-nic-only",
                "Network runs on an emulated NIC; no PV network device is present.");
        }
    }
}

// Legacy stacks, start types differing from the INFs, mixed vendors, the agent, and leftover devices.
static void CheckServices(const DriverInventory &inv, Findings &findings) {
    std::set<std::string> companies;
    for (const auto &s : inv.services) {
        if (s.legacy) {
            findings.Add(
                Level::Warn,
                "legacy-service",
                Format("Service %s belongs to an older or foreign PV driver stack.", Narrow(s.name).c_str()));
        }
        if (s.known && s.known->expectedStart != MAXDWORD && s.config.Ok() && s.startType != s.known->expectedStart) {
            findings.Add(
                Level::Warn,
                "start-type",
                Format(
                    "Service %s starts as %s; the INF installs it as %s.",
                    Narrow(s.name).c_str(),
                    StartName(s.startType),
                    StartName(s.known->expectedStart)));
        }
        if (s.known && (s.type & SERVICE_DRIVER) && !s.company.empty())
            companies.insert(s.company);
    }
    if (companies.size() > 1) {
        std::string list;
        for (const auto &c : companies) {
            if (!list.empty())
                list += "; ";
            list += c;
        }
        findings.Add(Level::Warn, "mixed-vendors", "Xen drivers come from several vendors: " + list + ".");
    }

    const ServiceInfo *agent = inv.FindService(L"xenagent");
    if (agent && agent->state != SERVICE_RUNNING && agent->startType != SERVICE_DISABLED)
        findings.Add(Level::Warn, "agent-stopped", "The xenagent service is not running.");

    for (const auto &p : inv.phantoms) {
        if (IsXenCategory(p.first.c_str())) {
            findings.Add(
                Level::Info,
                "phantom-devices",
                Format("%u non-present %s device(s) remain from earlier configurations.", p.second, p.first.c_str()));
        }
    }
}

//
// Doctor
//

int DriversDoctor(Writer &w, const XenInfo &xen) {
    // Gather and report the inventory, the pending reboot requests, the unplug state xen.sys will act on at the
    // next boot, and the active device; then judge them together.
    Findings findings;
    w.Object("drivers_doctor");

    DriverInventory inv;
    GatherInventory(inv);
    EmitServices(w, inv);
    EmitDevices(w, inv);

    EmitRebootRequests(w, GatherRebootRequests(inv.services), findings);

    BootOptions bootOptions = ReadBootOptions();
    bool bootEmulated = BootEmulated(bootOptions);
    CheckBootOptions(bootOptions, findings);

    std::vector<UnplugState> unplug;
    for (const auto &type : UnplugTypes)
        unplug.push_back(GatherUnplug(type));
    EmitUnplug(w, unplug, bootEmulated);

    bool activeFound = EmitActiveDevice(w);
    EmitClassUpperFilters(w);

    CheckInstallation(xen, inv, activeFound, findings);
    CheckUnplug(inv, unplug, bootEmulated, findings);
    CheckServices(inv, findings);
    if (findings.items.empty())
        findings.Add(Level::Ok, "drivers-ok", "No driver problems found.");

    EmitFindings(w, findings);
    w.Close();
    return findings.ExitCode();
}

int CmdDrivers(Writer &w, const Options &) {
    XenInfo xen;
    GatherXen(xen);
    return DriversDoctor(w, xen);
}
