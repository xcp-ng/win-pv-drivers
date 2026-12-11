using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Security;
using System.Security.AccessControl;
using System.Security.Principal;
using Microsoft.Win32;
using Microsoft.Win32.SafeHandles;
using Windows.Win32;
using Windows.Win32.Foundation;
using Windows.Win32.Security;

using static XenPlus.XenIfaceWmiNative;

namespace XenPlus;

[Collection("XenIfaceWmi")]
[Trait("Category", "XenIface")]
[Trait("Category", "XenIfaceWmi")]
[Trait("Category", "XenIfaceWmiHardening")]
[Trait("Issue", "WmiAccessControl")]
public class XenIfaceWmiSecurityTests(XenIfaceWmiFixture fixture) {
    const string WmiSecurityKey = @"SYSTEM\CurrentControlSet\Control\WMI\Security";

    static readonly SecurityIdentifier[] PrivilegedSids = [
        new(WellKnownSidType.LocalSystemSid, null),
        new(WellKnownSidType.BuiltinAdministratorsSid, null),
    ];

    public static TheoryData<string> DescribedGuids => [
        XenIfaceWmiGuids.XenStoreNodes.ToString("D"),
        XenIfaceWmiGuids.XenStoreSession.ToString("D"),
        XenIfaceWmiGuids.XenStoreBase.ToString("D"),
    ];

    public static TheoryData<string> RegisteredMethodGuids => [
        XenIfaceWmiGuids.XenStoreSession.ToString("D"),
        XenIfaceWmiGuids.XenStoreBase.ToString("D"),
    ];

    [Theory]
    [MemberData(nameof(DescribedGuids))]
    public void WmiSecurityDescriptorGrantsOnlySystemAndAdministrators(string guid) {
        fixture.RequireBaseInstanceName();
        byte[] descriptorBytes;
        try {
            using var key = Registry.LocalMachine.OpenSubKey(WmiSecurityKey);
            Assert.NotNull(key);
            var name = key.GetValueNames().FirstOrDefault(
                value => string.Equals(value.Trim('{', '}'), guid, StringComparison.OrdinalIgnoreCase));
            Assert.True(name != null, $"{WmiSecurityKey} has no descriptor for {guid}; WMI applies its default");
            descriptorBytes = Assert.IsType<byte[]>(key.GetValue(name));
        } catch (Exception error) when (error is SecurityException or UnauthorizedAccessException) {
            Assert.Skip($"{WmiSecurityKey} is not readable: {error.Message}");
            return;
        }

        var descriptor = new RawSecurityDescriptor(descriptorBytes, 0);
        Assert.True(descriptor.DiscretionaryAcl != null, $"The descriptor for {guid} has a NULL DACL");
        foreach (GenericAce ace in descriptor.DiscretionaryAcl) {
            if (ace.AceType is not (
                AceType.AccessAllowed or
                AceType.AccessAllowedObject or
                AceType.AccessAllowedCallback or
                AceType.AccessAllowedCallbackObject or
                AceType.AccessAllowedCompound)) {
                continue;
            }
            var sid = Assert.IsAssignableFrom<KnownAce>(ace).SecurityIdentifier;
            Assert.True(
                PrivilegedSids.Contains(sid),
                $"The descriptor for {guid} grants access to {sid}: {descriptor.GetSddlForm(AccessControlSections.Access)}");
        }
    }

    [Theory]
    [MemberData(nameof(RegisteredMethodGuids))]
    public void TokenWithoutAdministratorsCannotUseTheBlock(string guid) {
        fixture.RequireBaseInstanceName();
        using var token = CreateTokenWithoutAdministrators();
        var openError = ERROR_SUCCESS;
        var queryError = ERROR_SUCCESS;

        WindowsIdentity.RunImpersonated(token, () => {
            openError = XenIfaceWmiBlock.TryOpen(new Guid(guid), WMIGUID_QUERY | WMIGUID_EXECUTE, out var block);
            if (block != null) {
                using (block) {
                    queryError = block.TryQueryAllRaw(out _);
                }
            }
        });

        Assert.True(
            openError == ERROR_ACCESS_DENIED || queryError == ERROR_ACCESS_DENIED,
            $"A token without Administrators opened {guid} (open {openError}, query {queryError})");
    }

    static unsafe SafeAccessTokenHandle CreateTokenWithoutAdministrators() {
        HANDLE processToken;
        if (!PInvokeT.OpenProcessToken(
                PInvokeT.GetCurrentProcess(),
                TOKEN_ACCESS_MASK.TOKEN_ASSIGN_PRIMARY |
                TOKEN_ACCESS_MASK.TOKEN_DUPLICATE |
                TOKEN_ACCESS_MASK.TOKEN_IMPERSONATE |
                TOKEN_ACCESS_MASK.TOKEN_QUERY,
                &processToken)) {
            throw new Win32Exception(Marshal.GetLastPInvokeError(), "OpenProcessToken failed");
        }
        try {
            var administrators = new SecurityIdentifier(WellKnownSidType.BuiltinAdministratorsSid, null);
            var sid = new byte[administrators.BinaryLength];
            administrators.GetBinaryForm(sid, 0);
            fixed (byte* sidPointer = sid) {
                var disable = new SID_AND_ATTRIBUTES { Sid = new PSID(sidPointer), Attributes = 0 };
                HANDLE restricted;
                if (!PInvokeT.CreateRestrictedToken(
                        processToken,
                        CREATE_RESTRICTED_TOKEN_FLAGS.DISABLE_MAX_PRIVILEGE,
                        1,
                        &disable,
                        0,
                        null,
                        0,
                        null,
                        &restricted)) {
                    throw new Win32Exception(Marshal.GetLastPInvokeError(), "CreateRestrictedToken failed");
                }
                return new SafeAccessTokenHandle(restricted);
            }
        } finally {
            PInvokeT.CloseHandle(processToken);
        }
    }
}
