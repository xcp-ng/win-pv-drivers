using System.Collections.Concurrent;
using System.ComponentModel;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Security;
using System.Security.AccessControl;
using System.Security.Principal;
using System.Text;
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

    static readonly TimeSpan WatchEventTimeout = TimeSpan.FromSeconds(5);
    static readonly TimeSpan ListenerStartTimeout = TimeSpan.FromSeconds(60);
    static readonly TimeSpan CimListenTime = TimeSpan.FromSeconds(5);
    static readonly TimeSpan ListenerExitTimeout = TimeSpan.FromSeconds(30);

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

    [Fact(Explicit = true)]
    [Trait("Issue", "WmiWatchEventLeak")]
    public void StandardUserDoesNotReceiveWatchEventsThroughTheWmiService() {
        fixture.RequireBaseInstanceName();
        using var session = fixture.OpenSession();
        using var path = fixture.GetTempStorePath();
        Assert.Equal(ERROR_SUCCESS, session.SetWatch(path.Path));
        using var control = XenIfaceWmiEventSink.Register(XenIfaceWmiGuids.XenStoreWatchEvent);
        using var user = TemporaryStandardUser.Create();
        using var lines = new BlockingCollection<string>();
        using var listener = new Process {
            StartInfo = new ProcessStartInfo {
                FileName = Path.Combine(Environment.SystemDirectory, @"WindowsPowerShell\v1.0\powershell.exe"),
                Arguments = "-NoProfile -NonInteractive -ExecutionPolicy Bypass -Command " +
                    "Invoke-Expression $env:XENPLUS_TESTS_CIM_LISTENER",
                Environment = {
                    ["XENPLUS_TESTS_CIM_LISTENER"] = CimWatchListenerScript(path.Path),
                    ["TEMP"] = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows), "Temp"),
                    ["TMP"] = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows), "Temp"),
                },
                UserName = user.Name,
                Domain = Environment.MachineName,
                PasswordInClearText = user.Password,
                WorkingDirectory = Environment.SystemDirectory,
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardInput = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
            },
        };
        listener.OutputDataReceived += (_, line) => {
            if (line.Data != null) {
                lines.Add(line.Data);
            }
        };
        listener.ErrorDataReceived += (_, line) => {
            if (line.Data != null) {
                lines.Add("stderr: " + line.Data);
            }
        };
        listener.Start();
        listener.StandardInput.Close();
        listener.BeginOutputReadLine();
        listener.BeginErrorReadLine();
        var output = new List<string>();
        try {
            var status = WaitForStatus(listener, lines, output, ListenerStartTimeout);
            TestContext.Current.TestOutputHelper?.WriteLine($"Standard user CIM listener: {status}");
            if (status == "missing") {
                Assert.Skip("No XenStoreWatchEvent class is registered in root\\wmi");
            }
            Assert.True(
                status != null,
                $"The standard user CIM listener did not report a status " +
                $"({(listener.HasExited ? $"exit code 0x{listener.ExitCode:X8}" : "still running")}): " +
                string.Join(" | ", output));
            if (status != "ready") {
                return;
            }

            control.Drain();
            fixture.StoreWrite(path.Path, "changed");
            Assert.True(
                control.WaitFor(path.Path, WatchEventTimeout),
                $"Precondition: no watch event for {path.Path} reached an administrator");
            Assert.True(listener.WaitForExit(ListenerExitTimeout), "The standard user CIM listener did not exit");
            listener.WaitForExit();
            while (lines.TryTake(out var line)) {
                output.Add(line);
            }
            var events = output.Where(line => line.StartsWith("event ")).Select(line => line[6..]).ToList();
            TestContext.Current.TestOutputHelper?.WriteLine(
                $"Standard user CIM listener received: {string.Join(", ", events)}");
            Assert.DoesNotContain(path.Path, events);
        } finally {
            if (!listener.HasExited) {
                listener.Kill();
                listener.WaitForExit();
            }
        }
    }

    static string? WaitForStatus(
        Process listener,
        BlockingCollection<string> lines,
        List<string> output,
        TimeSpan timeout) {
        var deadline = DateTime.UtcNow + timeout;
        while (DateTime.UtcNow < deadline) {
            if (!lines.TryTake(out var line, TimeSpan.FromMilliseconds(200))) {
                if (listener.HasExited) {
                    listener.WaitForExit();
                    while (lines.TryTake(out var rest)) {
                        output.Add(rest);
                    }
                    return null;
                }
                continue;
            }
            output.Add(line);
            if (line.StartsWith("status ")) {
                return line[7..];
            }
        }
        return null;
    }

    static string CimWatchListenerScript(string path) {
        return $$"""
            $ErrorActionPreference = 'Stop'
            function Send($line) { [Console]::Out.WriteLine($line); [Console]::Out.Flush() }
            try {
                $class = Get-WmiObject -Namespace root\wmi -List -Class '*XenStoreWatchEvent' | Select-Object -First 1
                if (-not $class) { Send 'status missing'; exit }
                Register-WmiEvent -Namespace root\wmi -Class $class.Name -SourceIdentifier watch
            } catch {
                Send ('status error: ' + $_.Exception.Message)
                exit
            }
            Send 'status ready'
            $deadline = (Get-Date).AddSeconds({{(int)CimListenTime.TotalSeconds}})
            while ((Get-Date) -lt $deadline) {
                $received = Wait-Event -SourceIdentifier watch -Timeout 1
                if ($received) {
                    $id = $received.SourceEventArgs.NewEvent.EventId
                    Remove-Event -EventIdentifier $received.EventIdentifier
                    Send ('event ' + $id)
                    if ($id -eq '{{path.Replace("'", "''")}}') { break }
                }
            }
            """;
    }

    sealed class TemporaryStandardUser : IDisposable {
        public string Name { get; } = $"xpt{Guid.NewGuid():N}"[..12];
        public string Password { get; } = $"Xp!{Guid.NewGuid():N}"[..12] + "9a";

        public static TemporaryStandardUser Create() {
            var user = new TemporaryStandardUser();
            RunNet($"user {user.Name} {user.Password} /add");
            return user;
        }

        public void Dispose() {
            RunNet($"user {Name} /delete");
        }

        static void RunNet(string arguments) {
            using var net = Process.Start(new ProcessStartInfo {
                FileName = Path.Combine(Environment.SystemDirectory, "net.exe"),
                Arguments = arguments,
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardInput = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
            })!;
            net.StandardInput.Close();
            var error = net.StandardError.ReadToEnd();
            net.StandardOutput.ReadToEnd();
            net.WaitForExit();
            Assert.True(net.ExitCode == 0, $"net {arguments.Split(' ')[0]} {arguments.Split(' ')[1]} failed: {error}");
        }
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
