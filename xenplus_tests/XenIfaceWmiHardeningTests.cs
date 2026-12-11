using System.Runtime.InteropServices;

using static XenPlus.XenIfaceWmiNative;

namespace XenPlus;

public enum Utf8ConversionTarget {
    GetValue,
    SetValuePath,
    SetValueValue,
    RemoveValue,
    GetChildren,
    GetFirstChild,
    GetNextSibling,
}

[Collection("XenIfaceWmi")]
[Trait("Category", "XenIface")]
[Trait("Category", "XenIfaceWmi")]
[Trait("Category", "XenIfaceWmiHardening")]
public class XenIfaceWmiHardeningTests(XenIfaceWmiFixture fixture) {
    const char CjkIdeograph = '\u4e00';
    const int MaximumUnicodeStringLength = 32767;
    const string RawUtf8Variable = "XENIFACE_WMI_RAW_UTF8_BASE";

    static byte[] Utf16(string value) {
        return MemoryMarshal.AsBytes(value.AsSpan()).ToArray();
    }

    static (XenStoreSessionMethod Method, byte[] Input) BuildUtf8Call(
        Utf8ConversionTarget target,
        string text,
        string validPath) {

        return target switch {
            Utf8ConversionTarget.GetValue => (XenStoreSessionMethod.GetValue, WmiData.Counted(text)),
            Utf8ConversionTarget.SetValuePath => (
                XenStoreSessionMethod.SetValue,
                WmiData.Join(WmiData.Counted(text), WmiData.Counted("value"))),
            Utf8ConversionTarget.SetValueValue => (
                XenStoreSessionMethod.SetValue,
                WmiData.Join(WmiData.Counted(validPath), WmiData.Counted(text))),
            Utf8ConversionTarget.RemoveValue => (XenStoreSessionMethod.RemoveValue, WmiData.Counted(text)),
            Utf8ConversionTarget.GetChildren => (XenStoreSessionMethod.GetChildren, WmiData.Counted(text)),
            Utf8ConversionTarget.GetFirstChild => (XenStoreSessionMethod.GetFirstChild, WmiData.Counted(text)),
            Utf8ConversionTarget.GetNextSibling => (XenStoreSessionMethod.GetNextSibling, WmiData.Counted(text)),
            _ => throw new ArgumentOutOfRangeException(nameof(target)),
        };
    }

    public static TheoryData<Utf8ConversionTarget, int> Utf8SizeCases() {
        var cases = new TheoryData<Utf8ConversionTarget, int>();
        foreach (var target in Enum.GetValues<Utf8ConversionTarget>()) {
            foreach (var count in new[] { 21844, 21845, 21846, MaximumUnicodeStringLength }) {
                cases.Add(target, count);
            }
        }
        return cases;
    }

    [Theory]
    [Trait("Issue", "Utf8LengthOverflow")]
    [MemberData(nameof(Utf8SizeCases))]
    public void StringsWhoseUtf8FormExceeds64KAreRejected(Utf8ConversionTarget target, int count) {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();
        var (method, input) = BuildUtf8Call(target, new string(CjkIdeograph, count), path.Path);

        var result = session.Call(method, input);

        Assert.NotEqual(ERROR_SUCCESS, result.Error);
        Assert.Equal((int)ERROR_FILE_NOT_FOUND, fixture.StoreRead(path.Path).Error);
        fixture.AssertHealthy();
    }

    [Fact]
    [Trait("Issue", "Utf8LengthOverflow")]
    public void Utf8OverflowIsRejectedForAnUnknownSessionInstance() {
        var baseInstanceName = fixture.RequireBaseInstanceName();
        using var block = XenIfaceWmiBlock.Open(XenIfaceWmiGuids.XenStoreSession, WMIGUID_EXECUTE);
        var unknown = $"{baseInstanceName}\\Session_xenplus-tests-missing-{Guid.NewGuid():N}_0";

        var result = block.Execute(
            unknown,
            (uint)XenStoreSessionMethod.GetValue,
            WmiData.Counted(new string(CjkIdeograph, 21846)),
            4096);

        Assert.NotEqual(ERROR_SUCCESS, result.Error);
        fixture.AssertHealthy();
    }

    public static TheoryData<int, int> MalformedAddSessionLengths => new() {
        { 0xFFFE, 4 },
        { 0xFFFF, 4 },
        { 0xFFFE, 0 },
        { 0xFFFF, 0 },
        { 3, 4 },
        { 1, 0 },
        { 100, 4 },
    };

    [Theory]
    [Trait("Issue", "WmiStringLengthWrap")]
    [MemberData(nameof(MalformedAddSessionLengths))]
    public void AddSessionRejectsMalformedStringLengths(int prefix, int bodyLength) {
        fixture.RequireBaseInstanceName();
        var before = fixture.QuerySessions();
        try {
            var body = Utf16(new string('A', bodyLength / 2));
            var result = fixture.AddSessionRaw(WmiData.CountedRaw((ushort)prefix, body));

            Assert.NotEqual(ERROR_SUCCESS, result.Error);
            var known = before.Select(session => session.SessionId).ToHashSet();
            Assert.DoesNotContain(fixture.QuerySessions(), session => !known.Contains(session.SessionId));
        } finally {
            fixture.EndSessionsCreatedSince(before);
        }
        fixture.AssertHealthy();
    }

    static readonly XenStoreSessionMethod[] StringSessionMethods = [
        XenStoreSessionMethod.GetValue,
        XenStoreSessionMethod.GetChildren,
        XenStoreSessionMethod.SetValue,
        XenStoreSessionMethod.SetWatch,
        XenStoreSessionMethod.RemoveWatch,
        XenStoreSessionMethod.RemoveValue,
        XenStoreSessionMethod.Log,
        XenStoreSessionMethod.GetFirstChild,
        XenStoreSessionMethod.GetNextSibling,
    ];

    public static TheoryData<XenStoreSessionMethod> StringSessionMethodCases() => new(StringSessionMethods);

    public static TheoryData<XenStoreSessionMethod, int> WrappingSessionStringCases() {
        var cases = new TheoryData<XenStoreSessionMethod, int>();
        foreach (var method in StringSessionMethods) {
            cases.Add(method, 0xFFFE);
            cases.Add(method, 0xFFFF);
        }
        return cases;
    }

    [Theory]
    [Trait("Issue", "WmiStringLengthWrap")]
    [MemberData(nameof(WrappingSessionStringCases))]
    public void SessionMethodsRejectAWrappingStringLength(XenStoreSessionMethod method, int prefix) {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();
        fixture.StoreWrite($"{path.Path}/child", "1");
        var input = WmiData.CountedRaw((ushort)prefix, Utf16(path.Path));

        var result = session.Call(method, input);

        Assert.NotEqual(ERROR_SUCCESS, result.Error);
        fixture.AssertHealthy();
    }

    [Theory]
    [Trait("Issue", "WmiStringLengthWrap")]
    [MemberData(nameof(StringSessionMethodCases))]
    public void SessionMethodsRejectAnOddStringLength(XenStoreSessionMethod method) {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();
        fixture.StoreWrite($"{path.Path}/child", "1");
        var body = Utf16(path.Path);
        var input = WmiData.CountedRaw((ushort)(body.Length - 1), body);

        var result = session.Call(method, input);

        Assert.NotEqual(ERROR_SUCCESS, result.Error);
        fixture.AssertHealthy();
    }

    [Theory]
    [Trait("Issue", "WmiStringLengthWrap")]
    [InlineData(0xFFFE)]
    [InlineData(0xFFFF)]
    [InlineData(3)]
    [InlineData(200)]
    public void SetValueRejectsAMalformedValueLength(int prefix) {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();
        var input = WmiData.Join(WmiData.Counted(path.Path), WmiData.CountedRaw((ushort)prefix, Utf16("value")));

        var result = session.Call(XenStoreSessionMethod.SetValue, input);

        Assert.NotEqual(ERROR_SUCCESS, result.Error);
        Assert.Equal((int)ERROR_FILE_NOT_FOUND, fixture.StoreRead(path.Path).Error);
        fixture.AssertHealthy();
    }

    [Fact]
    [Trait("Issue", "WmiOutputSizeTruncation")]
    public void GetChildrenLargerThan64KFailsCleanlyOrReturnsEveryChild() {
        const int ChildCount = 150;
        using var session = fixture.OpenSession();
        using var root = fixture.GetTempStorePath();
        var parent = $"{root.Path}/{new string('p', 250)}";
        var names = Enumerable.Range(0, ChildCount).Select(index => $"c{index:D3}").ToArray();
        foreach (var name in names) {
            fixture.StoreWrite($"{parent}/{name}", "1");
        }
        var driverEstimate = names.Sum(name => 2 * parent.Length + sizeof(char) + sizeof(ushort) + 2 * name.Length);
        Assert.True(driverEstimate > 70000, $"Precondition: the child list needs {driverEstimate} bytes");
        var input = WmiData.Counted(parent);

        var small = session.Call(XenStoreSessionMethod.GetChildren, input, 16384);
        Assert.NotEqual(ERROR_SUCCESS, small.Error);

        var full = session.CallGrowing(XenStoreSessionMethod.GetChildren, input);
        if (full.Succeeded) {
            Assert.Equal(
                names.Select(name => $"{parent}/{name}").Order(StringComparer.Ordinal),
                XenIfaceWmiSession.ParseChildren(full.Output).Order(StringComparer.Ordinal));
        } else {
            Assert.NotEqual(ERROR_INSUFFICIENT_BUFFER, full.Error);
        }
        fixture.AssertHealthy();
    }

    [Theory]
    [Trait("Issue", "WmiOutputSizeTruncation")]
    [InlineData(-1)]
    [InlineData(0)]
    [InlineData(1)]
    public void SessionWithAMaximalInstanceNameDoesNotBreakEnumeration(int delta) {
        string instancePrefix;
        using (var probe = fixture.OpenSession()) {
            instancePrefix = probe.InstanceName[..probe.InstanceName.LastIndexOf("\\Session_", StringComparison.Ordinal)];
        }
        var unique = Guid.NewGuid().ToString("N");
        var idLength = MaximumUnicodeStringLength - instancePrefix.Length - "\\Session_".Length - "_0".Length + delta;
        var stringId = unique + new string('x', idLength - unique.Length);
        var instanceName = $"{instancePrefix}\\Session_{stringId}_0";
        Assert.Equal(MaximumUnicodeStringLength + delta, instanceName.Length);

        var before = fixture.QuerySessions();
        var add = fixture.AddSessionRaw(WmiData.Counted(stringId));
        try {
            if (add.Succeeded) {
                var sessionId = WmiData.ReadUInt32(add.Output, 0);
                using var block = XenIfaceWmiBlock.Open(XenIfaceWmiGuids.XenStoreSession, WMIGUID_QUERY);
                var error = block.TryQueryAll(out var instances);
                if (error == ERROR_SUCCESS) {
                    var ours = Assert.Single(
                        instances.Select(WmiData.ParseSession),
                        session => session.SessionId == sessionId);
                    Assert.Equal(stringId, ours.StringId);
                    Assert.Equal(instanceName, ours.InstanceName);
                } else {
                    Assert.NotEqual(ERROR_INSUFFICIENT_BUFFER, error);
                }
            }
        } finally {
            if (add.Succeeded) {
                using var block = XenIfaceWmiBlock.Open(XenIfaceWmiGuids.XenStoreSession, WMIGUID_EXECUTE);
                block.Execute(instanceName, (uint)XenStoreSessionMethod.EndSession, [], 0);
            }
            fixture.EndSessionsCreatedSince(before);
        }
        fixture.AssertHealthy();
    }

    [Fact]
    [Trait("Issue", "UnicodeConversionOverread")]
    public void TrailingHighSurrogateDoesNotConsumeBytesPastTheString() {
        using var session = fixture.OpenSession();
        using var root = fixture.GetTempStorePath();
        var outcomes = new List<string>();

        foreach (ushort tail in new ushort[] { 0xDE00, 0xDF3F }) {
            var path = $"{root.Path}/t{tail:x4}";
            var tailBytes = new byte[sizeof(ushort)];
            System.Buffers.Binary.BinaryPrimitives.WriteUInt16LittleEndian(tailBytes, tail);
            var input = WmiData.Join(WmiData.Counted(path), WmiData.Counted("abc\uD83D"), tailBytes);

            var result = session.Call(XenStoreSessionMethod.SetValue, input);

            var stored = fixture.StoreRead(path);
            outcomes.Add(result.Succeeded ? Convert.ToHexString(stored.Value ?? []) : "rejected");
        }

        Assert.True(
            outcomes[0] == outcomes[1],
            $"The stored value depends on the bytes after the string: {outcomes[0]} vs {outcomes[1]}");
        fixture.AssertHealthy();
    }

    public static TheoryData<string, string> UnpairedSurrogateCases => new() {
        { "a\uD83Db", "61EFBFBD62" },
        { "a\uDE00b", "61EFBFBD62" },
        { "a\uDE00\uD83Db", "61EFBFBDEFBFBD62" },
        { "a\uD83D", "61EFBFBD" },
        { "a\uD83D\uDE00b", "61F09F988062" },
    };

    [Theory]
    [Trait("Issue", "UnicodeConversionOverread")]
    [MemberData(nameof(UnpairedSurrogateCases))]
    public void UnpairedSurrogatesAreStoredAsReplacementCharacters(string value, string expectedUtf8) {
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();

        Assert.Equal(ERROR_SUCCESS, session.SetValue(path.Path, value));

        var stored = fixture.StoreRead(path.Path);
        Assert.Equal(0, stored.Error);
        Assert.Equal(expectedUtf8, Convert.ToHexString(stored.Value!));
        fixture.AssertHealthy();
    }

    public static TheoryData<string> TruncatedUtf8Leaves => ["lead2", "lead3", "lead4"];

    // Needs values that end in an incomplete UTF-8 sequence, which no guest-side write path can store.
    // From dom0, write the leaves under /local/domain/$DOMID/$BASE, give the guest ownership with
    // xenstore-chmod ... n$DOMID, and set XENIFACE_WMI_RAW_UTF8_BASE to $BASE in the guest.
    [Theory]
    [Trait("Issue", "UnicodeConversionOverread")]
    [Trait("Requires", "Dom0")]
    [MemberData(nameof(TruncatedUtf8Leaves))]
    public void GetValueDoesNotReadPastATruncatedUtf8Sequence(string leaf) {
        var basePath = Environment.GetEnvironmentVariable(RawUtf8Variable);
        if (string.IsNullOrWhiteSpace(basePath)) {
            Assert.Skip(
                $"Set {RawUtf8Variable} to a guest-relative path; from dom0 write its children lead2, lead3 and " +
                "lead4 as 'abc' followed by one 0xC3, 0xE4 or 0xF0 byte, e.g. " +
                "xenstore-write /local/domain/$DOMID/$BASE/lead3 \"$(printf 'abc\\xe4')\"");
        }
        var path = $"{basePath}/{leaf}";
        var raw = fixture.StoreRead(path);
        if (raw.Error != 0) {
            Assert.Skip($"{path} is missing (error {raw.Error}); dom0 must write it first");
        }
        var rawValue = raw.Value!;
        Assert.True(
            rawValue.Length == 4 && rawValue[..3].SequenceEqual("abc"u8.ToArray()) && rawValue[3] >= 0xC0,
            $"Precondition: {path} must hold 'abc' and one UTF-8 lead byte; it holds {Convert.ToHexString(rawValue)}");
        using var session = fixture.OpenSession();

        var (error, value) = session.GetValue(path);

        if (error == ERROR_SUCCESS) {
            Assert.StartsWith("abc", value, StringComparison.Ordinal);
            Assert.True(value!.Length <= rawValue.Length, $"GetValue returned {value.Length} characters for 4 bytes");
        }
        fixture.AssertHealthy();
    }
}
