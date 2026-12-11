using System.Text;

using static XenPlus.XenIfaceWmiNative;

namespace XenPlus;

[Collection("XenIfaceWmi")]
[Trait("Category", "XenIface")]
[Trait("Category", "XenIfaceWmi")]
public class XenIfaceWmiTests(XenIfaceWmiFixture fixture) {
    const int MaxWatchesPerSession = 63;
    static readonly TimeSpan WatchEventTimeout = TimeSpan.FromSeconds(5);
    static readonly TimeSpan NoWatchEventTimeout = TimeSpan.FromSeconds(1);

    static void AssertInstanceNotFound(uint error) {
        Assert.True(
            error is ERROR_WMI_INSTANCE_NOT_FOUND or ERROR_WMI_ITEMID_NOT_FOUND,
            $"Expected a WMI not-found error, got {error}");
    }

    [Fact]
    public void BaseBlockHasOneInstanceWithAdvancingXenTime() {
        var baseInstanceName = fixture.RequireBaseInstanceName();
        using var block = XenIfaceWmiBlock.Open(XenIfaceWmiGuids.XenStoreBase, WMIGUID_QUERY);

        var first = Assert.Single(block.QueryAll());
        Assert.Equal(baseInstanceName, first.Name);
        var firstTime = WmiData.ReadUInt64(first.Data, 0);
        Assert.NotEqual(0ul, firstTime);

        Assert.Equal(ERROR_SUCCESS, block.TryQuerySingle(baseInstanceName, out var single));
        var singleTime = WmiData.ReadUInt64(single, 0);
        Assert.True(singleTime >= firstTime, $"XenTime went backwards: {firstTime} then {singleTime}");
    }

    [Fact]
    public void AddSessionListsTheSessionWithItsStringId() {
        var stringId = $"xenplus-tests-{Guid.NewGuid():N}";
        using var session = fixture.OpenSession(stringId);

        Assert.Equal(stringId, session.StringId);
        Assert.EndsWith($"\\Session_{stringId}_0", session.InstanceName, StringComparison.Ordinal);

        using var block = XenIfaceWmiBlock.Open(XenIfaceWmiGuids.XenStoreSession, WMIGUID_QUERY);
        Assert.Equal(ERROR_SUCCESS, block.TryQuerySingle(session.InstanceName, out var data));
        var single = WmiData.ParseSession(new WmiInstance(session.InstanceName, data));
        Assert.Equal(session.SessionId, single.SessionId);
        Assert.Equal(stringId, single.StringId);
    }

    [Fact]
    public void SessionsWithTheSameStringIdGetDistinctInstances() {
        var stringId = $"xenplus-tests-{Guid.NewGuid():N}";
        using var first = fixture.OpenSession(stringId);
        using var second = fixture.OpenSession(stringId);

        Assert.NotEqual(first.SessionId, second.SessionId);
        Assert.NotEqual(first.InstanceName, second.InstanceName);
        Assert.EndsWith($"\\Session_{stringId}_1", second.InstanceName, StringComparison.Ordinal);
    }

    [Fact]
    public void EndSessionRemovesTheInstance() {
        var session = fixture.OpenSession();
        using (session) {
            Assert.Equal(ERROR_SUCCESS, session.End());
            Assert.DoesNotContain(fixture.QuerySessions(), info => info.SessionId == session.SessionId);

            using var path = fixture.GetTempStorePath();
            AssertInstanceNotFound(session.GetValue(path.Path).Error);
            AssertInstanceNotFound(session.Call(XenStoreSessionMethod.EndSession, []).Error);
        }
    }

    [Fact]
    public void ManySessionsCanBeCreatedAndEndedWithoutLeftovers() {
        const int SessionCount = 32;
        var sessions = new List<XenIfaceWmiSession>();
        try {
            for (var index = 0; index < SessionCount; index++) {
                sessions.Add(fixture.OpenSession());
            }
            Assert.Equal(SessionCount, sessions.Select(session => session.SessionId).Distinct().Count());
            foreach (var session in sessions) {
                Assert.Equal(ERROR_SUCCESS, session.End());
            }
        } finally {
            foreach (var session in sessions) {
                session.Dispose();
            }
        }

        var after = fixture.QuerySessions().Select(session => session.SessionId).ToHashSet();
        Assert.All(sessions, session => Assert.DoesNotContain(session.SessionId, after));
    }

    public static TheoryData<string> StoreValues => new() {
        "plain ascii value",
        "",
        "punctuation ~!@#$%^&*()_+-={}[]|\\:;\"'<>,.?/",
        "latin-1 \u00e9\u00e8\u00ff",
        "bmp \u4e00\u4e8c\u4e09 \u20ac \u0800 \uffee",
        "supplementary \U0001F600 \U0001D11E \U00010000 \U0010FFFF",
    };

    [Theory]
    [MemberData(nameof(StoreValues))]
    public void SetValueStoresUtf8AndGetValueReturnsTheSameString(string value) {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();

        Assert.Equal(ERROR_SUCCESS, session.SetValue(path.Path, value));
        var stored = fixture.StoreRead(path.Path);
        Assert.Equal(0, stored.Error);
        Assert.Equal(Encoding.UTF8.GetBytes(value), stored.Value);

        var (error, readBack) = session.GetValue(path.Path);
        Assert.Equal(ERROR_SUCCESS, error);
        Assert.Equal(value, readBack);
    }

    [Fact]
    public void GetValueReadsAValueWrittenThroughTheIoctl() {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();
        fixture.StoreWrite(path.Path, "written by ioctl");

        var (error, value) = session.GetValue(path.Path);
        Assert.Equal(ERROR_SUCCESS, error);
        Assert.Equal("written by ioctl", value);
    }

    [Fact]
    public void GetValueOfAMissingPathFails() {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();

        var (error, value) = session.GetValue(path.Path);
        Assert.NotEqual(ERROR_SUCCESS, error);
        Assert.Null(value);
    }

    [Fact]
    public void GetValueReportsTheRequiredSizeWhenTheOutputIsTooSmall() {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();
        var value = new string('v', 1000);
        fixture.StoreWrite(path.Path, value);

        var small = session.Call(XenStoreSessionMethod.GetValue, WmiData.Counted(path.Path), 16);
        Assert.Equal(ERROR_INSUFFICIENT_BUFFER, small.Error);
        Assert.True(
            small.Size >= sizeof(ushort) + 2 * value.Length,
            $"WMI asked for {small.Size} bytes; the value needs {sizeof(ushort) + 2 * value.Length}");

        var retry = session.Call(XenStoreSessionMethod.GetValue, WmiData.Counted(path.Path), (int)small.Size);
        Assert.Equal(ERROR_SUCCESS, retry.Error);
        Assert.Equal(value, WmiData.ReadCounted(retry.Output));
    }

    [Fact]
    public void RemoveValueDeletesTheNodeAndItsChildren() {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();
        fixture.StoreWrite(path.Path + "/a", "1");
        fixture.StoreWrite(path.Path + "/b/c", "2");

        Assert.Equal(ERROR_SUCCESS, session.RemoveValue(path.Path));
        Assert.Equal((int)ERROR_FILE_NOT_FOUND, fixture.StoreRead(path.Path + "/a").Error);
        Assert.Equal((int)ERROR_FILE_NOT_FOUND, fixture.StoreRead(path.Path + "/b/c").Error);
        Assert.Equal((int)ERROR_FILE_NOT_FOUND, fixture.StoreRead(path.Path).Error);
    }

    [Fact]
    public void GetChildrenReturnsTheFullPathOfEveryChild() {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();
        string[] names = ["alpha", "beta", "gamma-1", "delta_2"];
        foreach (var name in names) {
            fixture.StoreWrite($"{path.Path}/{name}", name);
        }

        var (error, children) = session.GetChildren(path.Path);
        Assert.Equal(ERROR_SUCCESS, error);
        Assert.Equal(
            names.Select(name => $"{path.Path}/{name}").Order(StringComparer.Ordinal),
            children!.Order(StringComparer.Ordinal));
    }

    [Fact]
    public void GetChildrenOfALeafReturnsNoChildren() {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();
        fixture.StoreWrite(path.Path, "leaf");

        var (error, children) = session.GetChildren(path.Path);
        if (error == ERROR_SUCCESS) {
            Assert.Empty(children!);
        } else {
            Assert.Equal(ERROR_PATH_NOT_FOUND, error);
        }
    }

    [Fact]
    public void GetFirstChildAndGetNextSiblingVisitEveryChildOnce() {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();
        string[] names = ["n1", "n2", "n3", "n4", "n5"];
        foreach (var name in names) {
            fixture.StoreWrite($"{path.Path}/{name}", name);
        }

        var visited = new List<string>();
        var (error, current) = session.GetFirstChild(path.Path);
        Assert.Equal(ERROR_SUCCESS, error);
        while (!string.IsNullOrEmpty(current)) {
            Assert.True(visited.Count <= names.Length, $"The walk did not end after {visited.Count} children");
            visited.Add(current);
            (error, current) = session.GetNextSibling(current);
            Assert.Equal(ERROR_SUCCESS, error);
        }

        Assert.Equal(
            names.Select(name => $"{path.Path}/{name}").Order(StringComparer.Ordinal),
            visited.Order(StringComparer.Ordinal));
    }

    [Fact]
    public void GetFirstChildOfALeafReturnsAnEmptyString() {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();
        fixture.StoreWrite(path.Path, "leaf");

        var (error, child) = session.GetFirstChild(path.Path);
        if (error == ERROR_SUCCESS) {
            Assert.Equal("", child);
        } else {
            Assert.Equal(ERROR_PATH_NOT_FOUND, error);
        }
    }

    [Fact]
    public void GetNextSiblingOfAMissingNameReturnsNoChildName() {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();
        string[] names = ["s1", "s2", "s3"];
        foreach (var name in names) {
            fixture.StoreWrite($"{path.Path}/{name}", name);
        }

        var (error, sibling) = session.GetNextSibling($"{path.Path}/does-not-exist");
        if (error == ERROR_SUCCESS) {
            Assert.Equal("", sibling);
        }
        fixture.AssertHealthy();
    }

    [Fact]
    public void CommittedTransactionPublishesItsWrites() {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();

        Assert.Equal(ERROR_SUCCESS, session.StartTransaction());
        Assert.Equal(ERROR_SUCCESS, session.SetValue(path.Path, "in transaction"));
        Assert.Equal((int)ERROR_FILE_NOT_FOUND, fixture.StoreRead(path.Path).Error);
        Assert.Equal("in transaction", session.GetValue(path.Path).Value);
        Assert.Equal(ERROR_SUCCESS, session.CommitTransaction());

        Assert.Equal(Encoding.ASCII.GetBytes("in transaction"), fixture.StoreRead(path.Path).Value);
    }

    [Fact]
    public void AbortedTransactionDiscardsItsWrites() {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();

        Assert.Equal(ERROR_SUCCESS, session.StartTransaction());
        Assert.Equal(ERROR_SUCCESS, session.SetValue(path.Path, "discarded"));
        Assert.Equal(ERROR_SUCCESS, session.AbortTransaction());

        Assert.Equal((int)ERROR_FILE_NOT_FOUND, fixture.StoreRead(path.Path).Error);
    }

    [Fact]
    public void TransactionMethodsOutOfSequenceFail() {
        using var session = fixture.OpenSession();

        Assert.NotEqual(ERROR_SUCCESS, session.CommitTransaction());
        Assert.NotEqual(ERROR_SUCCESS, session.AbortTransaction());
        Assert.Equal(ERROR_SUCCESS, session.StartTransaction());
        Assert.NotEqual(ERROR_SUCCESS, session.StartTransaction());
        Assert.Equal(ERROR_SUCCESS, session.AbortTransaction());
        Assert.NotEqual(ERROR_SUCCESS, session.AbortTransaction());
    }

    [Fact]
    public void EndSessionDuringATransactionDiscardsItsWrites() {
        using var path = fixture.GetTempStorePath();
        using (var session = fixture.OpenSession()) {
            Assert.Equal(ERROR_SUCCESS, session.StartTransaction());
            Assert.Equal(ERROR_SUCCESS, session.SetValue(path.Path, "discarded"));
            Assert.Equal(ERROR_SUCCESS, session.End());
        }

        Assert.Equal((int)ERROR_FILE_NOT_FOUND, fixture.StoreRead(path.Path).Error);
    }

    [Fact]
    public void LogAcceptsAMessage() {
        using var session = fixture.OpenSession();

        Assert.Equal(ERROR_SUCCESS, session.Log($"xenplus-tests WMI log {Guid.NewGuid():N}"));
    }

    [Fact]
    public void UnknownMethodIdsAreRejected() {
        var baseInstanceName = fixture.RequireBaseInstanceName();
        using var session = fixture.OpenSession();
        using var baseBlock = XenIfaceWmiBlock.Open(XenIfaceWmiGuids.XenStoreBase, WMIGUID_EXECUTE);

        Assert.Equal(ERROR_WMI_ITEMID_NOT_FOUND, session.Call((XenStoreSessionMethod)99, []).Error);
        Assert.Equal(ERROR_WMI_ITEMID_NOT_FOUND, baseBlock.Execute(baseInstanceName, 2, [], 16).Error);
    }

    [Theory]
    [InlineData(XenStoreSessionMethod.GetValue)]
    [InlineData(XenStoreSessionMethod.SetWatch)]
    [InlineData(XenStoreSessionMethod.StartTransaction)]
    [InlineData(XenStoreSessionMethod.EndSession)]
    public void MethodsOnAnUnknownSessionInstanceFail(XenStoreSessionMethod method) {
        var baseInstanceName = fixture.RequireBaseInstanceName();
        using var block = XenIfaceWmiBlock.Open(XenIfaceWmiGuids.XenStoreSession, WMIGUID_EXECUTE);
        var unknown = $"{baseInstanceName}\\Session_xenplus-tests-missing-{Guid.NewGuid():N}_0";

        var result = block.Execute(unknown, (uint)method, WmiData.Counted("data/xenplus-tests/unused"), 4096);
        AssertInstanceNotFound(result.Error);
    }

    [Fact]
    public void WatchRaisesAnEventCarryingThePathUntilRemoved() {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();
        using var sink = XenIfaceWmiEventSink.Register(XenIfaceWmiGuids.XenStoreWatchEvent);

        Assert.Equal(ERROR_SUCCESS, session.SetWatch(path.Path));
        sink.WaitFor(path.Path, WatchEventTimeout);
        sink.Drain();

        fixture.StoreWrite(path.Path, "first");
        Assert.True(sink.WaitFor(path.Path, WatchEventTimeout), "No watch event after the watched node changed");

        Assert.Equal(ERROR_SUCCESS, session.RemoveWatch(path.Path));
        Thread.Sleep(NoWatchEventTimeout);
        sink.Drain();
        fixture.StoreWrite(path.Path, "second");
        Assert.False(sink.WaitFor(path.Path, NoWatchEventTimeout), "A removed watch still raised an event");
    }

    [Fact]
    public void EndSessionStopsItsWatches() {
        using var path = fixture.GetTempStorePath();
        using var sink = XenIfaceWmiEventSink.Register(XenIfaceWmiGuids.XenStoreWatchEvent);
        using (var session = fixture.OpenSession()) {
            Assert.Equal(ERROR_SUCCESS, session.SetWatch(path.Path));
            sink.WaitFor(path.Path, WatchEventTimeout);
            Assert.Equal(ERROR_SUCCESS, session.End());
        }

        Thread.Sleep(NoWatchEventTimeout);
        sink.Drain();
        fixture.StoreWrite(path.Path, "after end");
        Assert.False(sink.WaitFor(path.Path, NoWatchEventTimeout), "An ended session's watch still raised an event");
    }

    [Fact]
    public void WatchCountPerSessionIsBounded() {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();

        for (var index = 0; index < MaxWatchesPerSession; index++) {
            Assert.Equal(ERROR_SUCCESS, session.SetWatch($"{path.Path}/w{index}"));
        }
        Assert.NotEqual(ERROR_SUCCESS, session.SetWatch($"{path.Path}/w{MaxWatchesPerSession}"));

        Assert.Equal(ERROR_SUCCESS, session.RemoveWatch($"{path.Path}/w0"));
        Thread.Sleep(NoWatchEventTimeout);
        Assert.Equal(ERROR_SUCCESS, session.SetWatch($"{path.Path}/w{MaxWatchesPerSession}"));
    }
}
