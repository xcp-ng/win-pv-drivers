using System.ComponentModel;
using System.Diagnostics;
using System.Diagnostics.CodeAnalysis;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Web;
using Windows.Win32;
using Windows.Win32.Foundation;
using Windows.Win32.System.Ole;
using Windows.Win32.UI.Shell;
using Windows.Win32.UI.WindowsAndMessaging;

namespace XenPlus;

sealed class MainWindow() : Window(typeof(MainWindow).FullName!, "xenplus_session main window") {
    const int MaxClipboardSize = 100000;
    const int NotifyIconId = 1;

    const int ClipboardOpenAttempts = 10;
    static readonly TimeSpan ClipboardOpenRetryDelay = TimeSpan.FromMilliseconds(50);

    readonly Lazy<AppConfig> _config = new();
    readonly SessionPolicyService _policy = new();

    readonly ClipboardPipe _pipe = new();
    readonly CancellationTokenSource _cts = new();
    readonly SemaphoreSlim _clipboardUpdateLock = new(1, 1);

    /// <remarks>
    /// for async tasks
    /// </remarks>
    readonly ReferenceCount _active = new();

    /// <remarks>
    /// interlocked
    /// </remarks>
    bool _posted = false;

    bool _listened = false;

    /// <summary>
    /// Was the last clipboard sequence number due to our own setting?
    /// </summary>
    uint _lastSeq = 0;

    bool _hasTrayIcon = false;
    uint _taskbarCreatedMessage = 0;
    readonly Lazy<DestroyMenuSafeHandle> _trayMenu = new(() => Resources.LoadMenu(Resources.TrayMenu));

    bool _showingAbout = false;

    bool _closing = false;

    HMENU GetSubMenu(SafeHandleReferenceScope menuScope, int index) {
        var result = PInvoke.GetSubMenu((HMENU)menuScope.Handle, index);
        if (result == HMENU.Null) {
            throw new Win32Exception(nameof(PInvoke.GetSubMenu));
        }
        return result;
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    static ushort LOWORD(WPARAM value) => (ushort)(value & 0xffff);
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    static ushort HIWORD(WPARAM value) => (ushort)((value >> 16) & 0xffff);

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    static ushort LOWORD(LPARAM value) => (ushort)(value & 0xffff);
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    static ushort HIWORD(LPARAM value) => (ushort)((value >> 16) & 0xffff);

    // dispatch machinery

    /// <remarks>
    /// Can be called from any thread.
    /// </remarks>
    public void OnPosted() {
        if (Interlocked.Exchange(ref _posted, true)) {
            return;
        }

        if (!PInvoke.PostMessage(_hwnd, (uint)WmApp.MainLoop, 0, 0)) {
            Interlocked.Exchange(ref _posted, false);
        }
    }

    public event EventHandler? Dispatched;

    async Task ReceiveClipboardAsync(HWND hwnd) {
        using var lifetime = _active.TryEnterScope();
        if (lifetime == null) {
            return;
        }
        await foreach (var data in _pipe.ReceiveAsync(_cts.Token)) {
            try {
                var translated = data.ReplaceLineEndings();
                var span = translated.AsSpan();
                if (span.Length > MaxClipboardSize) {
                    span = span[..MaxClipboardSize];
                }

                using var cb = ClipboardSafeHandle.CreateString(span);

                using var openClipboard = await OpenClipboardSafeHandle.OpenAsync(
                    hwnd,
                    ClipboardOpenAttempts,
                    ClipboardOpenRetryDelay,
                    _cts.Token);
                openClipboard.Empty();
                cb.SetClipboard();
                _lastSeq = PInvoke.GetClipboardSequenceNumber();
            } catch (OperationCanceledException) when (_cts.IsCancellationRequested) {
                return;
            } catch (Exception ex) {
                Trace.TraceInformation("setting clipboard failed: {0}", ex.ToString());
            }
        }
    }

    async void OnClipboardUpdateAsync(HWND hwnd) {
        using var lifetime = _active.TryEnterScope();
        if (lifetime == null) {
            return;
        }
        try {
            // both the clipboard read and pipe write must not overlap
            using var updateScope = await _clipboardUpdateLock.EnterScopeAsync(_cts.Token);

            if (!_listened) {
                return;
            }
            if (PInvoke.GetClipboardSequenceNumber() == _lastSeq) {
                Debug.WriteLine("bailing because sequence number is {0}", _lastSeq);
                return;
            }

            string s;
            using (var openClipboard = await OpenClipboardSafeHandle.OpenAsync(
                hwnd,
                ClipboardOpenAttempts,
                ClipboardOpenRetryDelay,
                _cts.Token)) {
                // OpenAsync may have retried, which would sleep and let others update _lastSeq (e.g. new copy or sync
                // from host). So we need to reread seq.
                var seq = PInvoke.GetClipboardSequenceNumber();
                if (seq == _lastSeq) {
                    Debug.WriteLine("bailing because sequence number is {0}", seq);
                    return;
                }
                _lastSeq = seq;

                if (openClipboard.IsExcludedFromMonitoring()) {
                    Debug.WriteLine("clipboard content opted out of monitoring, not reporting");
                    return;
                }
                using var cb = ClipboardSafeHandle.GetClipboard(CLIPBOARD_FORMAT.CF_UNICODETEXT);
                s = cb.GetString().ReplaceLineEndings("\n");
                Debug.WriteLine("got clipboard of length {0}", s.Length);
            }

            await _pipe.SendAsync(s, _cts.Token);
        } catch (OperationCanceledException) when (_cts.IsCancellationRequested) {
        } catch (Exception ex) {
            Trace.TraceInformation("writing client message failed: {0}", ex.ToString());
        }
    }

    void CreateTrayIcon(HWND hwnd) {
        if (_hasTrayIcon) {
            return;
        }

        using var hicon = Resources.LoadIcon(Resources.Icon, false);
        using var hiconScope = hicon.Borrow();

        var notifyData = new NOTIFYICONDATAW() {
            cbSize = (uint)Unsafe.SizeOf<NOTIFYICONDATAW>(),
            hWnd = hwnd,
            uID = NotifyIconId,
            uFlags = NOTIFY_ICON_DATA_FLAGS.NIF_MESSAGE |
                NOTIFY_ICON_DATA_FLAGS.NIF_ICON |
                NOTIFY_ICON_DATA_FLAGS.NIF_TIP |
                NOTIFY_ICON_DATA_FLAGS.NIF_SHOWTIP,
            uCallbackMessage = (uint)WmApp.TrayMenuMessage,
            hIcon = (HICON)hiconScope.Handle,
            szTip = VersionInfo.Description,
            uVersion = PInvoke.NOTIFYICON_VERSION_4,
        };
        if (!PInvoke.Shell_NotifyIcon(NOTIFY_ICON_MESSAGE.NIM_ADD, notifyData)) {
            throw new Exception("cannot create tray icon");
        }
        _hasTrayIcon = true;

        try {
            if (!PInvoke.Shell_NotifyIcon(NOTIFY_ICON_MESSAGE.NIM_SETVERSION, notifyData)) {
                throw new Exception("cannot set tray icon version");
            }
        } catch {
            DestroyTrayIcon(hwnd);
            throw;
        }
    }

    void DestroyTrayIcon(HWND hwnd) {
        if (!_hasTrayIcon) {
            return;
        }
        var notifyData = new NOTIFYICONDATAW() {
            cbSize = (uint)Unsafe.SizeOf<NOTIFYICONDATAW>(),
            hWnd = hwnd,
            uID = NotifyIconId,
        };
        PInvoke.Shell_NotifyIcon(NOTIFY_ICON_MESSAGE.NIM_DELETE, notifyData);
        _hasTrayIcon = false;
    }

    void RefreshTrayIcon(HWND hwnd) {
        if (_policy.ShowTrayIcon && _config.Value.ShowTrayIcon) {
            try {
                CreateTrayIcon(hwnd);
            } catch (Exception ex) {
                Trace.TraceInformation("cannot create tray icon: {0}", ex.ToString());
            }
        } else {
            DestroyTrayIcon(hwnd);
        }
    }

    LRESULT OnCreate(HWND hwnd) {
        if (!PInvoke.AddClipboardFormatListener(hwnd)) {
            throw new Win32Exception(nameof(PInvoke.AddClipboardFormatListener));
        }
        _listened = true;
        _ = ReceiveClipboardAsync(hwnd);

        _taskbarCreatedMessage = PInvoke.RegisterWindowMessage("TaskbarCreated");
        if (_taskbarCreatedMessage == 0) {
            Trace.TraceInformation("cannot register TaskbarCreated: {0}", Marshal.GetLastPInvokeError());
        }
        RefreshTrayIcon(hwnd);
        return (LRESULT)0;
    }

    async void OnCloseAsync(HWND hwnd) {
        if (Interlocked.Exchange(ref _closing, true)) {
            return;
        }
        _cts.Cancel();
        DestroyTrayIcon(hwnd);
        if (_listened) {
            PInvoke.RemoveClipboardFormatListener(hwnd);
            _listened = false;
        }
        await _active.RundownAsync(Timeout.InfiniteTimeSpan, CancellationToken.None);
        PInvoke.DestroyWindow(hwnd);
    }

    LRESULT OnContextMenu(HWND hwnd, uint msg, WPARAM wparam, LPARAM lparam) {
        try {
            var x = unchecked((int)(short)LOWORD(wparam));
            var y = unchecked((int)(short)HIWORD(wparam));

            PInvoke.SetForegroundWindow(hwnd);

            TRACK_POPUP_MENU_FLAGS flags = 0;
            if (PInvoke.GetSystemMetrics(SYSTEM_METRICS_INDEX.SM_MENUDROPALIGNMENT) != 0) {
                flags |= TRACK_POPUP_MENU_FLAGS.TPM_RIGHTALIGN;
            } else {
                flags |= TRACK_POPUP_MENU_FLAGS.TPM_LEFTALIGN;
            }

            using var menuScope = _trayMenu.Value.Borrow();
            unsafe {
                if (!PInvoke.TrackPopupMenuEx(
                    GetSubMenu(menuScope, 0),
                    (uint)flags,
                    x,
                    y,
                    hwnd,
                    null)) {
                    throw new Win32Exception(nameof(PInvoke.TrackPopupMenuEx));
                }
            }

            return (LRESULT)0;
        } catch (Exception ex) {
            Trace.TraceInformation("cannot show tray menu: {0}", ex.ToString());
            return (LRESULT)0;
        }
    }

    static bool SanitizeUri(string? source, [NotNullWhen(true)] out string? sanitized) {
        sanitized = null;

        if (!Uri.TryCreate(source, UriKind.Absolute, out var uri)) {
            return false;
        }

        if (!"https".Equals(uri.Scheme, StringComparison.OrdinalIgnoreCase) &&
            !"http".Equals(uri.Scheme, StringComparison.OrdinalIgnoreCase)) {
            return false;
        }

        if (!string.IsNullOrEmpty(uri.UserInfo) || string.IsNullOrEmpty(uri.Host)) {
            return false;
        }

        sanitized = uri.ToString();
        return true;
    }

    LRESULT OnAbout(HWND hwnd) {
        if (_showingAbout) {
            return (LRESULT)0;
        }
        _showingAbout = true;
        try {
            using var hinst = PInvoke.GetModuleHandle(null);
            using var hinstScope = hinst.Borrow();
            using var td = new TaskDialog();

            td.Instance = (HINSTANCE)hinstScope.Handle;
            td.EnableHyperlinks = true;
            td.AllowDialogCancellation = true;
            td.PositionRelativeToWindow = true;
            td.CloseButton = true;

            td.WindowTitle = $"About {VersionInfo.ProductName}";

            // TaskDialog in hyperlink mode uses a weird text flavor that's not simply HTML. But HTML encode anyway,
            // just to be sure.
            td.MainInstruction = HttpUtility.HtmlEncode(VersionInfo.VendorName) +
                " " +
                HttpUtility.HtmlEncode(VersionInfo.Description);

            td.Content = $"""
            Version: {VersionInfo.FileVersion}
            Package version: {HttpUtility.HtmlEncode(VersionInfo.ProductName)} {VersionInfo.ProductVersion}
            {HttpUtility.HtmlEncode(VersionInfo.Copyright)}
            """;

            unsafe {
                td.MainIconResource = Resources.MAKEINTRESOURCE(Resources.Icon);
            }

            if (!string.IsNullOrEmpty(VersionInfo.ProductUrl)) {
                td.Footer = $@"<a href=""{HttpUtility.HtmlAttributeEncode(VersionInfo.ProductUrl)}"">" +
                    HttpUtility.HtmlEncode(VersionInfo.ProductUrl) +
                    "</a>";
            }

            td.HyperlinkClicked += (sender, args) => {
                try {
                    if (SanitizeUri(args.Uri, out var uri)) {
                        var psi = new ProcessStartInfo() {
                            FileName = uri,
                            UseShellExecute = true,
                        };
                        Process.Start(psi)?.Dispose();
                    }
                } catch {
                }
            };

            td.Show(false, _cts.Token);
            return (LRESULT)0;
        } finally {
            _showingAbout = false;
        }
    }

    LRESULT OnCommand(HWND hwnd, uint msg, WPARAM wparam, LPARAM lparam) {
        if (HIWORD(wparam) != 0) {
            return base.WndProc(hwnd, msg, wparam, lparam);
        }
        switch (LOWORD(wparam)) {
            case Resources.TrayMenu_Hide:
                try {
                    _config.Value.ShowTrayIcon = false;
                } catch (Exception ex) {
                    Trace.TraceInformation("cannot set config: {0}", ex.ToString());
                }
                DestroyTrayIcon(hwnd);
                return (LRESULT)0;
            case Resources.TrayMenu_About:
                return OnAbout(hwnd);
            case Resources.TrayMenu_Exit:
                PInvoke.SendMessage(hwnd, PInvoke.WM_CLOSE, 0, 0);
                return (LRESULT)0;
            default:
                return (LRESULT)0;
        }
    }

    LRESULT OnPolicyChange(HWND hwnd) {
        _policy.Refresh();
        RefreshTrayIcon(hwnd);
        return (LRESULT)0;
    }

    protected override LRESULT WndProc(HWND hwnd, uint msg, WPARAM wparam, LPARAM lparam) {
        switch (msg) {
            case (uint)WmApp.MainLoop:
                Interlocked.Exchange(ref _posted, false);
                Dispatched?.Invoke(this, EventArgs.Empty);
                return (LRESULT)0;
            case PInvoke.WM_CREATE:
                return OnCreate(hwnd);
            case PInvoke.WM_CLIPBOARDUPDATE:
                OnClipboardUpdateAsync(hwnd);
                return (LRESULT)0;
            case (uint)WmApp.TrayMenuMessage:
                return (uint)LOWORD(lparam) switch {
                    PInvoke.WM_CONTEXTMENU => OnContextMenu(hwnd, msg, wparam, lparam),
                    _ => (LRESULT)0,
                };
            case PInvoke.WM_COMMAND:
                return OnCommand(hwnd, msg, wparam, lparam);
            case PInvoke.WM_WINDOWPOSCHANGING:
                // For some weird reason, revealing the desktop when our tray context menu is open will also forcefully
                // show our main window. We don't want that, so hook the show event to stop that.
                unsafe {
                    if (lparam != 0) {
                        ((WINDOWPOS*)lparam.Value)->flags &= ~SET_WINDOW_POS_FLAGS.SWP_SHOWWINDOW;
                    }
                }
                return base.WndProc(hwnd, msg, wparam, lparam);
            case PInvoke.WM_ENDSESSION:
                // Don't call RegisterApplicationRestart here because it'd restart after upgrade but before rebooting,
                // which is not necessary for xp_s. We are started by autorun anyway.
                if (wparam != 0) {
                    PInvoke.SendMessage(hwnd, PInvoke.WM_CLOSE, 0, 0);
                }
                return (LRESULT)0;
            case PInvoke.WM_SETTINGCHANGE:
                if ("Policy".Equals(Marshal.PtrToStringUni(lparam), StringComparison.Ordinal)) {
                    return OnPolicyChange(hwnd);
                }
                return (LRESULT)0;
            case PInvoke.WM_CLOSE:
                OnCloseAsync(hwnd);
                return (LRESULT)0;
            case PInvoke.WM_DESTROY:
                PInvoke.PostQuitMessage(0);
                return (LRESULT)0;
            default:
                if (_taskbarCreatedMessage != 0 && msg == _taskbarCreatedMessage) {
                    _hasTrayIcon = false;
                    RefreshTrayIcon(hwnd);
                    return (LRESULT)0;
                }
                return base.WndProc(hwnd, msg, wparam, lparam);
        }
    }
}
