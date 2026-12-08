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

    private readonly float _k;
    private readonly LauncherSettings _settings = LauncherSettings.Load();
    private GameInstall _install;

    private readonly GateEmblem _emblem = new();
    private readonly GateButton _playButton = new() { Look = GateButtonStyle.Primary, Text = "PLAY" };
    private readonly GateButton _updateButton = new() { Text = "Update only" };
    private readonly GateButton _officialButton = new() { Text = "Official launcher" };
    private readonly GateButton _minButton = new() { Look = GateButtonStyle.Caption, MinimizeGlyph = true, TabStop = false };
    private readonly GateButton _closeButton = new() { Look = GateButtonStyle.Caption, CloseGlyph = true, TabStop = false };

    private readonly GateTab[] _tabs = { new("Status"), new("Settings"), new("About") };
    private readonly Panel[] _pages = { new(), new(), new() };

    private readonly StatusRow _clientRow = new("Client");
    private readonly StatusRow _serverRow = new("Server");
    private readonly StatusRow _rendererRow = new("Renderer");
    private readonly StatusRow _overlayRow = new("Overlay");
    private readonly StatusRow _pluginsRow = new("Plugins");
    private readonly StatusRow _gameRow = new("Game");
    private readonly StatusRow _loginRow = new("Login");
    private readonly GateButton _settingsButton = new() { Text = "Game settings" };
    private readonly GateButton _notesButton = new() { Text = "Patch notes" };
    private readonly GateButton _refreshButton = new() { Text = "Refresh" };

    private readonly TextBox _rootBox = new();
    private readonly GateButton _detectButton = new() { Text = "Find" };
    private readonly GateButton _browseButton = new() { Text = "Browse..." };
    private readonly GateCheck _overlayCheck = new() { Text = "Load the in-game overlay and plugins" };
    private readonly GateCheck _autoLoginCheck = new() { Text = "Log in automatically with the saved login" };
    private readonly GateCheck _closeCheck = new() { Text = "Close ChaosGate after the game starts" };
    private readonly Label _loginValue = new();
    private readonly GateButton _loginSetButton = new() { Text = "Set..." };
    private readonly GateButton _loginForgetButton = new() { Text = "Forget" };

    private readonly AppUpdater _updater = LauncherUpdate.Create();
    private readonly SafetyStore _safety = new(Path.Combine(LauncherSettings.HomeDir, "overlay-safety.json"), OfficialKeys.Ed25519);
    private readonly Label _updateLabel = new();
    private readonly GateButton _checkUpdateButton = new() { Text = "Check for updates" };
    private readonly GateButton _applyUpdateButton = new() { Text = "Update" };
    private readonly GateButton _updateNotesButton = new() { Text = "What's new" };
    private readonly GateButton _goBackButton = new();
    private readonly GateButton _repairButton = new() { Text = "Repair" };
    private readonly GateCheck _updateCheckBox = new() { Text = "Check when ChaosGate starts" };
    private readonly GateCheck _updateAutoBox = new() { Text = "Install automatically" };
    private readonly GateCheck _updateBetaBox = new() { Text = "ChaosGate test versions" };
    private AppRelease? _offer;
    private bool _checking;
    private bool _restarting;
    private bool _moving;
    private bool _confirmFailed;
    private bool _needsRepair;

    private readonly ToolTip _tips = new();
    private readonly System.Windows.Forms.Timer _watch = new() { Interval = 2000 };
    private string _status = "";
    private int _progress = -1;
    private bool _busy;
    private bool _running;

    public MainForm()
    {
        _k = DeviceDpi / 96f;
        _install = new GameInstall(_settings.InstallRoot);

        Text = "ChaosGate";
        Icon = Chrome.AppIcon;
        StartPosition = FormStartPosition.CenterScreen;
        FormBorderStyle = FormBorderStyle.None;
        AutoScaleMode = AutoScaleMode.None;
        ClientSize = S(new Size(BaseWidth, BaseHeight));
        DoubleBuffered = true;
        BackColor = Back;
        ForeColor = Fore;
        Font = Fonts.Body;
        KeyPreview = true;

        BuildLayout();
        _needsRepair = _updater.NeedsRepair;
        if (_safety.Load() is { } safetyProblem)
            Program.Log("overlay kill list cache ignored: " + safetyProblem);

        _overlayCheck.Checked = _settings.OverlayEnabled;
        _closeCheck.Checked = _settings.CloseAfterLaunch;
        _autoLoginCheck.Checked = _settings.AutoLogin;
        _updateCheckBox.Checked = _settings.UpdateCheck;
        _updateAutoBox.Checked = _settings.UpdateAuto;
        _updateBetaBox.Checked = _updater.Beta = _settings.UpdateBeta;
        _updateCheckBox.CheckedChanged += (_, _) => { _settings.UpdateCheck = _updateCheckBox.Checked; SaveSettings(); };
        _updateAutoBox.CheckedChanged += (_, _) => { _settings.UpdateAuto = _updateAutoBox.Checked; SaveSettings(); };
        _updateBetaBox.CheckedChanged += async (_, _) =>
        {
            _settings.UpdateBeta = _updater.Beta = _updateBetaBox.Checked;
            SaveSettings();
            _offer = null;
            UpdateUpdateRow($"Version {LauncherUpdate.Version}.");
            await CheckUpdateAsync(startup: false);
        };
        _overlayCheck.CheckedChanged += (_, _) => { _settings.OverlayEnabled = _overlayCheck.Checked; SaveSettings(); UpdateAll(); };
        _closeCheck.CheckedChanged += (_, _) => { _settings.CloseAfterLaunch = _closeCheck.Checked; SaveSettings(); };
        _autoLoginCheck.CheckedChanged += (_, _) => { _settings.AutoLogin = _autoLoginCheck.Checked; SaveSettings(); UpdateLoginLine(); };
        _watch.Tick += (_, _) => UpdateGameLine();

        Shown += async (_, _) =>
        {
            // First thing: the previous launcher is waiting for this to keep the new version.
            string? updateNote = null;
            try { updateNote = _updater.ConfirmStarted(); }
            catch (Exception ex)
            {
                Program.Log("update confirm: " + ex);
                // Unconfirmed, the previous launcher will put the old files back: no game may start from here meanwhile.
                var st = _updater.LoadState();
                _confirmFailed = st.Phase == AppUpdater.Trial && AppReleases.Compare(st.To, LauncherUpdate.Version) == 0;
                if (_confirmFailed)
                    updateNote = "Could not record the update. Close ChaosGate and start it again.";
            }
            UpdateAnimation();
            if (!InstallLocator.LooksValid(_settings.InstallRoot))
                await DetectAsync(quiet: true);
            if (!_install.HasOfficialLauncher)
                SelectPage(1);
            else if (!_settings.NoticeSeen)
                SelectPage(2);
            ActiveControl = _playButton;
            await RefreshAsync();
            if (!_install.HasOfficialLauncher)
                SetStatus("Choose your Re-Fragmented folder: the one that holds Re-Fragment Launcher.exe.");
            else if (updateNote != null)
                SetStatus(updateNote);
            if (!_settings.NoticeSeen)
            {
                _settings.NoticeSeen = true;
                SaveSettings();
            }
            UpdateUpdateRow(updateNote);
#if CHAOSGATE_TEST
            if (Environment.GetEnvironmentVariable("CHAOSGATE_TEST_GOBACK") == "1" && _updater.HasPrevious)
            {
                await GoBackAsync(ask: false);
                return;
            }
#endif
            if (_updater.Enabled && _settings.UpdateCheck && !_running)
                await CheckUpdateAsync(startup: true);
            else if (!_updater.Enabled && _updater.CanFetch && _settings.UpdateCheck)
            {
                await _updater.CheckAsync();
                ApplySafety();
            }
        };
        Resize += (_, _) => UpdateAnimation();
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
                SetStatus("ChaosGate is moving its files. Wait a moment.");
                return;
            }
            if (_busy && MessageBox.Show(this, "ChaosGate is still working (update or settings). Close anyway?", "ChaosGate",
                    MessageBoxButtons.YesNo, MessageBoxIcon.Warning) != DialogResult.Yes)
                e.Cancel = true;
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
    }

    protected override void WndProc(ref Message m)
    {
        const int WM_NCHITTEST = 0x84, HTCLIENT = 1, HTCAPTION = 2;
        base.WndProc(ref m);
        if (m.Msg == WM_NCHITTEST && (int)m.Result == HTCLIENT)
        {
            var p = PointToClient(new Point((short)(m.LParam.ToInt64() & 0xFFFF), (short)((m.LParam.ToInt64() >> 16) & 0xFFFF)));
            if (p.Y < S(CaptionH))
                m.Result = HTCAPTION;
        }
    }

    protected override void OnKeyDown(KeyEventArgs e)
    {
        if (e.Control && e.KeyCode == Keys.Tab)
        {
            var current = Array.FindIndex(_tabs, t => t.Selected);
            SelectPage((current + (e.Shift ? _tabs.Length - 1 : 1)) % _tabs.Length);
            e.Handled = true;
        }
        base.OnKeyDown(e);
    }

    private void BuildLayout()
    {
        var w = BaseWidth;
        _minButton.Bounds = R(w - 92, 0, 46, CaptionH);
        _minButton.Click += (_, _) => WindowState = FormWindowState.Minimized;
        _closeButton.Bounds = R(w - 46, 0, 46, CaptionH);
        _closeButton.Click += (_, _) => Close();

        _minButton.BackColor = _closeButton.BackColor = LauncherTheme.Mix(T.Accent, T.Back, 0.06f);
        _emblem.Bounds = R(45, CaptionH + 18, 210, 210);
        _emblem.BackColor = T.Panel;
        _playButton.Bounds = R(28, 352, SideW - 56, 54);
        _playButton.Font = Fonts.Play;
        _playButton.Click += async (_, _) => await PlayAsync();
        _updateButton.Bounds = R(28, 414, (SideW - 64) / 2, 30);
        _updateButton.Click += async (_, _) => await UpdateAsync();
        _officialButton.Bounds = R(36 + (SideW - 64) / 2, 414, (SideW - 64) / 2, 30);
        _officialButton.Click += (_, _) => Launch(direct: false);

        var tabX = SideW + 28;
        for (var i = 0; i < _tabs.Length; i++)
        {
            var index = i;
            _tabs[i].Bounds = R(tabX, CaptionH + 16, 96, 26);
            _tabs[i].Click += (_, _) => SelectPage(index);
            tabX += 104;
        }
        foreach (var page in _pages)
        {
            page.Bounds = R(SideW + 28, CaptionH + 56, w - SideW - 56, BaseHeight - CaptionH - 56 - FooterH - 12);
            page.BackColor = Back;
        }

        BuildStatusPage(_pages[0]);
        BuildSettingsPage(_pages[1]);
        BuildAboutPage(_pages[2]);
        SelectPage(0);

        _tips.SetToolTip(_playButton, "Checks for game updates with the official launcher's own code, applies them, then starts the game.");
        _tips.SetToolTip(_updateButton, "Checks for and applies game updates without starting the game.");
        _tips.SetToolTip(_officialButton, "Opens the official launcher. The overlay still loads when the game starts from it.");
        _tips.SetToolTip(_settingsButton, "Opens the official game settings window.");
        _tips.SetToolTip(_detectButton, "Looks for the Re-Fragmented folder in the usual places.");
        _tips.SetToolTip(_autoLoginCheck, "With a saved login and the overlay on, the overlay types your login when the login box opens. Once per session, and never after you reach a town or field.");
        _tips.SetToolTip(_loginSetButton, "Saves your game login on this PC, encrypted for your Windows account.");

        Controls.AddRange(new Control[] { _minButton, _closeButton, _emblem, _playButton, _updateButton, _officialButton });
        Controls.AddRange(_tabs);
        Controls.AddRange(_pages);
    }

    private void BuildStatusPage(Panel page)
    {
        var width = page.Width / _k;
        var rows = new[] { _clientRow, _serverRow, _rendererRow, _overlayRow, _pluginsRow, _gameRow, _loginRow };
        for (var i = 0; i < rows.Length; i++)
        {
            rows[i].Bounds = R(0, i * 34, (int)width, 30);
            rows[i].NameWidth = S(86);
            rows[i].Font = Fonts.Body;
            rows[i].MouseEnter += (s, _) => _tips.SetToolTip((Control)s!, ((StatusRow)s!).Detail);
            page.Controls.Add(rows[i]);
        }
        var bw = ((int)width - 16) / 3;
        _settingsButton.Bounds = R(0, 254, bw, 30);
        _settingsButton.Click += async (_, _) => await GameSettingsAsync();
        _notesButton.Bounds = R(bw + 8, 254, bw, 30);
        _notesButton.Click += async (_, _) => await PatchNotesAsync();
        _refreshButton.Bounds = R(2 * (bw + 8), 254, bw, 30);
        _refreshButton.Click += async (_, _) => await RefreshAsync();
        page.Controls.AddRange(new Control[] { _settingsButton, _notesButton, _refreshButton });
    }

    private void BuildSettingsPage(Panel page)
    {
        var width = (int)(page.Width / _k);
        page.Controls.Add(new SectionLabel("Install folder") { Bounds = R(0, 0, width, 18) });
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

        page.Controls.Add(new SectionLabel("Launch") { Bounds = R(0, 66, width, 18) });
        _overlayCheck.Bounds = R(0, 88, width, 26);
        _autoLoginCheck.Bounds = R(0, 114, width, 26);
        _closeCheck.Bounds = R(0, 140, width, 26);

        page.Controls.Add(new SectionLabel("Saved login") { Bounds = R(0, 178, width, 18) });
        _loginValue.Bounds = R(0, 204, width - 188, 24);
        _loginValue.AutoEllipsis = true;
        _loginValue.TextAlign = ContentAlignment.MiddleLeft;
        _loginSetButton.Bounds = R(width - 180, 202, 84, 28);
        _loginSetButton.Click += (_, _) => EditLogin();
        _loginForgetButton.Bounds = R(width - 88, 202, 88, 28);
        _loginForgetButton.Click += (_, _) => ForgetLogin();

        page.Controls.Add(new SectionLabel("Folders") { Bounds = R(0, 236, width, 18) });
        var fw = (width - 24) / 4;
        var folders = new (string Text, Func<string> Path, bool Create)[]
        {
            ("Game", () => _install.Root, false),
            ("Game logs", () => _install.LogsDir, false),
            ("ChaosGate logs", () => LauncherSettings.LogDir, true),
            ("ChaosGate data", () => LauncherSettings.HomeDir, true),
        };
        for (var i = 0; i < folders.Length; i++)
        {
            var f = folders[i];
            var b = new GateButton { Text = f.Text, Bounds = R(i * (fw + 8), 258, fw, 28) };
            b.Click += (_, _) => OpenFolder(f.Path(), f.Create);
            page.Controls.Add(b);
        }

        page.Controls.Add(new SectionLabel("ChaosGate updates") { Bounds = R(0, 296, width, 18) });
        _updateCheckBox.Bounds = R(0, 316, width / 2 + 20, 26);
        _updateAutoBox.Bounds = R(width / 2 + 28, 316, width / 2 - 28, 26);
        _updateBetaBox.Bounds = R(0, 342, width / 2 + 20, 26);
        _updateCheckBox.Enabled = _updateAutoBox.Enabled = _updateBetaBox.Enabled = _updater.Enabled;
        _tips.SetToolTip(_updateBetaBox, "Also offers test versions of ChaosGate before they are released. They may have bugs. "
                                         + "Turning this off keeps your version until a higher normal one comes out, or use Go back on the About page.");

        page.Controls.AddRange(new Control[] { _rootBox, _detectButton, _browseButton, _overlayCheck, _autoLoginCheck, _closeCheck,
            _loginValue, _loginSetButton, _loginForgetButton, _updateCheckBox, _updateAutoBox, _updateBetaBox });
    }

    private void BuildAboutPage(Panel page)
    {
        var width = (int)(page.Width / _k);
        page.Controls.Add(new SectionLabel("ChaosGate") { Bounds = R(0, 0, width, 18) });
        page.Controls.Add(new Label
        {
            Bounds = R(0, 24, width, 72),
            ForeColor = Fore,
            Text = "An unofficial, community-made launcher and plugin host for Re-Fragmented. It is not made by or affiliated with "
                 + "the Re-Fragmented team or the owners of .hack. Use it at your own risk, and follow the server's rules.",
        });
        page.Controls.Add(new SectionLabel("What it does and doesn't do") { Bounds = R(0, 100, width, 18) });
        page.Controls.Add(new Label
        {
            Bounds = R(0, 124, width, 176),
            ForeColor = Dim,
            Text = "- Game files are never changed. The overlay is a Vulkan layer that only games started by ChaosGate load.\n"
                 + "- Game updates run the official launcher's own code, only for launcher versions ChaosGate has checked.\n"
                 + "- ChaosGate and its official plugins update from GitHub. Your settings and login are kept.\n"
                 + "- Your login stays on this PC, encrypted for your Windows account, and is only typed into the game's login box.\n"
                 + "- Plugins follow the server's wishes: no automation, no hidden game information, nothing that replaces a game mechanic.",
        });
        _updateLabel.Bounds = R(0, 304, width - 160, 28);
        _updateLabel.AutoEllipsis = true;
        _updateLabel.TextAlign = ContentAlignment.MiddleLeft;
        _updateLabel.ForeColor = Dim;
        _checkUpdateButton.Bounds = R(width - 150, 304, 150, 28);
        _checkUpdateButton.Click += async (_, _) => await CheckUpdateAsync(startup: false);
        _applyUpdateButton.Bounds = R(0, 338, 120, 28);
        _applyUpdateButton.Click += async (_, _) => await ApplyUpdateAsync();
        _updateNotesButton.Bounds = R(128, 338, 120, 28);
        _updateNotesButton.Click += (_, _) => ShowUpdateNotes();
        _goBackButton.Bounds = R(0, 338, 200, 28);
        _goBackButton.Click += async (_, _) => await GoBackAsync();
        _repairButton.Bounds = R(0, 338, 120, 28);
        _repairButton.Click += async (_, _) => await RepairAsync();
        _tips.SetToolTip(_repairButton, "Finishes putting back the files of an update that was cut short. ChaosGate may restart.");
        _tips.SetToolTip(_checkUpdateButton, "Looks for a newer ChaosGate on GitHub. Your settings, login and plugins are kept.");
        _tips.SetToolTip(_goBackButton, "Puts the version you had before the last update back. ChaosGate restarts.");
        page.Controls.AddRange(new Control[] { _updateLabel, _checkUpdateButton, _applyUpdateButton, _updateNotesButton, _goBackButton, _repairButton });
    }

    private void SelectPage(int index)
    {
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

        using (var band = new System.Drawing.Drawing2D.LinearGradientBrush(new Rectangle(0, 0, w, cap),
                   LauncherTheme.Mix(t.Accent, t.Back, 0.34f), LauncherTheme.Mix(t.Accent, t.Back, 0.04f), 0f))
            g.FillRectangle(band, 0, 0, w, cap);
        GateEmblem.Draw(g, new RectangleF(S(7), S(5), S(20), S(20)), 0, 0, 1f, true, halo: false);
        LauncherTheme.TextSpaced(g, "CHAOSGATE  //  " + t.Name.ToUpperInvariant(), Fonts.Strip, t.Accent2, S(34), S(9), 1.5f);

        using (var panel = new SolidBrush(t.Panel))
            g.FillRectangle(panel, 0, cap, side, h - cap - foot);
        using (var wire = new Pen(Color.FromArgb(45, t.Accent)))
        {
            for (var i = 0; i < 5; i++)
                g.DrawLine(wire, side - S(70) + i * S(16), cap, side - S(150) + i * S(16), cap + S(70));
            g.DrawLine(wire, S(16), S(340), side - S(16), S(340));
        }

        var title = "ChaosGate";
        var ts = g.MeasureString(title, Fonts.Display);
        using (var fore = new SolidBrush(t.Fore))
            g.DrawString(title, Fonts.Display, fore, (side - ts.Width) / 2f, S(268));
        var caption = "RE-FRAGMENTED // PLUGIN GATE";
        var cs = LauncherTheme.MeasureSpaced(g, caption, Fonts.Mono, 2f);
        LauncherTheme.TextSpaced(g, caption, Fonts.Mono, t.Dim, (side - cs.Width) / 2f, S(310), 2f);

        using (var border = new Pen(t.Border))
        {
            g.DrawLine(border, 0, cap, w, cap);
            g.DrawLine(border, side, cap, side, h - foot);
            g.DrawLine(border, 0, h - foot, w, h - foot);
            g.DrawRectangle(border, 0, 0, w - 1, h - 1);
        }
        using (var accent = new SolidBrush(t.Accent))
            g.FillRectangle(accent, side + 1, cap + 1, S(3), S(46));

        using (var footBack = new SolidBrush(LauncherTheme.Mix(t.Panel, t.Back, 0.5f)))
            g.FillRectangle(footBack, 1, h - foot + 1, w - 2, foot - 2);
        if (_progress >= 0)
        {
            using var bar = new SolidBrush(t.Accent);
            g.FillRectangle(bar, 1, h - foot + 1, (int)((w - 2) * Math.Clamp(_progress, 0, 100) / 100f), S(3));
        }
        var version = "v" + LauncherUpdate.Version;
        var vs = TextRenderer.MeasureText(version, Fonts.Mono);
        TextRenderer.DrawText(g, version, Fonts.Mono, new Point(w - vs.Width - S(12), h - foot + (foot - vs.Height) / 2), t.Dim);
        TextRenderer.DrawText(g, "> " + _status, Fonts.Mono, new Rectangle(S(12), h - foot, w - vs.Width - S(36), foot), _busy ? t.Accent2 : t.Fore,
            TextFormatFlags.VerticalCenter | TextFormatFlags.EndEllipsis | TextFormatFlags.NoPrefix);
    }

    private void SetStatus(string text)
    {
        _status = text;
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

    private async Task DetectAsync(bool quiet = false)
    {
        if (_busy)
            return;
        SetBusy(true, "Looking for Re-Fragmented...");
        var found = await Task.Run(InstallLocator.Detect);
        SetBusy(false, found == null ? (quiet ? "" : "Not found in the usual places. Use Browse to pick the folder.") : "Found " + found);
        if (found != null)
            await UseInstallAsync(found);
    }

    // No animation while unfocused or in game.
    private void UpdateAnimation() =>
        _emblem.Animate = WindowState != FormWindowState.Minimized && ActiveForm == this && !_running;

    private async Task BrowseAsync()
    {
        using var dlg = new FolderBrowserDialog
        {
            Description = "Pick the Re-Fragmented folder (the one with Re-Fragment Launcher.exe)",
            UseDescriptionForTitle = true,
            SelectedPath = _install.Root,
        };
        if (dlg.ShowDialog(this) != DialogResult.OK)
            return;
        var root = InstallLocator.Normalize(dlg.SelectedPath);
        if (root == null)
        {
            MessageBox.Show(this, "That folder doesn't hold Re-Fragment Launcher.exe and a Data folder. Pick the folder Re-Fragmented is installed in.",
                "ChaosGate", MessageBoxButtons.OK, MessageBoxIcon.Information);
            return;
        }
        await UseInstallAsync(root);
    }

    private async Task RefreshAsync()
    {
        if (_busy)
            return;
        SetBusy(true, "Checking the install...");
        var install = _install;
        await Task.Run(install.Refresh);
        SetBusy(false, install.Problem ?? "Ready.");
        UpdateAll();
    }

    private async Task PlayAsync()
    {
        if (!BridgeClient.Available)
        {
            Launch(direct: false);
            return;
        }
        if (await UpdateAsync())
            Launch(direct: true);
    }

    // Returns true when the game is current and ready to start.
    private async Task<bool> UpdateAsync()
    {
        if (_busy || _running)
            return false;
        SetBusy(true, "Checking for a launcher update...");
        SetProgress(0);
        try
        {
            var root = _install.Root;
            var patcher = await BridgeClient.RunAsync("check-patcher", root);
            if (patcher.Status == BridgeStatus.PatcherUpdate)
            {
                SetBusy(false, "The official launcher has an update of its own.");
                if (MessageBox.Show(this, "The official launcher has downloaded an update of its own and needs to install it.\n\nOpen the official launcher now? It updates itself, then you can close it and use ChaosGate again.",
                        "ChaosGate", MessageBoxButtons.YesNo, MessageBoxIcon.Information) == DialogResult.Yes)
                    Launch(direct: false);
                return false;
            }
            if (!CheckBridge(patcher, "Could not check for a launcher update"))
                return false;

            var progress = new Progress<(int Percent, string Label)>(p =>
            {
                SetProgress(p.Percent);
                SetStatus(p.Label);
            });
            SetStatus("Checking for updates...");
            var update = await BridgeClient.RunAsync("update", root, progress);
            if (!CheckBridge(update, "Update failed"))
                return false;

            await Task.Run(_install.Refresh);
            UpdateAll();
            var version = update.Values.TryGetValue("version", out var v) ? v : _install.ClientVersion;
            if (!_install.CanLaunchDirect)
            {
                SetBusy(false, _install.Problem ?? "The update finished, but the install is not in the expected state. Use the official launcher.");
                return false;
            }
            SetBusy(false, $"Up to date ({version}).");
            return true;
        }
        catch (Exception ex)
        {
            Program.Log("update: " + ex);
            SetBusy(false, ex.Message);
            return false;
        }
        finally
        {
            if (!IsDisposed)
            {
                SetProgress(-1);
                if (_busy)
                    SetBusy(false, _status);
            }
        }
    }

    private bool CheckBridge(BridgeResult r, string what)
    {
        switch (r.Status)
        {
            case BridgeStatus.Ok:
                return true;
            case BridgeStatus.Unsupported:
                SetBusy(false, (r.Error ?? "This official launcher version is not supported yet.") + " Use \"Official launcher\".");
                return false;
            default:
                SetBusy(false, what + ": " + (r.Error ?? "unknown error"));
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
            await Task.Run(_install.Refresh);
            UpdateAll();
            SetBusy(false, saved ? "Game settings saved." : "Game settings closed without changes.");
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
            SetBusy(false, "Ready.");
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
            SetStatus(_autoLoginCheck.Checked ? "Login saved. The overlay fills in the login box when the game opens." : "Login saved. Turn on automatic login to use it.");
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
                _clientRow.Set($"{i.ClientVersion}, matches the official record", Level.Good);
                break;
            case ClientState.Changed:
                _clientRow.Set($"{i.ClientVersion}, an update is waiting. Press Play.", Level.Warn);
                break;
            case ClientState.UpdatePending:
                _clientRow.Set("An update was interrupted. Press Play to finish it.", Level.Warn);
                break;
            default:
                _clientRow.Set(i.Problem ?? "Not found", Level.Bad);
                break;
        }

        // The server address is never shown, only whether the connection is set up.
        if (i.Endpoint.Length == 0)
            _serverRow.Set("Unknown", Level.Off);
        else if (i.Endpoint.Equals(i.ConnectionEndpoint, StringComparison.OrdinalIgnoreCase))
            _serverRow.Set("Public server, connection ready", Level.Good);
        else
            _serverRow.Set("Public server, set up on the next Play", Level.Warn);

        var backend = i.Backend.Length == 0 ? "auto" : i.Backend;
        if (i.State == ClientState.Missing)
            _rendererRow.Set("-", Level.Off);
        else if (i.BackendSupportsOverlay)
            _rendererRow.Set($"{backend}, works with the overlay", Level.Good);
        else
            _rendererRow.Set($"{backend}. Set the renderer to Auto or Vulkan for the overlay.", Level.Warn);

        _rootBox.Text = i.Root;
        UpdateOverlayLine();
        UpdateLoginLine();
        UpdatePluginsLine();
        UpdateGameLine();
    }

    private void UpdateOverlayLine()
    {
        if (!_overlayCheck.Checked)
            _overlayRow.Set("Off, the game starts unmodified", Level.Off);
        else if (!GameLauncher.OverlayFilesPresent)
            _overlayRow.Set("Overlay files are missing next to ChaosGate.exe", Level.Bad);
        else if (!_install.BackendSupportsOverlay)
            _overlayRow.Set("Won't load with this renderer", Level.Warn);
        else if (OverlayBlock() is { } block)
            _overlayRow.Set(OverlayOffText(block), Level.Warn);
        else
            _overlayRow.Set($"Ready. {ToggleKeyName()} opens ChaosGate in game.", Level.Good);
    }

    // The signed kill list names game versions the overlay must not load on.
    private ClientBlock? OverlayBlock() => SignedLists.OverlayOffFor(_safety.Current, _install.ClientVersion, () => _install.ClientSha256);

    private string OverlayOffText(ClientBlock b) =>
        _install.ClientVersion.Length > 0 ? $"Off for game version {_install.ClientVersion}: {b.Reason}" : "Off: " + b.Reason;

    private void ApplySafety()
    {
        if (_safety.Accept(_updater.FetchedSafety) is { } problem)
            Program.Log("overlay kill list: " + problem);
        if (!IsDisposed)
            UpdateOverlayLine();
    }

    private void UpdatePluginsLine()
    {
        var enabled = Plugins.EnabledStatus();
        if (!_overlayCheck.Checked)
        {
            _pluginsRow.Set(enabled.Count == 0 ? "None enabled" : $"{enabled.Count} enabled, off with the overlay", Level.Off);
            return;
        }
        if (enabled.Count == 0)
        {
            _pluginsRow.Set($"None enabled. Press {ToggleKeyName()} in game to add some.", Level.Info);
            return;
        }
        // Errors are the ones the framework recorded in the last game session.
        var failed = enabled.Where(p => p.Error != null).ToList();
        var text = string.Join(", ", enabled.Select(p => p.Error == null ? p.Name : p.Name + " (error)"));
        var level = failed.Count == 0 ? Level.Good : failed.Count == enabled.Count ? Level.Bad : Level.Warn;
        var detail = failed.Count == 0 ? text : string.Join("\n", failed.Select(p => $"{p.Name}: {p.Error}"));
        _pluginsRow.Set(text, level, detail);
    }

    private void UpdateLoginLine()
    {
        var user = LoginStore.LoadUsername();
        if (user != null)
        {
            _loginRow.Set(_autoLoginCheck.Checked ? $"{user}, filled in automatically" : $"{user}, automatic login is off", _autoLoginCheck.Checked ? Level.Good : Level.Off);
            _loginValue.Text = "Saved for " + user;
            _loginValue.ForeColor = Fore;
        }
        else if (LoginStore.Exists)
        {
            _loginRow.Set("Saved, but this Windows user can't read it", Level.Warn);
            _loginValue.Text = "Saved by another Windows user. Set it again.";
            _loginValue.ForeColor = T.Warn;
        }
        else
        {
            _loginRow.Set("Not saved", Level.Off);
            _loginValue.Text = "No login saved";
            _loginValue.ForeColor = Dim;
        }
        _loginForgetButton.Enabled = LoginStore.Exists;
    }

    private void UpdateGameLine()
    {
        var running = GameLauncher.FindRunningClients(_install);
        _gameRow.Set(running.Length > 0 ? "Running" : "Not running", running.Length > 0 ? Level.Good : Level.Off);
        foreach (var p in running)
            p.Dispose();
        _running = running.Length > 0;
        UpdateAnimation();
        _emblem.Mode = _busy ? GateMode.Busy : _running ? GateMode.Running : _install.HasOfficialLauncher ? GateMode.Idle : GateMode.Offline;
        SetButtons();
    }

    private void SetButtons()
    {
        var idle = !_busy && !_running;
        var ready = _install.HasOfficialLauncher;
        _browseButton.Enabled = _detectButton.Enabled = !_busy;
        // An unconfirmed or half-restored update may still move files: no game starts until it is settled.
        var settled = !_confirmFailed && LauncherUpdate.RecoveryError == null && !_needsRepair;
        _playButton.Enabled = idle && ready && settled;
        _playButton.Text = _running ? "IN GAME" : "PLAY";
        _officialButton.Enabled = idle && ready && settled;
        _updateButton.Enabled = idle && ready && BridgeClient.Available;
        _settingsButton.Enabled = idle && ready && BridgeClient.Available;
        _notesButton.Enabled = !_busy && ready && BridgeClient.Available;
        _refreshButton.Enabled = !_busy;
        _checkUpdateButton.Enabled = _updater.Enabled && !_busy && !_running && !_checking;
        _applyUpdateButton.Enabled = _goBackButton.Enabled = idle && !_checking && !_confirmFailed;
        _repairButton.Enabled = idle;
        _emblem.Mode = _busy ? GateMode.Busy : _running ? GateMode.Running : ready ? GateMode.Idle : GateMode.Offline;
    }

    private void Launch(bool direct)
    {
        var wanted = _overlayCheck.Checked && GameLauncher.OverlayFilesPresent && _install.BackendSupportsOverlay;
        var block = wanted ? OverlayBlock() : null;
        var overlay = wanted && block == null;
        var autoLogin = overlay && _autoLoginCheck.Checked && LoginStore.Exists;
        try
        {
            using var p = direct
                ? GameLauncher.StartDirect(_install, overlay, autoLogin)
                : GameLauncher.StartThroughOfficialLauncher(_install, overlay, autoLogin);
            SetStatus((direct ? "Game started" : "Official launcher started") + (overlay ? " with the overlay." : " without the overlay.")
                      + (block != null ? " " + OverlayOffText(block) : ""));
            if (block != null)
                Program.Log($"overlay off for client {_install.ClientVersion}: {block.Reason}");
            if (_closeCheck.Checked)
            {
                Close();
                return;
            }
        }
        catch (Exception ex)
        {
            Program.Log("launch: " + ex.Message);
            SetStatus(ex.Message);
            MessageBox.Show(this, ex.Message, "ChaosGate", MessageBoxButtons.OK, MessageBoxIcon.Warning);
        }
        UpdateGameLine();
    }

    private void UpdateUpdateRow(string? text = null)
    {
        _needsRepair = _updater.NeedsRepair;
        var repair = LauncherUpdate.RecoveryError != null || _needsRepair;
        _repairButton.Visible = repair;
        if (repair)
        {
            _applyUpdateButton.Visible = _updateNotesButton.Visible = _goBackButton.Visible = false;
            _updateLabel.Text = "An update was not finished" + (LauncherUpdate.RecoveryError is { } why ? ": " + why : ".");
            _updateLabel.ForeColor = T.Warn;
            SetButtons();
            return;
        }
        _applyUpdateButton.Visible = _updateNotesButton.Visible = _offer != null;
        var back = _offer == null && _updater.Enabled && _updater.HasPrevious ? _updater.LoadState().Previous : "";
        _goBackButton.Visible = back.Length > 0;
        _goBackButton.Text = "Go back to " + back;
        if (text != null)
            _updateLabel.Text = text;
        else if (_offer != null)
            _updateLabel.Text = AppUpdater.OfferText(_offer);
        else if (_updateLabel.Text.Length == 0)
            _updateLabel.Text = $"Version {LauncherUpdate.Version}. " + (_updater.DisabledReason ?? "");
        _updateLabel.ForeColor = _offer != null ? Accent : Dim;
        if (!_updater.Enabled)
            _tips.SetToolTip(_checkUpdateButton, _updater.DisabledReason);
        SetButtons();
    }

    private async Task CheckUpdateAsync(bool startup)
    {
        if (_checking || !_updater.Enabled || _running || _confirmFailed || LauncherUpdate.RecoveryError != null || _needsRepair)
            return;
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
            return;
        ApplySafety();
        // The test-version setting changed while the check ran: its toggle could not start a check, so run it now.
        if (_settings.UpdateBeta != betaAtStart)
        {
            await CheckUpdateAsync(startup);
            return;
        }
        r = AppUpdater.ForSetting(r, _settings.UpdateBeta);
        _offer = r.Kind == CheckKind.Available ? r.Release : null;
        switch (r.Kind)
        {
            case CheckKind.UpToDate:
                UpdateUpdateRow($"Version {LauncherUpdate.Version}. Up to date.");
                break;
            case CheckKind.Available:
                UpdateUpdateRow();
                var auto = startup && _settings.UpdateAuto && r.Release!.Version != _updater.LoadState().SkipAuto;
                if (auto && !_busy && !_running)
                {
                    await ApplyUpdateAsync();
                    return;
                }
                if (startup && !_busy)
                    SetStatus($"ChaosGate {r.Release!.Version} is available. Open About to update.");
                break;
            case CheckKind.Manual:
                UpdateUpdateRow(r.Message);
                break;
            default:
                Program.Log($"update check: {r.Kind} {r.Message}");
                UpdateUpdateRow((r.Kind == CheckKind.Refused ? "Update refused: " : "Update check failed: ") + r.Message);
                break;
        }
    }

    private void ShowUpdateNotes()
    {
        if (_offer == null)
            return;
        using var dlg = new NotesForm($"ChaosGate {_offer.Version}{(AppReleases.IsBeta(_offer) ? " (test version)" : "")}\n\n{(_offer.Notes.Length > 0 ? _offer.Notes : "No notes.")}") { Text = "What's new" };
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
        try
        {
            var staging = await _updater.DownloadAsync(offer);
            SetStatus($"Installing ChaosGate {offer.Version}...");
            _moving = true;
            await Task.Run(() => _updater.Apply(offer, staging, GameRunning));
        }
        catch (Exception ex)
        {
            Program.Log("update: " + ex);
            SetBusy(false, ex.Message);
            UpdateUpdateRow("Update failed: " + ex.Message);
            return;
        }
        finally
        {
            _moving = false;
        }
        await RestartIntoNewVersionAsync(offer.Version);
    }

    // The new launcher confirms from its Shown handler; if it does not start, this process puts the old files back.
    private async Task RestartIntoNewVersionAsync(string version)
    {
        SetStatus($"Starting ChaosGate {version}...");
        _watch.Stop();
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
            LauncherUpdate.RecoveryError = null;
        }
        catch (Exception ex)
        {
            Program.Log("repair: " + ex);
            LauncherUpdate.RecoveryError = ex.Message;
            SetBusy(false, "Repair failed: " + ex.Message);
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
        SetBusy(false, _updater.ConfirmStarted() ?? "Repaired.");
        UpdateUpdateRow($"Version {LauncherUpdate.Version}.");
    }

    private void SaveSettings()
    {
        try { _settings.Save(); }
        catch (Exception ex) { SetStatus("Could not save settings: " + ex.Message); }
    }

    private void OpenFolder(string path, bool create)
    {
        if (string.IsNullOrEmpty(path))
        {
            SetStatus("Choose the install folder first.");
            return;
        }
        if (create)
            Directory.CreateDirectory(path);
        else if (!Path.IsPathFullyQualified(path) || !Directory.Exists(path))
        {
            SetStatus("Folder not found: " + path);
            return;
        }
        Process.Start(new ProcessStartInfo("explorer.exe", "\"" + path + "\"") { UseShellExecute = false })?.Dispose();
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetPrivateProfileStringW(string section, string key, string def, char[] buf, int size, string path);

    [DllImport("user32.dll")]
    private static extern uint MapVirtualKeyW(uint code, uint mapType);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetKeyNameTextW(int lParam, char[] buf, int size);

    // The overlay stores its toggle key in data/overlay.ini as a hex virtual-key code.
    private static string ToggleKeyName()
    {
        var buf = new char[32];
        var n = GetPrivateProfileStringW("overlay", "toggle_key", "0x2D", buf, buf.Length, Path.Combine(LauncherSettings.HomeDir, "overlay.ini"));
        var text = new string(buf, 0, n).Trim();
        if (text.StartsWith("0x", StringComparison.OrdinalIgnoreCase))
            text = text[2..];
        if (!uint.TryParse(text, System.Globalization.NumberStyles.HexNumber, null, out var vk) || vk == 0 || vk > 0xFE)
            vk = 0x2D;
        uint[] extended = { 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x2D, 0x2E, 0x6F, 0x90 };
        var lParam = (int)((MapVirtualKeyW(vk, 0) & 0xFF) << 16) | (extended.Contains(vk) ? 1 << 24 : 0);
        var name = new char[64];
        var len = GetKeyNameTextW(lParam, name, name.Length);
        return len > 0 ? new string(name, 0, len) : $"key 0x{vk:X2}";
    }
}
