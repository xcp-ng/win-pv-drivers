// VM identity: the VM UUID and related values as the guest can see them, from the SMBIOS tables and from this
// domain's XenStore directory.
//
// The VM UUID reaches the guest three ways:
//  - SMBIOS System Information (type 1) UUID field;
//  - SMBIOS System Information (type 1) serial number string;
//  - XenStore "vm" key of this domain, whose value is the path /vm/<uuid>.
// The section reports each source as read and says whether they agree. It does not decide which one is right.

#include "common.hpp"
#include "xenstore.hpp"

#include <cctype>
#include <cstddef>
#include <cstring>

//
// SMBIOS
//

// GetSystemFirmwareTable provider 'RSMB' returns RawSMBIOSData (Microsoft "GetSystemFirmwareTable function"):
// a fixed header followed by the SMBIOS structure table. The table ID is ignored for this provider.
constexpr DWORD FIRMWARE_RSMB = 'RSMB';

// DMTF DSP0134 (SMBIOS 3.x): 6.1.2 "Structure header format", 7.1 "BIOS Information (Type 0)",
// 7.2 "System Information (Type 1)", 7.12 "OEM Strings (Type 11)".
#pragma pack(push, 1)
struct RawSmbiosData {
    uint8_t Used20CallingMethod;
    uint8_t MajorVersion;
    uint8_t MinorVersion;
    uint8_t DmiRevision;
    uint32_t Length; // bytes of structure table that follow
    // SMBIOSTableData[Length] follows.
};
struct SmbiosHeader {
    uint8_t Type;
    uint8_t Length; // formatted area only; the string set follows it
    uint16_t Handle;
};
struct SmbiosBios { // type 0, fields up to BIOS Release Date
    SmbiosHeader Header;
    uint8_t Vendor;
    uint8_t Version;
    uint16_t StartingAddressSegment;
    uint8_t ReleaseDate;
};
struct SmbiosSystemV20 { // type 1, SMBIOS 2.0 fields
    SmbiosHeader Header;
    uint8_t Manufacturer;
    uint8_t ProductName;
    uint8_t Version;
    uint8_t SerialNumber;
};
struct SmbiosSystemV21 { // type 1, fields added by SMBIOS 2.1
    SmbiosSystemV20 V20;
    uint8_t Uuid[16];
    uint8_t WakeUpType;
};
struct SmbiosSystemV24 { // type 1, fields added by SMBIOS 2.4
    SmbiosSystemV21 V21;
    uint8_t SkuNumber;
    uint8_t Family;
};
struct SmbiosOemStrings { // type 11
    SmbiosHeader Header;
    uint8_t Count;
};
#pragma pack(pop)
static_assert(sizeof(RawSmbiosData) == 8, "RawSMBIOSData: table data starts at offset 8");
static_assert(sizeof(SmbiosHeader) == 4, "SMBIOS: structure header is 4 bytes");
static_assert(offsetof(SmbiosBios, ReleaseDate) == 0x08, "SMBIOS type 0: BIOS Release Date at 08h");
static_assert(offsetof(SmbiosSystemV20, SerialNumber) == 0x07, "SMBIOS type 1: Serial Number at 07h");
static_assert(offsetof(SmbiosSystemV21, Uuid) == 0x08, "SMBIOS type 1: UUID at 08h");
static_assert(sizeof(SmbiosSystemV21) == 0x19, "SMBIOS type 1: 2.1 length is 19h");
static_assert(sizeof(SmbiosSystemV24) == 0x1B, "SMBIOS type 1: 2.4 length is 1Bh");

constexpr uint8_t SMBIOS_TYPE_BIOS = 0;
constexpr uint8_t SMBIOS_TYPE_SYSTEM = 1;
constexpr uint8_t SMBIOS_TYPE_OEM_STRINGS = 11;
constexpr uint8_t SMBIOS_TYPE_END_OF_TABLE = 127;

constexpr size_t UUID_BYTES = 16;

struct SmbiosInfo {
    ProbeResult probe;
    uint8_t major = 0, minor = 0;

    bool hasBios = false;
    std::string biosVendor, biosVersion, biosDate;

    bool hasSystem = false;
    std::string manufacturer, product, version, serial, sku, family;
    bool hasUuid = false;
    uint8_t uuid[UUID_BYTES] = {};

    std::vector<std::string> oemStrings;
};

// One structure of the table: where its formatted area is and the strings of its string set.
struct SmbiosStructure {
    const uint8_t *formatted;
    uint8_t length;
    std::vector<std::string> strings;

    // Copies the formatted area into *out when the structure is long enough to hold T.
    template <typename T>
    bool Read(T *out) const {
        if (length < sizeof(T))
            return false;
        memcpy(out, formatted, sizeof(T));
        return true;
    }
    // SMBIOS string numbers are 1-based; 0 means "no string".
    std::string String(uint8_t number) const {
        if (number == 0 || number > strings.size())
            return {};
        return strings[number - 1];
    }
};

// Firmware strings are untrusted text: non-printable bytes are shown as '?'.
static std::string PrintableString(const uint8_t *begin, const uint8_t *end) {
    std::string s;
    for (const uint8_t *p = begin; p < end; p++) {
        if (*p >= ' ' && *p <= '~')
            s += (char)*p;
        else
            s += '?';
    }
    return s;
}

// Walks the structure table. The table is firmware data: every structure's formatted area and string set must
// lie inside the table length the API returned, and the walk stops at the first structure that does not, or at
// the end-of-table structure.
template <typename Visit>
static void WalkSmbios(const uint8_t *table, size_t length, Visit visit) {
    size_t off = 0;
    while (off + sizeof(SmbiosHeader) <= length) {
        SmbiosHeader header;
        memcpy(&header, &table[off], sizeof(header));
        if (header.Length < sizeof(header) || off + header.Length > length)
            return;

        // The string set ends with two NUL bytes; with no strings it is just those two bytes.
        size_t stringsStart = off + header.Length;
        size_t terminator = stringsStart;
        while (terminator + 1 < length && !(table[terminator] == 0 && table[terminator + 1] == 0))
            terminator++;
        if (terminator + 1 >= length)
            return;

        SmbiosStructure s{&table[off], header.Length, {}};
        size_t start = stringsStart;
        for (size_t i = stringsStart; i < terminator; i++) {
            if (table[i] == 0) {
                s.strings.push_back(PrintableString(&table[start], &table[i]));
                start = i + 1;
            }
        }
        if (start < terminator)
            s.strings.push_back(PrintableString(&table[start], &table[terminator]));

        if (header.Type == SMBIOS_TYPE_END_OF_TABLE)
            return;
        visit(header.Type, s);
        off = terminator + 2;
    }
}

static SmbiosInfo ReadSmbios() {
    SmbiosInfo info;
    UINT size = GetSystemFirmwareTable(FIRMWARE_RSMB, 0, nullptr, 0);
    if (!size) {
        info.probe = ProbeResult::Win32Error(GetLastError());
        return info;
    }
    std::vector<uint8_t> buf(size);
    if (GetSystemFirmwareTable(FIRMWARE_RSMB, 0, buf.data(), size) != size) {
        info.probe = ProbeResult::Win32Error(GetLastError());
        return info;
    }
    RawSmbiosData raw;
    if (size < sizeof(raw)) {
        info.probe = ProbeResult::Unavailable("short RawSMBIOSData");
        return info;
    }
    memcpy(&raw, buf.data(), sizeof(raw));
    info.major = raw.MajorVersion;
    info.minor = raw.MinorVersion;
    size_t tableLength = raw.Length;
    if (tableLength > size - sizeof(raw))
        tableLength = size - sizeof(raw);

    // Only the first structure of each type is reported; a VM has one of each.
    WalkSmbios(&buf[sizeof(raw)], tableLength, [&](uint8_t type, const SmbiosStructure &s) {
        if (type == SMBIOS_TYPE_BIOS && !info.hasBios) {
            SmbiosBios bios;
            if (s.Read(&bios)) {
                info.hasBios = true;
                info.biosVendor = s.String(bios.Vendor);
                info.biosVersion = s.String(bios.Version);
                info.biosDate = s.String(bios.ReleaseDate);
            }
        } else if (type == SMBIOS_TYPE_SYSTEM && !info.hasSystem) {
            SmbiosSystemV20 v20;
            if (!s.Read(&v20))
                return;
            info.hasSystem = true;
            info.manufacturer = s.String(v20.Manufacturer);
            info.product = s.String(v20.ProductName);
            info.version = s.String(v20.Version);
            info.serial = s.String(v20.SerialNumber);

            SmbiosSystemV21 v21;
            if (s.Read(&v21)) {
                info.hasUuid = true;
                memcpy(info.uuid, v21.Uuid, sizeof(info.uuid));
            }
            SmbiosSystemV24 v24;
            if (s.Read(&v24)) {
                info.sku = s.String(v24.SkuNumber);
                info.family = s.String(v24.Family);
            }
        } else if (type == SMBIOS_TYPE_OEM_STRINGS) {
            for (const auto &str : s.strings)
                info.oemStrings.push_back(str);
        }
    });
    info.probe = ProbeResult::Success();
    return info;
}

//
// UUID text
//

// Formats 16 bytes as 8-4-4-4-12 lowercase hex. With swapFirstFields, the first three fields are stored
// little-endian, as SMBIOS 2.6 and later specify for the type 1 UUID (DSP0134 7.2.1 "System UUID").
static std::string UuidText(const uint8_t b[UUID_BYTES], bool swapFirstFields) {
    static const int Order[2][UUID_BYTES] = {
        {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
        {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15},
    };
    const int *order = Order[swapFirstFields ? 1 : 0];
    std::string s;
    for (size_t i = 0; i < UUID_BYTES; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            s += '-';
        s += Format("%02x", b[order[i]]);
    }
    return s;
}

// DSP0134 7.2.1: all bytes 0xFF means the UUID is not present; all 0x00 means it is present but not set.
static const char *UuidSpecialValue(const uint8_t b[UUID_BYTES]) {
    bool allZero = true;
    bool allOnes = true;
    for (size_t i = 0; i < UUID_BYTES; i++) {
        allZero = allZero && b[i] == 0x00;
        allOnes = allOnes && b[i] == 0xFF;
    }
    if (allOnes)
        return "not present (all FFh)";
    if (allZero)
        return "not set (all 00h)";
    return nullptr;
}

// Returns the lowercase 8-4-4-4-12 form of text, or an empty string when text is not exactly a UUID.
static std::string CanonicalUuid(const std::string &text) {
    constexpr size_t UUID_TEXT_LENGTH = 36;
    if (text.size() != UUID_TEXT_LENGTH)
        return {};
    std::string out;
    for (size_t i = 0; i < text.size(); i++) {
        char c = text[i];
        bool dashPosition = i == 8 || i == 13 || i == 18 || i == 23;
        if (dashPosition) {
            if (c != '-')
                return {};
        } else if (!isxdigit((unsigned char)c)) {
            return {};
        }
        out += (char)tolower((unsigned char)c);
    }
    return out;
}

//
// XenStore
//

struct XenStoreVm {
    ProbeResult open;
    ProbeResult vmProbe;
    std::string vmPath; // value of "vm", normally /vm/<uuid>
    std::string uuid;   // canonical UUID from the last path element, empty when it is not one
    struct Key {
        const char *path;
        ProbeResult probe;
        std::string value;
    };
    std::vector<Key> keys;
};

// Keys of this domain's directory reported as read. memory/* values are in KiB.
static const char *const VmKeys[] = {"name", "domid", "memory/target", "memory/static-max"};

static XenStoreVm ReadXenStoreVm() {
    XenStoreVm x;
    XenStoreReader store;
    x.open = store.Opened();
    if (!x.open.Ok())
        return x;

    x.vmProbe = store.Read("vm", &x.vmPath);
    if (x.vmProbe.Ok()) {
        size_t slash = x.vmPath.rfind('/');
        std::string last = x.vmPath;
        if (slash != std::string::npos)
            last = x.vmPath.substr(slash + 1);
        x.uuid = CanonicalUuid(last);
    }
    for (const char *path : VmKeys) {
        XenStoreVm::Key key{path, {}, {}};
        key.probe = store.Read(path, &key.value);
        x.keys.push_back(key);
    }
    return x;
}

//
// Report
//

// Says how the SMBIOS type 1 UUID relates to the XenStore UUID: equal as SMBIOS 2.6+ specifies the byte order,
// equal only when read in the older big-endian order, or different.
static std::string UuidFieldAgreement(const SmbiosInfo &s, const std::string &xenstoreUuid) {
    if (!s.hasUuid || xenstoreUuid.empty())
        return "n/a";
    if (UuidText(s.uuid, true) == xenstoreUuid)
        return "matches XenStore";
    if (UuidText(s.uuid, false) == xenstoreUuid)
        return "matches XenStore only in big-endian byte order (pre-2.6 layout)";
    return "differs from XenStore";
}

static std::string SerialAgreement(const SmbiosInfo &s, const std::string &xenstoreUuid) {
    std::string serial = CanonicalUuid(s.serial);
    if (serial.empty())
        return "serial number is not a UUID";
    if (xenstoreUuid.empty())
        return "n/a";
    if (serial == xenstoreUuid)
        return "matches XenStore";
    return "differs from XenStore";
}

static void EmitSmbios(Writer &w, const SmbiosInfo &s, const std::string &xenstoreUuid) {
    w.Object("smbios");
    EmitProbe(w, "probe", s.probe);
    if (s.probe.Ok()) {
        w.Str("version", Format("%u.%u", s.major, s.minor));
        if (s.hasBios) {
            w.Str("bios_vendor", s.biosVendor);
            w.Str("bios_version", s.biosVersion);
            w.Str("bios_date", s.biosDate);
        }
        if (s.hasSystem) {
            w.Str("manufacturer", s.manufacturer);
            w.Str("product", s.product);
            w.Str("system_version", s.version);
            w.Str("serial_number", s.serial);
            w.Str("serial_vs_xenstore", SerialAgreement(s, xenstoreUuid));
            if (s.hasUuid) {
                const char *special = UuidSpecialValue(s.uuid);
                if (special)
                    w.Str("uuid", special);
                else
                    w.Str("uuid", UuidText(s.uuid, true));
                w.Str("uuid_vs_xenstore", UuidFieldAgreement(s, xenstoreUuid));
            } else {
                w.Str("uuid", "absent (type 1 shorter than SMBIOS 2.1)");
            }
            w.Str("sku", s.sku);
            w.Str("family", s.family);
        } else {
            w.Str("system_information", "absent");
        }
        if (!s.oemStrings.empty()) {
            w.Array("oem_strings");
            for (const auto &str : s.oemStrings)
                w.Str(nullptr, str);
            w.Close();
        }
    }
    w.Close();
}

static void EmitXenStoreVm(Writer &w, const XenStoreVm &x, const XenInfo &xen) {
    w.Object("xenstore");
    EmitProbe(w, "probe", x.open);
    if (x.open.Ok()) {
        if (x.vmProbe.Ok()) {
            w.Str("vm", x.vmPath);
            if (x.uuid.empty())
                w.Str("uuid", "vm path does not end in a UUID");
            else
                w.Str("uuid", x.uuid);
        } else {
            EmitProbe(w, "vm", x.vmProbe);
        }
        for (const auto &key : x.keys) {
            if (key.probe.Ok())
                w.Str(key.path, key.value);
            else
                EmitProbe(w, key.path, key.probe);
        }
    }

    // The domain ID also comes from Xen's HVM CPUID leaf when Xen sets XEN_HVM_DOMID_PRESENT.
    if (xen.hasHvm && (xen.hvm.eax & XEN_HVM_DOMID_PRESENT))
        w.U64("cpuid_domid", xen.hvm.ecx);
    else
        w.Str("cpuid_domid", "not reported");
    w.Close();
}

void EmitVm(Writer &w, const XenInfo &xen) {
    SmbiosInfo smbios = ReadSmbios();
    XenStoreVm store = ReadXenStoreVm();

    w.Object("vm");
    EmitSmbios(w, smbios, store.uuid);
    EmitXenStoreVm(w, store, xen);
    w.Close();
}
