using Microsoft.Win32.SafeHandles;

namespace XenPlus.XenIface;

sealed class IoctlHandle : IDisposable {
    readonly SafeFileHandle _handle;

    IoctlHandle(SafeFileHandle handle, string path) {
        _handle = handle;
        Path = path;
    }

    public string Path { get; }

    public SafeFileHandle SafeHandle {
        get {
            return _handle;
        }
    }

    /// <summary>Takes ownership of the supplied safe handle.</summary>
    public static IoctlHandle FromSafeHandle(SafeFileHandle handle, string path) {
        return new(handle, path);
    }

    public static IoctlHandle Open(string devicePath) {
        return new(File.OpenHandle(
            devicePath,
            FileMode.Open,
            FileAccess.ReadWrite,
            FileShare.ReadWrite,
            FileOptions.Asynchronous), devicePath);
    }

    /// <summary>Opens a second, independent file object on the same device.</summary>
    public IoctlHandle OpenAnother() {
        return Open(Path);
    }

    /// <summary>Starts one raw overlapped IOCTL request.</summary>
    /// <param name="writeInput">Initializes the request-owned native input buffer synchronously before submission.
    /// If null, the zeroed buffer is submitted unchanged.</param>
    /// <param name="writeOutput">Optionally seeds output storage before submission, for canary checks.</param>
    public PendingIoctl Ioctl(
        uint ioctl,
        int inputLength,
        int outputLength,
        Action<nint>? writeInput = null,
        Action<nint>? writeOutput = null) {
        return new(_handle, ioctl, inputLength, outputLength, writeInput, writeOutput);
    }

    public void Dispose() {
        _handle.Dispose();
    }
}
