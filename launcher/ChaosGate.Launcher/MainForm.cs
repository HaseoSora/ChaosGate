using System.Diagnostics;
using System.Runtime.InteropServices;

namespace ChaosGate.Launcher;

public sealed class MainForm : Form
{
    private static LauncherTheme T => LauncherTheme.Current;
    internal static Color Back => T.Back;
    internal static Color Panel => T.Panel;
    internal static Color Fore => T.Fore;
    internal static Color Dim => T.Dim;
    internal static Color Accent => T.Accent;

    private const int BaseWidth = 800, BaseHeight = 500, CaptionH = 30, SideW = 300, FooterH = 34;
    private const int EmblemY = CaptionH + 29, TitleY = EmblemY + 220, PlayY = TitleY + 66;
    // Window chamfer at the top-left and bottom-right, in base units.
    private const int WindowCut = 10;

    private readonly float _k;
    private readonly LauncherSettings _settings = LauncherSettings.Load();
    private GameInstall _install;

    private readonly GateEmblem _emblem = new();
    private readonly GateButton _playButton = new() { Look = GateButtonStyle.Primary, Text = "PLAY" };
    private readonly GateButton _updateButton = new() { Text = "Update game" };
    private readonly GateButton _officialButton = new() { Text = "Official launcher" };
    private readonly GateButton _minButton = new() { Look = GateButtonStyle.Caption, MinimizeGlyph = true, TabStop = false };
    private readonly GateButton _closeButton = new() { Look = GateButtonStyle.Caption, CloseGlyph = true, TabStop = false };

    private readonly GateTab[] _tabs = { new("Status"), new("Settings"), new("Updates") };
    private readonly Panel[] _pages = { new(), new(), new() };

    private readonly StatusRow _clientRow = new("Game version");
    private readonly StatusRow _serverRow = new("Server");
    private readonly StatusRow _rendererRow = new("Renderer");
    private readonly StatusRow _overlayRow = new("Overlay");
    private readonly StatusRow _pluginsRow = new("Plugins");
    private readonly StatusRow _loginRow = new("Login");
    private readonly GateButton _settingsButton = new() { Text = "Game settings" };
    private readonly GateButton _notesButton = new() { Text = "Patch notes" };
    private readonly GateButton _refreshButton = new() { Text = "Refresh" };
    private readonly GateButton _logButton = new() { Text = "View log" };
    private readonly GateButton _cancelButton = new() { Text = "Cancel", Visible = false };

    private readonly TextBox _rootBox = new();
    private readonly GateButton _detectButton = new() { Text = "Find" };
    private readonly GateButton _browseButton = new() { Text = "Browse..." };
    private readonly GateCheck _overlayCheck = new() { Text = "Load overlay and plugins" };
    private readonly GateCheck _autoLoginCheck = new() { Text = "Log in automatically" };
    private readonly GateCheck _closeCheck = new() { Text = "Close ChaosGate when the game or official launcher starts" };
    private readonly Label _loginValue = new();
    private readonly Label _keyValue = new();
    private readonly GateButton _keyButton = new() { Text = "Change" };
    private bool _capturingKey;
    private readonly GateButton _loginSetButton = new() { Text = "Change..." };
    private readonly GateButton _loginForgetButton = new() { Text = "Forget" };

    private readonly AppUpdater _updater = LauncherUpdate.Create();
    private readonly SafetyStore _safety = new(Path.Combine(LauncherSettings.HomeDir, "overlay-safety.json"), OfficialKeys.Ed25519);
    private readonly Label _updateLabel = new();
    private readonly GateButton _checkUpdateButton = new() { Text = "Check for updates" };
    private readonly GateButton _applyUpdateButton = new() { Text = "Update ChaosGate" };
    private readonly GateButton _updateNotesButton = new() { Text = "What's new" };
    private readonly GateButton _goBackButton = new();
    private readonly GateButton _repairButton = new() { Text = "Repair" };
    private readonly GateCheck _updateCheckBox = new() { Text = "Check at startup" };
    private readonly GateCheck _updateBetaBox = new() { Text = "Offer testing versions" };
    private AppRelease? _offer;
    private AppRelease? _runningRelease;
    private bool _checking;
    private bool _restarting;
    private bool _moving;
    private bool _confirmFailed;
    private bool _needsRepair;
    private bool _readOnlySaid;

    private readonly ToolTip _tips = new();
    private readonly System.Windows.Forms.Timer _watch = new() { Interval = 2000 };
    private string _status = "";
    private Rectangle _statusRect;
    private bool _statusCut, _statusTip;
    private int _progress = -1;
    private bool _busy;
    private bool _running;
    private Process[] _watched = Array.Empty<Process>();
    private GameExit? _exit;
    private int _exitPid;
    private DateTime _startedUtc;
    private bool _withOverlay, _withoutPlugins;
    private CancellationTokenSource? _cancel;
    private Process? _startingVia;
    private DateTime _startingUntil;
    private bool _starting;
    // Set while a DX12 loader waits for the client.
    private CancellationTokenSource? _inject;

    private const int ServerProbeSeconds = 60;
    private bool? _serverUp;
    private string _serverProbed = "";
    private DateTime _serverProbeAt;
    private bool _serverProbing;

    public MainForm()
    {
        _k = DeviceDpi / 96f;
        _install = new GameInstall(_settings.InstallRoot);

        Text = "ChaosGate";
        Icon = Chrome.AppIcon;
        StartPosition = FormStartPosition.CenterScreen;
        FormBorderStyle = FormBorderStyle.None;
        MaximizeBox = false;
        AutoScaleMode = AutoScaleMode.None;
        ClientSize = S(new Size(BaseWidth, BaseHeight));
        RestoreWindowPosition();
        DoubleBuffered = true;
        BackColor = Back;
        ForeColor = Fore;
        Font = Fonts.Body;
        KeyPreview = true;
        Deactivate += (_, _) => EndKeyCapture();

        BuildLayout();
        _needsRepair = _updater.NeedsRepair;
        if (_safety.Load() is { } safetyProblem)
            Program.Log("overlay kill list cache ignored: " + safetyProblem);

        _overlayCheck.Checked = _settings.OverlayEnabled;
        _closeCheck.Checked = _settings.CloseAfterLaunch;
        _autoLoginCheck.Checked = _settings.AutoLogin;
        _updateCheckBox.Checked = _settings.UpdateCheck;
        _updateBetaBox.Checked = _updater.Beta = _settings.UpdateBeta;
        _updateCheckBox.CheckedChanged += (_, _) => { _settings.UpdateCheck = _updateCheckBox.Checked; SaveSettings(); };
        _updateBetaBox.CheckedChanged += async (_, _) =>
        {
            _settings.UpdateBeta = _updater.Beta = _updateBetaBox.Checked;
            SaveSettings();
            _offer = null;
            UpdateUpdateRow($"Version {LauncherUpdate.Version}.");
            await CheckUpdateAsync(startup: false);
        };
        _overlayCheck.CheckedChanged += (_, _) =>
        {
            _settings.OverlayEnabled = _overlayCheck.Checked;
            SaveSettings();
            UpdateAll();
            SayNextStart("Overlay and plugins", _overlayCheck.Checked);
        };
        _closeCheck.CheckedChanged += (_, _) => { _settings.CloseAfterLaunch = _closeCheck.Checked; SaveSettings(); };
        _autoLoginCheck.CheckedChanged += (_, _) =>
        {
            _settings.AutoLogin = _autoLoginCheck.Checked;
            SaveSettings();
            UpdateLoginLine();
            SayNextStart("Automatic login", _autoLoginCheck.Checked);
        };
        _watch.Tick += (_, _) => { UpdateGameLine(); ProbeServerIfDue(); };

        Shown += async (_, _) =>
        {
            // Confirm first; the old process waits for it.
            string? updateNote = null;
            try { updateNote = _updater.ConfirmStarted(); }
            catch (Exception ex)
            {
                Program.Log("update confirm: " + ex);
                // Unconfirmed, the previous launcher will put the old files back: no game may start from here meanwhile.
                var st = _updater.LoadState();
                _confirmFailed = st.Phase == AppUpdater.Trial && AppReleases.Compare(st.To, LauncherUpdate.Version) == 0;
                if (_confirmFailed)
                    updateNote = ReadyText;
            }
            UpdateAnimation();
            var refreshed = !InstallLocator.LooksValid(_settings.InstallRoot) && await DetectAsync(quiet: true);
            if (!_install.HasOfficialLauncher)
                SelectPage(1);
            else if (!_settings.NoticeSeen)
                SelectPage(2);
            ActiveControl = _playButton;
            if (!refreshed)
                await RefreshAsync();
            if (!_install.HasOfficialLauncher)
                SetStatus("Pick the folder with Epitaph Launcher.exe.");
            else if (updateNote != null)
                SetStatus(updateNote);
            if (!_settings.NoticeSeen)
            {
                _settings.NoticeSeen = true;
                SaveSettings();
            }
            UpdateUpdateRow(updateNote);
            await CatchUpAsync();
#if CHAOSGATE_TEST
            if (Environment.GetEnvironmentVariable("CHAOSGATE_TEST_GOBACK") == "1" && _updater.HasPrevious)
            {
                await GoBackAsync(ask: false);
                return;
            }
#endif
            // The kill list is read at every start; only update offers follow "Check at startup".
            if (!(_updater.Enabled && _settings.UpdateCheck && !_running && await CheckUpdateAsync(startup: true)))
                await RefreshSafetyAsync();
        };
        Resize += (_, _) =>
        {
            UpdateAnimation();
            if (WindowState == FormWindowState.Minimized)
                _watch.Stop();
            else if (Visible && !_watch.Enabled)
            {
                _watch.Start();
                UpdateGameLine();
            }
        };
        Activated += (_, _) => UpdateAnimation();
        Deactivate += (_, _) => UpdateAnimation();
        _watch.Start();
        FormClosing += (_, e) =>
        {
            if (_restarting)
                return;
            if (_moving)
            {
                e.Cancel = true;
                SetStatus("Moving ChaosGate files. Wait a moment.");
                return;
            }
            if (_busy && MessageBox.Show(this, "ChaosGate is still busy. Close it anyway?", "ChaosGate",
                    MessageBoxButtons.YesNo, MessageBoxIcon.Warning) != DialogResult.Yes)
                e.Cancel = true;
        };
        FormClosed += (_, _) =>
        {
            if (!_restarting)
            {
                if (_withOverlay)
                {
                    _settings.UnwatchedSince = _startedUtc;
                    SaveSettings();
                }
                SaveWindowPosition();
            }
            EndStarting();
        };
    }

    private int S(int v) => (int)Math.Round(v * _k);
    private Size S(Size s) => new(S(s.Width), S(s.Height));
    private Rectangle R(int x, int y, int w, int h) => new(S(x), S(y), S(w), S(h));

    protected override CreateParams CreateParams
    {
        get
        {
            var cp = base.CreateParams;
            cp.Style |= 0x00020000 | 0x00080000;
            cp.ClassStyle |= 0x00020000;
            return cp;
        }
    }

    protected override void OnHandleCreated(EventArgs e)
    {
        base.OnHandleCreated(e);
        Chrome.DarkCaption(this);
        Chrome.SquareCorners(this);
        CutWindow();
    }

    protected override void OnSizeChanged(EventArgs e)
    {
        base.OnSizeChanged(e);
        if (IsHandleCreated)
            CutWindow();
    }

    private void CutWindow()
    {
        var size = ClientSize;
        if (size.Width <= 0 || size.Height <= 0)
            return;
        var c = S(WindowCut);
        using var path = new System.Drawing.Drawing2D.GraphicsPath();
        path.AddPolygon(new[]
        {
            new Point(0, c), new Point(c, 0), new Point(size.Width, 0), new Point(size.Width, size.Height - c),
            new Point(size.Width - c, size.Height), new Point(0, size.Height),
        });
        var old = Region;
        Region = new Region(path);
        old?.Dispose();
    }

    protected override void WndProc(ref Message m)
    {
        const int WM_NCHITTEST = 0x84, HTCLIENT = 1, HTCAPTION = 2, WM_NCLBUTTONDBLCLK = 0xA3, WM_SYSCOMMAND = 0x112, SC_MAXIMIZE = 0xF030;
        // Fixed layout: a caption double-click, Win+Up or a snap must not maximize the window.
        if (m.Msg == WM_NCLBUTTONDBLCLK || (m.Msg == WM_SYSCOMMAND && ((int)m.WParam.ToInt64() & 0xFFF0) == SC_MAXIMIZE))
            return;
        base.WndProc(ref m);
        if (m.Msg == WM_NCHITTEST && (int)m.Result == HTCLIENT)
        {
            var p = PointToClient(new Point((short)(m.LParam.ToInt64() & 0xFFFF), (short)((m.LParam.ToInt64() >> 16) & 0xFFFF)));
            if (p.Y < S(CaptionH))
                m.Result = HTCAPTION;
        }
    }

    protected override void OnMouseMove(MouseEventArgs e)
    {
        base.OnMouseMove(e);
        var over = _statusCut && _statusRect.Contains(e.Location);
        if (over && !_statusTip)
        {
            var text = Wrap(_status)!;
            var height = TextRenderer.MeasureText(text, SystemFonts.StatusFont ?? Font).Height;
            _tips.Show(text, this, _statusRect.Left, _statusRect.Top - height - S(12));
            _statusTip = true;
        }
        else if (!over)
            HideStatusTip();
    }

    protected override void OnMouseLeave(EventArgs e)
    {
        base.OnMouseLeave(e);
        HideStatusTip();
    }

    private void HideStatusTip()
    {
        if (!_statusTip)
            return;
        _tips.Hide(this);
        _statusTip = false;
    }

    // Windows tooltips do not wrap, so a long error runs off the screen.
    private static string? Wrap(string? text, int width = 90)
    {
        if (text == null)
            return null;
        var sb = new System.Text.StringBuilder();
        foreach (var line in text.Split('\n'))
        {
            var n = 0;
            foreach (var word in line.Split(' '))
            {
                if (n > 0 && n + 1 + word.Length > width)
                {
                    sb.Append('\n');
                    n = 0;
                }
                else if (n > 0)
                {
                    sb.Append(' ');
                    n++;
                }
                sb.Append(word);
                n += word.Length;
            }
            sb.Append('\n');
        }
        return sb.ToString().TrimEnd('\n');
    }

    protected override void OnKeyDown(KeyEventArgs e)
    {
        if (e.Control && e.KeyCode == Keys.Tab)
        {
            var current = Array.FindIndex(_tabs, t => t.Selected);
            SelectPage((current + (e.Shift ? _tabs.Length - 1 : 1)) % _tabs.Length);
            e.Handled = true;
        }
        else if (e.KeyCode == Keys.Escape && _cancel != null)
        {
            _cancel.Cancel();
            e.Handled = true;
        }
        base.OnKeyDown(e);
    }

    private void BuildLayout()
    {
        var w = BaseWidth;
        _minButton.Bounds = R(w - 92, 0, 46, CaptionH);
        _minButton.Click += (_, _) => WindowState = FormWindowState.Minimized;
        _minButton.AccessibleName = "Minimize";
        _closeButton.Bounds = R(w - 46, 0, 46, CaptionH);
        _closeButton.Click += (_, _) => Close();
        _closeButton.AccessibleName = "Close";

        _minButton.BackColor = _closeButton.BackColor = LauncherTheme.Mix(T.Accent, T.Back, 0.06f);
        _emblem.Bounds = R(45, EmblemY, 210, 210);
        _emblem.BackColor = T.Panel;
        _playButton.Bounds = R(28, PlayY, SideW - 56, 54);
        _playButton.Font = Fonts.Play;
        _playButton.BackColor = T.Panel;
        _playButton.Click += async (_, _) => await PlayAsync();
        _updateButton.Bounds = R(28, PlayY + 62, (SideW - 64) / 2, 30);
        _updateButton.Click += async (_, _) => await UpdateAsync();
        _officialButton.Bounds = R(36 + (SideW - 64) / 2, PlayY + 62, (SideW - 64) / 2, 30);
        _officialButton.Click += async (_, _) => await LaunchAsync(direct: false);
        var versionWidth = TextRenderer.MeasureText("v" + LauncherUpdate.Version, Fonts.Mono).Width;
        _cancelButton.Bounds = new Rectangle(ClientSize.Width - versionWidth - S(24) - S(76), ClientSize.Height - S(FooterH) + S(5), S(76), S(FooterH - 10));
        _cancelButton.Click += (_, _) => _cancel?.Cancel();

        var tabX = SideW + 28;
        for (var i = 0; i < _tabs.Length; i++)
        {
            var index = i;
            _tabs[i].Bounds = R(tabX, CaptionH + 16, 112, 26);
            _tabs[i].Click += (_, _) => SelectPage(index);
            tabX += 120;
        }
        foreach (var page in _pages)
        {
            page.Bounds = R(SideW + 28, CaptionH + 56, w - SideW - 56, BaseHeight - CaptionH - 56 - FooterH - 12);
            page.BackColor = Back;
        }

        BuildStatusPage(_pages[0]);
        BuildSettingsPage(_pages[1]);
        BuildUpdatesPage(_pages[2]);
        SelectPage(0);

        _tips.SetToolTip(_playButton, "Updates the game if needed, then starts it.");
        _tips.SetToolTip(_officialButton, "Opens the official launcher. If the overlay is on, it also loads in the game you start there.");
        _tips.SetToolTip(_autoLoginCheck, "Types your saved login into the game's login box, once each time you start the game.");

        Controls.AddRange(new Control[] { _minButton, _closeButton, _emblem, _playButton, _updateButton, _officialButton, _cancelButton });
        Controls.AddRange(_tabs);
        Controls.AddRange(_pages);
    }

    private void BuildStatusPage(Panel page)
    {
        var width = page.Width / _k;
        var rows = new[] { _clientRow, _serverRow, _rendererRow, _overlayRow, _pluginsRow, _loginRow };
        for (var i = 0; i < rows.Length; i++)
        {
            rows[i].Bounds = R(0, i * 34, (int)width, 30);
            rows[i].NameWidth = S(100);
            rows[i].Font = Fonts.Body;
            rows[i].MouseEnter += (s, _) => _tips.SetToolTip((Control)s!, Wrap(((StatusRow)s!).Tip));
            page.Controls.Add(rows[i]);
        }
        var bw = ((int)width - 24) / 4;
        _settingsButton.Bounds = R(0, 220, bw, 30);
        _settingsButton.Click += async (_, _) => await GameSettingsAsync();
        _notesButton.Bounds = R(bw + 8, 220, bw, 30);
        _notesButton.Click += async (_, _) => await PatchNotesAsync();
        _refreshButton.Bounds = R(2 * (bw + 8), 220, bw, 30);
        _refreshButton.Click += async (_, _) => await RefreshAsync();
        _logButton.Bounds = R(3 * (bw + 8), 220, bw, 30);
        _logButton.Click += (_, _) => OpenLatestLog();
        page.Controls.AddRange(new Control[] { _settingsButton, _notesButton, _refreshButton, _logButton });
    }

    private void BuildSettingsPage(Panel page)
    {
        var width = (int)(page.Width / _k);
        page.Controls.Add(new SectionLabel("Game folder") { Bounds = R(0, 0, width, 18) });
        page.Controls.Add(new SectionLabel("Overlay") { Bounds = R(0, 92, width, 18) });
        page.Controls.Add(new SectionLabel("Login") { Bounds = R(0, 184, width, 18) });
        page.Controls.Add(new SectionLabel("Open folder") { Bounds = R(0, 276, width, 18) });
        _rootBox.Bounds = R(0, 24, width - 188, 26);
        _rootBox.ReadOnly = true;
        _rootBox.BackColor = Panel;
        _rootBox.ForeColor = Fore;
        _rootBox.BorderStyle = BorderStyle.FixedSingle;
        _rootBox.Text = _install.Root;
        _detectButton.Bounds = R(width - 180, 23, 84, 28);
        _detectButton.Click += async (_, _) => await DetectAsync();
        _browseButton.Bounds = R(width - 88, 23, 88, 28);
        _browseButton.Click += async (_, _) => await BrowseAsync();

        _closeCheck.Bounds = R(0, 56, width, 26);

        _overlayCheck.Bounds = R(0, 116, width, 26);
        _keyValue.Bounds = R(0, 148, width - 96, 24);
        _keyValue.TextAlign = ContentAlignment.MiddleLeft;
        _keyButton.Bounds = R(width - 88, 146, 88, 28);
        _keyButton.Click += (_, _) => BeginKeyCapture();
        UpdateKeyLine();

        _loginValue.Bounds = R(0, 210, width - 188, 24);
        _loginValue.AutoEllipsis = true;
        _loginValue.TextAlign = ContentAlignment.MiddleLeft;
        _loginSetButton.Bounds = R(width - 180, 208, 84, 28);
        _loginSetButton.Click += (_, _) => EditLogin();
        _loginForgetButton.Bounds = R(width - 88, 208, 88, 28);
        _loginForgetButton.Click += (_, _) => ForgetLogin();
        _autoLoginCheck.Bounds = R(0, 240, width, 26);

        var fw = (width - 24) / 4;
        var folders = new (string Text, Func<string> Path, bool Create)[]
        {
            ("Game folder", () => _install.Root, false),
            ("Game logs", () => _install.LogsDir, false),
            ("ChaosGate logs", () => LauncherSettings.LogDir, true),
            ("ChaosGate data", () => LauncherSettings.HomeDir, true),
        };
        for (var i = 0; i < folders.Length; i++)
        {
            var f = folders[i];
            var b = new GateButton { Text = f.Text, Bounds = R(i * (fw + 8), 300, fw, 28) };
            b.Click += (_, _) => OpenFolder(f.Path(), f.Create);
            page.Controls.Add(b);
        }

        page.Controls.AddRange(new Control[] { _rootBox, _detectButton, _browseButton, _overlayCheck, _autoLoginCheck, _closeCheck,
            _loginValue, _loginSetButton, _loginForgetButton, _keyValue, _keyButton });
    }

    private void UpdateKeyLine()
    {
        _keyValue.Text = _capturingKey ? "Press the new menu key (Esc cancels)" : "Menu key: " + KeyName(ReadToggleKey());
        _keyValue.ForeColor = _capturingKey ? Fore : Dim;
        _keyButton.Text = _capturingKey ? "Cancel" : "Change";
    }

    private void BeginKeyCapture()
    {
        _capturingKey = !_capturingKey;
        UpdateKeyLine();
    }

    private void EndKeyCapture()
    {
        if (!_capturingKey)
            return;
        _capturingKey = false;
        UpdateKeyLine();
    }

    // Same keys the in-game capture refuses: modifiers, Caps Lock, Win, Tab, Enter, Space and F4 (Alt+F4).
    private static bool UsableToggleKey(uint vk) =>
        vk is > 0 and <= 0xFE and not (0x01 or 0x02 or 0x09 or 0x0D or 0x10 or 0x11 or 0x12 or 0x14 or 0x1B or 0x20 or 0x5B or 0x5C or 0x73)
        && vk is not (>= 0xA0 and <= 0xA5);

    protected override bool ProcessCmdKey(ref Message msg, Keys keyData)
    {
        if (!_capturingKey)
            return base.ProcessCmdKey(ref msg, keyData);
        var vk = (uint)(keyData & Keys.KeyCode);
        if (vk == 0x1B)
            EndKeyCapture();
        else if (!UsableToggleKey(vk))
            SetStatus(KeyName(vk) + " can't open the menu. Pick another key.");
        else
        {
            Directory.CreateDirectory(LauncherSettings.HomeDir);
            var saved = WritePrivateProfileStringW("overlay", "toggle_key", $"0x{vk:X2}", OverlayIni);
            EndKeyCapture();
            UpdateOverlayLine();
            SetStatus(!saved ? "The menu key could not be saved." : $"Menu key set to {KeyName(vk)}." + (_running ? " It applies from the next game start." : ""));
        }
        return true;
    }

    private const string Notice = "Unofficial community launcher and plugin host for .hack//Epitaph. "
                                + "Use it at your own risk and follow the server's rules.";

    private const string Facts = "- Game files are never changed. The overlay loads only in games started from ChaosGate.\n"
                               + "- Game updates use the official launcher's own code, and only launcher versions ChaosGate knows.\n"
                               + "- Your login is encrypted on this PC and typed only into the game.\n"
                               + "- At the .hack//Epitaph team's request, plugins add no automation, reveal nothing the game hides "
                               + "and replace nothing players earn or buy.\n\n"
                               + "Not affiliated with the .hack//Epitaph team or the owners of .hack.";

    private int _updateActionsY, _updateTogglesY;
    private Label? _noticeLabel, _factsLabel;

    private void BuildUpdatesPage(Panel page)
    {
        var width = (int)(page.Width / _k);
        var y = 0;
        _updateLabel.Bounds = R(0, y, width - 160, 28);
        _updateLabel.AutoEllipsis = true;
        _updateLabel.TextAlign = ContentAlignment.MiddleLeft;
        _updateLabel.ForeColor = Dim;
        _checkUpdateButton.Bounds = R(width - 150, y, 150, 28);
        _checkUpdateButton.Click += async (_, _) => await CheckUpdateAsync(startup: false);
        _updateActionsY = y + 36;
        _updateTogglesY = _updateActionsY + 38;
        _applyUpdateButton.Bounds = R(0, _updateActionsY, 150, 28);
        _applyUpdateButton.Click += async (_, _) => await ApplyUpdateAsync();
        _updateNotesButton.Bounds = R(158, _updateActionsY, 120, 28);
        _updateNotesButton.Click += (_, _) => ShowUpdateNotes();
        _goBackButton.Bounds = R(0, _updateActionsY, 200, 28);
        _goBackButton.Click += async (_, _) => await GoBackAsync();
        _repairButton.Bounds = R(0, _updateActionsY, 120, 28);
        _repairButton.Click += async (_, _) => await RepairAsync();
        _tips.SetToolTip(_repairButton, "May restart ChaosGate.");
        var noticeY = AddText(page, Notice, Fore, 0, width);
        _noticeLabel = (Label)page.Controls[^1];
        AddText(page, Facts, Dim, noticeY + 10, width);
        _factsLabel = (Label)page.Controls[^1];
        PlaceUpdateToggles(false);
        _updateCheckBox.Enabled = _updateBetaBox.Enabled = _updater.Enabled;
        _tips.SetToolTip(_updateBetaBox, "Testing versions may have bugs. If you turn this off, you keep the version you have until a newer normal release.");
        page.Controls.AddRange(new Control[] { _updateLabel, _checkUpdateButton, _applyUpdateButton, _updateNotesButton, _goBackButton, _repairButton,
            _updateCheckBox, _updateBetaBox });
    }

    private void PlaceUpdateToggles(bool actions)
    {
        var width = (int)(_pages[2].Width / _k);
        var y = actions ? _updateTogglesY : _updateActionsY;
        _updateCheckBox.Bounds = R(0, y, width / 2, 26);
        _updateBetaBox.Bounds = R(width / 2, y, width - width / 2, 26);
        if (_noticeLabel == null || _factsLabel == null)
            return;
        var gap = _factsLabel.Top - _noticeLabel.Top;
        _noticeLabel.Top = S(y + 26 + 24);
        _factsLabel.Top = _noticeLabel.Top + gap;
    }

    // Returns the bottom edge in base units.
    private int AddText(Panel page, string text, Color color, int y, int width)
    {
        var px = TextRenderer.MeasureText(text, Fonts.Body, new Size(S(width), int.MaxValue), TextFormatFlags.WordBreak | TextFormatFlags.NoPrefix).Height;
        var h = (int)Math.Ceiling(px / _k) + 2;
        page.Controls.Add(new Label { Bounds = R(0, y, width, h), ForeColor = color, Font = Fonts.Body, UseMnemonic = false, Text = text });
        return y + h;
    }

    private void SelectPage(int index)
    {
        EndKeyCapture();
        for (var i = 0; i < _tabs.Length; i++)
        {
            _tabs[i].Selected = i == index;
            _pages[i].Visible = i == index;
        }
    }

    protected override void OnPaint(PaintEventArgs e)
    {
        base.OnPaint(e);
        var g = e.Graphics;
        Fonts.Smooth(g);
        var t = T;
        var w = ClientSize.Width;
        var h = ClientSize.Height;
        var cap = S(CaptionH);
        var side = S(SideW);
        var foot = S(FooterH);

        var cut = S(WindowCut);
        using (var band = new System.Drawing.Drawing2D.LinearGradientBrush(new Rectangle(0, 0, w, cap),
                   LauncherTheme.Mix(t.Accent, t.Back, 0.34f), LauncherTheme.Mix(t.Accent, t.Back, 0.04f), 0f))
            g.FillRectangle(band, 0, 0, w, cap);
        GateEmblem.Draw(g, new RectangleF(S(12), S(5), S(20), S(20)), 1f, true, halo: false);
        LauncherTheme.TextSpaced(g, "CHAOSGATE", Fonts.Strip, LauncherTheme.Mix(t.Accent2, t.Back, 0.6f), S(39), S(9), 1.5f);

        using (var panel = new SolidBrush(t.Panel))
            g.FillRectangle(panel, 0, cap, side, h - cap - foot);

        // Triangle pair in the side panel's top-right corner; "//" right of the tabs.
        var ornament = LauncherTheme.Mix(t.Dim, t.Back, 0.4f);
        Gate.TrianglePair(g, new PointF(side - S(36), cap + S(10)), S(12), LauncherTheme.Mix(t.Dim, t.Panel, 0.4f));
        var tabsRight = _tabs[^1].Right;
        if (w - S(48) > tabsRight + S(8))
            Gate.DoubleSlash(g, new RectangleF(w - S(48), cap + S(20), S(22), S(18)), ornament);

        var title = "ChaosGate";
        var ts = g.MeasureString(title, Gate.Header);
        using (var fore = new SolidBrush(t.Fore))
            g.DrawString(title, Gate.Header, fore, (side - ts.Width) / 2f, S(TitleY));

        using (var border = new Pen(t.Border))
        {
            g.DrawLine(border, 0, cap, w, cap);
            g.DrawLine(border, side, cap, side, h - foot);
            g.DrawLine(border, 0, h - foot, w, h - foot);
            // Crisp diagonals so the outline follows the window region's pixel steps.
            var mode = g.SmoothingMode;
            g.SmoothingMode = System.Drawing.Drawing2D.SmoothingMode.None;
            g.DrawPolygon(border, Gate.Chamfer(new Rectangle(0, 0, w - 1, h - 1), cut, true, true));
            g.SmoothingMode = mode;
        }

        using (var footBack = new SolidBrush(LauncherTheme.Mix(t.Panel, t.Back, 0.5f)))
            g.FillPolygon(footBack, Gate.Chamfer(new Rectangle(1, h - foot + 1, w - 3, foot - 3), cut - 1, false, true));
        if (_progress >= 0)
        {
            using var bar = new SolidBrush(t.Accent);
            g.FillRectangle(bar, 1, h - foot + 1, (int)((w - 2) * Math.Clamp(_progress, 0, 100) / 100f), S(3));
        }
        var version = "v" + LauncherUpdate.Version;
        var vs = TextRenderer.MeasureText(version, Fonts.Mono);
        TextRenderer.DrawText(g, version, Fonts.Mono, new Point(w - vs.Width - S(12), h - foot + (foot - vs.Height) / 2), t.Dim);
        var statusRight = _cancelButton.Visible ? _cancelButton.Left - S(12) : w - vs.Width - S(24);
        _statusRect = new Rectangle(S(12), h - foot, statusRight - S(12), foot);
        _statusCut = TextRenderer.MeasureText(g, "> " + _status, Fonts.Mono, Size.Empty, TextFormatFlags.NoPrefix).Width > _statusRect.Width;
        TextRenderer.DrawText(g, "> " + _status, Fonts.Mono, _statusRect,
            _busy ? t.Accent2 : LauncherTheme.Mix(t.Fore, t.Dim, 0.6f),
            TextFormatFlags.VerticalCenter | TextFormatFlags.EndEllipsis | TextFormatFlags.NoPrefix);
    }

    private void SetStatus(string text)
    {
        _status = text;
        HideStatusTip();
        Invalidate(new Rectangle(0, ClientSize.Height - S(FooterH), ClientSize.Width, S(FooterH)));
    }

    private void SetProgress(int value)
    {
        _progress = value;
        Invalidate(new Rectangle(0, ClientSize.Height - S(FooterH), ClientSize.Width, S(FooterH)));
    }

    private async Task UseInstallAsync(string root)
    {
        _settings.InstallRoot = root;
        SaveSettings();
        _install = new GameInstall(root);
        _rootBox.Text = _install.Root;
        await RefreshAsync();
    }

    // True when an install was found and has been read.
    private async Task<bool> DetectAsync(bool quiet = false)
    {
        if (_busy)
            return false;
        SetBusy(true, "Looking for the game...");
        var found = await Task.Run(InstallLocator.Detect);
        SetBusy(false, found == null ? (quiet ? "" : "Not found. Use Browse.") : "Found " + found);
        if (found == null)
            return false;
        await UseInstallAsync(found);
        return true;
    }

    // No animation while unfocused or in game.
    private void UpdateAnimation() =>
        _emblem.Animate = WindowState != FormWindowState.Minimized && ActiveForm == this && !_running;

    private async Task BrowseAsync()
    {
        using var dlg = new FolderBrowserDialog
        {
            Description = "Game folder (with Epitaph Launcher.exe)",
            UseDescriptionForTitle = true,
            SelectedPath = _install.Root,
        };
        if (dlg.ShowDialog(this) != DialogResult.OK)
            return;
        var root = InstallLocator.Normalize(dlg.SelectedPath);
        if (root == null)
        {
            MessageBox.Show(this, "That isn't the game folder. Pick the one with Epitaph Launcher.exe and the Data folder.",
                "ChaosGate", MessageBoxButtons.OK, MessageBoxIcon.Information);
            return;
        }
        await UseInstallAsync(root);
    }

    private async Task RefreshAsync()
    {
        if (_busy)
            return;
        SetBusy(true, "Checking the game folder...");
        var install = await ReloadInstallAsync();
        var readOnly = LauncherSettings.ReadOnly && Settled && install.HasOfficialLauncher && !_readOnlySaid;
        _readOnlySaid |= readOnly;
        SetBusy(false, readOnly ? LauncherSettings.ReadOnlyText : install.Problem ?? ReadyText);
        UpdateAll();
    }

    // Reads the install on a worker into a new instance; it replaces _install unless another folder was chosen meanwhile.
    private async Task<GameInstall> ReloadInstallAsync()
    {
        var root = _install.Root;
        var fresh = await Task.Run(() => GameInstall.Load(root));
        if (_install.Root == fresh.Root)
            _install = fresh;
        return fresh;
    }

    private async Task PlayAsync()
    {
        if (!BridgeClient.Available)
        {
            await LaunchAsync(direct: false);
            return;
        }
        _bridgeRefused = false;
        if (await UpdateAsync())
            await LaunchAsync(direct: true, official: _official);
        else if (_bridgeRefused)
            await LaunchAsync(direct: false, "ChaosGate doesn't support this version of the official launcher yet.");
    }

    // Returns true when the game is current and ready to start.
    private async Task<bool> UpdateAsync()
    {
        if (_busy || _running)
            return false;
        SetBusy(true, "Checking the official launcher...");
        SetProgress(0);
        var cancel = BeginCancellable();
        try
        {
            _official = null;
            var root = _install.Root;
            var patcher = await BridgeClient.RunAsync("check-patcher", root, cancel: cancel);
            if (patcher.Status == BridgeStatus.PatcherUpdate)
            {
                EndCancellable();
                SetBusy(false, "The official launcher needs an update.");
                if (MessageBox.Show(this, "The official launcher needs to update itself.\n\nOpen it now? Close it when it is done, then press Play again.",
                        "ChaosGate", MessageBoxButtons.YesNo, MessageBoxIcon.Information) == DialogResult.Yes)
                    await LaunchAsync(direct: false, keepOpen: true);
                return false;
            }
            if (!CheckBridge(patcher, "Could not check the official launcher"))
                return false;

            var progress = new Progress<(int Percent, string Label)>(p =>
            {
                SetProgress(p.Percent);
                SetStatus(p.Label);
            });
            // The official updater writes game files; stopping it midway is not safe.
            EndCancellable();
            SetStatus("Checking for updates...");
            var update = await BridgeClient.RunAsync("update", root, progress);
            if (!CheckBridge(update, "Update failed"))
                return false;

            var install = await ReloadInstallAsync();
            UpdateAll();
            var version = update.Values.TryGetValue("version", out var v) ? v : install.ClientVersion;
            if (update.Values.TryGetValue("client", out var client) && update.Values.TryGetValue("args", out var args))
                _official = new OfficialLaunch(client, update.Values.TryGetValue("sha256", out var sha) ? sha : "", args);
            if (!install.CanLaunchWith(_official))
            {
                SetBusy(false, install.Problem ?? "The update finished, but ChaosGate can't start the game. Press \"Official launcher\" and start it there.");
                return false;
            }
            SetBusy(false, string.IsNullOrEmpty(version) ? "Up to date." : $"Up to date ({version}).");
            return true;
        }
        catch (OperationCanceledException)
        {
            EndCancellable();
            await ReloadInstallAsync();
            UpdateAll();
            SetBusy(false, "Update cancelled.");
            return false;
        }
        catch (Exception ex)
        {
            Program.Log("update: " + ex);
            SetBusy(false, ex.Message);
            return false;
        }
        finally
        {
            EndCancellable();
            if (!IsDisposed)
            {
                SetProgress(-1);
                if (_busy)
                    SetBusy(false, _status);
            }
        }
    }

    // Set when the bridge refused the official launcher, so Play can hand over to it.
    private bool _bridgeRefused;

    // Launch arguments from the last successful bridge update, used by the Play that follows it.
    private OfficialLaunch? _official;

    public const string NoAnswerText = "The server doesn't answer. It may be down, or a download or stream is filling your connection.";

    private bool CheckBridge(BridgeResult r, string what)
    {
        switch (r.Status)
        {
            case BridgeStatus.Ok:
                return true;
            case BridgeStatus.Unsupported:
                _bridgeRefused = BridgeClient.Available;
                SetBusy(false, (r.Error ?? "ChaosGate doesn't support this version of the official launcher yet.") + " Press \"Official launcher\" instead.");
                return false;
            default:
                SetBusy(false, r.Values.ContainsKey("no-answer") ? NoAnswerText : what + ": " + (r.Error ?? "unknown error"));
                Program.Log("bridge: " + what + ": " + System.Text.RegularExpressions.Regex.Replace(r.Error ?? "unknown error", @"'[^']*[\\/]([^'\\/]+)'", "'$1'"));
                return false;
        }
    }

    private async Task GameSettingsAsync()
    {
        if (_busy || _running)
            return;
        SetBusy(true, "Game settings are open.");
        try
        {
            var r = await BridgeClient.RunAsync("settings", _install.Root);
            if (!CheckBridge(r, "Could not open the settings"))
                return;
            var saved = r.Values.TryGetValue("saved", out var s) && s == "1";
            await ReloadInstallAsync();
            UpdateAll();
            SetBusy(false, saved ? "Game settings saved." : "Game settings unchanged.");
        }
        catch (Exception ex)
        {
            SetBusy(false, ex.Message);
        }
        finally
        {
            if (_busy)
                SetBusy(false, _status);
        }
    }

    private async Task PatchNotesAsync()
    {
        if (_busy)
            return;
        SetBusy(true, "Loading patch notes...");
        try
        {
            var r = await BridgeClient.RunAsync("notes", _install.Root);
            if (!CheckBridge(r, "Could not load the patch notes"))
                return;
            SetBusy(false, ReadyText);
            using var dlg = new NotesForm(r.Notes ?? "");
            dlg.ShowDialog(this);
        }
        catch (Exception ex)
        {
            SetBusy(false, ex.Message);
        }
        finally
        {
            if (_busy)
                SetBusy(false, _status);
        }
    }

    private void EditLogin()
    {
        using var dlg = new LoginForm(LoginStore.LoadUsername() ?? "");
        if (dlg.ShowDialog(this) != DialogResult.OK)
            return;
        try
        {
            LoginStore.Save(dlg.Username, dlg.Password);
            SetStatus(_autoLoginCheck.Checked ? "Login saved." : "Login saved, but \"Log in automatically\" is off.");
        }
        catch (Exception ex)
        {
            SetStatus(ex.Message);
        }
        finally
        {
            dlg.ClearPassword();
        }
        UpdateLoginLine();
    }

    private void ForgetLogin()
    {
        if (MessageBox.Show(this, "Remove the saved login from this PC?", "ChaosGate", MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes)
            return;
        try
        {
            LoginStore.Forget();
            SetStatus("Saved login removed.");
        }
        catch (Exception ex)
        {
            SetStatus(ex.Message);
        }
        UpdateLoginLine();
    }

    private void SetBusy(bool busy, string status)
    {
        _busy = busy;
        SetStatus(status);
        SetButtons();
    }

    private void UpdateAll()
    {
        var i = _install;
        switch (i.State)
        {
            case ClientState.Current:
                _clientRow.Set($"{i.ClientVersion}, installed", Level.Good);
                break;
            case ClientState.Changed:
                _clientRow.Set($"{i.ClientVersion}. Press Play to check for updates.", Level.Warn);
                break;
            case ClientState.UpdatePending:
                _clientRow.Set("The last update was interrupted. Press Play to update again.", Level.Warn);
                break;
            default:
                _clientRow.Set(i.Problem ?? "Not found", Level.Bad);
                break;
        }

        UpdateServerLine();
        ProbeServerIfDue();

        if (i.State == ClientState.Missing)
            _rendererRow.Set("-", Level.Off);
        else if (i.IsDx12)
            _rendererRow.Set(i.BackendName, Level.Good, "The overlay loads after the game window opens.");
        else if (i.BackendSupportsOverlay)
            _rendererRow.Set(i.BackendName, Level.Good);
        else
            _rendererRow.Set($"{i.BackendName}. The overlay needs Automatic, Vulkan or DirectX 12.", Level.Warn, "Change the renderer in Game settings.");

        _rootBox.Text = i.Root;
        UpdateOverlayLine();
        UpdateLoginLine();
        UpdatePluginsLine();
        UpdateGameLine();
    }

    // The server address is never shown, only whether it answers and whether the connection is set up.
    private void UpdateServerLine()
    {
        var i = _install;
        var setUp = i.Endpoint.Equals(i.ConnectionEndpoint, StringComparison.OrdinalIgnoreCase);
        if (i.Endpoint.Length == 0)
            _serverRow.Set("Unknown", Level.Off);
        else if (!ServerProbe.TryParse(i.Endpoint, out _, out _))
            _serverRow.Set(setUp ? "Public, ready" : "Public. Play sets up the connection.", setUp ? Level.Good : Level.Warn);
        else if (_serverUp == null ||!_serverProbed.Equals(i.Endpoint, StringComparison.OrdinalIgnoreCase))
            _serverRow.Set("Checking...", Level.Off);
        else if (_serverUp == false)
            _serverRow.Set("Offline", Level.Bad, "The game server does not answer. It may be down or in maintenance.");
        else if (setUp)
            _serverRow.Set("Reachable", Level.Good, ReachableTip);
        else
            _serverRow.Set("Reachable. Play sets up the connection.", Level.Warn, ReachableTip);
    }

    // A connection only shows the server is up; the game asks for the login state itself.
    private const string ReachableTip = "The game server answers. Logins can still be closed, for example during maintenance.";

    private async void ProbeServerIfDue()
    {
        var endpoint = _install.Endpoint;
        if (_serverProbing || _running || endpoint.Length == 0 || WindowState == FormWindowState.Minimized)
            return;
        var same = _serverProbed.Equals(endpoint, StringComparison.OrdinalIgnoreCase);
        if (same && DateTime.UtcNow - _serverProbeAt < TimeSpan.FromSeconds(ServerProbeSeconds))
            return;
        _serverProbing = true;
        try
        {
            var up = await ServerProbe.ReachableAsync(endpoint);
            if (IsDisposed)
                return;
            if (up == null && !same)
                Program.Log("server probe: endpoint not in host:port form");
            else if (up != null && (up != _serverUp || !same))
                Program.Log("server probe: " + (up == true ? "reachable" : "offline"));
            _serverUp = up;
            _serverProbed = endpoint;
            _serverProbeAt = DateTime.UtcNow;
            UpdateServerLine();
        }
        catch (Exception ex)
        {
            Program.Log("server probe: " + ex.Message);
        }
        finally
        {
            _serverProbing = false;
        }
    }

    public const string MissingFilesText = "Files are missing. Unzip ChaosGate again over its folder.";
    private const string MissingFilesTip = "ChaosGate files are missing, maybe removed by a virus scanner. Unzip ChaosGate again over its folder.";

    private void UpdateOverlayLine()
    {
        if (!_overlayCheck.Checked)
            _overlayRow.Set("Off", Level.Off);
        else if (!GameLauncher.OverlayFilesPresent)
            _overlayRow.Set("Overlay files missing in the ChaosGate folder", Level.Bad, MissingFilesTip);
        else if (!_install.BackendSupportsOverlay)
            _overlayRow.Set("Won't load with this renderer", Level.Warn, "Change the renderer in Game settings.");
        else if (WineMode.OnMac && !_install.IsDx12)
            _overlayRow.Set("Needs DirectX 12 on Mac", Level.Warn, StartDiagnostics.MacText);
        else if (_install.IsDx12 && !Dx12Loader.Available)
            _overlayRow.Set("DX12 loader missing in the ChaosGate folder", Level.Bad, MissingFilesTip);
        else if (OverlayBlock() is { } block)
            _overlayRow.Set(OverlayOffText(block), Level.Warn);
        else if (_install.IsDx12)
            _overlayRow.Set($"Ready (DX12). {ToggleKeyName()} opens it in game.", Level.Good);
        else
            _overlayRow.Set($"Ready. {ToggleKeyName()} opens it in game.", Level.Good);
    }

    // The signed kill list names game versions the overlay must not load on.
    private ClientBlock? OverlayBlock() => SignedLists.OverlayOffFor(_safety.Current, _install.ClientVersion, () => _install.ClientSha256);

    private string OverlayOffText(ClientBlock b) =>
        _install.ClientVersion.Length > 0 ? $"Off for game version {_install.ClientVersion}: {b.Reason}" : "Off: " + b.Reason;

    private void ApplySafety(SafetyList? fetched)
    {
        if (_safety.Accept(fetched) is { } problem)
            Program.Log("overlay kill list: " + problem);
        if (IsDisposed)
            return;
        UpdateOverlayLine();
        UpdatePluginsLine();
    }

    private bool _safetyFetching;

    // Reads only the kill list from the release file; offers nothing.
    private async Task RefreshSafetyAsync()
    {
        if (!_updater.CanFetch || _safetyFetching)
            return;
        _safetyFetching = true;
        SafetyList? fetched;
        try
        {
            fetched = await _updater.FetchSafetyAsync();
        }
        finally
        {
            _safetyFetching = false;
        }
        if (fetched != null)
            ApplySafety(fetched);
    }

    private void UpdatePluginsLine()
    {
        var enabled = Plugins.EnabledStatus();
        if (!_overlayCheck.Checked)
        {
            _pluginsRow.Set(enabled.Count == 0 ? "None enabled" : $"{enabled.Count} enabled, but the overlay is off", Level.Off,
                enabled.Count == 0 ? null : string.Join(", ", enabled.Select(p => p.Name)));
            return;
        }
        if (enabled.Count == 0)
        {
            _pluginsRow.Set($"None. Add some in game with {ToggleKeyName()}.", Level.Info);
            return;
        }
        if (_install.BackendSupportsOverlay && GameLauncher.OverlayFilesPresent && OverlayBlock() is { } block)
        {
            _pluginsRow.Set($"{enabled.Count} enabled, paused for this game version", Level.Warn, OverlayOffText(block));
            return;
        }
        // Errors and holds are the ones the framework recorded in the last game session; a pause ends with the block.
        enabled = enabled.Select(p => p.Hold?.Badge == "PAUSED" ? p with { Hold = null } : p).ToList();
        var failed = enabled.Count(p => p.Error != null);
        var held = enabled.Count(p => p.Error == null && p.Hold != null);
        var level = failed == enabled.Count ? Level.Bad : failed + held > 0 ? Level.Warn : Level.Good;
        var (text, detail) = Plugins.Summary(enabled);
        _pluginsRow.Set(text, level, detail);
    }

    private void UpdateLoginLine()
    {
        var user = LoginStore.LoadUsername();
        if (user != null && LoginStore.IsCreateName(user))
        {
            const string create = "The saved name ends in _C, which makes the server create the account again. Automatic login stays off until you save the name without _C.";
            _loginRow.Set("The name ends in _C. Save it without _C.", Level.Warn, create);
            _loginValue.Text = create;
            _loginValue.ForeColor = T.Warn;
        }
        else if (user != null)
        {
            _loginRow.Set(!_autoLoginCheck.Checked ? $"{user}, automatic login off" : _overlayCheck.Checked ? $"{user}, logs in automatically" : $"{user}. Automatic login needs the overlay.",
                _autoLoginCheck.Checked && _overlayCheck.Checked ? Level.Good : Level.Off);
            _loginValue.Text = "Login saved for " + user;
            _loginValue.ForeColor = Fore;
        }
        else if (LoginStore.Exists)
        {
            const string unreadable = "The saved login can't be read on this PC or Windows account. Enter it again.";
            _loginRow.Set("Can't be read. Enter it again.", Level.Warn, unreadable);
            _loginValue.Text = unreadable;
            _loginValue.ForeColor = T.Warn;
        }
        else
        {
            _loginRow.Set("Not saved", Level.Off);
            _loginValue.Text = "No login saved";
            _loginValue.ForeColor = Dim;
        }
        _loginForgetButton.Enabled = LoginStore.Exists;
        _loginSetButton.Text = LoginStore.Exists ? "Change..." : "Set...";
    }

    // Lists processes only while no client is held; a held client is checked through its own handle.
    private void UpdateGameLine()
    {
        _watched = GameLauncher.StillRunning(_watched);
        if (_watched.Length == 0 && (WindowState != FormWindowState.Minimized || _starting || _running))
            _watched = GameLauncher.FindRunningClients(_install);
        var running = _watched.Length > 0;
        var exited = _running && !running;
        _running = running;
        if (running && _watched.All(p => p.Id != _exitPid))
        {
            if (_exit != null)
                NoteExit();
            _exitPid = _watched[0].Id;
            _exit = GameExit.Open(_exitPid);
        }
        if (_starting && (_running || DateTime.UtcNow >= _startingUntil || StartingLauncherExited()))
            EndStarting();
        if (exited)
            OnGameExited();
        UpdateAnimation();
        SetButtons();
    }

    // The session's plugin errors and holds are on disk now, and the official launcher may have changed the renderer or the client.
    private async void OnGameExited()
    {
        NoteExit();
        UpdateOverlayLine();
        UpdateLoginLine();
        UpdatePluginsLine();
        if (!_busy)
        {
            await ReloadInstallAsync();
            if (IsDisposed)
                return;
            UpdateAll();
        }
        await RefreshSafetyAsync();
    }

    private void NoteExit()
    {
        if (_exit?.Code() is { } code)
        {
            Program.Log($"game ended after {_exit.Ran.TotalMinutes:0} min: exit code {GameExit.Text(code)}");
            if (GameExit.IsCrash(code))
                NoteCrash("The game crashed.");
        }
        _exit?.Dispose();
        _exit = null;
        _exitPid = 0;
        _withOverlay = _withoutPlugins = false;
    }

    // Counts once per session.
    private void NoteCrash(string? status)
    {
        if (_withOverlay)
        {
            _settings.AskAfterCrash = true;
            SaveSettings();
            if (status != null)
                SetStatus(status + " The next start can leave the plugins out.");
        }
        else if (_withoutPlugins)
            SetStatus("The game also crashed without plugins.");
        _withOverlay = _withoutPlugins = false;
    }

    // The game kept running after ChaosGate closed.
    private async Task CatchUpAsync()
    {
        if (_settings.UnwatchedSince is not { } since)
            return;
        UpdateGameLine();
        if (_running)
        {
            (_withOverlay, _startedUtc, _settings.UnwatchedSince) = (true, since, null);
            SaveSettings();
            return;
        }
        var install = _install;
        var crashed = await Task.Run(() => GameExit.CrashedSince(since, Path.GetFileName(install.Client), install.LogsDir));
        if (IsDisposed || _settings.UnwatchedSince != since)
            return;
        _settings.UnwatchedSince = null;
        _settings.AskAfterCrash |= crashed;
        SaveSettings();
        if (crashed && !_busy)
            SetStatus("The game crashed. The next start can leave the plugins out.");
    }

    // Asked once per crash.
    private bool LeavePluginsOut(bool ask)
    {
        if (!_settings.AskAfterCrash)
            return false;
        _settings.AskAfterCrash = false;
        SaveSettings();
        return ask && MessageBox.Show(this, "The game crashed last time. Start it without the overlay and plugins this time?\n\n"
                                     + "If it runs fine without them, one of the plugins may be the cause.",
            "ChaosGate", MessageBoxButtons.YesNo, MessageBoxIcon.Question, MessageBoxDefaultButton.Button2) == DialogResult.Yes;
    }

    // An unconfirmed or half-restored update may still move files: no game starts until it is settled.
    private bool Settled => !_confirmFailed && LauncherUpdate.RecoveryError == null && !_needsRepair;

    private const string UnconfirmedText = "Could not record the update. Close ChaosGate and start it again.";

    public const string RepairText = "Play is off because an update was not finished. Open Updates and press Repair.";
    public const string AdminRepairText = "An update was not finished, so Play is off. Close ChaosGate and start it once as administrator.";

    private string ReadyText => LauncherUpdate.NeedsAdmin ? AdminRepairText : _confirmFailed ? UnconfirmedText
        : !Settled ? RepairText
        : _settings.Unreadable ? LauncherSettings.UnreadableText
        : "Ready.";

    private void SetButtons()
    {
        var idle = !_busy && !_running && !_starting;
        var ready = _install.HasOfficialLauncher;
        _browseButton.Enabled = _detectButton.Enabled = !_busy;
        var settled = Settled;
        _playButton.Enabled = idle && ready && settled;
        _playButton.Text = _running ? "IN GAME" : _starting ? "STARTING" : "PLAY";
        _officialButton.Enabled = idle && ready && settled;
        _updateButton.Enabled = idle && ready && BridgeClient.Available;
        _settingsButton.Enabled = idle && ready && BridgeClient.Available;
        _notesButton.Enabled = !_busy && ready && BridgeClient.Available;
        _refreshButton.Enabled = !_busy;
        _checkUpdateButton.Enabled = _updater.Enabled && !_busy && !_running && !_checking;
        _applyUpdateButton.Enabled = _goBackButton.Enabled = idle && _inject == null && !_checking && !_confirmFailed;
        _repairButton.Enabled = idle && _inject == null;
        _emblem.Mode = _busy || _starting ? GateMode.Busy : _running ? GateMode.Running : ready ? GateMode.Idle : GateMode.Offline;
    }

    // keepOpen: Play is needed again after this start, so "Close ChaosGate when..." waits for the next one.
    private async Task LaunchAsync(bool direct, string? note = null, OfficialLaunch? official = null, bool keepOpen = false)
    {
        if (_busy || _starting)
            return;
        SetBusy(true, direct ? "Starting the game..." : "Starting the official launcher...");
        GameInstall install;
        try
        {
            install = await ReloadInstallAsync();
        }
        catch (Exception ex)
        {
            Program.Log("launch: " + ex.Message);
            SetBusy(false, ex.Message);
            return;
        }
        SetBusy(false, _status);
        // One game at a time, modded or not: a second client would read the same controller.
        if (GameRunning())
        {
            SetStatus("A game is already running. Only one game at a time.");
            UpdateGameLine();
            return;
        }
        if (ClientDlls.TooOld(WineMode.Version) && !await OldWineAsync(install.Client))
            return;
        // An older start may still wait for its client; it must not load the overlay into this one.
        _inject?.Cancel();
        var wanted = _overlayCheck.Checked && GameLauncher.OverlayFilesPresent && install.BackendSupportsOverlay
                     && (!install.IsDx12 || Dx12Loader.Available);
        var missing = _overlayCheck.Checked && install.BackendSupportsOverlay && !wanted;
        var block = wanted ? OverlayBlock() : null;
        _withoutPlugins = !keepOpen && LeavePluginsOut(ask: wanted && block == null);
        var overlay = wanted && block == null && !_withoutPlugins;
        (_withOverlay, _startedUtc) = (overlay, DateTime.UtcNow);
        if (_settings.UnwatchedSince != null)
        {
            _settings.UnwatchedSince = null;
            SaveSettings();
        }
        var autoLogin = overlay && _autoLoginCheck.Checked && LoginStore.Exists && !LoginStore.IsCreateName(LoginStore.LoadUsername());
        var dx12 = overlay && install.IsDx12;
        // Before the facts, so they show the prefix as the game will see it.
        WineMode.Result? wine = null;
        if (overlay && !dx12 && WineMode.OnLinux)
        {
            SetBusy(true, _status);
            try { wine = await Task.Run(() => WineMode.Prepare(install.Client)); }
            finally { SetBusy(false, _status); }
        }
        if (wine is { } w)
            Program.Log("wine: Linux Vulkan setup " + (w.Ok ? w.Text : "failed: " + w.Text));
        var facts = StartDiagnostics.Collect(install);
        // Automatic without a Vulkan device: the game picks DX12, so the overlay goes the DX12 way.
        var autoDx12 = false;
        if (overlay && install.IsAuto && !WineMode.IsWine && !facts.LoaderLocal && Dx12Loader.Available)
        {
            SetBusy(true, _status);
            try { autoDx12 = await Dx12Loader.NoVulkanDeviceAsync(); }
            finally { SetBusy(false, _status); }
        }
        dx12 |= autoDx12;
        var warning = overlay && !dx12 ? StartDiagnostics.Warning(facts, direct) : null;
        if (wine is { Ok: false } bad)
            warning = "The Linux setup for the overlay failed, so it may not show: " + bad.Text;
        var envSet = new List<string>();
        var overlayState = overlay ? (autoDx12 ? "on (dx12, no vulkan device)" : dx12 ? "on (dx12)" : "on (vulkan layer)")
                           : !_overlayCheck.Checked ? "off (setting)"
                           : !GameLauncher.OverlayFilesPresent ? "off (files missing)"
                           : !install.BackendSupportsOverlay ? "off (renderer)"
                           : install.IsDx12 && !Dx12Loader.Available ? "off (dx12 loader missing)"
                           : _withoutPlugins ? "off (after a crash)"
                           : "off (client blocked)";
        CancellationTokenSource? waiting = null;
        try
        {
            if (dx12)
                _inject = waiting = new CancellationTokenSource();
            var startedUtc = DateTime.UtcNow;
            Task<InjectResult>? inject = null;
            Task<EarlyExit?>? ended = null;
            try
            {
                if (direct)
                {
                    var game = GameLauncher.StartDirect(install, overlay, autoLogin, official, facts.LoaderOld, envSet, autoDx12);
                    var pid = game.Id;
                    ended = WatchStartAsync(game, install, overlay);
                    if (dx12)
                        inject = GameLauncher.InjectDx12Async(install, pid, startedUtc, waiting!.Token, autoDx12);
                }
                else
                {
                    // The client starts later from the official launcher, so PLAY waits for it.
                    _startingVia = GameLauncher.StartThroughOfficialLauncher(install, overlay, autoLogin, facts.LoaderOld, envSet, autoDx12);
                    _startingUntil = DateTime.UtcNow + TimeSpan.FromSeconds(45);
                    _starting = true;
                    if (dx12)
                        inject = GameLauncher.InjectDx12Async(install, null, startedUtc, waiting!.Token, autoDx12);
                }
            }
            finally
            {
                Program.Log(StartDiagnostics.Describe(facts, direct, install.Backend, overlayState, envSet, StartDiagnostics.InheritedLoaderVariables()));
            }
            SetStatus((note != null ? note + " " : "") + (missing ? "Started" : direct ? "Game started" : "Official launcher started") + (!overlay ? " without the overlay." : warning != null || inject != null ? "." : " with the overlay.")
                      + (block != null ? " " + OverlayOffText(block) : "") + (missing ? " " + MissingFilesText : "") + (warning != null ? " " + warning : "")
                      + (inject != null ? " Loading the DX12 overlay..." : ""));
            if (block != null)
                Program.Log($"overlay off for client {install.ClientVersion}: {block.Reason}");
            if (inject != null)
            {
                var result = await inject;
                if (_inject == waiting)
                    _inject = null;
                Program.Log(result.Log);
                // The exit code tells how the game ended.
                var early = !result.Ok && ended != null && await Task.WhenAny(ended, Task.Delay(500)) == ended ? await ended : null;
                if (IsDisposed || waiting!.IsCancellationRequested)
                    return;
                SetStatus(early?.Status ?? result.Status);
                if (!result.Ok)
                {
                    UpdateGameLine();
                    _withOverlay = false;
                    return;
                }
            }
            if (_closeCheck.Checked && !keepOpen)
            {
                Close();
                return;
            }
        }
        catch (Exception ex)
        {
            Program.Log("launch: " + ex.Message);
            _withOverlay = _withoutPlugins = false;
            // ERROR_ELEVATION_REQUIRED: the client or the official launcher is marked to run as administrator.
            var text = ex is System.ComponentModel.Win32Exception { NativeErrorCode: 740 } ? StartDiagnostics.ElevationText : ex.Message;
            SetStatus(text);
            MessageBox.Show(this, text, "ChaosGate", MessageBoxButtons.OK, MessageBoxIcon.Warning);
        }
        finally
        {
            if (waiting != null)
            {
                if (_inject == waiting)
                    _inject = null;
                waiting.Dispose();
            }
        }
        UpdateGameLine();
    }

    private async Task<bool> OldWineAsync(string client)
    {
        SetBusy(true, _status);
        var bad = new List<DllProblem>();
        try { bad = await Task.Run(() => ClientDlls.Check(client)); }
        catch (Exception ex) { Program.Log("game DLLs: " + ex.Message); }
        finally { SetBusy(false, _status); }
        if (bad.Count == 0)
            return true;
        Program.Log("game DLLs: " + string.Join("; ", bad));
        var text = ClientDlls.Status(ClientDlls.DllNotFound, bad, WineMode.HostSystem, WineMode.Version);
        SetStatus(text);
        return MessageBox.Show(this, text + "\n\nStart it anyway?", "ChaosGate", MessageBoxButtons.YesNo, MessageBoxIcon.Warning,
            MessageBoxDefaultButton.Button2) == DialogResult.Yes;
    }

    // Null when the game still runs or the player closed it. A game started by the official launcher can't be watched.
    private async Task<EarlyExit?> WatchStartAsync(Process game, GameInstall install, bool overlay)
    {
        try
        {
            var r = await StartWatch.WaitAsync(game, install.LogsDir, overlay, overlay ? Plugins.LaunchArguments() : "", client: install.Client);
            if (r == null)
                return null;
            Program.Log(r.Log);
            if (IsDisposed || r.Status.Length == 0)
                return null;
            SetStatus(r.Status);
            if (r.Crashed)
                NoteCrash(null);
            UpdateGameLine();
            return r;
        }
        catch (Exception ex)
        {
            Program.Log("game watch: " + ex.Message);
            return null;
        }
    }

    private bool StartingLauncherExited()
    {
        try
        {
            return _startingVia == null || _startingVia.HasExited;
        }
        catch (InvalidOperationException)
        {
            return true;
        }
    }

    private void EndStarting()
    {
        _starting = false;
        _startingVia?.Dispose();
        _startingVia = null;
    }

    private CancellationToken BeginCancellable()
    {
        _cancel?.Dispose();
        _cancel = new CancellationTokenSource();
        _cancelButton.Visible = true;
        Invalidate(new Rectangle(0, ClientSize.Height - S(FooterH), ClientSize.Width, S(FooterH)));
        return _cancel.Token;
    }

    private void EndCancellable()
    {
        if (_cancel == null)
            return;
        _cancel.Dispose();
        _cancel = null;
        if (IsDisposed)
            return;
        _cancelButton.Visible = false;
        Invalidate(new Rectangle(0, ClientSize.Height - S(FooterH), ClientSize.Width, S(FooterH)));
    }

    private void UpdateUpdateRow(string? text = null)
    {
        _needsRepair = _updater.NeedsRepair;
        var repair = LauncherUpdate.RecoveryError != null || _needsRepair;
        _repairButton.Visible = repair;
        if (repair)
        {
            _applyUpdateButton.Visible = _updateNotesButton.Visible = _goBackButton.Visible = false;
            PlaceUpdateToggles(true);
            _updateLabel.Text = LauncherUpdate.NeedsAdmin ? AdminRepairText : "An update was not finished" + (LauncherUpdate.RecoveryError is { } why ? ": " + why : ".");
            _updateLabel.ForeColor = T.Warn;
            SetButtons();
            return;
        }
        _applyUpdateButton.Visible = _offer != null;
        _runningRelease ??= _updater.InstalledRelease();
        var back = _offer == null && _updater.Enabled && _updater.HasPrevious ? _updater.LoadState().Previous : "";
        _goBackButton.Visible = back.Length > 0;
        _goBackButton.Text = "Go back to " + back;
        _updateNotesButton.Visible = (_offer ?? _runningRelease) != null;
        _updateNotesButton.Left = S(_offer != null ? 158 : back.Length > 0 ? 208 : 0);
        PlaceUpdateToggles(_updateNotesButton.Visible || back.Length > 0);
        if (text != null)
            _updateLabel.Text = text;
        else if (_offer != null)
            _updateLabel.Text = AppUpdater.OfferText(_offer, _updater.LoadState());
        else if (_updateLabel.Text.Length == 0)
            _updateLabel.Text = $"Version {LauncherUpdate.Version}. " + (_updater.DisabledReason ?? "");
        _updateLabel.ForeColor = _offer != null ? Accent : Dim;
        if (!_updater.Enabled)
            _tips.SetToolTip(_checkUpdateButton, _updater.DisabledReason);
        SetButtons();
    }

    // True when a check ran; it also refreshes the kill list.
    private async Task<bool> CheckUpdateAsync(bool startup)
    {
        if (_checking || !_updater.Enabled || _running || _confirmFailed || LauncherUpdate.RecoveryError != null || _needsRepair)
            return false;
        _checking = true;
        UpdateUpdateRow("Checking for updates...");
        var betaAtStart = _settings.UpdateBeta;
        CheckResult r;
        try
        {
            r = await _updater.CheckAsync();
        }
        finally
        {
            _checking = false;
        }
        if (IsDisposed)
            return true;
        ApplySafety(_updater.FetchedSafety);
        // The test-version setting changed while the check ran: its toggle could not start a check, so run it now.
        if (_settings.UpdateBeta != betaAtStart)
        {
            await CheckUpdateAsync(startup);
            return true;
        }
        if (r.Kind == CheckKind.UpToDate && r.Release is { } release && _updater.IsRunning(release))
            _runningRelease = release;
        r = AppUpdater.ForSetting(r, _settings.UpdateBeta);
        _offer = r.Kind == CheckKind.Available ? r.Release : null;
        switch (r.Kind)
        {
            case CheckKind.UpToDate:
                UpdateUpdateRow($"Version {LauncherUpdate.Version}. Up to date.");
                break;
            case CheckKind.Available:
                UpdateUpdateRow();
                if (startup && !_busy)
                    SetStatus($"ChaosGate {r.Release!.Version} is available. Open Updates to install it.");
                break;
            case CheckKind.Manual:
                UpdateUpdateRow(r.Message);
                break;
            default:
                Program.Log($"update check: {r.Kind} {r.Detail ?? r.Message}");
                UpdateUpdateRow((r.Detail != null ? "" : r.Kind == CheckKind.Refused ? "Update refused: " : "Update check failed: ") + r.Message);
                break;
        }
        return true;
    }

    private void ShowUpdateNotes()
    {
        if ((_offer ?? _runningRelease) is not { } release)
            return;
        var notes = AppReleases.NotesText(release, _offer != null ? LauncherUpdate.Version : null);
        using var dlg = new NotesForm(notes.Length > 0 ? notes : "No notes.") { Text = "What's new" };
        dlg.ShowDialog(this);
    }

    private bool GameRunning()
    {
        var running = GameLauncher.FindRunningClients(_install);
        foreach (var p in running)
            p.Dispose();
        return running.Length > 0;
    }

    private async Task ApplyUpdateAsync()
    {
        var offer = _offer;
        if (offer == null || _busy || _checking)
            return;
        if (AppReleases.IsBeta(offer) && !_settings.UpdateBeta)
        {
            _offer = null;
            UpdateUpdateRow($"Version {LauncherUpdate.Version}.");
            return;
        }
        if (_running || GameRunning())
        {
            SetStatus("Close the game before updating ChaosGate.");
            return;
        }
        SetBusy(true, $"Downloading ChaosGate {offer.Version}...");
        SetProgress(0);
        var cancel = BeginCancellable();
        try
        {
            var progress = new Progress<(long Done, long Total)>(d =>
            {
                if (_cancel == null || IsDisposed)
                    return;
                SetProgress((int)(d.Done * 100 / d.Total));
                SetStatus($"Downloading ChaosGate {offer.Version}... {d.Done / 1048576.0:0.0} of {d.Total / 1048576.0:0.0} MB");
            });
            var staging = await _updater.DownloadAsync(offer, progress, cancel);
            cancel.ThrowIfCancellationRequested();
            EndCancellable();
            SetProgress(-1);
            SetStatus($"Installing ChaosGate {offer.Version}...");
            _moving = true;
            await Task.Run(() => _updater.Apply(offer, staging, GameRunning));
        }
        catch (OperationCanceledException) when (cancel.IsCancellationRequested)
        {
            SetBusy(false, "Update cancelled.");
            UpdateUpdateRow();
            return;
        }
        catch (Exception ex)
        {
            Program.Log("update: " + ex);
            var failed = (ex.Message.StartsWith("The update failed", StringComparison.Ordinal) ? "" : "Update failed: ") + ex.Message;
            SetBusy(false, failed);
            UpdateUpdateRow(failed);
            return;
        }
        finally
        {
            _moving = false;
            EndCancellable();
            if (!IsDisposed)
                SetProgress(-1);
        }
        await RestartIntoNewVersionAsync(offer.Version);
    }

    // The new launcher confirms from its Shown handler; if it does not start, this process puts the old files back.
    private async Task RestartIntoNewVersionAsync(string version)
    {
        SetStatus($"Starting ChaosGate {version}...");
        _watch.Stop();
        SaveWindowPosition();
        Hide();
        Program.ReleaseInstance();
        var ok = false;
        try
        {
            ok = await _updater.RunTrialAsync(() => LauncherUpdate.StartLauncher(LauncherUpdate.UpdatedArg), TimeSpan.FromSeconds(60));
        }
        catch (Exception ex)
        {
            // The restore did not finish; the next start finishes it or offers Repair.
            Program.Log("update trial: " + ex);
        }
        finally
        {
            try
            {
                if (!ok)
                    LauncherUpdate.StartLauncher(LauncherUpdate.RestoredArg)?.Dispose();
                else if (_updater.TrialStoppedAfterConfirm)
                    LauncherUpdate.StartLauncher(LauncherUpdate.UpdatedArg)?.Dispose();
            }
            catch (Exception ex)
            {
                Program.Log("restart after update: " + ex);
            }
            _restarting = true;
            Close();
        }
    }

    private async Task GoBackAsync(bool ask = true)
    {
        var back = _updater.LoadState().Previous;
        if (_busy || back.Length == 0)
            return;
        if (_running || GameRunning())
        {
            SetStatus("Close the game first.");
            return;
        }
        if (ask && MessageBox.Show(this, $"Go back to ChaosGate {back}? ChaosGate restarts. Your settings, login and plugins are kept.", "ChaosGate",
                MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes)
            return;
        SetBusy(true, $"Going back to ChaosGate {back}...");
        _moving = true;
        try
        {
            await Task.Run(() => _updater.RestorePrevious(GameRunning));
        }
        catch (Exception ex)
        {
            Program.Log("go back: " + ex);
            SetBusy(false, ex.Message);
            UpdateUpdateRow();
            return;
        }
        finally
        {
            _moving = false;
        }
        RestartRestored();
    }

    private void RestartRestored()
    {
        _watch.Stop();
        SaveWindowPosition();
        Hide();
        Program.ReleaseInstance();
        try
        {
            LauncherUpdate.StartLauncher(LauncherUpdate.RestoredArg)?.Dispose();
        }
        catch (Exception ex)
        {
            Program.Log("restart: " + ex);
        }
        _restarting = true;
        Close();
    }

    private async Task RepairAsync()
    {
        if (_busy)
            return;
        if (_running || GameRunning())
        {
            SetStatus("Close the game first.");
            return;
        }
        SetBusy(true, "Putting back the files of the unfinished update...");
        _moving = true;
        bool restart;
        try
        {
            restart = await Task.Run(_updater.RecoverAtStartup);
            LauncherUpdate.SetRecoveryError(null);
        }
        catch (Exception ex)
        {
            Program.Log("repair: " + ex);
            LauncherUpdate.SetRecoveryError(ex);
            SetBusy(false, LauncherUpdate.NeedsAdmin ? AdminRepairText : "Repair failed: " + ex.Message);
            UpdateUpdateRow();
            return;
        }
        finally
        {
            _moving = false;
        }
        if (restart)
        {
            RestartRestored();
            return;
        }
        string? confirm;
        try { confirm = _updater.ConfirmStarted(); }
        catch (Exception ex)
        {
            Program.Log("repair confirm: " + ex);
            confirm = "Repaired, but the update state was not saved: " + ex.Message;
        }
        SetBusy(false, confirm ?? "Repaired.");
        UpdateUpdateRow($"Version {LauncherUpdate.Version}.");
    }

    // The game reads both choices once, when it starts.
    private void SayNextStart(string what, bool on)
    {
        if (_running && !_settings.Unreadable)
            SetStatus($"{what} turned {(on ? "on" : "off")}. This applies from the next game start.");
    }

    private void SaveSettings()
    {
        if (_settings.Unreadable)
            SetStatus(LauncherSettings.UnreadableText);
        try { _settings.Save(); }
        catch (Exception ex) { SetStatus(LauncherSettings.ReadOnly ? LauncherSettings.ReadOnlyText : "Could not save settings: " + ex.Message); }
    }

    private void RestoreWindowPosition()
    {
        if (_settings.WindowX is not { } x || _settings.WindowY is not { } y)
            return;
        // At least part of the caption must be on a screen, so the window can still be dragged.
        var caption = new Rectangle(x, y, Width, S(CaptionH));
        var visible = Screen.AllScreens.Any(sc =>
        {
            var part = Rectangle.Intersect(sc.WorkingArea, caption);
            return part.Width >= S(120) && part.Height >= S(CaptionH) / 2;
        });
        if (!visible)
            return;
        StartPosition = FormStartPosition.Manual;
        Location = new Point(x, y);
    }

    private void SaveWindowPosition()
    {
        var at = WindowState == FormWindowState.Normal ? Location : RestoreBounds.Location;
        if (_settings.WindowX == at.X && _settings.WindowY == at.Y)
            return;
        _settings.WindowX = at.X;
        _settings.WindowY = at.Y;
        try { _settings.Save(); }
        catch (Exception ex) { Program.Log("save window position: " + ex.Message); }
    }

    public static FileInfo? LogToOpen(string dir, string status)
    {
        if (!Directory.Exists(dir))
            return null;
        var kind = status.Contains("overlay log", StringComparison.OrdinalIgnoreCase) ? "overlay-*.log"
            : status.Contains("launcher log", StringComparison.OrdinalIgnoreCase) ? "launcher.log" : "*.log";
        FileInfo? Newest(string pattern) => new DirectoryInfo(dir).GetFiles(pattern).OrderByDescending(f => f.LastWriteTimeUtc).FirstOrDefault();
        return Newest(kind) ?? Newest("*.log");
    }

    private void OpenLatestLog()
    {
        var latest = LogToOpen(LauncherSettings.LogDir, _status);
        if (latest == null)
        {
            OpenFolder(LauncherSettings.LogDir, create: true);
            return;
        }
        try
        {
            OpenText(latest.FullName);
        }
        catch (Exception ex)
        {
            Program.Log("open log: " + ex.Message);
            OpenFolder(LauncherSettings.LogDir, create: true);
        }
    }

    // Wine has no program set for .log files.
    public static void OpenText(string file)
    {
        try
        {
            Process.Start(new ProcessStartInfo(file) { UseShellExecute = true })?.Dispose();
        }
        catch (System.ComponentModel.Win32Exception)
        {
            Process.Start(new ProcessStartInfo("notepad.exe", "\"" + file + "\"") { UseShellExecute = false })?.Dispose();
        }
    }

    private void OpenFolder(string path, bool create)
    {
        if (string.IsNullOrEmpty(path))
        {
            SetStatus("Choose your game folder first.");
            return;
        }
        if (create)
        {
            try { Directory.CreateDirectory(path); }
            catch (Exception ex)
            {
                SetStatus("Could not create the folder: " + ex.Message);
                return;
            }
        }
        else if (!Path.IsPathFullyQualified(path) || !Directory.Exists(path))
        {
            SetStatus("Folder not found: " + path);
            return;
        }
        try
        {
            Process.Start(new ProcessStartInfo("explorer.exe", "\"" + path + "\"") { UseShellExecute = false })?.Dispose();
        }
        catch (System.ComponentModel.Win32Exception ex)
        {
            SetStatus("Could not open the folder: " + ex.Message);
        }
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetPrivateProfileStringW(string section, string key, string def, char[] buf, int size, string path);

    [DllImport("user32.dll")]
    private static extern uint MapVirtualKeyW(uint code, uint mapType);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetKeyNameTextW(int lParam, char[] buf, int size);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern bool WritePrivateProfileStringW(string section, string key, string value, string path);

    private static string OverlayIni => Path.Combine(LauncherSettings.HomeDir, "overlay.ini");

    private static string ToggleKeyName() => KeyName(ReadToggleKey());

    // The overlay reads data/overlay.ini at game start (hex or decimal, as wcstoul with base 0); Insert by default.
    private static uint ReadToggleKey()
    {
        var buf = new char[32];
        var n = GetPrivateProfileStringW("overlay", "toggle_key", "0x2D", buf, buf.Length, OverlayIni);
        var text = new string(buf, 0, n).Trim();
        var hex = text.StartsWith("0x", StringComparison.OrdinalIgnoreCase);
        var ok = hex
            ? uint.TryParse(text[2..], System.Globalization.NumberStyles.HexNumber, null, out var vk)
            : uint.TryParse(text, out vk);
        return ok && vk is > 0 and < 256 ? vk : 0x2D;
    }

    private static string KeyName(uint vk)
    {
        uint[] extended = { 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x2D, 0x2E, 0x6F, 0x90 };
        var lParam = (int)((MapVirtualKeyW(vk, 0) & 0xFF) << 16) | (extended.Contains(vk) ? 1 << 24 : 0);
        var name = new char[64];
        var len = GetKeyNameTextW(lParam, name, name.Length);
        return len > 0 ? new string(name, 0, len) : $"key 0x{vk:X2}";
    }
}
