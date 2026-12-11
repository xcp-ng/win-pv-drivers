using System.Diagnostics;

using static XenPlus.XenIfaceWmiNative;

namespace XenPlus;

[Collection("XenIfaceDeviceLifecycle")]
[Trait("Category", "XenIface")]
[Trait("Category", "XenIfaceDeviceLifecycle")]
[Trait("Category", "XenIfaceWmi")]
public class XenIfaceWmiLifecycleTests(XenIfaceSourceFixture fixture) : IClassFixture<XenIfaceSourceFixture> {
    static readonly TimeSpan ProviderTimeout = TimeSpan.FromSeconds(30);

    static async Task WaitForBaseInstanceAsync(CancellationToken cancellationToken) {
        var deadline = Stopwatch.GetTimestamp() + (long)(ProviderTimeout.TotalSeconds * Stopwatch.Frequency);
        uint error;
        do {
            error = XenIfaceWmiBlock.TryOpen(XenIfaceWmiGuids.XenStoreBase, WMIGUID_QUERY, out var block);
            if (block != null) {
                using (block) {
                    error = block.TryQueryAll(out var instances);
                    if (error == ERROR_SUCCESS && instances.Count == 1) {
                        return;
                    }
                }
            }
            await Task.Delay(TimeSpan.FromMilliseconds(500), cancellationToken);
        } while (Stopwatch.GetTimestamp() < deadline);

        throw new TimeoutException($"XenStoreBase did not come back within {ProviderTimeout} (last error {error})");
    }

    [Fact]
    public async Task WmiProviderServesNewSessionsAfterDisableAndReenable() {
        var cancellationToken = TestContext.Current.CancellationToken;
        var instanceId = await fixture.RequireActiveDeviceInstanceIdAsync(cancellationToken);
        var wmi = new XenIfaceWmiFixture();
        wmi.RequireBaseInstanceName();
        using var earlier = wmi.OpenSession();

        try {
            await fixture.DisableDeviceAsync(instanceId, cancellationToken);
        } finally {
            await fixture.EnableDeviceAsync(instanceId, TestContext.Current.CancellationToken);
        }
        await WaitForBaseInstanceAsync(cancellationToken);

        wmi.AssertHealthy();
        var (error, _) = earlier.GetValue("domid");
        Assert.True(
            error is ERROR_SUCCESS or
                ERROR_WMI_GUID_NOT_FOUND or
                ERROR_WMI_INSTANCE_NOT_FOUND or
                ERROR_WMI_ITEMID_NOT_FOUND,
            $"A session opened before the disable failed with {error} instead of a clean result");
    }
}
