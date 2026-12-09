// Speculative-execution mitigations as the Windows kernel reports them to user mode, plus the registry
// override an administrator may have set.
//
// The information classes, buffer sizes, bit masks and status values below come from Microsoft's
// SpeculationControl PowerShell module (SpeculationControl.psm1, Get-SpeculationControlSettings), used under
// its license:
//
//   MIT License
//
//   Copyright (c) Microsoft Corporation. All rights reserved.
//
//   Permission is hereby granted, free of charge, to any person obtaining a copy
//   of this software and associated documentation files (the "Software"), to deal
//   in the Software without restriction, including without limitation the rights
//   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
//   copies of the Software, and to permit persons to whom the Software is
//   furnished to do so, subject to the following conditions:
//
//   The above copyright notice and this permission notice shall be included in all
//   copies or substantial portions of the Software.
//
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
//   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
//   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
//   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
//   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
//   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
//   SOFTWARE
//
// The section reports the kernel's flags as they are. It does not apply the module's per-vendor inferences
// (for example, treating AMD as immune to MDS when the kernel does not say so).

#include "common.hpp"

#include <iterator>

constexpr ULONG SystemKernelVaShadowInformation = 196;
constexpr ULONG SystemSpeculationControlInformation = 201;

// Class 201 returns one flags word on older builds and two on newer ones; class 196 returns one.
constexpr ULONG SPECULATION_CONTROL_LENGTH = 2 * sizeof(ULONG);
constexpr ULONG KVA_SHADOW_LENGTH = sizeof(ULONG);

// Class 201, first word. Bits the module does not name print as bitN.
static const char *const SpeculationFlagNames[32] = {
    "BpbEnabled",
    "BpbDisabledSystemPolicy",
    "BpbDisabledNoHardwareSupport",
    "SpecCtrlEnumerated",
    "SpecCmdEnumerated",
    "IbrsPresent",
    "StibpPresent",
    "SmepPresent",
    "SsbdAvailable",
    "SsbdSupported",
    "SsbdSystemWide",
    nullptr,
    "SsbdRequired",
    nullptr,
    "SpecCtrlRetpolineEnabled",
    "SpecCtrlImportOptimizationEnabled",
    "EnhancedIbrs",
    "HvL1tfStatusAvailable",
    "HvL1tfProcessorNotAffected",
    "HvL1tfMitigationEnabled",
    "HvL1tfMitigationNotEnabled_Hardware",
    "HvL1tfMitigationNotEnabled_LoadOption",
    "HvL1tfMitigationNotEnabled_CoreScheduler",
    "EnhancedIbrsReported",
    "MdsHardwareProtected",
    "MbClearEnabled",
    "MbClearReported",
};

// Class 201, second word: single-bit flags. The multi-bit status fields are decoded by StatusFields below.
static const char *const SpeculationFlag2Names[32] = {
    "SbdrSsdpHardwareProtected",
    "FbsdpHardwareProtected",
    "PsdpHardwareProtected",
    "FbClearEnabled",
    "FbClearReported",
    "BhbEnabled",
    "BhbDisabledSystemPolicy",
    "BhbDisabledNoHardwareSupport",
    nullptr, // BranchConfusionStatus
    nullptr, // BranchConfusionStatus
    "BranchConfusionReported",
    "RdclHardwareProtectedReported",
    "RdclHardwareProtected",
    "GdsReported",
    nullptr, // GdsStatus
    nullptr, // GdsStatus
    nullptr, // GdsStatus
    "SrsoReported",
    nullptr, // SrsoStatus
    nullptr, // SrsoStatus
    "DivideByZeroReported",
    nullptr, // DivideByZeroStatus
    "RfdsReported",
    nullptr, // RfdsStatus
    nullptr, // RfdsStatus
};

// The status values most fields share (SYSTEM_SPECULATION_CONTROL_*_MITIGATION_UNSUPPORTED and so on).
static const char *const MitigationStatusNames[] = {
    "mitigation unsupported",
    "mitigation disabled",
    "hardware immune",
    "mitigated",
    "mitigated and locked", // GDS only
};
static const char *const DivideByZeroStatusNames[] = {
    "hardware immune",
    "mitigated",
};

// A status field of the second word. The kernel fills it only when its Reported bit is set.
struct StatusField {
    const char *name;
    uint32_t reportedBit;
    uint32_t mask;
    uint32_t shift;
    const char *const *values;
    size_t valueCount;
};
static const StatusField StatusFields[] = {
    {"branch_confusion (retbleed)", 0x400, 0x300, 8, MitigationStatusNames, 4},
    {"gds", 0x2000, 0x1C000, 14, MitigationStatusNames, 5},
    {"srso", 0x20000, 0xC0000, 18, MitigationStatusNames, 4},
    {"divide_by_zero", 0x100000, 0x200000, 21, DivideByZeroStatusNames, std::size(DivideByZeroStatusNames)},
    {"rfds", 0x400000, 0x1800000, 23, MitigationStatusNames, 4},
};

// Every single-bit flag of the second word, so BitNames skips the status fields.
static uint32_t Flags2SingleBits() {
    uint32_t mask = 0;
    for (uint32_t bit = 0; bit < 32; bit++) {
        if (SpeculationFlag2Names[bit])
            mask |= 1u << bit;
    }
    return mask;
}

static std::string StatusText(const StatusField &field, uint32_t flags2) {
    if (!(flags2 & field.reportedBit))
        return "not reported";
    uint32_t value = (flags2 & field.mask) >> field.shift;
    if (value >= field.valueCount)
        return Format("unknown value %u", value);
    return field.values[value];
}

// Class 196.
static const char *const KvaShadowFlagNames[32] = {
    "KvaShadowEnabled",
    "KvaShadowUserGlobal",
    "KvaShadowPcid",
    "KvaShadowInvpcid",
    "KvaShadowRequired",
    "KvaShadowRequiredAvailable",
    nullptr, // L1tfInvalidPteBit
    nullptr, // L1tfInvalidPteBit
    nullptr, // L1tfInvalidPteBit
    nullptr, // L1tfInvalidPteBit
    nullptr, // L1tfInvalidPteBit
    nullptr, // L1tfInvalidPteBit
    "L1tfFlushSupported",
    "L1tfMitigationPresent",
};
constexpr uint32_t KVA_L1TF_INVALID_PTE_BIT_MASK = 0xFC0;
constexpr uint32_t KVA_L1TF_INVALID_PTE_BIT_SHIFT = 6;

// The class is unknown to this Windows: the module treats both statuses as "no support", not as an error.
constexpr XD_NTSTATUS XD_STATUS_NOT_IMPLEMENTED = (XD_NTSTATUS)0xC0000002L;

static ProbeResult QueryFlags(ULONG infoClass, ULONG length, ULONG flags[2], ULONG *returned) {
    auto ntqsi = Nt().NtQuerySystemInformation;
    if (!ntqsi)
        return ProbeResult::Unavailable("NtQuerySystemInformation not found");
    flags[0] = 0;
    flags[1] = 0;
    *returned = 0;
    XD_NTSTATUS st = ntqsi(infoClass, flags, length, returned);
    ProbeResult r = ProbeResult::Status(st);
    if (st == XD_STATUS_INVALID_INFO_CLASS || st == XD_STATUS_NOT_IMPLEMENTED)
        r.note = "not supported by this Windows";
    return r;
}

static void EmitSpeculationControl(Writer &w) {
    ULONG flags[2];
    ULONG returned = 0;
    ProbeResult r = QueryFlags(SystemSpeculationControlInformation, SPECULATION_CONTROL_LENGTH, flags, &returned);

    w.Object("speculation_control");
    EmitProbe(w, "probe", r);
    if (r.Ok()) {
        // The second word exists only when the kernel returned more than the first one.
        bool hasFlags2 = returned > sizeof(ULONG);
        w.Hex("flags", flags[0]);
        w.Str("flags_set", BitNames(flags[0], SpeculationFlagNames));
        if (hasFlags2) {
            w.Hex("flags2", flags[1]);
            w.Str("flags2_set", BitNames(flags[1], SpeculationFlag2Names, Flags2SingleBits()));
        } else {
            w.Str("flags2", "not returned");
        }
        for (const auto &field : StatusFields) {
            if (hasFlags2)
                w.Str(field.name, StatusText(field, flags[1]));
            else
                w.Str(field.name, "not reported");
        }
    }
    w.Close();
}

static void EmitKvaShadow(Writer &w) {
    ULONG flags[2];
    ULONG returned = 0;
    ProbeResult r = QueryFlags(SystemKernelVaShadowInformation, KVA_SHADOW_LENGTH, flags, &returned);

    w.Object("kva_shadow");
    EmitProbe(w, "probe", r);
    if (r.Ok()) {
        w.Hex("flags", flags[0]);
        w.Str("flags_set", BitNames(flags[0], KvaShadowFlagNames));
        w.U64("l1tf_invalid_pte_bit", (flags[0] & KVA_L1TF_INVALID_PTE_BIT_MASK) >> KVA_L1TF_INVALID_PTE_BIT_SHIFT);
    }
    w.Close();
}

// Administrator overrides (Microsoft KB4072698): FeatureSettingsOverride selects mitigations and
// FeatureSettingsOverrideMask says which of its bits apply. They state a request, not what the kernel enabled.
static void EmitRegistryOverride(Writer &w) {
    const wchar_t *key = L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management";
    w.Object("registry_override");
    for (const wchar_t *name : {L"FeatureSettingsOverride", L"FeatureSettingsOverrideMask"}) {
        DWORD value = 0;
        DWORD size = sizeof(value);
        LSTATUS st = RegGetValueW(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_DWORD, nullptr, &value, &size);
        if (st == ERROR_SUCCESS)
            w.Hex(Narrow(name).c_str(), value);
        else
            w.Str(Narrow(name).c_str(), "unset");
    }
    w.Close();
}

void EmitMitigations(Writer &w) {
    w.Object("mitigations");
    EmitSpeculationControl(w);
    EmitKvaShadow(w);
    EmitRegistryOverride(w);
    w.Close();
}
