using System.Diagnostics;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using Microsoft.Web.WebView2.Core;
using Microsoft.Web.WebView2.WinForms;
using Microsoft.Win32;

namespace GhostMatrixWallpaper;

internal sealed class UserSettings
{
    public int ThemePreset { get; set; } = 0;
    public int TargetFps { get; set; } = 45;
    public int Quality { get; set; } = 1;
    public bool ShowCity { get; set; } = true;
    public bool ShowClouds { get; set; } = true;
    public bool EnableReboot { get; set; } = true;
    public bool AutoPauseFullscreen { get; set; } = true;
    public bool AutoEcoBattery { get; set; } = true;
}

internal static class NativeWin32
{
    public const int GWL_STYLE = -16;
    public const int GWL_EXSTYLE = -20;
    public const uint WS_CHILD = 0x40000000;
    public const uint WS_POPUP = 0x80000000;
    public const uint WS_VISIBLE = 0x10000000;
    public const uint WS_EX_TOOLWINDOW = 0x00000080;
    public const uint WS_EX_TRANSPARENT = 0x00000020;
    public const uint WS_EX_NOACTIVATE = 0x08000000;

    public const uint SWP_NOACTIVATE = 0x0010;
    public const uint SWP_SHOWWINDOW = 0x0040;
    public const uint SWP_FRAMECHANGED = 0x0020;

    public const uint SMTO_NORMAL = 0x0000;
    public const uint RDW_INVALIDATE = 0x0001;
    public const uint RDW_ERASE = 0x0004;
    public const uint RDW_ALLCHILDREN = 0x0080;
    public const uint RDW_UPDATENOW = 0x0100;

    public delegate bool EnumWindowsProc(IntPtr hWnd, IntPtr lParam);

    [StructLayout(LayoutKind.Sequential)]
    public struct RECT
    {
        public int Left, Top, Right, Bottom;
        public int Width => Right - Left;
        public int Height => Bottom - Top;
    }

    [DllImport("user32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern IntPtr FindWindow(string? lpClassName, string? lpWindowName);

    [DllImport("user32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern IntPtr FindWindowEx(IntPtr parentHandle, IntPtr childAfter, string? className, string? windowTitle);

    [DllImport("user32.dll", SetLastError = true)]
    public static extern IntPtr SendMessageTimeout(
        IntPtr hWnd, uint msg, IntPtr wParam, IntPtr lParam,
        uint fuFlags, uint uTimeout, out IntPtr lpdwResult);

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool EnumWindows(EnumWindowsProc lpEnumFunc, IntPtr lParam);

    [DllImport("user32.dll", SetLastError = true)]
    public static extern IntPtr SetParent(IntPtr hWndChild, IntPtr hWndNewParent);

    [DllImport("user32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool SetWindowPos(
        IntPtr hWnd, IntPtr hWndInsertAfter, int X, int Y, int cx, int cy, uint uFlags);

    [DllImport("user32.dll", EntryPoint = "GetWindowLongPtrW", SetLastError = true)]
    public static extern IntPtr GetWindowLongPtr(IntPtr hWnd, int nIndex);

    [DllImport("user32.dll", EntryPoint = "SetWindowLongPtrW", SetLastError = true)]
    public static extern IntPtr SetWindowLongPtr(IntPtr hWnd, int nIndex, IntPtr dwNewLong);

    [DllImport("user32.dll")]
    public static extern IntPtr GetForegroundWindow();

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool GetWindowRect(IntPtr hWnd, out RECT lpRect);

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool IsWindowVisible(IntPtr hWnd);

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool IsIconic(IntPtr hWnd);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern int GetClassName(IntPtr hWnd, StringBuilder lpClassName, int nMaxCount);

    [DllImport("user32.dll")]
    public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint lpdwProcessId);

    [DllImport("user32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool DestroyIcon(IntPtr hIcon);

    [DllImport("user32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool RedrawWindow(IntPtr hWnd, IntPtr lprcUpdate, IntPtr hrgnUpdate, uint flags);

    public readonly record struct DesktopTarget(IntPtr ParentHwnd, IntPtr InsertAfterHwnd, bool IsRaised24H2);

    public static DesktopTarget ResolveDesktopHost()
    {
        IntPtr progman = FindWindow("Progman", null);
        if (progman == IntPtr.Zero)
            return new DesktopTarget(IntPtr.Zero, IntPtr.Zero, false);

        // Ask Explorer to spawn the background WorkerW layer behind desktop icons
        SendMessageTimeout(progman, 0x052C, new IntPtr(0xD), new IntPtr(0x1), SMTO_NORMAL, 1000, out _);

        IntPtr workerW = IntPtr.Zero;
        IntPtr defView = IntPtr.Zero;

        EnumWindows((topHandle, _) =>
        {
            IntPtr shellView = FindWindowEx(topHandle, IntPtr.Zero, "SHELLDLL_DefView", null);
            if (shellView != IntPtr.Zero)
            {
                defView = shellView;
                workerW = FindWindowEx(IntPtr.Zero, topHandle, "WorkerW", null);
                return false;
            }
            return true;
        }, IntPtr.Zero);

        if (workerW != IntPtr.Zero)
        {
            // Classic Windows 10 & Windows 11 <= 23H2 desktop host
            return new DesktopTarget(workerW, IntPtr.Zero, false);
        }

        // Windows 11 24H2 raised-desktop architecture:
        // SHELLDLL_DefView and WorkerW live as children directly inside Progman.
        IntPtr progmanDefView = FindWindowEx(progman, IntPtr.Zero, "SHELLDLL_DefView", null);
        if (progmanDefView != IntPtr.Zero)
        {
            return new DesktopTarget(progman, progmanDefView, true);
        }

        return new DesktopTarget(progman, defView, false);
    }
}

internal sealed class WallpaperForm : Form
{
    public Rectangle ScreenBounds { get; }
    public WebView2? WebView { get; private set; }
    public bool IsReady { get; private set; }
    public bool IsOccluded { get; set; }
    public bool EffectivePaused { get; set; }

    private readonly Action<WallpaperForm> _onReady;

    public WallpaperForm(Rectangle screenBounds, Action<WallpaperForm> onReady)
    {
        ScreenBounds = screenBounds;
        _onReady = onReady;

        FormBorderStyle = FormBorderStyle.None;
        ShowInTaskbar = false;
        StartPosition = FormStartPosition.Manual;
        BackColor = Color.FromArgb(4, 1, 7);
        Bounds = screenBounds;
    }

    protected override CreateParams CreateParams
    {
        get
        {
            CreateParams cp = base.CreateParams;
            cp.ExStyle |= (int)(NativeWin32.WS_EX_TOOLWINDOW | NativeWin32.WS_EX_NOACTIVATE | NativeWin32.WS_EX_TRANSPARENT);
            return cp;
        }
    }

    protected override bool ShowWithoutActivation => true;

    public void AttachToDesktop(NativeWin32.DesktopTarget target)
    {
        if (target.ParentHwnd == IntPtr.Zero) return;

        Rectangle virtualScreen = SystemInformation.VirtualScreen;
        int relX = ScreenBounds.X - virtualScreen.X;
        int relY = ScreenBounds.Y - virtualScreen.Y;

        long style = NativeWin32.GetWindowLongPtr(Handle, NativeWin32.GWL_STYLE).ToInt64();
        style &= ~(long)NativeWin32.WS_POPUP;
        style |= (long)(NativeWin32.WS_CHILD | NativeWin32.WS_VISIBLE);
        NativeWin32.SetWindowLongPtr(Handle, NativeWin32.GWL_STYLE, new IntPtr(style));

        NativeWin32.SetParent(Handle, target.ParentHwnd);
        NativeWin32.SetWindowPos(
            Handle,
            target.InsertAfterHwnd,
            relX,
            relY,
            ScreenBounds.Width,
            ScreenBounds.Height,
            NativeWin32.SWP_NOACTIVATE | NativeWin32.SWP_SHOWWINDOW | NativeWin32.SWP_FRAMECHANGED
        );
    }

    public async Task InitializeWebViewAsync(CoreWebView2Environment env, string webDir)
    {
        var wv = new WebView2
        {
            Dock = DockStyle.Fill,
            DefaultBackgroundColor = Color.FromArgb(4, 1, 7)
        };
        Controls.Add(wv);
        WebView = wv;

        await wv.EnsureCoreWebView2Async(env);
        if (IsDisposed || wv.IsDisposed || wv.CoreWebView2 == null) return;

        CoreWebView2 core = wv.CoreWebView2;
        core.Settings.AreDefaultContextMenusEnabled = false;
        core.Settings.AreDevToolsEnabled = false;
        core.Settings.AreHostObjectsAllowed = false;
        core.Settings.IsStatusBarEnabled = false;
        core.Settings.IsZoomControlEnabled = false;
        core.Settings.IsBuiltInErrorPageEnabled = false;

        core.SetVirtualHostNameToFolderMapping(
            "ghostmatrix.local",
            webDir,
            CoreWebView2HostResourceAccessKind.Allow
        );

        core.NavigationCompleted += (_, e) =>
        {
            if (e.IsSuccess && !IsDisposed)
            {
                IsReady = true;
                _onReady(this);
            }
        };

        core.ProcessFailed += (_, _) =>
        {
            if (!IsDisposed && wv.CoreWebView2 != null)
            {
                IsReady = false;
                wv.CoreWebView2.Reload();
            }
        };

        core.Navigate("https://ghostmatrix.local/index.html");
    }

    public void ExecJs(string script)
    {
        if (!IsReady || IsDisposed || WebView == null || WebView.IsDisposed || WebView.CoreWebView2 == null)
            return;
        _ = WebView.CoreWebView2.ExecuteScriptAsync(script);
    }

    public void CleanDispose()
    {
        IsReady = false;
        try
        {
            if (WebView != null && !WebView.IsDisposed)
            {
                WebView.Dispose();
                WebView = null;
            }
        }
        catch { }

        try
        {
            if (!IsDisposed && IsHandleCreated)
            {
                NativeWin32.SetParent(Handle, IntPtr.Zero);
            }
            Close();
            Dispose();
        }
        catch { }
    }
}

internal sealed class GhostMatrixAppContext : ApplicationContext
{
    private const string StartupRegKey = @"Software\Microsoft\Windows\CurrentVersion\Run";
    private const string StartupValueName = "GhostMatrixWallpaper";

    private readonly string _settingsPath;
    private readonly string _webDir;
    private readonly string _webViewDataDir;
    private readonly uint _selfPid = (uint)Environment.ProcessId;

    private readonly SynchronizationContext? _uiContext;
    private UserSettings _settings = new();
    private CoreWebView2Environment? _webEnv;
    private readonly List<WallpaperForm> _forms = new();
    private NativeWin32.DesktopTarget _desktopTarget;
    private int _rebuildGeneration;

    private readonly NotifyIcon _trayIcon;
    private readonly Icon _appIcon;
    private ToolStripMenuItem? _statusMenuItem;
    private ToolStripMenuItem? _pauseMenuItem;
    private readonly List<ToolStripMenuItem> _themeItems = new();
    private readonly List<ToolStripMenuItem> _fpsItems = new();
    private readonly List<ToolStripMenuItem> _qualityItems = new();
    private ToolStripMenuItem? _cityItem;
    private ToolStripMenuItem? _cloudsItem;
    private ToolStripMenuItem? _rebootItem;
    private ToolStripMenuItem? _autoPauseItem;
    private ToolStripMenuItem? _autoEcoItem;
    private ToolStripMenuItem? _startupItem;

    private readonly System.Windows.Forms.Timer _occlusionTimer;
    private readonly System.Windows.Forms.Timer _displayDebounceTimer;

    private bool _userPaused;
    private bool _sessionLocked;
    private bool _systemSuspended;
    private bool _onBattery;
    private bool _shuttingDown;

    private static readonly string[] ThemeNames =
    {
        "Ghost Purple",
        "Classic Matrix Green",
        "Cyber Cyan",
        "Crimson Override",
        "Amber Terminal"
    };
    private static readonly int[] FpsChoices = { 30, 45, 60 };
    private static readonly string[] QualityNames = { "Eco (Lowest Load)", "Balanced (Recommended)", "Full" };

    public GhostMatrixAppContext()
    {
        if (SynchronizationContext.Current == null)
        {
            SynchronizationContext.SetSynchronizationContext(new WindowsFormsSynchronizationContext());
        }
        _uiContext = SynchronizationContext.Current;
        string appData = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "GhostMatrixWallpaper");
        Directory.CreateDirectory(appData);
        _settingsPath = Path.Combine(appData, "settings.json");

        _webViewDataDir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "GhostMatrixWallpaper", "WebView2");
        Directory.CreateDirectory(_webViewDataDir);

        _webDir = ResolveWebDir();
        LoadSettings();
        _onBattery = SystemInformation.PowerStatus.PowerLineStatus == PowerLineStatus.Offline;

        _appIcon = CreateMatrixTrayIcon();
        _trayIcon = new NotifyIcon
        {
            Icon = _appIcon,
            Text = "Ghost Matrix 3D Wallpaper",
            Visible = true
        };
        _trayIcon.DoubleClick += (_, _) => TogglePause();
        BuildTrayMenu();

        _occlusionTimer = new System.Windows.Forms.Timer { Interval = 1500 };
        _occlusionTimer.Tick += (_, _) => CheckFullscreenOcclusion();
        _occlusionTimer.Start();

        _displayDebounceTimer = new System.Windows.Forms.Timer { Interval = 450 };
        _displayDebounceTimer.Tick += async (_, _) =>
        {
            _displayDebounceTimer.Stop();
            await RebuildMonitorsAsync();
        };

        SystemEvents.DisplaySettingsChanged += OnDisplaySettingsChanged;
        SystemEvents.SessionSwitch += OnSessionSwitch;
        SystemEvents.PowerModeChanged += OnPowerModeChanged;

        _ = StartAsync();
    }

    private string ResolveWebDir()
    {
        string exeDir = AppContext.BaseDirectory;
        string[] candidates =
        {
            Path.Combine(exeDir, "web"),
            exeDir,
            Path.GetFullPath(Path.Combine(exeDir, "..", "web")),
            Path.GetFullPath(Path.Combine(exeDir, "..", "..", "web")),
            Path.GetFullPath(Path.Combine(exeDir, "..", "..", "..", "web"))
        };
        foreach (string dir in candidates)
        {
            if (File.Exists(Path.Combine(dir, "index.html")))
                return dir;
        }
        return exeDir;
    }

    private async Task StartAsync()
    {
        try
        {
            if (!File.Exists(Path.Combine(_webDir, "index.html")))
            {
                MessageBox.Show(
                    $"Could not locate web\\index.html next to GhostMatrixWallpaper.exe.\nSearched: {_webDir}",
                    "Ghost Matrix 3D Wallpaper",
                    MessageBoxButtons.OK,
                    MessageBoxIcon.Error
                );
                ExitApplication();
                return;
            }

            var opts = new CoreWebView2EnvironmentOptions("--autoplay-policy=no-user-gesture-required");
            _webEnv = await CoreWebView2Environment.CreateAsync(null, _webViewDataDir, opts);
            await RebuildMonitorsAsync();
        }
        catch (WebView2RuntimeNotFoundException)
        {
            MessageBox.Show(
                "Microsoft Edge WebView2 Runtime is required.\nInstall it for free from Microsoft:\nhttps://developer.microsoft.com/en-us/microsoft-edge/webview2/",
                "Ghost Matrix 3D Wallpaper",
                MessageBoxButtons.OK,
                MessageBoxIcon.Warning
            );
            ExitApplication();
        }
        catch (Exception ex)
        {
            MessageBox.Show(
                $"Failed to initialize Ghost Matrix 3D Wallpaper:\n{ex.Message}",
                "Ghost Matrix 3D Wallpaper",
                MessageBoxButtons.OK,
                MessageBoxIcon.Error
            );
            ExitApplication();
        }
    }

    private async Task RebuildMonitorsAsync()
    {
        if (_shuttingDown || _webEnv == null) return;
        int gen = ++_rebuildGeneration;

        TearDownMonitors();
        _desktopTarget = NativeWin32.ResolveDesktopHost();

        foreach (Screen screen in Screen.AllScreens)
        {
            if (_shuttingDown || gen != _rebuildGeneration) return;
            var form = new WallpaperForm(screen.Bounds, ApplySettingsToForm);
            _ = form.Handle; // Create HWND before parenting to avoid startup flash
            form.AttachToDesktop(_desktopTarget);
            form.Show();
            _forms.Add(form);
            await form.InitializeWebViewAsync(_webEnv, _webDir);
        }
        if (gen == _rebuildGeneration) RefreshStatusText();
    }

    private void TearDownMonitors()
    {
        foreach (WallpaperForm f in _forms)
        {
            f.CleanDispose();
        }
        _forms.Clear();
    }

    private int EffectiveFps => (_settings.AutoEcoBattery && _onBattery) ? Math.Min(_settings.TargetFps, 30) : _settings.TargetFps;
    private int EffectiveQuality => (_settings.AutoEcoBattery && _onBattery) ? 0 : _settings.Quality;
    private bool SystemPaused => _sessionLocked || _systemSuspended;

    private void ApplySettingsToForm(WallpaperForm form)
    {
        bool paused = _userPaused || SystemPaused || (_settings.AutoPauseFullscreen && form.IsOccluded);
        form.EffectivePaused = paused;
        string js =
            "(function(){var a=window.ghostMatrixAPI;if(!a)return;" +
            $"a.setTheme({_settings.ThemePreset});" +
            $"a.setFps({EffectiveFps});" +
            $"a.setQuality({EffectiveQuality});" +
            $"a.setCity({(_settings.ShowCity ? "true" : "false")});" +
            $"a.setClouds({(_settings.ShowClouds ? "true" : "false")});" +
            $"a.setReboot({(_settings.EnableReboot ? "true" : "false")});" +
            $"a.setPaused({(paused ? "true" : "false")});" +
            "})();";
        form.ExecJs(js);
    }

    private void SyncAllForms()
    {
        foreach (WallpaperForm f in _forms) ApplySettingsToForm(f);
        RefreshStatusText();
    }

    private void SyncPauseState()
    {
        foreach (WallpaperForm f in _forms)
        {
            bool shouldPause = _userPaused || SystemPaused || (_settings.AutoPauseFullscreen && f.IsOccluded);
            if (f.EffectivePaused != shouldPause)
            {
                f.EffectivePaused = shouldPause;
                f.ExecJs($"window.ghostMatrixAPI && window.ghostMatrixAPI.setPaused({(shouldPause ? "true" : "false")});");
            }
        }
        RefreshStatusText();
    }

    private void CheckFullscreenOcclusion()
    {
        if (_shuttingDown || !_settings.AutoPauseFullscreen || _userPaused || SystemPaused || _forms.Count == 0)
            return;

        IntPtr fg = NativeWin32.GetForegroundWindow();
        bool hasFullscreen = false;
        NativeWin32.RECT fgRect = default;

        if (fg != IntPtr.Zero && NativeWin32.IsWindowVisible(fg) && !NativeWin32.IsIconic(fg))
        {
            NativeWin32.GetWindowThreadProcessId(fg, out uint pid);
            if (pid != _selfPid)
            {
                var cls = new StringBuilder(64);
                NativeWin32.GetClassName(fg, cls, cls.Capacity);
                string clsName = cls.ToString();
                if (clsName != "Progman" && clsName != "WorkerW" && clsName != "Shell_TrayWnd" && clsName != "Shell_SecondaryTrayWnd")
                {
                    if (NativeWin32.GetWindowRect(fg, out fgRect))
                    {
                        hasFullscreen = true;
                    }
                }
            }
        }

        bool changed = false;
        foreach (WallpaperForm form in _forms)
        {
            bool covered = false;
            if (hasFullscreen)
            {
                Rectangle sb = form.ScreenBounds;
                covered = fgRect.Left <= sb.Left + 2 &&
                          fgRect.Top <= sb.Top + 2 &&
                          fgRect.Right >= sb.Right - 2 &&
                          fgRect.Bottom >= sb.Bottom - 2;
            }
            if (form.IsOccluded != covered)
            {
                form.IsOccluded = covered;
                changed = true;
            }
        }

        if (changed) SyncPauseState();
    }

    private void PostToUi(Action action)
    {
        if (_shuttingDown) return;
        if (_uiContext != null) _uiContext.Post(_ => { if (!_shuttingDown) action(); }, null);
        else action();
    }

    private void OnDisplaySettingsChanged(object? sender, EventArgs e)
    {
        PostToUi(() =>
        {
            _displayDebounceTimer.Stop();
            _displayDebounceTimer.Start();
        });
    }

    private void OnSessionSwitch(object? sender, SessionSwitchEventArgs e)
    {
        PostToUi(() =>
        {
            if (e.Reason is SessionSwitchReason.SessionLock or SessionSwitchReason.ConsoleDisconnect or SessionSwitchReason.RemoteDisconnect)
                _sessionLocked = true;
            else if (e.Reason is SessionSwitchReason.SessionUnlock or SessionSwitchReason.ConsoleConnect or SessionSwitchReason.RemoteConnect)
                _sessionLocked = false;
            SyncPauseState();
        });
    }

    private void OnPowerModeChanged(object? sender, PowerModeChangedEventArgs e)
    {
        PostToUi(() =>
        {
            if (e.Mode == PowerModes.Suspend)
            {
                _systemSuspended = true;
                SyncPauseState();
            }
            else if (e.Mode == PowerModes.Resume)
            {
                _systemSuspended = false;
                SyncPauseState();
            }
            else if (e.Mode == PowerModes.StatusChange)
            {
                bool bat = SystemInformation.PowerStatus.PowerLineStatus == PowerLineStatus.Offline;
                if (bat != _onBattery)
                {
                    _onBattery = bat;
                    SyncAllForms();
                }
            }
        });
    }

    private void LoadSettings()
    {
        try
        {
            if (File.Exists(_settingsPath))
            {
                string json = File.ReadAllText(_settingsPath);
                var loaded = JsonSerializer.Deserialize<UserSettings>(json);
                if (loaded != null) _settings = loaded;
            }
        }
        catch { }
    }

    private void SaveSettings()
    {
        try
        {
            string json = JsonSerializer.Serialize(_settings, new JsonSerializerOptions { WriteIndented = true });
            File.WriteAllText(_settingsPath, json);
        }
        catch { }
    }

    private static bool IsStartupEnabled()
    {
        try
        {
            using RegistryKey? key = Registry.CurrentUser.OpenSubKey(StartupRegKey, false);
            return key?.GetValue(StartupValueName) is string s && !string.IsNullOrWhiteSpace(s);
        }
        catch { return false; }
    }

    private static void SetStartupEnabled(bool enable)
    {
        try
        {
            using RegistryKey? key = Registry.CurrentUser.OpenSubKey(StartupRegKey, true);
            if (key == null) return;
            if (enable)
            {
                string? exe = Environment.ProcessPath;
                if (!string.IsNullOrWhiteSpace(exe))
                    key.SetValue(StartupValueName, $"\"{exe}\"");
            }
            else
            {
                key.DeleteValue(StartupValueName, false);
            }
        }
        catch { }
    }

    private void BuildTrayMenu()
    {
        var menu = new ContextMenuStrip();

        _statusMenuItem = new ToolStripMenuItem("Ghost Matrix 3D v2.0") { Enabled = false };
        menu.Items.Add(_statusMenuItem);
        menu.Items.Add(new ToolStripSeparator());

        _pauseMenuItem = new ToolStripMenuItem("Pause Wallpaper", null, (_, _) => TogglePause());
        menu.Items.Add(_pauseMenuItem);

        menu.Items.Add(new ToolStripMenuItem("Trigger Hard Reboot Now", null, (_, _) => TriggerRebootNow()));
        menu.Items.Add(new ToolStripSeparator());

        var themeMenu = new ToolStripMenuItem("Color Theme");
        for (int i = 0; i < ThemeNames.Length; i++)
        {
            int idx = i;
            var item = new ToolStripMenuItem(ThemeNames[i], null, (_, _) =>
            {
                _settings.ThemePreset = idx;
                SaveSettings();
                SyncMenuChecks();
                SyncAllForms();
            });
            _themeItems.Add(item);
            themeMenu.DropDownItems.Add(item);
        }
        menu.Items.Add(themeMenu);

        var fpsMenu = new ToolStripMenuItem("Frame Rate Cap");
        foreach (int fps in FpsChoices)
        {
            int val = fps;
            string label = fps == 30 ? "30 FPS (Lowest Load)" : (fps == 45 ? "45 FPS (Balanced)" : "60 FPS (Smooth)");
            var item = new ToolStripMenuItem(label, null, (_, _) =>
            {
                _settings.TargetFps = val;
                SaveSettings();
                SyncMenuChecks();
                SyncAllForms();
            }) { Tag = val };
            _fpsItems.Add(item);
            fpsMenu.DropDownItems.Add(item);
        }
        menu.Items.Add(fpsMenu);

        var qualMenu = new ToolStripMenuItem("Visual Quality");
        for (int i = 0; i < QualityNames.Length; i++)
        {
            int idx = i;
            var item = new ToolStripMenuItem(QualityNames[i], null, (_, _) =>
            {
                _settings.Quality = idx;
                SaveSettings();
                SyncMenuChecks();
                SyncAllForms();
            });
            _qualityItems.Add(item);
            qualMenu.DropDownItems.Add(item);
        }
        menu.Items.Add(qualMenu);

        var fxMenu = new ToolStripMenuItem("Scene && Power");
        _cityItem = new ToolStripMenuItem("3D Glyph Megacity", null, (_, _) =>
        {
            _settings.ShowCity = !_settings.ShowCity;
            SaveSettings(); SyncMenuChecks(); SyncAllForms();
        });
        fxMenu.DropDownItems.Add(_cityItem);

        _cloudsItem = new ToolStripMenuItem("Volumetric Gradient Clouds", null, (_, _) =>
        {
            _settings.ShowClouds = !_settings.ShowClouds;
            SaveSettings(); SyncMenuChecks(); SyncAllForms();
        });
        fxMenu.DropDownItems.Add(_cloudsItem);

        _rebootItem = new ToolStripMenuItem("Hard Reboot (Every 5–10 min)", null, (_, _) =>
        {
            _settings.EnableReboot = !_settings.EnableReboot;
            SaveSettings(); SyncMenuChecks(); SyncAllForms();
        });
        fxMenu.DropDownItems.Add(_rebootItem);

        fxMenu.DropDownItems.Add(new ToolStripSeparator());

        _autoPauseItem = new ToolStripMenuItem("Auto-Pause on Fullscreen", null, (_, _) =>
        {
            _settings.AutoPauseFullscreen = !_settings.AutoPauseFullscreen;
            if (!_settings.AutoPauseFullscreen)
            {
                foreach (var f in _forms) f.IsOccluded = false;
            }
            SaveSettings(); SyncMenuChecks(); SyncPauseState();
        });
        fxMenu.DropDownItems.Add(_autoPauseItem);

        _autoEcoItem = new ToolStripMenuItem("Auto-Eco on Battery (30 FPS)", null, (_, _) =>
        {
            _settings.AutoEcoBattery = !_settings.AutoEcoBattery;
            SaveSettings(); SyncMenuChecks(); SyncAllForms();
        });
        fxMenu.DropDownItems.Add(_autoEcoItem);
        menu.Items.Add(fxMenu);

        _startupItem = new ToolStripMenuItem("Start with Windows", null, (_, _) =>
        {
            SetStartupEnabled(!IsStartupEnabled());
            SyncMenuChecks();
        });
        menu.Items.Add(_startupItem);

        menu.Items.Add(new ToolStripSeparator());
        menu.Items.Add(new ToolStripMenuItem("Exit", null, (_, _) => ExitApplication()));

        _trayIcon.ContextMenuStrip = menu;
        SyncMenuChecks();
        RefreshStatusText();
    }

    private void SyncMenuChecks()
    {
        for (int i = 0; i < _themeItems.Count; i++) _themeItems[i].Checked = _settings.ThemePreset == i;
        foreach (var item in _fpsItems) item.Checked = item.Tag is int v && v == _settings.TargetFps;
        for (int i = 0; i < _qualityItems.Count; i++) _qualityItems[i].Checked = _settings.Quality == i;
        if (_cityItem != null) _cityItem.Checked = _settings.ShowCity;
        if (_cloudsItem != null) _cloudsItem.Checked = _settings.ShowClouds;
        if (_rebootItem != null) _rebootItem.Checked = _settings.EnableReboot;
        if (_autoPauseItem != null) _autoPauseItem.Checked = _settings.AutoPauseFullscreen;
        if (_autoEcoItem != null) _autoEcoItem.Checked = _settings.AutoEcoBattery;
        if (_startupItem != null) _startupItem.Checked = IsStartupEnabled();
    }

    private void RefreshStatusText()
    {
        string state;
        if (_userPaused) state = "Paused";
        else if (SystemPaused) state = "Suspended";
        else if (_forms.Count > 0 && _forms.All(f => _settings.AutoPauseFullscreen && f.IsOccluded)) state = "Auto-Paused (Fullscreen)";
        else if (_settings.AutoEcoBattery && _onBattery) state = $"Battery Eco • {EffectiveFps} FPS";
        else
        {
            string q = EffectiveQuality == 0 ? "Eco" : (EffectiveQuality == 1 ? "Balanced" : "Full");
            state = $"Active • {EffectiveFps} FPS • {q}";
        }
        if (_statusMenuItem != null) _statusMenuItem.Text = $"Ghost Matrix 3D — {state}";
        if (_pauseMenuItem != null) _pauseMenuItem.Text = _userPaused ? "Resume Wallpaper" : "Pause Wallpaper";
    }

    private void TogglePause()
    {
        _userPaused = !_userPaused;
        SyncPauseState();
    }

    private void TriggerRebootNow()
    {
        if (_userPaused)
        {
            _userPaused = false;
            SyncPauseState();
        }
        foreach (WallpaperForm f in _forms)
        {
            f.ExecJs("window.ghostMatrixAPI && window.ghostMatrixAPI.triggerReboot();");
        }
    }

    private static Icon CreateMatrixTrayIcon()
    {
        using var bmp = new Bitmap(32, 32);
        using (Graphics g = Graphics.FromImage(bmp))
        {
            g.SmoothingMode = SmoothingMode.AntiAlias;
            g.Clear(Color.FromArgb(14, 4, 24));
            using var borderPen = new Pen(Color.FromArgb(192, 132, 252), 2f);
            g.DrawRectangle(borderPen, 2, 2, 27, 27);
            using var barBrush = new SolidBrush(Color.FromArgb(168, 85, 247));
            g.FillRectangle(barBrush, 8, 6, 4, 18);
            g.FillRectangle(barBrush, 15, 9, 4, 17);
            g.FillRectangle(barBrush, 22, 6, 4, 14);
            using var headBrush = new SolidBrush(Color.FromArgb(245, 208, 254));
            g.FillRectangle(headBrush, 8, 21, 4, 4);
            g.FillRectangle(headBrush, 15, 23, 4, 4);
            g.FillRectangle(headBrush, 22, 17, 4, 4);
        }
        IntPtr hIcon = bmp.GetHicon();
        try
        {
            using Icon temp = Icon.FromHandle(hIcon);
            return (Icon)temp.Clone();
        }
        finally
        {
            NativeWin32.DestroyIcon(hIcon);
        }
    }

    private void ExitApplication()
    {
        if (_shuttingDown) return;
        _shuttingDown = true;

        _occlusionTimer.Stop();
        _occlusionTimer.Dispose();
        _displayDebounceTimer.Stop();
        _displayDebounceTimer.Dispose();

        SystemEvents.DisplaySettingsChanged -= OnDisplaySettingsChanged;
        SystemEvents.SessionSwitch -= OnSessionSwitch;
        SystemEvents.PowerModeChanged -= OnPowerModeChanged;

        TearDownMonitors();

        // Repaint the desktop host cleanly without modifying the user's static wallpaper setting
        if (_desktopTarget.ParentHwnd != IntPtr.Zero)
        {
            NativeWin32.RedrawWindow(
                _desktopTarget.ParentHwnd, IntPtr.Zero, IntPtr.Zero,
                NativeWin32.RDW_INVALIDATE | NativeWin32.RDW_ERASE | NativeWin32.RDW_ALLCHILDREN | NativeWin32.RDW_UPDATENOW
            );
        }

        _trayIcon.Visible = false;
        _trayIcon.ContextMenuStrip?.Dispose();
        _trayIcon.Dispose();
        _appIcon.Dispose();

        ExitThread();
    }
}

internal static class Program
{
    [STAThread]
    private static void Main()
    {
        using var mutex = new Mutex(true, @"Local\GhostMatrix3DWallpaper_Singleton", out bool isFirst);
        if (!isFirst) return;

        ApplicationConfiguration.Initialize();
        Application.Run(new GhostMatrixAppContext());
    }
}
