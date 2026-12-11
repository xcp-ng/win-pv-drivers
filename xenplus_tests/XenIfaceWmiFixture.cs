using System.Text;

using static XenPlus.XenIfaceWmiNative;

namespace XenPlus;

[CollectionDefinition("XenIfaceWmi", DisableParallelization = true)]
public sealed class XenIfaceWmiCollection : ICollectionFixture<XenIfaceWmiFixture>;

public sealed class XenIfaceWmiFixture {
    internal sealed class TempStorePath(XenIfaceWmiFixture fixture) : IDisposable {
        internal string Path { get; } = $"data/xenplus-tests/wmi-{Guid.NewGuid():N}";

        public void Dispose() {
            try {
                fixture.StoreRemove(Path);
            } catch (Exception) {
            }
        }
    }

    const int StoreValueBufferLength = 4097;
    string? _baseInstanceName;

    internal string RequireBaseInstanceName() {
        Assert.SkipUnless(
            XenIfaceIoctlDeviceDiscovery.IsAdministrator(),
            "XenIface WMI tests require an elevated test process");
        if (_baseInstanceName != null) {
            return _baseInstanceName;
        }

        var error = XenIfaceWmiBlock.TryOpen(XenIfaceWmiGuids.XenStoreBase, WMIGUID_QUERY, out var block);
        if (error == ERROR_WMI_GUID_NOT_FOUND) {
            Assert.Skip("The XenIface WMI provider is not registered");
        }
        Assert.True(error == ERROR_SUCCESS, $"WmiOpenBlock(XenStoreBase) failed with {error}");
        using (block) {
            var instance = Assert.Single(block!.QueryAll());
            _baseInstanceName = instance.Name;
        }
        return _baseInstanceName;
    }

    internal WmiCallResult AddSessionRaw(ReadOnlySpan<byte> input, int outputSize = sizeof(uint)) {
        var baseInstanceName = RequireBaseInstanceName();
        using var block = XenIfaceWmiBlock.Open(XenIfaceWmiGuids.XenStoreBase, WMIGUID_QUERY | WMIGUID_EXECUTE);
        return block.Execute(baseInstanceName, (uint)XenStoreBaseMethod.AddSession, input, outputSize);
    }

    internal XenIfaceWmiSession OpenSession(string? stringId = null) {
        stringId ??= $"xenplus-tests-{Guid.NewGuid():N}";
        var result = AddSessionRaw(WmiData.Counted(stringId));
        Assert.True(result.Succeeded, $"AddSession failed with {result.Error}");
        return AttachSession(WmiData.ReadUInt32(result.Output, 0));
    }

    internal XenIfaceWmiSession AttachSession(uint sessionId) {
        var block = XenIfaceWmiBlock.Open(XenIfaceWmiGuids.XenStoreSession, WMIGUID_QUERY | WMIGUID_EXECUTE);
        try {
            var info = Assert.Single(QuerySessions(block), session => session.SessionId == sessionId);
            return new XenIfaceWmiSession(block, info);
        } catch {
            block.Dispose();
            throw;
        }
    }

    internal List<WmiSessionInfo> QuerySessions() {
        RequireBaseInstanceName();
        using var block = XenIfaceWmiBlock.Open(XenIfaceWmiGuids.XenStoreSession, WMIGUID_QUERY);
        return QuerySessions(block);
    }

    static List<WmiSessionInfo> QuerySessions(XenIfaceWmiBlock block) {
        var error = block.TryQueryAll(out var instances);
        if (error is ERROR_WMI_INSTANCE_NOT_FOUND or ERROR_WMI_GUID_NOT_FOUND) {
            return [];
        }
        Assert.True(error == ERROR_SUCCESS, $"Querying XenStoreSession instances failed with {error}");
        return [.. instances.Select(WmiData.ParseSession)];
    }

    internal void EndSessionsCreatedSince(IEnumerable<WmiSessionInfo> before) {
        var known = before.Select(session => session.SessionId).ToHashSet();
        foreach (var session in QuerySessions().Where(session => !known.Contains(session.SessionId))) {
            using var block = XenIfaceWmiBlock.Open(XenIfaceWmiGuids.XenStoreSession, WMIGUID_EXECUTE);
            block.Execute(session.InstanceName, (uint)XenStoreSessionMethod.EndSession, [], 0);
        }
    }

    internal void AssertHealthy() {
        using var session = OpenSession();
        using var path = GetTempStorePath();
        var value = $"healthy-{Guid.NewGuid():N}";
        Assert.Equal(ERROR_SUCCESS, session.SetValue(path.Path, value));
        var (error, readBack) = session.GetValue(path.Path);
        Assert.Equal(ERROR_SUCCESS, error);
        Assert.Equal(value, readBack);
        Assert.Equal(Encoding.ASCII.GetBytes(value), StoreRead(path.Path).Value);
        Assert.Contains(QuerySessions(), info => info.SessionId == session.SessionId);
    }

    internal TempStorePath GetTempStorePath() {
        return new TempStorePath(this);
    }

    static int Complete(PendingIoctl call) {
        if (call.IsPending) {
            Assert.True(
                call.WaitTerminal(XenIfaceIoctlTestSupport.CompletionTimeout),
                "The XenStore IOCTL did not complete before the timeout");
        }
        return call.TerminalSuccess ? 0 : call.TerminalError;
    }

    static XenIfaceIoctlHandle OpenDevice() {
        return XenIfaceIoctlHandle.Open(XenIfaceIoctlDeviceDiscovery.RequireActiveDevicePath());
    }

    internal (int Error, byte[]? Value) StoreRead(string path) {
        using var handle = OpenDevice();
        using var call = XenIfaceIoctlTestSupport.StoreIoctl(
            handle,
            XenIfaceIoctl.IOCTL_XENIFACE_STORE_READ,
            path + "\0",
            StoreValueBufferLength);
        var error = Complete(call);
        return error == 0 ? (0, call.ReadNulTerminatedBytes(StoreValueBufferLength)) : (error, null);
    }

    internal void StoreWrite(string path, string value) {
        using var handle = OpenDevice();
        using var call = XenIfaceIoctlTestSupport.StoreIoctl(
            handle,
            XenIfaceIoctl.IOCTL_XENIFACE_STORE_WRITE,
            path + "\0" + value + "\0",
            0);
        var error = Complete(call);
        Assert.True(error == 0, $"IOCTL store write of {path} failed with {error}");
    }

    internal int StoreRemove(string path) {
        using var handle = OpenDevice();
        using var call = XenIfaceIoctlTestSupport.StoreIoctl(
            handle,
            XenIfaceIoctl.IOCTL_XENIFACE_STORE_REMOVE,
            path + "\0",
            0);
        return Complete(call);
    }
}
