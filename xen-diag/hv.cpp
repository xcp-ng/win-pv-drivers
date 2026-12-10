// Hypervisor probes over CPUID: Xen leaves, Viridian (Hyper-V compatible) leaves, and the Viridian doctor.
//
// Xen leaf layouts are from Xen's public headers (xen/include/public/arch-x86/cpuid.h). Viridian bit names,
// layouts and meanings are from the Hyper-V Top Level Functional Specification (TLFS), "Feature and Interface
// Discovery". The doctor judges the Viridian leaves by the TLFS and reports the toolstack's platform keys as
// XenStore shows them; a key whose effect shows in CPUID is judged in effect or not by that CPUID value.

#include "common.hpp"
#include "xenstore.hpp"

#include <algorithm>
#include <cstring>

constexpr uint32_t MAX_DUMPED_LEAVES = 0x40;

//
// Xen
//

// Xen's leaves start at the first otherwise unused 0x100-aligned leaf from 0x40000000, so they move up when
// another interface such as Viridian sits at 0x40000000 (public cpuid.h). Scan every slot.
constexpr uint32_t XEN_SCAN_STEP = 0x100;
constexpr uint32_t XEN_SCAN_LAST = 0x4000FF00;

void GatherXen(XenInfo &xen) {
    xen.hvPresent = HypervisorPresent();
    if (!xen.hvPresent)
        return;

    xen.firstSignature = CpuidSignature(Cpuid(HV_CPUID_BASE));

    // A slot is Xen's when it carries the signature and a max leaf within the slot that covers at least the
    // hypercall leaf.
    for (uint32_t base = HV_CPUID_BASE; base <= XEN_SCAN_LAST; base += XEN_SCAN_STEP) {
        CpuidRegs r = Cpuid(base);
        if (CpuidSignature(r) == "XenVMMXenVMM" && r.eax >= base + XEN_LEAF_HYPERCALL && r.eax < base + XEN_SCAN_STEP) {
            xen.found = true;
            xen.base = base;
            xen.maxLeaf = r.eax;
            break;
        }
    }
    if (!xen.found)
        return;

    uint32_t b = xen.base;
    for (uint32_t leaf = b; leaf <= xen.maxLeaf && leaf < b + MAX_DUMPED_LEAVES; leaf++) {
        uint32_t subleaves = 1;
        if (leaf == b + XEN_LEAF_TIME)
            subleaves = XEN_TIME_SUBLEAVES;
        for (uint32_t sub = 0; sub < subleaves; sub++)
            xen.leaves.push_back({leaf, sub, Cpuid(leaf, sub)});
    }

    CpuidRegs v = Cpuid(b + XEN_LEAF_VERSION);
    xen.major = HIWORD(v.eax);
    xen.minor = LOWORD(v.eax);

    CpuidRegs l2 = Cpuid(b + XEN_LEAF_HYPERCALL);
    xen.hasLeaf2 = true;
    xen.hypercallPages = l2.eax;
    xen.msrBase = l2.ebx;

    if (xen.maxLeaf >= b + XEN_LEAF_TIME) {
        xen.hasTime = true;
        xen.time0 = Cpuid(b + XEN_LEAF_TIME, 0);
        xen.time1 = Cpuid(b + XEN_LEAF_TIME, 1);
        xen.time2 = Cpuid(b + XEN_LEAF_TIME, 2);
    }
    if (xen.maxLeaf >= b + XEN_LEAF_HVM) {
        xen.hasHvm = true;
        xen.hvm = Cpuid(b + XEN_LEAF_HVM, 0);
    }
}

void EmitLeaves(Writer &w, const char *key, const std::vector<CpuidLeaf> &leaves) {
    w.Array(key);
    for (const auto &l : leaves) {
        w.Inline(nullptr);
        w.Hex("leaf", l.leaf);
        w.U64("subleaf", l.subleaf);
        w.Hex("eax", l.r.eax);
        w.Hex("ebx", l.r.ebx);
        w.Hex("ecx", l.r.ecx);
        w.Hex("edx", l.r.edx);
        w.Close();
    }
    w.Close();
}

// Time leaf subleaf 0 EBX (public cpuid.h).
static const char *TscModeName(uint32_t mode) {
    switch (mode) {
    case 0:
        return "default";
    case 1:
        return "always_emulate";
    case 2:
        return "native";
    case 3:
        return "native_paravirt";
    default:
        return "unknown";
    }
}

static const char *const XenHvmFlagNames[32] = {
    "APIC_ACCESS_VIRT",
    "X2APIC_VIRT",
    "IOMMU_MAPPINGS",
    "VCPU_ID_PRESENT",
    "DOMID_PRESENT",
    "UPCALL_VECTOR",
};

static void EmitXenTime(Writer &w, const XenInfo &xen) {
    w.Object("time");
    w.Hex("flags", xen.time0.eax);
    w.Bool("vtsc", xen.Vtsc());
    w.Bool("host_tsc_safe", xen.HostTscSafe());
    w.Bool("rdtscp", xen.time0.eax & XEN_TIME_RDTSCP_AVAILABLE);
    w.U64("tsc_mode", xen.time0.ebx);
    w.Str("tsc_mode_name", TscModeName(xen.time0.ebx));
    w.U64("guest_tsc_khz", xen.time0.ecx);
    w.U64("incarnation", xen.time0.edx);
    // Subleaf 1: EBX:EAX = vtsc offset, ECX = multiplier fraction, EDX = shift as a signed 8-bit value.
    w.U64("vtsc_offset", ((uint64_t)xen.time1.ebx << 32) | xen.time1.eax);
    w.Hex("vtsc_mul_frac", xen.time1.ecx);
    w.I64("vtsc_shift", (int8_t)xen.time1.edx);
    w.U64("host_cpu_khz", xen.time2.eax);
    w.Close();
}

static void EmitXenHvm(Writer &w, const XenInfo &xen) {
    w.Object("hvm");
    w.Hex("flags", xen.hvm.eax);
    w.Str("flags_decoded", BitNames(xen.hvm.eax, XenHvmFlagNames));
    if (xen.hvm.eax & XEN_HVM_VCPU_ID_PRESENT)
        w.U64("vcpu_id", xen.hvm.ebx);
    else
        w.Null("vcpu_id");
    if (xen.hvm.eax & XEN_HVM_DOMID_PRESENT)
        w.U64("domain_id", xen.hvm.ecx);
    else
        w.Null("domain_id");
    w.Close();
}

void EmitXen(Writer &w, const XenInfo &xen) {
    w.Object("xen");
    w.Bool("hypervisor_present", xen.hvPresent);
    if (xen.hvPresent)
        w.Str("signature_at_0x40000000", xen.firstSignature);
    w.Bool("found", xen.found);
    if (xen.found) {
        w.Hex("base", xen.base);
        w.Hex("max_leaf", xen.maxLeaf);
        w.Str("version", Format("%u.%u", xen.major, xen.minor));
        if (xen.hasLeaf2) {
            w.U64("hypercall_pages", xen.hypercallPages);
            w.Hex("hypercall_msr", xen.msrBase);
        }
        if (xen.hasTime)
            EmitXenTime(w, xen);
        if (xen.hasHvm)
            EmitXenHvm(w, xen);
        EmitLeaves(w, "leaves", xen.leaves);
    }
    w.Close();
}

//
// Viridian
//

// Viridian leaves, as offsets from HV_CPUID_BASE (TLFS).
constexpr uint32_t HV_LEAF_INTERFACE = 1;
constexpr uint32_t HV_LEAF_VERSION = 2;
constexpr uint32_t HV_LEAF_FEATURES = 3;
constexpr uint32_t HV_LEAF_RECOMMENDATIONS = 4;
constexpr uint32_t HV_LEAF_LIMITS = 5;

// Leaf 1 EAX "Hv#1": the guest can use the TLFS interface.
constexpr uint32_t HV_INTERFACE_HV1 = 0x31237648;

void GatherViridian(ViridianInfo &v) {
    v.hvPresent = HypervisorPresent();
    if (!v.hvPresent)
        return;
    CpuidRegs r = Cpuid(HV_CPUID_BASE);
    v.signature = CpuidSignature(r);
    v.present = v.signature == "Microsoft Hv";
    if (!v.present)
        return;
    v.maxLeaf = r.eax;
    for (uint32_t leaf = HV_CPUID_BASE; leaf <= v.maxLeaf && leaf < HV_CPUID_BASE + MAX_DUMPED_LEAVES; leaf++)
        v.leaves.push_back({leaf, 0, Cpuid(leaf)});
}

CpuidRegs ViridianInfo::Leaf(uint32_t leaf) const {
    for (const auto &l : leaves) {
        if (l.leaf == leaf)
            return l.r;
    }
    return {};
}

// Leaf 1 EAX holds the interface signature as four ASCII characters.
static std::string InterfaceSignature(uint32_t eax) {
    char text[5];
    memcpy(&text[0], &eax, sizeof(eax));
    text[4] = '\0';
    return text;
}

void EmitViridianRaw(Writer &w, const ViridianInfo &v) {
    w.Object("viridian");
    w.Bool("hypervisor_present", v.hvPresent);
    w.Bool("present", v.present);
    if (v.hvPresent)
        w.Str("signature", v.signature);
    if (v.present) {
        w.Hex("max_leaf", v.maxLeaf);
        w.Str("interface", InterfaceSignature(v.Leaf(HV_CPUID_BASE + HV_LEAF_INTERFACE).eax));
        EmitLeaves(w, "leaves", v.leaves);
    }
    w.Close();
}

// TLFS names. Leaf 0x40000003 EAX/EBX: partition privilege mask; EDX: feature flags.
static const char *const L3EaxNames[32] = {
    "AccessVpRunTimeReg",
    "AccessPartitionReferenceCounter",
    "AccessSynicRegs",
    "AccessSyntheticTimerRegs",
    "AccessIntrCtrlRegs",
    "AccessHypercallMsrs",
    "AccessVpIndex",
    "AccessResetReg",
    "AccessStatsReg",
    "AccessPartitionReferenceTsc",
    "AccessGuestIdleReg",
    "AccessFrequencyRegs",
    "AccessDebugRegs",
    "AccessReenlightenmentControls",
    nullptr,
    "AccessTscInvariantControls",
};
static const char *const L3EbxNames[32] = {
    "CreatePartitions",
    "AccessPartitionId",
    "AccessMemoryPool",
    nullptr,
    "PostMessages",
    "SignalEvents",
    "CreatePort",
    "ConnectPort",
    "AccessStats",
    nullptr,
    nullptr,
    "Debugging",
    "CpuManagement",
    nullptr,
    nullptr,
    nullptr,
    "AccessVSM",
    "AccessVpRegisters",
    nullptr,
    nullptr,
    "EnableExtendedHypercalls",
    "StartVirtualProcessor",
};
static const char *const L3EdxNames[32] = {
    "MwaitAvailable",
    "GuestDebuggingAvailable",
    "PerformanceMonitorsAvailable",
    "CpuDynamicPartitioningAvailable",
    "XmmRegistersForFastHypercallAvailable",
    "GuestIdleAvailable",
    "HypervisorSleepStateSupportAvailable",
    "NumaDistanceQueryAvailable",
    "FrequencyRegsAvailable",
    "SyntheticMachineCheckAvailable",
    "GuestCrashRegsAvailable",
    "DebugRegsAvailable",
    "Npiep1Available",
    "DisableHypervisorAvailable",
    "ExtendedGvaRangesForFlushVirtualAddressListAvailable",
    "FastHypercallOutputAvailable",
    "SvmFeaturesAvailable",
    "SintPollingModeAvailable",
    "HypercallMsrLockAvailable",
    "DirectSyntheticTimers",
    "RegisterPatAvailable",
    "RegisterBndcfgsAvailable",
    "WatchdogTimerAvailable",
    "SyntheticTimeUnhaltedTimerAvailable",
    "DeviceDomainsAvailable",
    "S1DeviceDomainsAvailable",
    "LbrAvailable",
    "IptAvailable",
    "CrossVtlFlushAvailable",
    "IdleSpecCtrlAvailable",
    "TranslateGvaFlagsAvailable",
};
// Leaf 0x40000004 EAX: implementation recommendations.
static const char *const L4EaxNames[32] = {
    "UseHypercallForAddressSpaceSwitch",
    "UseHypercallForLocalFlush",
    "UseHypercallForRemoteFlush",
    "UseApicMsrs",
    "UseHvRegisterForReset",
    "UseRelaxedTiming",
    "UseDmaRemapping",
    "UseInterruptRemapping",
    "UseX2ApicMsrs",
    "DeprecateAutoEoi",
    "UseSyntheticClusterIpi",
    "UseExProcessorMasks",
    "Nested",
    "UseIntForMbecSystemCalls",
    "UseVmcsEnlightenments",
    "UseSyncedTimeline",
    nullptr,
    "UseDirectLocalFlushEntire",
    "NoNonArchitecturalCoreSharing",
};
// Leaf 0x40000006 EAX: hardware features in use.
static const char *const L6EaxNames[32] = {
    "ApicOverlayAssist",
    "MsrBitmaps",
    "ArchitecturalPerformanceCounters",
    "SecondLevelAddressTranslation",
    "DmaRemapping",
    "InterruptRemapping",
    "MemoryPatrolScrubber",
    "DmaProtection",
    "HpetRequested",
    "SyntheticTimersVolatile",
};

// The TLFS bits the doctor judges, named as in the tables above.
constexpr uint32_t L3A_PARTITION_REFERENCE_COUNTER = 1u << 1;
constexpr uint32_t L3A_PARTITION_REFERENCE_TSC = 1u << 9;
constexpr uint32_t L4A_REMOTE_FLUSH = 1u << 2;
constexpr uint32_t L4A_SYNTHETIC_CLUSTER_IPI = 1u << 10;
constexpr uint32_t L4A_EX_PROCESSOR_MASKS = 1u << 11;

// The plain processor masks of the TLFS flush and IPI hypercalls are 64 bits wide; naming a processor beyond
// them needs the "Ex" hypercalls with a sparse processor set.
constexpr uint32_t HV_PROCESSOR_MASK_BITS = 64;

// Leaf 0x40000005 EAX, the maximum number of virtual processors per partition. The TLFS ("Hypervisor Implementation
// Limits") says a zero means the hypervisor does not expose the value. Microsoft's "Requirements for Implementing
// the Microsoft Hypervisor Interface" says how Windows reads it: with 0 it keeps its default limit of 64 virtual
// processors; with 0xFFFFFFFF ("no specific limit") Windows Server 2012 / Windows 8 and later may use more than 64,
// up to the maximum of the Windows version.
constexpr uint32_t L5A_NO_VP_LIMIT = 0xFFFFFFFF;
constexpr uint32_t WINDOWS_DEFAULT_VP_LIMIT = 64;

enum class Reg { Eax, Ebx, Ecx, Edx };

struct RegSpec {
    uint32_t leaf;
    const char *regName;
    Reg reg;
    const char *const *names; // NULL for registers without named bits
};
static const RegSpec FeatureRegs[] = {
    {0x40000003, "eax", Reg::Eax, L3EaxNames},
    {0x40000003, "ebx", Reg::Ebx, L3EbxNames},
    {0x40000003, "ecx", Reg::Ecx, nullptr},
    {0x40000003, "edx", Reg::Edx, L3EdxNames},
    {0x40000004, "eax", Reg::Eax, L4EaxNames},
    {0x40000004, "ecx", Reg::Ecx, nullptr},
    {0x40000004, "edx", Reg::Edx, nullptr},
    {0x40000006, "eax", Reg::Eax, L6EaxNames},
    {0x40000006, "ebx", Reg::Ebx, nullptr},
    {0x40000006, "ecx", Reg::Ecx, nullptr},
    {0x40000006, "edx", Reg::Edx, nullptr},
};

static uint32_t RegValue(const CpuidRegs &r, Reg reg) {
    switch (reg) {
    case Reg::Eax:
        return r.eax;
    case Reg::Ebx:
        return r.ebx;
    case Reg::Ecx:
        return r.ecx;
    case Reg::Edx:
        return r.edx;
    }
    return 0;
}

// The Viridian leaves the doctor judges.
struct ViridianLeaves {
    CpuidRegs l1{}, l2{}, l3{}, l4{}, l5{};
    bool l4Valid = false; // leaf 4 is not all zero, so the hypervisor makes recommendations
    bool l5Valid = false; // the maximum leaf includes leaf 5
};

static ViridianLeaves ReadViridianLeaves(const ViridianInfo &v) {
    ViridianLeaves l;
    l.l1 = v.Leaf(HV_CPUID_BASE + HV_LEAF_INTERFACE);
    l.l2 = v.Leaf(HV_CPUID_BASE + HV_LEAF_VERSION);
    l.l3 = v.Leaf(HV_CPUID_BASE + HV_LEAF_FEATURES);
    l.l4 = v.Leaf(HV_CPUID_BASE + HV_LEAF_RECOMMENDATIONS);
    l.l5 = v.Leaf(HV_CPUID_BASE + HV_LEAF_LIMITS);
    l.l4Valid = l.l4.eax || l.l4.ebx || l.l4.ecx || l.l4.edx;
    l.l5Valid = v.maxLeaf >= HV_CPUID_BASE + HV_LEAF_LIMITS;
    return l;
}

static void EmitViridianVersion(Writer &w, const ViridianInfo &v, const ViridianLeaves &l) {
    w.Hex("max_leaf", v.maxLeaf);
    w.Hex("interface", l.l1.eax);
    w.Bool("interface_hv1", l.l1.eax == HV_INTERFACE_HV1);

    // Leaf 2: EAX build, EBX major.minor, ECX service pack, EDX service branch (31:24) and number (23:0).
    w.Object("version");
    w.U64("build", l.l2.eax);
    w.Str("version", Format("%u.%u", HIWORD(l.l2.ebx), LOWORD(l.l2.ebx)));
    w.U64("service_pack", l.l2.ecx);
    w.U64("service_branch", l.l2.edx >> 24);
    w.U64("service_number", l.l2.edx & 0x00FFFFFF);
    w.Close();

    w.Bool("recommendations", l.l4Valid);
    if (l.l4Valid)
        w.U64("spinlock_retries", l.l4.ebx);
    // Leaf 5 EAX: the maximum number of virtual processors supported.
    w.Hex("max_virtual_processors", l.l5.eax);
}

static void EmitFeatures(Writer &w, const ViridianInfo &v) {
    w.Array("features");
    for (const auto &spec : FeatureRegs) {
        if (spec.leaf > v.maxLeaf)
            continue;
        uint32_t value = RegValue(v.Leaf(spec.leaf), spec.reg);
        w.Inline(nullptr);
        w.Hex("leaf", spec.leaf);
        w.Str("reg", spec.regName);
        w.Hex("value", value);
        w.Str("set", BitNames(value, spec.names));
        w.Close();
    }
    w.Close();
}

//
// Platform keys
//

// The toolstack's platform settings for this VM, under this domain's XenStore home.
constexpr char PLATFORM_DIR[] = "platform";
constexpr char VIRIDIAN_KEY_PREFIX[] = "viridian";
// One child per possible vCPU of this domain.
constexpr char CPU_DIR[] = "cpu";

// The Viridian keys the XCP-ng documentation recommends ("Enabling Viridian extensions", docs PR 545):
//  - Windows needs the six base keys set to true;
//  - for more than 64 vCPUs and for optimal operation it also needs the four hypercall and processor-limit keys.
// Two of the latter are turned on automatically when the maximum vCPU count is above 64:
//  - viridian_no_vp_limit, unless set to false;
//  - viridian_ex_processor_masks, when viridian_hcall_remote_tlb_flush or viridian_hcall_ipi is on. The
//    documentation does not say whether an explicit false overrides this; the doctor treats it as off.
// The keys and these rules describe what the toolstack asks for. A host whose toolstack or Xen lacks the
// patches behind them ignores the keys, so a key with a CPUID sign (CpuidSign) is judged by that sign whenever its
// leaf is valid.
constexpr uint32_t AUTO_ENABLE_ABOVE_VCPUS = 64;

enum class KeyGroup { Base, LargeVm };
enum class AutoRule { None, NoVpLimit, ExProcessorMasks };

// How CPUID shows that a key is in effect.
enum class CpuidSign {
    None,         // no CPUID value the doctor reads shows it
    Leaf4Bit,     // the key's bit in leaf 0x40000004 EAX is set
    Leaf5NoLimit, // leaf 0x40000005 EAX lets Windows use more than 64 processors (see ReadCpuidSign)
};

struct RecommendedKey {
    const char *name;
    KeyGroup group;
    AutoRule autoRule;
    CpuidSign sign;
    int l4Bit; // with CpuidSign::Leaf4Bit: the bit number in leaf 0x40000004 EAX; otherwise unused
};
static const RecommendedKey RecommendedKeys[] = {
    {"viridian", KeyGroup::Base, AutoRule::None, CpuidSign::None, 0},
    {"viridian_time_ref_count", KeyGroup::Base, AutoRule::None, CpuidSign::None, 0},
    {"viridian_reference_tsc", KeyGroup::Base, AutoRule::None, CpuidSign::None, 0},
    {"viridian_apic_assist", KeyGroup::Base, AutoRule::None, CpuidSign::None, 0},
    {"viridian_crash_ctl", KeyGroup::Base, AutoRule::None, CpuidSign::None, 0},
    {"viridian_stimer", KeyGroup::Base, AutoRule::None, CpuidSign::None, 0},
    {"viridian_hcall_remote_tlb_flush", KeyGroup::LargeVm, AutoRule::None, CpuidSign::Leaf4Bit, 2},
    {"viridian_hcall_ipi", KeyGroup::LargeVm, AutoRule::None, CpuidSign::Leaf4Bit, 10},
    {"viridian_ex_processor_masks", KeyGroup::LargeVm, AutoRule::ExProcessorMasks, CpuidSign::Leaf4Bit, 11},
    {"viridian_no_vp_limit", KeyGroup::LargeVm, AutoRule::NoVpLimit, CpuidSign::Leaf5NoLimit, 0},
};

// A key's value as read from XenStore. xapi stores booleans as "true" and "false"; anything else is reported
// as unrecognized rather than guessed.
enum class KeyValue { Unset, True, False, Unrecognized, Unreadable };

struct PlatformKey {
    std::string name;
    std::string text; // raw value when read
    KeyValue value = KeyValue::Unset;
    ProbeResult read;
    const RecommendedKey *recommended = nullptr; // NULL for viridian* keys the documentation does not list
    bool effective = false;                      // in effect: by CPUID when cpuidKnown, else by value and rules
    bool automatic = false;                      // on only by an automatic rule
    bool cpuidKnown = false;                     // effective comes from the key's CPUID sign
};

struct PlatformState {
    ProbeResult listed;
    std::vector<PlatformKey> keys; // the recommended keys first, then other viridian* keys present
    uint32_t maxVcpus = 0;
    const char *maxVcpusSource = "unknown";
    bool onlineKnown = false; // every cpu/<n>/availability key was read
    uint32_t onlineVcpus = 0; // with onlineKnown: the vCPUs the toolstack marks online
};

static KeyValue ParseKeyValue(const std::string &text) {
    if (text == "true")
        return KeyValue::True;
    if (text == "false")
        return KeyValue::False;
    return KeyValue::Unrecognized;
}

static const char *KeyValueText(const PlatformKey &key) {
    switch (key.value) {
    case KeyValue::Unset:
        return "(unset)";
    case KeyValue::Unreadable:
        return "(unreadable)";
    default:
        return key.text.c_str();
    }
}

static const PlatformKey *FindKey(const PlatformState &p, const char *name) {
    for (const auto &key : p.keys) {
        if (key.name == name)
            return &key;
    }
    return nullptr;
}

static bool KeyIsTrue(const PlatformState &p, const char *name) {
    const PlatformKey *key = FindKey(p, name);
    return key && key->value == KeyValue::True;
}

// Reads a key's CPUID sign. Returns false when the key has no sign or its leaf is not valid; otherwise stores
// whether the sign shows the key in effect in *applied.
static bool ReadCpuidSign(const RecommendedKey &key, const ViridianLeaves &leaves, bool *applied) {
    switch (key.sign) {
    case CpuidSign::Leaf4Bit:
        if (!leaves.l4Valid)
            return false;
        *applied = (leaves.l4.eax & (1u << key.l4Bit)) != 0;
        return true;
    case CpuidSign::Leaf5NoLimit:
        // The key lets Windows use more than its default of 64 virtual processors. Xen reports 0 (off) or
        // L5A_NO_VP_LIMIT (on); an explicit limit above 64 has the same effect, and CheckViridianLeaves judges
        // whether it covers the VM.
        if (!leaves.l5Valid)
            return false;
        *applied = leaves.l5.eax == L5A_NO_VP_LIMIT || leaves.l5.eax > WINDOWS_DEFAULT_VP_LIMIT;
        return true;
    case CpuidSign::None:
        break;
    }
    return false;
}

// Names a key's CPUID sign for messages.
static std::string CpuidSignText(const RecommendedKey &key) {
    switch (key.sign) {
    case CpuidSign::Leaf4Bit:
        return Format("%s in leaf 0x40000004 EAX", L4EaxNames[key.l4Bit]);
    case CpuidSign::Leaf5NoLimit:
        return Format("0x%08X (or a limit above %u) in leaf 0x40000005 EAX", L5A_NO_VP_LIMIT, WINDOWS_DEFAULT_VP_LIMIT);
    case CpuidSign::None:
        break;
    }
    return "-";
}

// Decides whether each key is in effect. A key with a CPUID sign is judged by that sign when leaves holds a valid
// leaf for it: CPUID is what the running domain was given. Otherwise the key's value decides, and the documented
// automatic rules apply to the keys left unset.
//
// leaves: the Viridian leaves, or NULL when there is no Viridian interface to read.
static void ResolveEffective(PlatformState &p, const ViridianLeaves *leaves) {
    bool large = p.maxVcpus > AUTO_ENABLE_ABOVE_VCPUS;
    bool hcallFlushOrIpi = KeyIsTrue(p, "viridian_hcall_remote_tlb_flush") || KeyIsTrue(p, "viridian_hcall_ipi");
    for (auto &key : p.keys) {
        bool applied = false;
        if (leaves && key.recommended && ReadCpuidSign(*key.recommended, *leaves, &applied)) {
            key.cpuidKnown = true;
            key.effective = applied;
            continue;
        }

        key.effective = key.value == KeyValue::True;
        if (key.value != KeyValue::Unset || !key.recommended)
            continue;
        switch (key.recommended->autoRule) {
        case AutoRule::NoVpLimit:
            key.automatic = large;
            break;
        case AutoRule::ExProcessorMasks:
            key.automatic = large && hcallFlushOrIpi;
            break;
        case AutoRule::None:
            break;
        }
        key.effective = key.automatic;
    }
}

// The domain's maximum vCPU count: the XenStore cpu directory, else the processor entries of the firmware
// MADT, enabled or not (ACPI lets firmware list processors that are not enabled yet).
//
// With the cpu directory it also counts the vCPUs whose availability is "online". The toolstack writes that key
// when it adds or removes vCPUs. It records the toolstack's request, not what runs: Xen cannot stop a vCPU an HVM
// guest keeps running, and Windows cannot remove a processor, so a vCPU marked offline may still be in use.
static void ReadMaxVcpus(const XenStoreReader &store, const EnvInfo &env, PlatformState &p) {
    std::vector<std::string> cpus;
    if (store.Directory(CPU_DIR, &cpus).Ok() && !cpus.empty()) {
        p.maxVcpus = (uint32_t)cpus.size();
        p.maxVcpusSource = "XenStore cpu/";

        p.onlineKnown = true;
        for (const auto &cpu : cpus) {
            std::string availability;
            if (!store.Read(std::string(CPU_DIR) + "/" + cpu + "/availability", &availability).Ok()) {
                p.onlineKnown = false;
                break;
            }
            if (availability == "online")
                p.onlineVcpus++;
        }
    } else if (env.madt.Ok() && env.FirmwareTotal() > 0) {
        p.maxVcpus = env.FirmwareTotal();
        p.maxVcpusSource = "firmware MADT entries";
    } else {
        p.maxVcpus = env.activeProcessors;
        p.maxVcpusSource = "active processors";
    }
}

// leaves: the Viridian leaves, or NULL when there is no Viridian interface to read (see ResolveEffective).
static PlatformState ReadPlatformState(const EnvInfo &env, const ViridianLeaves *leaves) {
    PlatformState p;
    XenStoreReader store;
    ReadMaxVcpus(store, env, p);

    std::vector<std::string> children;
    p.listed = store.Directory(PLATFORM_DIR, &children);
    if (!p.listed.Ok())
        return p;

    auto readKey = [&](const std::string &name, const RecommendedKey *recommended) {
        PlatformKey key;
        key.name = name;
        key.recommended = recommended;
        if (std::find(children.begin(), children.end(), name) != children.end()) {
            key.read = store.Read(std::string(PLATFORM_DIR) + "/" + name, &key.text);
            if (key.read.Ok())
                key.value = ParseKeyValue(key.text);
            else
                key.value = KeyValue::Unreadable;
        }
        p.keys.push_back(key);
    };
    for (const auto &r : RecommendedKeys)
        readKey(r.name, &r);
    for (const auto &child : children) {
        bool viridian = child.compare(0, sizeof(VIRIDIAN_KEY_PREFIX) - 1, VIRIDIAN_KEY_PREFIX) == 0;
        if (viridian && !FindKey(p, child.c_str()))
            readKey(child, nullptr);
    }

    ResolveEffective(p, leaves);
    return p;
}

static const char *RecommendationText(const PlatformKey &key) {
    if (!key.recommended)
        return "-";
    if (key.recommended->group == KeyGroup::Base)
        return "true (required)";
    return "true (>64 vCPUs, optimal)";
}

static const char *EffectiveText(const PlatformKey &key) {
    if (key.cpuidKnown)
        return key.effective ? "on (CPUID)" : "off (CPUID)";
    if (key.automatic)
        return "on (automatic)";
    if (key.effective)
        return "on";
    return "off";
}

static void EmitPlatformKeys(Writer &w, const PlatformState &p) {
    w.Object("platform_keys");
    EmitProbe(w, "xenstore", p.listed);
    w.U64("max_vcpus", p.maxVcpus);
    w.Str("max_vcpus_source", p.maxVcpusSource);
    if (p.onlineKnown)
        w.U64("online_vcpus", p.onlineVcpus);
    if (p.listed.Ok()) {
        w.Array("keys");
        for (const auto &key : p.keys) {
            w.Inline(nullptr);
            w.Str("key", key.name);
            w.Str("value", KeyValueText(key));
            w.Str("effective", EffectiveText(key));
            w.Str("recommended", RecommendationText(key));
            w.Close();
        }
        w.Close();
    }
    w.Close();
}

// Checks the keys against the documented recommendations and gives the host command that sets every missing
// one at once.
static void CheckPlatformKeys(const PlatformState &p, Findings &findings) {
    if (!p.listed.Ok()) {
        findings.Add(
            Level::Info,
            "platform-keys-unreadable",
            "The platform keys could not be read from XenStore (" + ProbeText(p.listed) +
                "): the XCP-ng Viridian recommendations are not checked.");
        return;
    }

    bool large = p.maxVcpus > AUTO_ENABLE_ABOVE_VCPUS;
    std::string missing;
    for (const auto &key : p.keys) {
        if (!key.recommended)
            continue;
        if (key.value == KeyValue::Unrecognized) {
            findings.Add(
                Level::Warn,
                "viridian-key-value",
                Format("platform:%s is \"%s\", not true or false.", key.name.c_str(), key.text.c_str()));
        }
        if (key.effective)
            continue;

        // Setting the key again would not help: the toolstack asked for it, and the hypervisor did not apply it.
        // A missing enlightenment is a Warn; the leaf checks report its consequence, such as the 64-processor
        // limit, as a Fail.
        if (key.cpuidKnown && key.value == KeyValue::True) {
            findings.Add(
                Level::Warn,
                "viridian-key-not-applied",
                Format(
                    "platform:%s is true but CPUID does not show %s: this host does not apply the key, or the VM "
                    "has not been restarted since it was set.",
                    key.name.c_str(),
                    CpuidSignText(*key.recommended).c_str()));
            continue;
        }

        missing += Format(" platform:%s=true", key.name.c_str());

        if (key.recommended->group == KeyGroup::Base) {
            findings.Add(
                Level::Warn,
                "viridian-key",
                Format(
                    "platform:%s is %s: XCP-ng recommends true for Windows to work properly.",
                    key.name.c_str(),
                    KeyValueText(key)));
        } else if (large && key.recommended->sign == CpuidSign::Leaf5NoLimit && !key.cpuidKnown) {
            // Without leaf 5 the key is the only sign of the processor limit. With leaf 5, the vp-limit-default
            // finding reports the limit itself.
            findings.Add(
                Level::Fail,
                "viridian-key-large-vm",
                Format(
                    "platform:%s is off with %u vCPUs: Windows needs it to use more than 64 vCPUs.",
                    key.name.c_str(),
                    p.maxVcpus));
        } else if (large) {
            findings.Add(
                Level::Warn,
                "viridian-key-large-vm",
                Format(
                    "platform:%s is off with %u vCPUs: XCP-ng recommends true for VMs with more than 64 vCPUs.",
                    key.name.c_str(),
                    p.maxVcpus));
        } else {
            findings.Add(
                Level::Info,
                "viridian-key-optimal",
                Format("platform:%s is off: XCP-ng recommends true for optimal operation.", key.name.c_str()));
        }
    }
    if (!missing.empty()) {
        findings.Add(
            Level::Info,
            "viridian-keys-fix",
            "Set the missing keys on the host; they apply at the VM's next start: xe vm-param-set uuid=<vm-uuid>" +
                missing);
    }
}

//
// Doctor
//

// Judges the leaves by the TLFS: which enlightenments Windows can use, and whether the hypercall
// recommendations fit the VM's processor count.
//
// vcpus: the most vCPUs the VM can run, counting the ones it can hot-add.
static void CheckViridianLeaves(const ViridianLeaves &l, const EnvInfo &env, uint32_t vcpus, Findings &findings) {
    if (!(l.l3.eax & L3A_PARTITION_REFERENCE_TSC)) {
        findings.Add(
            Level::Warn,
            "reference-tsc-off",
            "AccessPartitionReferenceTsc is clear: QueryPerformanceCounter cannot use the hypervisor reference TSC "
            "page.");
    }
    if (!(l.l3.eax & L3A_PARTITION_REFERENCE_COUNTER)) {
        findings.Add(Level::Info, "time-ref-count-off", "AccessPartitionReferenceCounter is clear.");
    }
    if (!l.l4Valid) {
        findings.Add(
            Level::Info,
            "no-recommendations",
            "Leaf 0x40000004 is all zero: the hypervisor makes no recommendations; the recommendation checks are "
            "skipped.");
    }
    if (env.madt.Ok() && env.FirmwareEnabled() > env.activeProcessors) {
        findings.Add(
            Level::Fail,
            "processors-missing",
            Format(
                "Firmware lists %u enabled processors but Windows runs %lu.",
                env.FirmwareEnabled(),
                env.activeProcessors));
    }
    // Leaf 5 EAX as Windows reads it (see L5A_NO_VP_LIMIT): 0 keeps the default limit of 64, L5A_NO_VP_LIMIT
    // removes the limit, and any other value is an explicit limit.
    if (l.l5Valid && l.l5.eax == 0) {
        if (vcpus > WINDOWS_DEFAULT_VP_LIMIT) {
            findings.Add(
                Level::Fail,
                "vp-limit-default",
                Format(
                    "Up to %u vCPUs but leaf 0x40000005 EAX is 0: Windows keeps its default limit of %u virtual "
                    "processors. 0x%08X (no limit) lets Windows Server 2012 / Windows 8 and later use more.",
                    vcpus,
                    WINDOWS_DEFAULT_VP_LIMIT,
                    L5A_NO_VP_LIMIT));
        }
    } else if (l.l5Valid && l.l5.eax != L5A_NO_VP_LIMIT) {
        if (vcpus > l.l5.eax) {
            findings.Add(
                Level::Fail,
                "vp-limit",
                Format(
                    "Up to %u vCPUs but leaf 0x40000005 EAX limits the VM to %u virtual processors.",
                    vcpus,
                    l.l5.eax));
        } else {
            findings.Add(
                Level::Info,
                "vp-limit-explicit",
                Format(
                    "Leaf 0x40000005 EAX is %u: an explicit limit, not 0 (Windows default of %u) or 0x%08X (no "
                    "limit). It covers the VM's %u vCPUs.",
                    l.l5.eax,
                    WINDOWS_DEFAULT_VP_LIMIT,
                    L5A_NO_VP_LIMIT,
                    vcpus));
        }
    }

    bool remoteFlush = (l.l4.eax & L4A_REMOTE_FLUSH) != 0;
    bool clusterIpi = (l.l4.eax & L4A_SYNTHETIC_CLUSTER_IPI) != 0;
    bool exMasks = (l.l4.eax & L4A_EX_PROCESSOR_MASKS) != 0;
    // The plain masks only fall short when Windows can run more than 64 processors; with leaf 5 at 0 (or absent,
    // or a limit of 64 or less) it cannot, and vp-limit-default reports that limit instead.
    bool beyond64 = l.l5Valid && (l.l5.eax == L5A_NO_VP_LIMIT || l.l5.eax > WINDOWS_DEFAULT_VP_LIMIT);
    if (l.l4Valid && beyond64 && vcpus > HV_PROCESSOR_MASK_BITS && (remoteFlush || clusterIpi) && !exMasks) {
        findings.Add(
            Level::Fail,
            "ex-processor-masks",
            Format(
                "Up to %u vCPUs with UseHypercallForRemoteFlush or UseSyntheticClusterIpi, but no "
                "UseExProcessorMasks: the recommended hypercalls cannot name processors above 63.",
                vcpus));
    }
    if (l.l4Valid && vcpus > 1 && !remoteFlush) {
        findings.Add(
            Level::Info,
            "remote-tlb-flush-off",
            "UseHypercallForRemoteFlush is clear: remote TLB flushes use IPIs instead of a hypercall.");
    }
}

// Compares the vCPUs the toolstack marks online with the processors Windows runs. The firmware MADT cannot do this
// after boot: it keeps the enabled entries of the boot.
//
// leaves: the Viridian leaves, or NULL when there is no Viridian interface; with them a shortfall above 64 names
// a zero leaf 5 as the likely cause.
static void
CheckVcpuAvailability(const PlatformState &p, const EnvInfo &env, const ViridianLeaves *leaves, Findings &findings) {
    if (!p.onlineKnown)
        return;

    unsigned long active = env.activeProcessors;
    if (active < p.onlineVcpus) {
        std::string cause;
        bool defaultLimit = leaves && leaves->l5Valid && leaves->l5.eax == 0;
        if (defaultLimit && p.onlineVcpus > WINDOWS_DEFAULT_VP_LIMIT && active <= WINDOWS_DEFAULT_VP_LIMIT) {
            cause = Format(
                " Leaf 0x40000005 EAX is 0, which keeps Windows at its default limit of %u.",
                WINDOWS_DEFAULT_VP_LIMIT);
        }
        findings.Add(
            Level::Fail,
            "vcpus-not-started",
            Format(
                "Xen has %u vCPUs online but Windows runs %lu processors (a vCPU added in the last seconds may "
                "still be starting).%s",
                p.onlineVcpus,
                active,
                cause.c_str()));
    } else if (active > p.onlineVcpus) {
        findings.Add(
            Level::Warn,
            "vcpus-marked-offline",
            Format(
                "Windows runs %lu processors but XenStore marks only %u vCPUs online. Windows does not remove "
                "processors, so the vCPUs marked offline are still in use and the toolstack's vCPU count is "
                "wrong.",
                active,
                p.onlineVcpus));
    }
}

int ViridianDoctor(Writer &w, const EnvInfo &env, const XenInfo &xen, const ViridianInfo &v) {
    Findings findings;
    w.Object("viridian_doctor");
    w.Bool("viridian_present", v.present);
    w.Bool("xen", xen.found);

    // The platform keys say what the toolstack asked for; CPUID says what the hypervisor applied. Read the leaves
    // first so that the keys can be judged by them.
    ViridianLeaves leaves;
    const ViridianLeaves *applied = nullptr;
    if (v.present) {
        leaves = ReadViridianLeaves(v);
        applied = &leaves;
    }
    PlatformState platform = ReadPlatformState(env, applied);
    EmitPlatformKeys(w, platform);
    CheckPlatformKeys(platform, findings);
    CheckVcpuAvailability(platform, env, applied, findings);

    // Without a hypervisor or a Viridian interface there is nothing to decode: report and stop.
    if (!v.hvPresent) {
        findings.Add(Level::Fail, "no-hypervisor", "CPUID 1 ECX bit 31 is clear: not running under a hypervisor.");
        EmitFindings(w, findings);
        w.Close();
        return EXIT_DIAG_ERROR;
    }
    if (!v.present) {
        findings.Add(
            Level::Warn,
            "viridian-off",
            Format(
                "No Viridian interface (0x40000000 says \"%s\"): Windows runs without enlightenments, including the "
                "reference TSC page.",
                v.signature.c_str()));
        EmitFindings(w, findings);
        w.Close();
        return findings.ExitCode();
    }

    EmitViridianVersion(w, v, leaves);
    EmitFeatures(w, v);

    // Hot-add can take the VM up to its maximum vCPU count, so the hypercall checks use the larger of that and
    // the processors running now.
    uint32_t vcpus = std::max(env.VcpuEstimate(), platform.maxVcpus);
    CheckViridianLeaves(leaves, env, vcpus, findings);
    if (findings.items.empty())
        findings.Add(Level::Ok, "viridian-ok", "No Viridian problems found.");

    EmitFindings(w, findings);
    w.Close();
    return findings.ExitCode();
}

int CmdInfo(Writer &w, const Options &) {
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
    if (!xen.found)
        return EXIT_DIAG_ERROR;
    return EXIT_DIAG_OK;
}

int CmdViridian(Writer &w, const Options &) {
    EnvInfo env;
    XenInfo xen;
    ViridianInfo v;
    GatherEnv(env);
    GatherXen(xen);
    GatherViridian(v);
    return ViridianDoctor(w, env, xen, v);
}
