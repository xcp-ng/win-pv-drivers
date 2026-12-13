using System.Runtime.InteropServices;
using Windows.Win32;
using Windows.Win32.Foundation;
using Windows.Win32.System.Diagnostics.Etw;

namespace XenPlus.XenIface.Wmi;

static unsafe partial class NativeMethods {
    public const uint WMIGUID_QUERY = PInvokeT.WMIGUID_QUERY;
    public const uint WMIGUID_NOTIFICATION = PInvokeT.WMIGUID_NOTIFICATION;
    public const uint WMIGUID_EXECUTE = PInvokeT.WMIGUID_EXECUTE;

    public const uint NOTIFICATION_CALLBACK_DIRECT = 0x00000004;

    public const uint WNODE_FLAG_ALL_DATA = PInvokeT.WNODE_FLAG_ALL_DATA;
    public const uint WNODE_FLAG_SINGLE_INSTANCE = PInvokeT.WNODE_FLAG_SINGLE_INSTANCE;
    public const uint WNODE_FLAG_FIXED_INSTANCE_SIZE = PInvokeT.WNODE_FLAG_FIXED_INSTANCE_SIZE;
    public const uint WNODE_FLAG_ANSI_INSTANCENAMES = PInvokeT.WNODE_FLAG_ANSI_INSTANCENAMES;

    public static readonly int WNODE_HEADER_SIZE = sizeof(WNODE_HEADER);
    public static readonly int WNODE_HEADER_LINKAGE =
        Offset<WNODE_HEADER>(nameof(WNODE_HEADER.Anonymous1)) +
        Offset<WNODE_HEADER._Anonymous1_e__Union._Anonymous_e__Struct>(
            nameof(WNODE_HEADER._Anonymous1_e__Union._Anonymous_e__Struct.Linkage));
    public static readonly int WNODE_HEADER_FLAGS = Offset<WNODE_HEADER>(nameof(WNODE_HEADER.Flags));

    public static readonly int WNODE_ALL_DATA_DATA_BLOCK_OFFSET =
        Offset<WNODE_ALL_DATA>(nameof(WNODE_ALL_DATA.DataBlockOffset));
    public static readonly int WNODE_ALL_DATA_INSTANCE_COUNT =
        Offset<WNODE_ALL_DATA>(nameof(WNODE_ALL_DATA.InstanceCount));
    public static readonly int WNODE_ALL_DATA_OFFSET_INSTANCE_NAME_OFFSETS =
        Offset<WNODE_ALL_DATA>(nameof(WNODE_ALL_DATA.OffsetInstanceNameOffsets));
    public static readonly int WNODE_ALL_DATA_FIXED_INSTANCE_SIZE =
        Offset<WNODE_ALL_DATA>(nameof(WNODE_ALL_DATA.Anonymous));
    public static readonly int WNODE_ALL_DATA_OFFSET_INSTANCE_DATA_AND_LENGTH =
        Offset<WNODE_ALL_DATA>(nameof(WNODE_ALL_DATA.Anonymous));

    public static readonly int WNODE_SINGLE_INSTANCE_OFFSET_INSTANCE_NAME =
        Offset<WNODE_SINGLE_INSTANCE>(nameof(WNODE_SINGLE_INSTANCE.OffsetInstanceName));
    public static readonly int WNODE_SINGLE_INSTANCE_DATA_BLOCK_OFFSET =
        Offset<WNODE_SINGLE_INSTANCE>(nameof(WNODE_SINGLE_INSTANCE.DataBlockOffset));
    public static readonly int WNODE_SINGLE_INSTANCE_SIZE_DATA_BLOCK =
        Offset<WNODE_SINGLE_INSTANCE>(nameof(WNODE_SINGLE_INSTANCE.SizeDataBlock));

    public const uint ERROR_SUCCESS = (uint)WIN32_ERROR.ERROR_SUCCESS;
    public const uint ERROR_FILE_NOT_FOUND = (uint)WIN32_ERROR.ERROR_FILE_NOT_FOUND;
    public const uint ERROR_PATH_NOT_FOUND = (uint)WIN32_ERROR.ERROR_PATH_NOT_FOUND;
    public const uint ERROR_ACCESS_DENIED = (uint)WIN32_ERROR.ERROR_ACCESS_DENIED;
    public const uint ERROR_INSUFFICIENT_BUFFER = (uint)WIN32_ERROR.ERROR_INSUFFICIENT_BUFFER;
    public const uint ERROR_WMI_GUID_NOT_FOUND = (uint)WIN32_ERROR.ERROR_WMI_GUID_NOT_FOUND;
    public const uint ERROR_WMI_INSTANCE_NOT_FOUND = (uint)WIN32_ERROR.ERROR_WMI_INSTANCE_NOT_FOUND;
    public const uint ERROR_WMI_ITEMID_NOT_FOUND = (uint)WIN32_ERROR.ERROR_WMI_ITEMID_NOT_FOUND;

    static int Offset<T>(string field) where T : unmanaged {
        return (int)Marshal.OffsetOf<T>(field);
    }

    [LibraryImport("advapi32.dll")]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    public static partial uint WmiOpenBlock(Guid* guid, uint desiredAccess, nint* dataBlockHandle);

    [LibraryImport("advapi32.dll")]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    public static partial uint WmiCloseBlock(nint dataBlockHandle);

    [LibraryImport("advapi32.dll")]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    public static partial uint WmiQueryAllDataW(nint dataBlockHandle, uint* bufferSize, void* buffer);

    [LibraryImport("advapi32.dll")]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    public static partial uint WmiQuerySingleInstanceW(
        nint dataBlockHandle,
        char* instanceName,
        uint* bufferSize,
        void* buffer);

    [LibraryImport("advapi32.dll")]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    public static partial uint WmiExecuteMethodW(
        nint methodDataBlockHandle,
        char* methodInstanceName,
        uint methodId,
        uint inputValueBufferSize,
        void* inputValueBuffer,
        uint* outputBufferSize,
        void* outputBuffer);

    [LibraryImport("advapi32.dll")]
    [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
    public static partial uint WmiNotificationRegistrationW(
        Guid* guid,
        byte enable,
        void* deliveryInfo,
        nuint deliveryContext,
        uint flags);
}
