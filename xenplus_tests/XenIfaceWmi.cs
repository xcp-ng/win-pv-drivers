using System.Buffers.Binary;
using System.Collections.Concurrent;
using System.ComponentModel;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

using static XenPlus.XenIfaceWmiNative;

namespace XenPlus;

static class XenIfaceWmiGuids {
    public static readonly Guid XenStoreNodes = new("1D80EB99-A1D6-4492-B62F-8B4549FF0B5E");
    public static readonly Guid XenStoreSession = new("12138A69-97B2-49DD-B9DE-54749AABC789");
    public static readonly Guid XenStoreWatchEvent = new("8C436757-56BA-4273-9E58-CA4E689260E5");
    public static readonly Guid XenStoreBase = new("AB8136BF-8EA7-420D-ADAD-89C83E587925");
}

enum XenStoreBaseMethod : uint {
    AddSession = 1,
}

public enum XenStoreSessionMethod : uint {
    GetValue = 1,
    GetChildren = 2,
    SetValue = 3,
    EndSession = 4,
    SetWatch = 5,
    RemoveWatch = 6,
    RemoveValue = 7,
    Log = 8,
    StartTransaction = 9,
    CommitTransaction = 10,
    AbortTransaction = 11,
    GetFirstChild = 12,
    GetNextSibling = 13,
}

readonly record struct WmiCallResult(uint Error, uint Size, byte[] Output) {
    public bool Succeeded => Error == ERROR_SUCCESS;
}

readonly record struct WmiInstance(string Name, byte[] Data);

readonly record struct WmiSessionInfo(uint SessionId, string StringId, string InstanceName);

static class WmiData {
    public static byte[] Counted(string value) {
        var body = MemoryMarshal.AsBytes(value.AsSpan());
        if (body.Length > ushort.MaxValue) {
            throw new ArgumentException("A counted WMI string holds at most 65535 bytes", nameof(value));
        }
        return CountedRaw((ushort)body.Length, body);
    }

    public static byte[] CountedRaw(ushort prefix, ReadOnlySpan<byte> body) {
        var buffer = new byte[sizeof(ushort) + body.Length];
        BinaryPrimitives.WriteUInt16LittleEndian(buffer, prefix);
        body.CopyTo(buffer.AsSpan(sizeof(ushort)));
        return buffer;
    }

    public static byte[] Join(params byte[][] parts) {
        var output = new List<byte>();
        foreach (var part in parts) {
            if (output.Count % 2 != 0) {
                output.Add(0);
            }
            output.AddRange(part);
        }
        return [.. output];
    }

    public static string ReadCounted(ReadOnlySpan<byte> data, ref int offset) {
        offset = (offset + 1) & ~1;
        if (offset + sizeof(ushort) > data.Length) {
            throw new InvalidDataException($"Counted string length at {offset} is past the {data.Length}-byte buffer");
        }
        var length = BinaryPrimitives.ReadUInt16LittleEndian(data[offset..]);
        offset += sizeof(ushort);
        if (length % 2 != 0) {
            throw new InvalidDataException($"Counted string at {offset - sizeof(ushort)} has odd length {length}");
        }
        if (offset + length > data.Length) {
            throw new InvalidDataException(
                $"Counted string of {length} bytes at {offset} is past the {data.Length}-byte buffer");
        }
        var value = new string(MemoryMarshal.Cast<byte, char>(data.Slice(offset, length)));
        offset += length;
        return value;
    }

    public static string ReadCounted(ReadOnlySpan<byte> data) {
        var offset = 0;
        return ReadCounted(data, ref offset);
    }

    public static uint ReadUInt32(ReadOnlySpan<byte> data, int offset) {
        if (offset < 0 || offset + sizeof(uint) > data.Length) {
            throw new InvalidDataException($"ULONG at {offset} is past the {data.Length}-byte buffer");
        }
        return BinaryPrimitives.ReadUInt32LittleEndian(data[offset..]);
    }

    public static ulong ReadUInt64(ReadOnlySpan<byte> data, int offset) {
        if (offset < 0 || offset + sizeof(ulong) > data.Length) {
            throw new InvalidDataException($"ULONGLONG at {offset} is past the {data.Length}-byte buffer");
        }
        return BinaryPrimitives.ReadUInt64LittleEndian(data[offset..]);
    }

    public static List<WmiInstance> ParseAllData(ReadOnlySpan<byte> buffer) {
        var instances = new List<WmiInstance>();
        var nodeOffset = 0;
        while (true) {
            if (nodeOffset + WNODE_ALL_DATA_FIXED_INSTANCE_SIZE + sizeof(uint) > buffer.Length) {
                throw new InvalidDataException($"WNODE_ALL_DATA at {nodeOffset} is past the {buffer.Length}-byte buffer");
            }
            var node = buffer[nodeOffset..];
            var nodeSize = (int)ReadUInt32(node, 0);
            if (nodeSize < WNODE_HEADER_SIZE || nodeSize > node.Length) {
                throw new InvalidDataException($"WNODE_ALL_DATA at {nodeOffset} has invalid BufferSize {nodeSize}");
            }
            node = node[..nodeSize];

            var flags = ReadUInt32(node, WNODE_HEADER_FLAGS);
            if ((flags & WNODE_FLAG_ALL_DATA) == 0) {
                throw new InvalidDataException($"WNODE at {nodeOffset} is not WNODE_ALL_DATA (flags {flags:x8})");
            }
            if ((flags & WNODE_FLAG_ANSI_INSTANCENAMES) != 0) {
                throw new InvalidDataException("WNODE_ALL_DATA carries ANSI instance names");
            }

            var dataBlockOffset = (int)ReadUInt32(node, WNODE_ALL_DATA_DATA_BLOCK_OFFSET);
            var instanceCount = (int)ReadUInt32(node, WNODE_ALL_DATA_INSTANCE_COUNT);
            var nameOffsets = (int)ReadUInt32(node, WNODE_ALL_DATA_OFFSET_INSTANCE_NAME_OFFSETS);
            if (instanceCount > 0 && nameOffsets == 0) {
                throw new InvalidDataException("WNODE_ALL_DATA has instances but no instance name offsets");
            }

            for (var index = 0; index < instanceCount; index++) {
                var nameOffset = (int)ReadUInt32(node, nameOffsets + index * sizeof(uint));
                var name = ReadCounted(node, ref nameOffset).TrimEnd('\0');

                int dataOffset;
                int dataLength;
                if ((flags & WNODE_FLAG_FIXED_INSTANCE_SIZE) != 0) {
                    dataLength = (int)ReadUInt32(node, WNODE_ALL_DATA_FIXED_INSTANCE_SIZE);
                    dataOffset = dataBlockOffset + index * ((dataLength + 7) & ~7);
                } else {
                    var entry = WNODE_ALL_DATA_OFFSET_INSTANCE_DATA_AND_LENGTH + index * 2 * sizeof(uint);
                    dataOffset = (int)ReadUInt32(node, entry);
                    dataLength = (int)ReadUInt32(node, entry + sizeof(uint));
                }
                if (dataOffset < 0 || dataLength < 0 || dataOffset + dataLength > node.Length) {
                    throw new InvalidDataException(
                        $"Instance {index} data ({dataOffset}, {dataLength}) is past the {node.Length}-byte WNODE");
                }
                instances.Add(new WmiInstance(name, node.Slice(dataOffset, dataLength).ToArray()));
            }

            var linkage = (int)ReadUInt32(node, WNODE_HEADER_LINKAGE);
            if (linkage == 0) {
                return instances;
            }
            nodeOffset += linkage;
        }
    }

    public static byte[] ParseSingleInstanceData(ReadOnlySpan<byte> node) {
        var dataBlockOffset = (int)ReadUInt32(node, WNODE_SINGLE_INSTANCE_DATA_BLOCK_OFFSET);
        var sizeDataBlock = (int)ReadUInt32(node, WNODE_SINGLE_INSTANCE_SIZE_DATA_BLOCK);
        if (dataBlockOffset < 0 || sizeDataBlock < 0 || dataBlockOffset + sizeDataBlock > node.Length) {
            throw new InvalidDataException(
                $"WNODE_SINGLE_INSTANCE data ({dataBlockOffset}, {sizeDataBlock}) is past the {node.Length}-byte WNODE");
        }
        return node.Slice(dataBlockOffset, sizeDataBlock).ToArray();
    }

    public static WmiSessionInfo ParseSession(WmiInstance instance) {
        var sessionId = ReadUInt32(instance.Data, 0);
        var offset = sizeof(uint);
        var stringId = ReadCounted(instance.Data, ref offset);
        return new WmiSessionInfo(sessionId, stringId, instance.Name);
    }
}

sealed unsafe class XenIfaceWmiBlock : IDisposable {
    const int MaximumQueryBufferSize = 16 << 20;
    nint _handle;

    XenIfaceWmiBlock(nint handle) {
        _handle = handle;
    }

    public static uint TryOpen(Guid guid, uint access, out XenIfaceWmiBlock? block) {
        nint handle = 0;
        var error = WmiOpenBlock(&guid, access, &handle);
        block = error == ERROR_SUCCESS ? new XenIfaceWmiBlock(handle) : null;
        return error;
    }

    public static XenIfaceWmiBlock Open(Guid guid, uint access) {
        var error = TryOpen(guid, access, out var block);
        if (error != ERROR_SUCCESS) {
            throw new Win32Exception((int)error, $"WmiOpenBlock({guid}) failed with {error}");
        }
        return block!;
    }

    public WmiCallResult Execute(string instanceName, uint methodId, ReadOnlySpan<byte> input, int outputSize) {
        ObjectDisposedException.ThrowIf(_handle == 0, this);
        ArgumentOutOfRangeException.ThrowIfNegative(outputSize);
        var output = new byte[outputSize];
        var size = (uint)outputSize;
        uint error;
        fixed (char* name = instanceName)
        fixed (byte* inputPointer = input)
        fixed (byte* outputPointer = output) {
            error = WmiExecuteMethodW(
                _handle,
                name,
                methodId,
                (uint)input.Length,
                inputPointer,
                &size,
                outputSize == 0 ? null : outputPointer);
        }
        if (error == ERROR_SUCCESS) {
            Assert.True(size <= (uint)outputSize, $"WMI reported {size} output bytes for a {outputSize}-byte buffer");
            return new WmiCallResult(error, size, output[..(int)size]);
        }
        return new WmiCallResult(error, size, []);
    }

    public WmiCallResult ExecuteGrowing(
        string instanceName,
        uint methodId,
        ReadOnlySpan<byte> input,
        int initialOutputSize = 4096,
        int maximumOutputSize = 1 << 20) {

        var outputSize = initialOutputSize;
        while (true) {
            var result = Execute(instanceName, methodId, input, outputSize);
            if (result.Error != ERROR_INSUFFICIENT_BUFFER || outputSize >= maximumOutputSize) {
                return result;
            }
            outputSize = (int)Math.Min(maximumOutputSize, Math.Max((long)result.Size, (long)outputSize * 2));
        }
    }

    public uint TryQueryAllRaw(out byte[] buffer, int initialSize = 4096) {
        ObjectDisposedException.ThrowIf(_handle == 0, this);
        var size = (uint)initialSize;
        while (true) {
            buffer = new byte[size];
            var requested = size;
            uint error;
            fixed (byte* pointer = buffer) {
                error = WmiQueryAllDataW(_handle, &size, pointer);
            }
            if (error == ERROR_INSUFFICIENT_BUFFER && size > requested && size <= MaximumQueryBufferSize) {
                continue;
            }
            if (error == ERROR_SUCCESS) {
                buffer = buffer[..(int)Math.Min(size, (uint)buffer.Length)];
            }
            return error;
        }
    }

    public uint TryQueryAll(out List<WmiInstance> instances) {
        var error = TryQueryAllRaw(out var buffer);
        instances = error == ERROR_SUCCESS ? WmiData.ParseAllData(buffer) : [];
        return error;
    }

    public List<WmiInstance> QueryAll() {
        var error = TryQueryAll(out var instances);
        if (error != ERROR_SUCCESS) {
            throw new Win32Exception((int)error, "WmiQueryAllDataW failed");
        }
        return instances;
    }

    public uint TryQuerySingle(string instanceName, out byte[] data) {
        ObjectDisposedException.ThrowIf(_handle == 0, this);
        var size = 4096u;
        while (true) {
            var buffer = new byte[size];
            var requested = size;
            uint error;
            fixed (char* name = instanceName)
            fixed (byte* pointer = buffer) {
                error = WmiQuerySingleInstanceW(_handle, name, &size, pointer);
            }
            if (error == ERROR_INSUFFICIENT_BUFFER && size > requested && size <= MaximumQueryBufferSize) {
                continue;
            }
            data = error == ERROR_SUCCESS ?
                WmiData.ParseSingleInstanceData(buffer.AsSpan(0, (int)Math.Min(size, (uint)buffer.Length))) :
                [];
            return error;
        }
    }

    public void Dispose() {
        var handle = Interlocked.Exchange(ref _handle, 0);
        if (handle != 0) {
            WmiCloseBlock(handle);
        }
    }
}

sealed class XenIfaceWmiSession : IDisposable {
    readonly XenIfaceWmiBlock _block;
    bool _ended;

    internal XenIfaceWmiSession(XenIfaceWmiBlock block, WmiSessionInfo info) {
        _block = block;
        SessionId = info.SessionId;
        StringId = info.StringId;
        InstanceName = info.InstanceName;
    }

    public uint SessionId { get; }
    public string StringId { get; }
    public string InstanceName { get; }

    public WmiCallResult Call(XenStoreSessionMethod method, ReadOnlySpan<byte> input, int outputSize = 4096) {
        return _block.Execute(InstanceName, (uint)method, input, outputSize);
    }

    public WmiCallResult CallGrowing(XenStoreSessionMethod method, ReadOnlySpan<byte> input) {
        return _block.ExecuteGrowing(InstanceName, (uint)method, input);
    }

    public uint SetValue(string path, string value) {
        return Call(XenStoreSessionMethod.SetValue, WmiData.Join(WmiData.Counted(path), WmiData.Counted(value))).Error;
    }

    public (uint Error, string? Value) GetValue(string path) {
        var result = CallGrowing(XenStoreSessionMethod.GetValue, WmiData.Counted(path));
        return result.Succeeded ? (result.Error, WmiData.ReadCounted(result.Output)) : (result.Error, null);
    }

    public uint RemoveValue(string path) {
        return Call(XenStoreSessionMethod.RemoveValue, WmiData.Counted(path)).Error;
    }

    public uint SetWatch(string path) {
        return Call(XenStoreSessionMethod.SetWatch, WmiData.Counted(path)).Error;
    }

    public uint RemoveWatch(string path) {
        return Call(XenStoreSessionMethod.RemoveWatch, WmiData.Counted(path)).Error;
    }

    public uint Log(string message) {
        return Call(XenStoreSessionMethod.Log, WmiData.Counted(message)).Error;
    }

    public uint StartTransaction() {
        return Call(XenStoreSessionMethod.StartTransaction, []).Error;
    }

    public uint CommitTransaction() {
        return Call(XenStoreSessionMethod.CommitTransaction, []).Error;
    }

    public uint AbortTransaction() {
        return Call(XenStoreSessionMethod.AbortTransaction, []).Error;
    }

    public (uint Error, string[]? Children) GetChildren(string path) {
        var result = CallGrowing(XenStoreSessionMethod.GetChildren, WmiData.Counted(path));
        if (!result.Succeeded) {
            return (result.Error, null);
        }
        return (result.Error, ParseChildren(result.Output));
    }

    public static string[] ParseChildren(ReadOnlySpan<byte> output) {
        var count = WmiData.ReadUInt32(output, 0);
        var offset = sizeof(uint);
        var children = new string[count];
        for (var index = 0; index < count; index++) {
            children[index] = WmiData.ReadCounted(output, ref offset);
        }
        return children;
    }

    public (uint Error, string? Path) GetFirstChild(string path) {
        var result = CallGrowing(XenStoreSessionMethod.GetFirstChild, WmiData.Counted(path));
        return result.Succeeded ? (result.Error, WmiData.ReadCounted(result.Output)) : (result.Error, null);
    }

    public (uint Error, string? Path) GetNextSibling(string path) {
        var result = CallGrowing(XenStoreSessionMethod.GetNextSibling, WmiData.Counted(path));
        return result.Succeeded ? (result.Error, WmiData.ReadCounted(result.Output)) : (result.Error, null);
    }

    public uint End() {
        var error = Call(XenStoreSessionMethod.EndSession, []).Error;
        if (error == ERROR_SUCCESS) {
            _ended = true;
        }
        return error;
    }

    public void Dispose() {
        if (!_ended) {
            End();
        }
        _block.Dispose();
    }
}

sealed unsafe class XenIfaceWmiEventSink : IDisposable {
    static readonly ConcurrentDictionary<nuint, XenIfaceWmiEventSink> Sinks = new();
    static long _nextContext;

    readonly BlockingCollection<string> _events = [];
    readonly nuint _context;
    Guid _guid;
    bool _registered;

    XenIfaceWmiEventSink(Guid guid) {
        _guid = guid;
        _context = (nuint)Interlocked.Increment(ref _nextContext);
    }

    public static XenIfaceWmiEventSink Register(Guid guid) {
        var sink = new XenIfaceWmiEventSink(guid);
        Sinks[sink._context] = sink;
        uint error;
        fixed (Guid* pointer = &sink._guid) {
            error = WmiNotificationRegistrationW(
                pointer,
                1,
                (delegate* unmanaged[Stdcall]<nint, nuint, void>)&OnNotification,
                sink._context,
                NOTIFICATION_CALLBACK_DIRECT);
        }
        if (error != ERROR_SUCCESS) {
            Sinks.TryRemove(sink._context, out _);
            throw new Win32Exception((int)error, $"WmiNotificationRegistrationW({guid}) failed");
        }
        sink._registered = true;
        return sink;
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvStdcall)])]
    static void OnNotification(nint wnode, nuint context) {
        if (!Sinks.TryGetValue(context, out var sink)) {
            return;
        }
        try {
            var size = (int)*(uint*)wnode;
            var node = new ReadOnlySpan<byte>((void*)wnode, size);
            var flags = WmiData.ReadUInt32(node, WNODE_HEADER_FLAGS);
            if ((flags & WNODE_FLAG_SINGLE_INSTANCE) == 0) {
                sink._events.Add($"<unexpected WNODE flags {flags:x8}>");
                return;
            }
            sink._events.Add(WmiData.ReadCounted(WmiData.ParseSingleInstanceData(node)));
        } catch (Exception error) {
            sink._events.TryAdd($"<undecodable event: {error.Message}>");
        }
    }

    public void Drain() {
        while (_events.TryTake(out _)) {
        }
    }

    public bool WaitFor(string eventId, TimeSpan timeout) {
        var deadline = DateTime.UtcNow + timeout;
        while (true) {
            var remaining = deadline - DateTime.UtcNow;
            if (remaining <= TimeSpan.Zero) {
                return false;
            }
            if (_events.TryTake(out var received, remaining)) {
                Assert.False(received.StartsWith('<'), $"Received a malformed watch event: {received}");
                if (received == eventId) {
                    return true;
                }
            }
        }
    }

    public void Dispose() {
        if (_registered) {
            fixed (Guid* pointer = &_guid) {
                WmiNotificationRegistrationW(
                    pointer,
                    0,
                    (delegate* unmanaged[Stdcall]<nint, nuint, void>)&OnNotification,
                    _context,
                    NOTIFICATION_CALLBACK_DIRECT);
            }
            _registered = false;
        }
        Sinks.TryRemove(_context, out _);
    }
}
