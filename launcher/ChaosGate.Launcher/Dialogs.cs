namespace ChaosGate.Launcher;

public sealed class LoginForm : Form
{
    private readonly TextBox _user = new();
    private readonly TextBox _pass = new();

    public string Username => _user.Text.Trim();
    public string Password => _pass.Text;

    public LoginForm(string username)
    {
        Text = "Saved login";
        Icon = Chrome.AppIcon;
        StartPosition = FormStartPosition.CenterParent;
        FormBorderStyle = FormBorderStyle.FixedDialog;
        MinimizeBox = MaximizeBox = false;
        ShowInTaskbar = false;
        AutoScaleDimensions = new SizeF(96F, 96F);
        AutoScaleMode = AutoScaleMode.Dpi;
        ClientSize = new Size(400, 172);
        BackColor = MainForm.Back;
        ForeColor = MainForm.Fore;
        Font = Fonts.Body;

        var info = new Label
        {
            Text = "Stored on this PC, encrypted for your Windows account.",
            ForeColor = MainForm.Dim,
            Bounds = new Rectangle(16, 12, 368, 20),
        };
        var userLabel = new Label { Text = "Username", ForeColor = MainForm.Dim, AutoSize = true, Location = new Point(16, 49) };
        var passLabel = new Label { Text = "Password", ForeColor = MainForm.Dim, AutoSize = true, Location = new Point(16, 83) };
        foreach (var box in new[] { _user, _pass })
        {
            box.BackColor = MainForm.Panel;
            box.ForeColor = MainForm.Fore;
            box.BorderStyle = BorderStyle.FixedSingle;
        }
        _user.SetBounds(100, 46, 284, 24);
        _user.Text = username;
        _pass.SetBounds(100, 80, 284, 24);
        _pass.UseSystemPasswordChar = true;

        var save = new GateButton { Look = GateButtonStyle.Primary, Text = "Save", Bounds = new Rectangle(208, 124, 84, 30) };
        save.Click += (_, _) =>
        {
            if (Username.Length == 0 || Password.Length == 0)
            {
                MessageBox.Show(this, "Enter a username and a password.", Text, MessageBoxButtons.OK, MessageBoxIcon.Information);
                return;
            }
            if (Username.Any(char.IsSurrogate) || Password.Any(char.IsSurrogate))
            {
                MessageBox.Show(this, "Emoji and other characters outside the basic set can't be typed into the game.", Text,
                    MessageBoxButtons.OK, MessageBoxIcon.Information);
                return;
            }
            if (LoginStore.IsCreateName(Username))
            {
                MessageBox.Show(this, "A name ending in _C makes the server create the account again, which replaces it. " +
                    "Save the name without _C.", Text, MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return;
            }
            DialogResult = DialogResult.OK;
        };
        var cancel = new GateButton { Text = "Cancel", Bounds = new Rectangle(300, 124, 84, 30) };
        cancel.DialogResult = DialogResult.Cancel;
        AcceptButton = save;
        CancelButton = cancel;

        Controls.AddRange(new Control[] { info, userLabel, _user, passLabel, _pass, save, cancel });
        Shown += (_, _) => (username.Length > 0 ? _pass : _user).Focus();
    }

    public void ClearPassword() => _pass.Clear();

    protected override void OnHandleCreated(EventArgs e)
    {
        base.OnHandleCreated(e);
        Chrome.DarkCaption(this);
    }
}

public sealed class NotesForm : Form
{
    public NotesForm(string notes)
    {
        Text = "Patch notes";
        Icon = Chrome.AppIcon;
        StartPosition = FormStartPosition.CenterParent;
        ShowInTaskbar = false;
        AutoScaleDimensions = new SizeF(96F, 96F);
        AutoScaleMode = AutoScaleMode.Dpi;
        ClientSize = new Size(640, 560);
        MinimumSize = new Size(400, 300);
        BackColor = MainForm.Back;
        ForeColor = MainForm.Fore;
        Font = Fonts.Body;

        var text = new TextBox
        {
            Multiline = true,
            ReadOnly = true,
            ScrollBars = ScrollBars.Vertical,
            WordWrap = true,
            BackColor = MainForm.Panel,
            ForeColor = MainForm.Fore,
            BorderStyle = BorderStyle.None,
            Font = Fonts.Notes,
            Dock = DockStyle.Fill,
            Text = notes.Replace("\r\n", "\n").Replace("\n", "\r\n"),
        };
        var pad = new Panel { Dock = DockStyle.Fill, Padding = new Padding(12), BackColor = MainForm.Panel };
        pad.Controls.Add(text);
        Controls.Add(pad);
        Shown += (_, _) => text.Select(0, 0);
    }

    protected override void OnHandleCreated(EventArgs e)
    {
        base.OnHandleCreated(e);
        Chrome.DarkCaption(this);
    }
}
