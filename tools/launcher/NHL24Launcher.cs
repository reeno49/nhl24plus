using System;
using System.Collections;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Threading;
using System.Web.Script.Serialization;
using System.IO;
using System.Linq;
using System.Windows.Forms;

class Launcher : Form
{
    const string SettingsFile = "launcher_settings.txt";
    string gameDir;
    Label pathLabel, statusLabel, header1, header2;
    ComboBox display;
    Dictionary<string, object> config = new Dictionary<string, object>();
    ProgressBar bar;
    Button play, install, browse;
    System.Drawing.Image bg;
    CheckBox unlocked, skipPasses, profiling, diag;
    bool uploadLog; // More options: log texture uploads (stutter diagnosis)
    const string AppTitle = "nhl24plus v0.1-beta";
    bool skipFill = true; // More options: skip filling new render targets (on by default since v0.1-beta)
    bool drawThread; // More options: record draws on a second thread (off by default)
    bool gpuCore; // More options: a fast core of its own for the main draw thread (stage 19, off by default)
    bool lockRes = true; // More options: keep the game at one resolution (on by default since v0.1-beta, also for settings files without the key)

    [STAThread]
    static void Main()
    {
        bool created;
        using (var single = new Mutex(true, "Local\\NHL24PlusLauncher", out created))
        {
            if (!created)
            {
                var me = Process.GetCurrentProcess();
                foreach (var p in Process.GetProcessesByName(me.ProcessName))
                    if (p.Id != me.Id && p.MainWindowHandle != IntPtr.Zero) { BringToFront(p.MainWindowHandle); return; }
                MessageBox.Show("The NHL 24+ launcher is already running.", "NHL 24+");
                return;
            }
            Application.EnableVisualStyles();
            Application.Run(new Launcher());
        }
    }

    Launcher()
    {
        Text = AppTitle;
        try { Icon = System.Drawing.Icon.ExtractAssociatedIcon(Application.ExecutablePath); } catch { }
        ClientSize = new System.Drawing.Size(460, 414);
        FormBorderStyle = FormBorderStyle.FixedDialog;
        MaximizeBox = false;
        StartPosition = FormStartPosition.CenterScreen;

        pathLabel = new Label { Left = 12, Top = 322, Width = 340, Height = 22, AutoEllipsis = true };
        browse = new Button { Text = "Change...", Left = 352, Top = 316, Width = 96, Height = 28 };
        browse.Click += (s, e) => Browse();

        unlocked = new CheckBox { Text = "Unlocked frame rate", Left = 12, Top = 68, Width = 380, Checked = true };

        skipPasses = new CheckBox { Text = "Skip depth-only passes (experimental)", Left = 12, Top = 96, Width = 380, Checked = false };
        profiling = new CheckBox { Text = "Readback profiling counters", Left = 12, Top = 124, Width = 380, Checked = false };
        diag = new CheckBox { Text = "Diagnostic logging", Left = 12, Top = 152, Width = 380, Checked = true };

        play = new Button { Text = "Play", Left = 12, Top = 268, Width = 140, Height = 40 };
        play.Click += (s, e) => Play();
        var save = new Button { Text = "Save settings", Left = 160, Top = 268, Width = 140, Height = 40 };
        save.Click += (s, e) => { Save(); };

        var roster = new Button { Text = "Install roster + CBA patch", Left = 12, Top = 216, Width = 214, Height = 30 };
        roster.Click += (s, e) => InstallRoster();
        var restore = new Button { Text = "Restore backup...", Left = 234, Top = 216, Width = 214, Height = 30 };
        restore.Click += (s, e) => Restore();

        install = new Button { Text = "Install game...", Left = 308, Top = 268, Width = 140, Height = 40 };
        install.Click += (s, e) => InstallGame();
        statusLabel = new Label { Left = 12, Top = 358, Width = 436, Height = 18 };
        bar = new ProgressBar { Left = 12, Top = 382, Width = 436, Height = 18, Maximum = 1000 };

        header1 = new Label { Text = "Play options (applied at launch)", Left = 12, Top = 10, Width = 436, Height = 20 };
        header2 = new Label { Text = "Roster and patches", Left = 12, Top = 190, Width = 330, Height = 20 };
        var tools = new Button { Text = "Tools...", Left = 352, Top = 184, Width = 96, Height = 28 };
        tools.Click += (s, e) => ShowTools();

        var displayLabel = new Label { Text = "Display:", Left = 12, Top = 38, Width = 80, Height = 24 };
        display = new ComboBox { Left = 100, Top = 34, Width = 190, DropDownStyle = ComboBoxStyle.DropDownList, Font = new System.Drawing.Font("Segoe UI", 10f) };
        display.Items.AddRange(new object[] { "Windowed", "Fullscreen", "Fullscreen (Borderless)" });
        display.SelectedIndex = 0;
        var more = new Button { Text = "More options...", Left = 300, Top = 32, Width = 148, Height = 30 };
        more.Click += (s, e) => ShowAdvanced();

        Controls.AddRange(new Control[] { tools, displayLabel, display, more, header1, header2, install, statusLabel, bar, roster, restore, pathLabel, browse, unlocked, skipPasses, profiling, diag, play, save });

        DoubleBuffered = true;
        try
        {
            using (var st = System.Reflection.Assembly.GetExecutingAssembly().GetManifestResourceStream("bg.jpg"))
                bg = System.Drawing.Image.FromStream(st);
        }
        catch { }
        foreach (Control c in Controls)
        {
            if (c is Label || c is CheckBox)
            {
                c.ForeColor = System.Drawing.Color.White;
                c.BackColor = System.Drawing.Color.Transparent;
                c.Font = new System.Drawing.Font("Segoe UI Semibold", 11f);
            }
            var b = c as Button;
            if (b != null)
            {
                b.FlatStyle = FlatStyle.Flat;
                b.Font = new System.Drawing.Font("Segoe UI Semibold", 10.5f);
                b.ForeColor = System.Drawing.Color.White;
                b.BackColor = System.Drawing.Color.FromArgb(18, 40, 80);
                b.FlatAppearance.BorderColor = System.Drawing.Color.FromArgb(90, 170, 255);
                b.FlatAppearance.MouseOverBackColor = System.Drawing.Color.FromArgb(40, 90, 170);
                b.Cursor = Cursors.Hand;
                b.EnabledChanged += (o, e) => StyleButton((Button)o);
            }
        }
        play.BackColor = System.Drawing.Color.FromArgb(30, 110, 220);
        foreach (var h in new[] { header1, header2 })
        {
            h.Font = new System.Drawing.Font("Segoe UI Semibold", 9.5f);
            h.ForeColor = System.Drawing.Color.FromArgb(150, 205, 255);
        }
        pathLabel.Font = new System.Drawing.Font("Segoe UI Semibold", 9.5f);
        statusLabel.Font = new System.Drawing.Font("Segoe UI Semibold", 9.5f);

        gameDir = FindGameDir();
        if (gameDir == null && AppDomain.CurrentDomain.BaseDirectory.ToLower().Contains("\\temp\\"))
        {
            MessageBox.Show("Extract the whole zip to a folder first, then run the launcher from there.");
            Environment.Exit(0);
        }
        ShowPath();
        LoadSettings();
        RefreshInstalled();
    }

    void StyleButton(Button b)
    {
        bool on = b.Enabled;
        b.BackColor = on ? (b == play ? System.Drawing.Color.FromArgb(30, 110, 220) : System.Drawing.Color.FromArgb(18, 40, 80)) : System.Drawing.Color.FromArgb(45, 48, 55);
        b.ForeColor = on ? System.Drawing.Color.White : System.Drawing.Color.FromArgb(125, 130, 140);
        b.FlatAppearance.BorderColor = on ? System.Drawing.Color.FromArgb(90, 170, 255) : System.Drawing.Color.FromArgb(75, 78, 85);
        b.Cursor = on ? Cursors.Hand : Cursors.Default;
    }

    [DllImport("user32.dll")] static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] static extern bool ShowWindow(IntPtr h, int cmd);
    [DllImport("user32.dll")] static extern bool IsIconic(IntPtr h);
    [DllImport("user32.dll")] static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);

    static void BringToFront(IntPtr h)
    {
        if (IsIconic(h)) ShowWindow(h, 9);
        keybd_event(0x12, 0, 0, UIntPtr.Zero);
        keybd_event(0x12, 0, 2, UIntPtr.Zero);
        SetForegroundWindow(h);
    }

    Form splash;

    void ShowSplash()
    {
        var f = new Form
        {
            FormBorderStyle = FormBorderStyle.None, StartPosition = FormStartPosition.CenterScreen,
            ClientSize = new System.Drawing.Size(520, 260), TopMost = true, ShowInTaskbar = false, BackColor = System.Drawing.Color.Black
        };
        var img = bg;
        f.Paint += (o, e) =>
        {
            if (img != null)
            {
                float sc = Math.Max((float)f.ClientSize.Width / img.Width, (float)f.ClientSize.Height / img.Height);
                float w = img.Width * sc, h = img.Height * sc;
                e.Graphics.DrawImage(img, (f.ClientSize.Width - w) / 2, (f.ClientSize.Height - h) / 2, w, h);
            }
            using (var shade = new System.Drawing.SolidBrush(System.Drawing.Color.FromArgb(160, 0, 0, 0))) e.Graphics.FillRectangle(shade, f.ClientRectangle);
            using (var pen = new System.Drawing.Pen(System.Drawing.Color.FromArgb(90, 255, 255, 255))) e.Graphics.DrawRectangle(pen, 0, 0, f.ClientSize.Width - 1, f.ClientSize.Height - 1);
        };
        f.Controls.Add(new Label
        {
            Text = "NHL 24 Plus", Left = 0, Top = 70, Width = 520, Height = 54, TextAlign = System.Drawing.ContentAlignment.MiddleCenter,
            Font = new System.Drawing.Font("Segoe UI Semibold", 30f), ForeColor = System.Drawing.Color.White, BackColor = System.Drawing.Color.Transparent
        });
        f.Controls.Add(new Label
        {
            Text = "Loading... please be patient.", Left = 0, Top = 132, Width = 520, Height = 26,
            TextAlign = System.Drawing.ContentAlignment.MiddleCenter, Font = new System.Drawing.Font("Segoe UI", 10.5f), ForeColor = System.Drawing.Color.Gainsboro, BackColor = System.Drawing.Color.Transparent
        });
        f.Controls.Add(new Label
        {
            Text = "The first start after an update can take several minutes.", Left = 0, Top = 156, Width = 520, Height = 24,
            TextAlign = System.Drawing.ContentAlignment.MiddleCenter, Font = new System.Drawing.Font("Segoe UI", 9.5f), ForeColor = System.Drawing.Color.Gainsboro, BackColor = System.Drawing.Color.Transparent
        });
        f.Controls.Add(new ProgressBar { Left = 60, Top = 190, Width = 400, Height = 8, Style = ProgressBarStyle.Marquee, MarqueeAnimationSpeed = 30 });
        splash = f;
        Hide();
        f.Show();
        f.Refresh();
    }

    void CloseSplash()
    {
        if (splash == null) return;
        splash.Close();
        splash.Dispose();
        splash = null;
    }

    void WaitForFirstFrames(Process proc, DateTime started)
    {
        string log = Path.Combine(gameDir, "user", "log", "shad_log.txt");
        string ready = Path.Combine(gameDir, "user", "log", "game_ready.txt");
        long pos = -1;
        for (int i = 0; i < 1200 && !proc.HasExited; i++) // up to 10 min: an update recompiles the saved shaders
        {
            try
            {
                if (File.Exists(ready) && File.GetLastWriteTime(ready) >= started.AddSeconds(-2)) { Thread.Sleep(300); return; }
                if (File.Exists(log) && File.GetLastWriteTime(log) >= started.AddSeconds(-2))
                {
                    using (var fs = new FileStream(log, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
                    {
                        if (pos < 0 || pos > fs.Length) pos = 0;
                        fs.Position = pos;
                        var buf = new byte[fs.Length - pos];
                        int n = fs.Read(buf, 0, buf.Length);
                        pos += n;
                        string chunk = System.Text.Encoding.UTF8.GetString(buf, 0, n);
                        if (chunk.Contains("ThrottleFlipSubmit") || chunk.Contains("Flip: frame stats") || chunk.Contains("HideSplashScreen")) { Thread.Sleep(500); return; }
                    }
                }
            }
            catch { }
            Thread.Sleep(500);
        }
    }

    void FocusGame(Process proc)
    {
        var started = DateTime.Now;
        var worker = new Thread(() =>
        {
            IntPtr h = IntPtr.Zero;
            for (int i = 0; i < 240 && !proc.HasExited; i++)
            {
                proc.Refresh();
                h = proc.MainWindowHandle;
                if (h != IntPtr.Zero) break;
                Thread.Sleep(250);
            }
            if (h != IntPtr.Zero)
                for (int k = 0; k < 8 && !proc.HasExited; k++)
                {
                    proc.Refresh();
                    if (proc.MainWindowHandle != IntPtr.Zero) BringToFront(proc.MainWindowHandle);
                    Thread.Sleep(500);
                }
            WaitForFirstFrames(proc, started);
            BeginInvoke((Action)(() => CloseSplash()));
            if (!proc.HasExited)
            {
                proc.Refresh();
                if (proc.MainWindowHandle != IntPtr.Zero) BringToFront(proc.MainWindowHandle);
            }
            proc.WaitForExit();
            int code = 0;
            try { code = proc.ExitCode; } catch { }
            var ran = DateTime.Now - started;
            Log("Game exited with code " + code + " (0x" + code.ToString("X8") + ") after " + (int)ran.TotalSeconds + " s");
            try { if (File.Exists(PendingFile()) && ActivateRoster(null) == "active") { File.Delete(PendingFile()); Log("Pending roster activated after exit"); } } catch { }
            if (code == 102)
                BeginInvoke((Action)(() => { Show(); MessageBox.Show(this, "NHL 24 is already running."); }));
            else if (code == 101)
                BeginInvoke((Action)(() =>
                {
                    Show();
                    if (MessageBox.Show(this, "The game files could not be loaded. Try Reinstall game, or Tools > Use existing game files.\n\nSave a diagnostics zip?", "NHL 24+", MessageBoxButtons.YesNo, MessageBoxIcon.Warning) == DialogResult.Yes)
                        SaveDiagnostics();
                }));
            else if (code != 0)
                BeginInvoke((Action)(() =>
                {
                    Show();
                    Activate();
                    if (MessageBox.Show(this, "NHL 24 closed unexpectedly (exit code 0x" + code.ToString("X8") + ", after " + (int)ran.TotalSeconds +
                        " seconds).\n\nSave a diagnostics zip you can send with a bug report?", "NHL 24+", MessageBoxButtons.YesNo, MessageBoxIcon.Warning) == DialogResult.Yes)
                        SaveDiagnostics();
                }));
            else if (ran < TimeSpan.FromSeconds(30)) BeginInvoke((Action)(() => Show()));
            else BeginInvoke((Action)(() => Close()));
        });
        worker.IsBackground = true;
        worker.Start();
    }

    protected override void OnPaintBackground(PaintEventArgs e)
    {
        base.OnPaintBackground(e);
        if (bg == null) return;
        float scale = Math.Max((float)ClientSize.Width / bg.Width, (float)ClientSize.Height / bg.Height);
        float w = bg.Width * scale, h = bg.Height * scale;
        e.Graphics.DrawImage(bg, (ClientSize.Width - w) / 2, (ClientSize.Height - h) / 2, w, h);
        using (var shade = new System.Drawing.SolidBrush(System.Drawing.Color.FromArgb(175, 0, 0, 0)))
            e.Graphics.FillRectangle(shade, ClientRectangle);
    }

    string FindGameDir()
    {
        if (File.Exists(LocationFile()))
        {
            string saved = File.ReadAllText(LocationFile()).Trim();
            if (File.Exists(Path.Combine(saved, "nhl24.exe"))) return saved;
        }
        string here = AppDomain.CurrentDomain.BaseDirectory;
        var d = new DirectoryInfo(here);
        for (int i = 0; i < 4 && d != null; i++, d = d.Parent)
        {
            if (File.Exists(Path.Combine(d.FullName, "nhl24.exe"))) return d.FullName;
            string rel = Path.Combine(d.FullName, "release");
            if (File.Exists(Path.Combine(rel, "nhl24.exe"))) return rel;
        }
        return null;
    }

    void ShowPath()
    {
        pathLabel.Text = gameDir == null ? "Game not found. Click Change... and pick nhl24.exe." : "Game: " + gameDir;
    }

    string LocationFile() { return Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "launcher_location.txt"); }

    void Browse()
    {
        using (var dlg = new OpenFileDialog { Title = "Select nhl24.exe", Filter = "nhl24.exe|nhl24.exe" })
        {
            if (dlg.ShowDialog() != DialogResult.OK) return;
            gameDir = Path.GetDirectoryName(dlg.FileName);
            File.WriteAllText(LocationFile(), gameDir);
            ShowPath();
            LoadSettings();
            RefreshInstalled();
        }
    }

    string SettingsPath()
    {
        return gameDir == null ? null : Path.Combine(gameDir, SettingsFile);
    }

    void LoadSettings()
    {
        if (gameDir != null)
        {
            ReadConfig();
            int i = display.Items.IndexOf(Cfg("GPU", "full_screen_mode", "Windowed"));
            display.SelectedIndex = i < 0 ? 0 : i;
        }
        string p = SettingsPath();
        if (p == null || !File.Exists(p)) return;
        foreach (var line in File.ReadAllLines(p))
        {
            var kv = line.Split(new[] { '=' }, 2);
            if (kv.Length != 2) continue;
            bool on = kv[1].Trim() == "1";
            switch (kv[0].Trim())
            {
                case "unlocked": unlocked.Checked = on; break;
                case "skip": skipPasses.Checked = on; break;
                case "prof": profiling.Checked = on; break;
                case "diag": diag.Checked = on; break;
                case "uploadlog": uploadLog = on; break;
                case "skipfill": skipFill = on; break;
                case "lockres": lockRes = on; break;
                case "gpucore": gpuCore = on; break;
                case "drawthread": drawThread = on; break;
            }
        }
    }

    bool Save()
    {
        string p = SettingsPath();
        if (p == null) { MessageBox.Show("Pick the game folder first."); return false; }
        File.WriteAllLines(p, new[] {
            "unlocked=" + (unlocked.Checked ? "1" : "0"),
            "skip=" + (skipPasses.Checked ? "1" : "0"),
            "prof=" + (profiling.Checked ? "1" : "0"),
            "diag=" + (diag.Checked ? "1" : "0"),
            "uploadlog=" + (uploadLog ? "1" : "0"), "skipfill=" + (skipFill ? "1" : "0"),
            "lockres=" + (lockRes ? "1" : "0"),
            "gpucore=" + (gpuCore ? "1" : "0"), "drawthread=" + (drawThread ? "1" : "0") });
        ApplyDisplay();
        return true;
    }

    string Root()
    {
        return Path.GetFileName(gameDir.TrimEnd(Path.DirectorySeparatorChar)).ToLower() == "release"
            ? Directory.GetParent(gameDir).FullName : gameDir;
    }

    string GameFilesDir() { return Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "game_files"); }
    string GamePathFile() { return Path.Combine(gameDir, "user", "game_path.txt"); }

    bool GameInstalled()
    {
        if (gameDir == null || !File.Exists(GamePathFile())) return false;
        return File.Exists(File.ReadAllText(GamePathFile()).Trim());
    }

    void RefreshInstalled()
    {
        bool ok = GameInstalled();
        foreach (Control c in Controls)
            if (c != pathLabel && c != statusLabel && c != bar && c != install && c.Text != "Change..." && c.Text != "Tools...")
                c.Visible = ok;
        play.Enabled = ok;
        if (ok)
        {
            install.SetBounds(308, 268, 140, 40);
            install.Text = "Reinstall game...";
        }
        else
        {
            install.SetBounds(12, 40, 436, 70);
            install.Text = "Install game...";
        }
        statusLabel.Text = ok || gameDir == null ? "" : "Select your NHL 24 game package to set the game up.";
    }

    void InstallGame()
    {
        if (!Ready()) return;
        string baseFile;
        using (var dlg = new OpenFileDialog { Title = "Select the NHL 24 base game package (v1.00)", Filter = "PS4 package (*.pkg)|*.pkg" })
        {
            if (dlg.ShowDialog() != DialogResult.OK) return;
            baseFile = dlg.FileName;
        }
        if (Path.GetFileName(baseFile).ToLower().Contains("update"))
        {
            MessageBox.Show("That looks like the update package. Select the base game package (v1.00) first.");
            return;
        }
        string updateFile = null;
        if (MessageBox.Show("Do you also have the 1.60 update package?", "Update package", MessageBoxButtons.YesNo) == DialogResult.Yes)
        {
            using (var dlg = new OpenFileDialog { Title = "Select the NHL 24 update package", Filter = "PS4 package (*.pkg)|*.pkg", InitialDirectory = Path.GetDirectoryName(baseFile) })
            {
                if (dlg.ShowDialog() == DialogResult.OK) updateFile = dlg.FileName;
            }
        }
        string target = GameFilesDir();
        try
        {
            var drive = new DriveInfo(Path.GetPathRoot(target));
            if (drive.AvailableFreeSpace < 40L * 1024 * 1024 * 1024)
            {
                MessageBox.Show("About 40 GB of free space is needed on " + drive.Name + ".");
                return;
            }
        }
        catch { }
        string msg = "Install the game from:\n" + baseFile + (updateFile != null ? "\n+ update: " + updateFile : "") + "\n\nInto: " + target;
        if (MessageBox.Show(msg, "Install game", MessageBoxButtons.OKCancel) != DialogResult.OK) return;
        install.Enabled = false;
        browse.Enabled = false;
        play.Enabled = false;
        var worker = new Thread(() =>
        {
            bool ok = RunExtract(baseFile, target, "Installing base game");
            if (ok && updateFile != null) ok = RunExtract(updateFile, target, "Installing update");
            BeginInvoke((Action)(() => FinishInstall(ok, target)));
        });
        worker.IsBackground = true;
        worker.Start();
    }

    bool RunExtract(string pkg, string target, string label)
    {
        var psi = new ProcessStartInfo(Path.Combine(gameDir, "nhl24.exe"),
            "--extract-pkg \"" + pkg + "\" --extract-to \"" + target + "\"")
        {
            WorkingDirectory = gameDir,
            UseShellExecute = false,
            RedirectStandardOutput = true,
            CreateNoWindow = true
        };
        string error = null;
        using (var proc = Process.Start(psi))
        {
            string line;
            while ((line = proc.StandardOutput.ReadLine()) != null)
            {
                if (line.StartsWith("error:")) error = line;
                var parts = line.Split(' ');
                if (parts.Length >= 3 && parts[0] == "progress")
                {
                    double done, total;
                    if (double.TryParse(parts[1], out done) && double.TryParse(parts[2], out total) && total > 0)
                    {
                        int v = (int)(done / total * 1000);
                        BeginInvoke((Action)(() => { bar.Value = Math.Min(1000, v); statusLabel.Text = label + " (" + (int)done + "/" + (int)total + " files)"; }));
                    }
                }
            }
            proc.WaitForExit();
            if (proc.ExitCode != 0)
            {
                string e = error ?? ("extractor exited with code " + proc.ExitCode);
                Log("Install failed (" + pkg + "): " + e);
                BeginInvoke((Action)(() => MessageBox.Show("Install failed: " + e)));
                return false;
            }
        }
        return true;
    }

    void FinishInstall(bool ok, string target)
    {
        install.Enabled = true;
        browse.Enabled = true;
        string eboot = Path.Combine(target, "eboot.bin");
        if (ok && File.Exists(eboot))
        {
            Directory.CreateDirectory(Path.GetDirectoryName(GamePathFile()));
            File.WriteAllText(GamePathFile(), eboot);
            bar.Value = 1000;
            Log("Game installed: " + eboot);
            MessageBox.Show("Game installed.");
        }
        else if (ok) MessageBox.Show("Install finished but eboot.bin was not found in " + target);
        RefreshInstalled();
    }

    string PayloadDir()
    {
        return Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "payload");
    }

    string RosterDir()
    {
        string home = Path.Combine(gameDir, "user", "home");
        if (!Directory.Exists(home)) return null;
        foreach (var u in Directory.GetDirectories(home))
        {
            string sd = Path.Combine(u, "savedata");
            if (!Directory.Exists(sd)) continue;
            foreach (var t in Directory.GetDirectories(sd, "CUSA*"))
            {
                string r = Path.Combine(t, "RosterCustom0");
                if (Directory.Exists(r)) return r;
            }
        }
        return null;
    }

    string PatchFile() { return Path.Combine(gameDir, "user", "patches", "nhl24.xml"); }

    bool Ready()
    {
        if (gameDir == null) { MessageBox.Show("Game not found. Put this launcher in the emulator folder."); return false; }
        if (Process.GetProcessesByName("nhl24").Length > 0) { MessageBox.Show("Close the game first."); return false; }
        return true;
    }

    string NewBackup()
    {
        string b = Path.Combine(gameDir, "launcher_backups", DateTime.Now.ToString("yyyyMMdd_HHmmss"));
        Directory.CreateDirectory(b);
        return b;
    }

    static uint Xxh32(byte[] d, int len)
    {
        const uint P1 = 2654435761u, P2 = 2246822519u, P3 = 3266489917u, P4 = 668265263u, P5 = 374761393u;
        Func<uint, int, uint> rotl = (x, r) => (x << r) | (x >> (32 - r));
        int i = 0;
        uint h;
        unchecked
        {
            if (len >= 16)
            {
                uint v1 = P1 + P2, v2 = P2, v3 = 0, v4 = 0 - P1;
                while (i <= len - 16)
                {
                    v1 = rotl(v1 + BitConverter.ToUInt32(d, i) * P2, 13) * P1;
                    v2 = rotl(v2 + BitConverter.ToUInt32(d, i + 4) * P2, 13) * P1;
                    v3 = rotl(v3 + BitConverter.ToUInt32(d, i + 8) * P2, 13) * P1;
                    v4 = rotl(v4 + BitConverter.ToUInt32(d, i + 12) * P2, 13) * P1;
                    i += 16;
                }
                h = rotl(v1, 1) + rotl(v2, 7) + rotl(v3, 12) + rotl(v4, 18);
            }
            else h = P5;
            h += (uint)len;
            while (i <= len - 4)
            {
                h += BitConverter.ToUInt32(d, i) * P3;
                h = rotl(h, 17) * P4;
                i += 4;
            }
            while (i < len)
            {
                h += d[i] * P5;
                h = rotl(h, 11) * P1;
                i++;
            }
            h ^= h >> 15; h *= P2; h ^= h >> 13; h *= P3; h ^= h >> 16;
        }
        return h;
    }

    static void Lz4DecodeBlock(byte[] src, int start, int end, List<byte> output)
    {
        int i = start;
        while (i < end)
        {
            int t = src[i++];
            int ll = t >> 4;
            if (ll == 15) { int b; do { b = src[i++]; ll += b; } while (b == 255); }
            for (int k = 0; k < ll; k++) output.Add(src[i + k]);
            i += ll;
            if (i >= end) break;
            int off = src[i] | (src[i + 1] << 8);
            i += 2;
            int ml = t & 15;
            if (ml == 15) { int b; do { b = src[i++]; ml += b; } while (b == 255); }
            ml += 4;
            int s = output.Count - off;
            if (off == 0 || s < 0) throw new InvalidDataException("bad LZ4 offset");
            for (int k = 0; k < ml; k++) output.Add(output[s + k]);
        }
    }

    static void Lz4Emit(List<byte> o, byte[] src, int litStart, int litEnd, int offset, int mlen)
    {
        int ll = litEnd - litStart;
        int tok = Math.Min(ll, 15) << 4;
        if (mlen > 0) tok |= Math.Min(mlen - 4, 15);
        o.Add((byte)tok);
        if (ll >= 15)
        {
            int r = ll - 15;
            while (r >= 255) { o.Add(255); r -= 255; }
            o.Add((byte)r);
        }
        for (int k = litStart; k < litEnd; k++) o.Add(src[k]);
        if (mlen > 0)
        {
            o.Add((byte)(offset & 255));
            o.Add((byte)(offset >> 8));
            if (mlen - 4 >= 15)
            {
                int r = mlen - 4 - 15;
                while (r >= 255) { o.Add(255); r -= 255; }
                o.Add((byte)r);
            }
        }
    }

    static byte[] Lz4CompressBlock(byte[] src, int n)
    {
        var o = new List<byte>();
        var table = new Dictionary<uint, int>();
        int i = 0, anchor = 0, limit = n - 12;
        while (i < limit)
        {
            uint key = BitConverter.ToUInt32(src, i);
            int cand;
            bool have = table.TryGetValue(key, out cand);
            table[key] = i;
            if (have && i - cand <= 65535)
            {
                int m = 4, maxm = n - 5 - i;
                while (m < maxm && src[cand + m] == src[i + m]) m++;
                Lz4Emit(o, src, anchor, i, i - cand, m);
                i += m;
                anchor = i;
            }
            else i++;
        }
        Lz4Emit(o, src, anchor, n, 0, 0);
        return o.ToArray();
    }

    static byte[] Concat(params byte[][] parts)
    {
        int n = 0;
        foreach (var p in parts) n += p.Length;
        var r = new byte[n];
        int at = 0;
        foreach (var p in parts) { Buffer.BlockCopy(p, 0, r, at, p.Length); at += p.Length; }
        return r;
    }

    static byte[] Slice(byte[] d, int from, int len)
    {
        var r = new byte[len];
        Buffer.BlockCopy(d, from, r, 0, len);
        return r;
    }

    static string CompactSave(byte[] D, byte[] I, out byte[] newD, out byte[] newI)
    {
        newD = D; newI = I;
        var entries = new List<Tuple<byte[], long, List<long[]>>>();
        int pos = 0;
        bool fragmented = false;
        while (pos + 48 <= I.Length)
        {
            long count = BitConverter.ToInt64(I, pos + 32), size = BitConverter.ToInt64(I, pos + 40);
            if (count < 1 || count > 64 || pos + 48 + 32 * count > I.Length) return "unrecognised save index";
            var segs = new List<long[]>();
            long total = 0;
            for (int k = 0; k < count; k++)
            {
                long st = BitConverter.ToInt64(I, pos + 48 + 32 * k), en = BitConverter.ToInt64(I, pos + 56 + 32 * k);
                if (st < 0 || en < st || en > D.Length) return "save index points outside the data";
                segs.Add(new[] { st, en });
                total += en - st;
            }
            if (total != size) return "save index sizes don't add up";
            if (count > 1) fragmented = true;
            entries.Add(Tuple.Create(Slice(I, pos, 32), size, segs));
            pos += 48 + 32 * (int)count;
        }
        if (pos != I.Length) return "unrecognised save index";
        if (!fragmented) return null;
        entries.Sort((x, y) => x.Item3[0][0].CompareTo(y.Item3[0][0]));
        var d = new List<byte>();
        var idx = new List<byte>();
        foreach (var e in entries)
        {
            long start = d.Count;
            foreach (var sg in e.Item3) d.AddRange(Slice(D, (int)sg[0], (int)(sg[1] - sg[0])));
            idx.AddRange(e.Item1);
            idx.AddRange(BitConverter.GetBytes(1L));
            idx.AddRange(BitConverter.GetBytes(e.Item2));
            idx.AddRange(BitConverter.GetBytes(start));
            idx.AddRange(BitConverter.GetBytes((long)d.Count));
            idx.AddRange(new byte[16]);
        }
        newD = d.ToArray();
        newI = idx.ToArray();
        return null;
    }

    static string PatchProfile(byte[] D, byte[] I, out byte[] newD, out byte[] newI)
    {
        newD = null; newI = null;
        try
        {
            string cerr = CompactSave(D, I, out D, out I);
            if (cerr != null) return cerr;
            if (D.Length < 80 || D[52] != 1 || D[53] != 0x04 || D[54] != 0x22 || D[55] != 0x4d || D[56] != 0x18) return "unrecognised profile format";
            if (D[57] != 0x64 || D[58] != 0x40) return "unsupported profile compression";
            int pos = 60;
            var blocks = new List<int[]>();
            while (true)
            {
                uint sz = BitConverter.ToUInt32(D, pos);
                if (sz == 0) break;
                blocks.Add(new[] { pos, (int)(sz & 0x7fffffff), (sz & 0x80000000) != 0 ? 1 : 0 });
                pos += 4 + (int)(sz & 0x7fffffff);
            }
            int chkPos = pos + 4, trailerPos = chkPos + 4;
            var dec = new List<byte>();
            foreach (var b in blocks)
            {
                if (b[2] == 1) for (int k = 0; k < b[1]; k++) dec.Add(D[b[0] + 4 + k]);
                else Lz4DecodeBlock(D, b[0] + 4, b[0] + 4 + b[1], dec);
            }
            byte[] decArr = dec.ToArray();
            if (Xxh32(decArr, decArr.Length) != BitConverter.ToUInt32(D, chkPos)) return "profile checksum mismatch (damaged profile)";
            if (BitConverter.ToUInt32(D, trailerPos) != (uint)decArr.Length) return "profile length mismatch (damaged profile)";
            var latin = System.Text.Encoding.GetEncoding(28591);
            string text = latin.GetString(decArr);
            const string a = "\"ActiveRosterType\":\"None\",\n\"ActiveRosterSaveSlot\":-1";
            const string b2 = "\"ActiveRosterType\":\"Custom\",\"ActiveRosterSaveSlot\":0";
            if (text.IndexOf("\"ActiveRosterType\":\"Custom\"") >= 0) return "already";
            int at = text.IndexOf(a);
            if (at < 0 || text.IndexOf(a, at + 1) >= 0) return "roster setting not found in profile";
            if (at + a.Length >= 65536 || blocks.Count < 1) return "unexpected profile layout";
            byte[] neu = latin.GetBytes(text.Substring(0, at) + b2 + text.Substring(at + a.Length));
            if (neu.Length != decArr.Length) return "length changed";
            byte[] first = Slice(neu, 0, 65536);
            byte[] comp = Lz4CompressBlock(first, first.Length);
            var check = new List<byte>();
            Lz4DecodeBlock(comp, 0, comp.Length, check);
            for (int k = 0; k < first.Length; k++) if (check[k] != first[k]) return "internal compression check failed";
            var frame = new List<byte>(Slice(D, 53, 7));
            frame.AddRange(BitConverter.GetBytes((uint)comp.Length));
            frame.AddRange(comp);
            for (int bi = 1; bi < blocks.Count; bi++)
                frame.AddRange(Slice(D, blocks[bi][0], 4 + blocks[bi][1]));
            frame.AddRange(BitConverter.GetBytes(0u));
            frame.AddRange(BitConverter.GetBytes(Xxh32(neu, neu.Length)));
            var payload = new List<byte> { 1 };
            payload.AddRange(frame);
            payload.AddRange(BitConverter.GetBytes((uint)neu.Length));
            byte[] chunk = Concat(BitConverter.GetBytes((ulong)payload.Count), Slice(D, 44, 8), payload.ToArray());
            int oldLen = trailerPos + 4 - 36;
            newD = Concat(Slice(D, 0, 36), chunk, Slice(D, 36 + oldLen, D.Length - 36 - oldLen));
            long delta = chunk.Length - oldLen;
            newI = (byte[])I.Clone();
            bool found = false;
            for (int off = 0; off + 80 <= I.Length; off += 80)
            {
                string name = System.Text.Encoding.ASCII.GetString(I, off, 32).TrimEnd('\0');
                long start = BitConverter.ToInt64(I, off + 48), end = BitConverter.ToInt64(I, off + 56);
                if (name == "Profile0")
                {
                    if (start != 36 || end != 36 + oldLen) return "unexpected profile index";
                    Buffer.BlockCopy(BitConverter.GetBytes((long)chunk.Length), 0, newI, off + 40, 8);
                    Buffer.BlockCopy(BitConverter.GetBytes((long)(36 + chunk.Length)), 0, newI, off + 56, 8);
                    found = true;
                }
                else if (start >= 36 + oldLen)
                {
                    Buffer.BlockCopy(BitConverter.GetBytes(start + delta), 0, newI, off + 48, 8);
                    Buffer.BlockCopy(BitConverter.GetBytes(end + delta), 0, newI, off + 56, 8);
                }
            }
            return found ? null : "profile entry missing in index";
        }
        catch (Exception ex) { return "could not read profile: " + ex.Message; }
    }

    string PendingFile() { return Path.Combine(gameDir, "roster_pending.txt"); }

    string ProfileDir()
    {
        string r = RosterDir();
        return r == null ? null : Path.Combine(Path.GetDirectoryName(r), "Profile0");
    }

    bool SeedProfile(string backupDir)
    {
        string src = Path.Combine(PayloadDir(), "profile");
        string pd = ProfileDir();
        if (pd == null || !File.Exists(Path.Combine(src, "DATA")) || !File.Exists(Path.Combine(src, "INDEX"))) return false;
        string bk = Path.Combine(backupDir, "profile");
        Directory.CreateDirectory(bk);
        File.WriteAllText(Path.Combine(bk, "created.txt"), pd);
        CopyDir(src, pd, "");
        return true;
    }

    string ActivateRoster(string backupDir)
    {
        string pd = ProfileDir();
        if (pd == null || !File.Exists(Path.Combine(pd, "DATA")) || !File.Exists(Path.Combine(pd, "INDEX"))) return "nodata";
        byte[] nd, ni;
        string err = PatchProfile(File.ReadAllBytes(Path.Combine(pd, "DATA")), File.ReadAllBytes(Path.Combine(pd, "INDEX")), out nd, out ni);
        if (err == "already") return "active";
        if (err != null) return err;
        string bk = Path.Combine(backupDir ?? NewBackup(), "profile");
        Directory.CreateDirectory(bk);
        foreach (var f in new[] { "DATA", "INDEX" }) File.Copy(Path.Combine(pd, f), Path.Combine(bk, f), true);
        File.WriteAllBytes(Path.Combine(pd, "DATA"), nd);
        File.WriteAllBytes(Path.Combine(pd, "INDEX"), ni);
        return "active";
    }

    string NewRosterDir()
    {
        string home = Path.Combine(gameDir, "user", "home");
        string user = "1000";
        if (Directory.Exists(home))
        {
            var users = Directory.GetDirectories(home);
            if (users.Length > 0) user = Path.GetFileName(users[0]);
        }
        string title = "CUSA37933";
        try
        {
            string sfo = Path.Combine(Path.GetDirectoryName(File.ReadAllText(GamePathFile()).Trim()), "sce_sys", "param.sfo");
            var m = System.Text.RegularExpressions.Regex.Match(System.Text.Encoding.GetEncoding(28591).GetString(File.ReadAllBytes(sfo)), @"CUSA\d{5}");
            if (m.Success) title = m.Value;
        }
        catch { }
        return Path.Combine(home, user, "savedata", title, "RosterCustom0");
    }

    static void CopyDir(string src, string dest, string skip)
    {
        Directory.CreateDirectory(dest);
        foreach (var f in Directory.GetFiles(src))
            if (Path.GetFileName(f) != skip) File.Copy(f, Path.Combine(dest, Path.GetFileName(f)), true);
        foreach (var d in Directory.GetDirectories(src))
            CopyDir(d, Path.Combine(dest, Path.GetFileName(d)), skip);
    }

    void InstallRoster()
    {
        if (!Ready()) return;
        string src = Path.Combine(PayloadDir(), "roster");
        string srcPatch = Path.Combine(src, "nhl24.xml");
        if (!File.Exists(Path.Combine(src, "DATA")) || !File.Exists(Path.Combine(src, "INDEX")) || !File.Exists(srcPatch))
        {
            MessageBox.Show("This package has no roster pack (payload/roster: DATA, INDEX, nhl24.xml).");
            return;
        }
        string dest = RosterDir();
        bool created = dest == null;
        if (created) dest = NewRosterDir();
        string msg = "This replaces your current roster and installs the matching CBA patch. Your current files are backed up first. Continue?";
        if (MessageBox.Show(msg, "Install roster", MessageBoxButtons.YesNo) != DialogResult.Yes) return;
        string backup = NewBackup();
        string b = Path.Combine(backup, "roster");
        Directory.CreateDirectory(b);
        if (created)
        {
            File.WriteAllText(Path.Combine(b, "created.txt"), dest);
            CopyDir(src, dest, "nhl24.xml");
        }
        else
            foreach (var f in new[] { "DATA", "INDEX" })
            {
                File.Copy(Path.Combine(dest, f), Path.Combine(b, f));
                File.Copy(Path.Combine(src, f), Path.Combine(dest, f), true);
            }
        string pb = Path.Combine(backup, "patches");
        Directory.CreateDirectory(pb);
        if (File.Exists(PatchFile())) File.Copy(PatchFile(), Path.Combine(pb, "nhl24.xml"));
        Directory.CreateDirectory(Path.GetDirectoryName(PatchFile()));
        File.Copy(srcPatch, PatchFile(), true);
        string status = ActivateRoster(backup);
        if (status == "nodata" && SeedProfile(backup)) status = "active";
        string note;
        if (status == "active") note = "The roster is active.";
        else if (status == "nodata")
        {
            File.WriteAllText(PendingFile(), "1");
            note = "The game has not created your profile yet. Start the game once (the normal first-run setup runs) and the roster switches on when you close it.";
        }
        else note = "The roster is installed, but your profile could not be switched to it (" + status + "). Choose Custom Roster in the game's roster menu.";
        Log("Roster installed, status=" + status + ", backup=" + backup);
        MessageBox.Show("Roster and CBA patch installed.\n\n" + note + "\n\nBackup: " + backup);
    }

    void Restore()
    {
        if (!Ready()) return;
        string root = Path.Combine(gameDir, "launcher_backups");
        var all = Directory.Exists(root) ? Directory.GetDirectories(root) : new string[0];
        if (all.Length == 0) { MessageBox.Show("No backups yet."); return; }
        Array.Sort(all);
        string b = all[all.Length - 1];
        if (MessageBox.Show("Restore the most recent backup (" + Path.GetFileName(b) + ")?", "Restore", MessageBoxButtons.YesNo) != DialogResult.Yes) return;
        string r = Path.Combine(b, "roster"), p = Path.Combine(b, "patches", "nhl24.xml");
        string createdMarker = Path.Combine(r, "created.txt");
        if (File.Exists(createdMarker))
        {
            string made = File.ReadAllText(createdMarker).Trim();
            if (Directory.Exists(made)) Directory.Delete(made, true);
        }
        else if (Directory.Exists(r) && RosterDir() != null)
            foreach (var f in new[] { "DATA", "INDEX" })
                if (File.Exists(Path.Combine(r, f))) File.Copy(Path.Combine(r, f), Path.Combine(RosterDir(), f), true);
        string pr = Path.Combine(b, "profile");
        string profileMarker = Path.Combine(pr, "created.txt");
        if (File.Exists(profileMarker))
        {
            string made = File.ReadAllText(profileMarker).Trim();
            if (Directory.Exists(made)) Directory.Delete(made, true);
        }
        else if (Directory.Exists(pr) && ProfileDir() != null)
            foreach (var f in new[] { "DATA", "INDEX" })
                if (File.Exists(Path.Combine(pr, f))) File.Copy(Path.Combine(pr, f), Path.Combine(ProfileDir(), f), true);
        if (File.Exists(PendingFile())) File.Delete(PendingFile());
        if (File.Exists(p)) File.Copy(p, PatchFile(), true);
        Directory.Delete(b, true);
        MessageBox.Show("Backup restored.");
    }

    string ConfigPath() { return Path.Combine(gameDir, "user", "config.json"); }

    void ReadConfig()
    {
        config = new Dictionary<string, object>();
        try
        {
            if (File.Exists(ConfigPath()))
                config = new JavaScriptSerializer { MaxJsonLength = int.MaxValue }.Deserialize<Dictionary<string, object>>(File.ReadAllText(ConfigPath()));
        }
        catch { }
    }

    T Cfg<T>(string section, string key, T def)
    {
        object sec;
        if (!config.TryGetValue(section, out sec)) return def;
        var d = sec as Dictionary<string, object>;
        object v;
        if (d == null || !d.TryGetValue(key, out v) || v == null) return def;
        try { return (T)Convert.ChangeType(v, typeof(T)); } catch { return def; }
    }

    void SetCfg(string section, string key, object value)
    {
        object sec;
        var d = config.TryGetValue(section, out sec) ? sec as Dictionary<string, object> : null;
        if (d == null) { d = new Dictionary<string, object>(); config[section] = d; }
        d[key] = value;
    }

    void WriteConfig()
    {
        Directory.CreateDirectory(Path.GetDirectoryName(ConfigPath()));
        File.WriteAllText(ConfigPath(), new JavaScriptSerializer { MaxJsonLength = int.MaxValue }.Serialize(config));
    }

    void ApplyDisplay()
    {
        ReadConfig();
        string mode = (string)display.SelectedItem;
        SetCfg("GPU", "full_screen_mode", mode);
        SetCfg("GPU", "full_screen", mode != "Windowed");
        WriteConfig();
    }

    string UsersPath() { return Path.Combine(gameDir, "user", "users.json"); }

    Dictionary<string, object> ReadUsers()
    {
        try
        {
            if (File.Exists(UsersPath()))
                return new JavaScriptSerializer { MaxJsonLength = int.MaxValue }.Deserialize<Dictionary<string, object>>(File.ReadAllText(UsersPath()));
        }
        catch { }
        return null;
    }

    static ArrayList UserList(Dictionary<string, object> root)
    {
        object u;
        if (root == null || !root.TryGetValue("Users", out u)) return null;
        var d = u as Dictionary<string, object>;
        object l;
        return d != null && d.TryGetValue("user", out l) ? l as ArrayList : null;
    }

    string ReadProfileName()
    {
        var list = UserList(ReadUsers());
        if (list != null)
            foreach (var o in list)
            {
                var d = o as Dictionary<string, object>;
                if (d != null && d.ContainsKey("user_id") && Convert.ToInt32(d["user_id"]) == 1000 && d.ContainsKey("user_name"))
                    return Convert.ToString(d["user_name"]);
            }
        return "shadPS4";
    }

    void WriteProfileName(string name)
    {
        var root = ReadUsers();
        var list = UserList(root);
        if (list == null)
        {
            list = new ArrayList();
            for (int k = 0; k < 4; k++)
                list.Add(new Dictionary<string, object> {
                    { "user_id", 1000 + k }, { "user_name", k == 0 ? "shadPS4" : "shadPS4-" + (k + 1) }, { "user_color", k + 1 },
                    { "player_index", k + 1 }, { "shadnet_npid", "" }, { "shadnet_password", "" }, { "shadnet_token", "" },
                    { "shadnet_email", "" }, { "shadnet_enabled", false }, { "np_country", "us" }, { "np_language", "en" },
                    { "np_age", 30 }, { "np_date_of_birth", "1994-01-01" } });
            root = new Dictionary<string, object> { { "Users", new Dictionary<string, object> { { "user", list } } } };
        }
        foreach (var o in list)
        {
            var d = o as Dictionary<string, object>;
            if (d != null && d.ContainsKey("user_id") && Convert.ToInt32(d["user_id"]) == 1000) d["user_name"] = name;
        }
        Directory.CreateDirectory(Path.GetDirectoryName(UsersPath()));
        File.WriteAllText(UsersPath(), new JavaScriptSerializer { MaxJsonLength = int.MaxValue }.Serialize(root));
    }

    static string BuildId()
    {
        try { return File.GetLastWriteTime(Application.ExecutablePath).ToString("yyyy.MM.dd.HHmm"); }
        catch { return "unknown"; }
    }

    static string LogPath() { return Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "launcher.log"); }

    static readonly object logLock = new object();

    static void Log(string msg)
    {
        try
        {
            lock (logLock)
            {
                var p = LogPath();
                if (File.Exists(p) && new FileInfo(p).Length > 1024 * 1024)
                {
                    File.Copy(p, p + ".old", true);
                    File.Delete(p);
                }
                File.AppendAllText(p, "[" + DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss") + "] " + msg + Environment.NewLine);
            }
        }
        catch { }
    }

    string UserDir() { return Path.Combine(gameDir, "user"); }
    string HomeDir() { return Path.Combine(UserDir(), "home"); }

    static void OpenFolder(string dir)
    {
        try
        {
            Directory.CreateDirectory(dir);
            Process.Start("explorer.exe", "\"" + dir + "\"");
        }
        catch (Exception ex) { MessageBox.Show("Could not open " + dir + ": " + ex.Message); }
    }

    bool GameRunning()
    {
        foreach (var p in Process.GetProcessesByName("nhl24"))
        {
            try { if (gameDir == null || p.MainModule.FileName.StartsWith(gameDir, StringComparison.OrdinalIgnoreCase)) return true; }
            catch { return true; }
        }
        return false;
    }

    static void CopyShared(string src, string dst)
    {
        using (var i = new FileStream(src, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
        using (var o = File.Create(dst))
            i.CopyTo(o);
    }

    void ShowTools()
    {
        if (gameDir == null) { MessageBox.Show("Game not found. Click Change... and pick nhl24.exe."); return; }
        var f = new Form
        {
            Text = "Tools",
            FormBorderStyle = FormBorderStyle.FixedDialog,
            MaximizeBox = false,
            MinimizeBox = false,
            StartPosition = FormStartPosition.CenterParent,
            BackColor = System.Drawing.Color.FromArgb(14, 24, 44),
            ForeColor = System.Drawing.Color.White,
            Font = new System.Drawing.Font("Segoe UI", 10f),
            ClientSize = new System.Drawing.Size(460, 10)
        };
        int y = 12;
        Action<string> head = t =>
        {
            f.Controls.Add(new Label { Text = t, Left = 12, Top = y, Width = 436, Height = 22, ForeColor = System.Drawing.Color.FromArgb(150, 205, 255), Font = new System.Drawing.Font("Segoe UI Semibold", 10f) });
            y += 26;
        };
        int col = 0;
        Action<string, Action> btn = (t, a) =>
        {
            var b = new Button
            {
                Text = t, Left = col == 0 ? 12 : 236, Top = y, Width = 212, Height = 32,
                FlatStyle = FlatStyle.Flat, BackColor = System.Drawing.Color.FromArgb(18, 40, 80), Cursor = Cursors.Hand
            };
            b.FlatAppearance.BorderColor = System.Drawing.Color.FromArgb(90, 170, 255);
            b.FlatAppearance.MouseOverBackColor = System.Drawing.Color.FromArgb(40, 90, 170);
            b.Click += (o, e) => a();
            f.Controls.Add(b);
            if (col == 1) y += 40;
            col ^= 1;
        };
        Action endRow = () => { if (col == 1) { y += 40; col = 0; } y += 4; };

        head("Folders");
        btn("Open game folder", () => OpenFolder(gameDir));
        btn("Open logs", () => OpenFolder(Path.Combine(UserDir(), "log")));
        btn("Open saves", () => OpenFolder(HomeDir()));
        btn("Open launcher log", () => { if (File.Exists(LogPath())) Process.Start("notepad.exe", "\"" + LogPath() + "\""); else MessageBox.Show("No launcher log yet."); });
        endRow();

        head("Troubleshooting");
        btn("Save diagnostics zip...", () => SaveDiagnostics());
        btn("Clear shader cache...", () => ClearShaderCache());
        endRow();

        head("Saves");
        btn("Export saves...", () => ExportSaves());
        btn("Import saves...", () => ImportSaves());
        endRow();

        head("Game files");
        btn("Use existing game files...", () => { if (UseExistingInstall()) f.Close(); });
        endRow();

        f.Controls.Add(new Label
        {
            Text = AppTitle + "  (launcher build " + BuildId() + ")", Left = 12, Top = y + 4, Width = 436, Height = 20,
            ForeColor = System.Drawing.Color.FromArgb(140, 150, 170), Font = new System.Drawing.Font("Segoe UI", 9f)
        });
        y += 30;
        f.ClientSize = new System.Drawing.Size(460, y);
        f.ShowDialog(this);
    }

    void SaveDiagnostics()
    {
        if (gameDir == null) return;
        if (MessageBox.Show(this, "The diagnostics zip holds logs and crash files. They can include your Windows user name, folder names and PC details, so only send it to someone you trust and don't post it publicly.\n\nContinue?",
            AppTitle, MessageBoxButtons.OKCancel, MessageBoxIcon.Information) != DialogResult.OK) return;
        string dest;
        using (var dlg = new SaveFileDialog
        {
            Title = "Save diagnostics zip",
            Filter = "Zip file (*.zip)|*.zip",
            FileName = "NHL24Plus_diagnostics_" + DateTime.Now.ToString("yyyyMMdd_HHmmss") + ".zip",
            InitialDirectory = Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory)
        })
        {
            if (dlg.ShowDialog(this) != DialogResult.OK) return;
            dest = dlg.FileName;
        }
        string tmp = Path.Combine(Path.GetTempPath(), "nhl24plus_diag_" + Guid.NewGuid().ToString("N"));
        try
        {
            Directory.CreateDirectory(tmp);
            var missing = new List<string>();
            Action<string, string> grab = (src, name) =>
            {
                try { if (File.Exists(src)) CopyShared(src, Path.Combine(tmp, name)); else missing.Add(name); }
                catch (Exception ex) { missing.Add(name + " (" + ex.Message + ")"); }
            };
            string logDir = Path.Combine(UserDir(), "log");
            if (Directory.Exists(logDir))
                foreach (var file in Directory.GetFiles(logDir))
                    if (new FileInfo(file).Length < 200L * 1024 * 1024) grab(file, "log_" + Path.GetFileName(file));
            grab(Path.Combine(UserDir(), "config.json"), "config.json");
            grab(Path.Combine(UserDir(), "game_path.txt"), "game_path.txt");
            grab(Path.Combine(UserDir(), "patches", "nhl24.xml"), "nhl24.xml");
            grab(SettingsPath(), SettingsFile);
            grab(LogPath(), "launcher.log");
            grab(LogPath() + ".old", "launcher.log.old");

            var info = new List<string>();
            info.Add("Version: " + AppTitle);
            info.Add("Launcher build: " + BuildId());
            info.Add("Launcher path: " + Application.ExecutablePath);
            info.Add("Game folder: " + gameDir);
            string exe = Path.Combine(gameDir, "nhl24.exe");
            if (File.Exists(exe))
            {
                var fi = new FileInfo(exe);
                info.Add("nhl24.exe: " + fi.Length + " bytes, modified " + fi.LastWriteTime.ToString("yyyy-MM-dd HH:mm:ss"));
            }
            info.Add("Game installed: " + GameInstalled());
            try
            {
                string eboot = File.Exists(GamePathFile()) ? File.ReadAllText(GamePathFile()).Trim() : "";
                if (eboot.Length > 0)
                {
                    string gdir = Path.GetDirectoryName(eboot);
                    info.Add("Update folder present: " + Directory.Exists(gdir + "-UPDATE"));
                }
            }
            catch { }
            info.Add("Roster pending: " + File.Exists(PendingFile()));
            info.Add("OS: " + Environment.OSVersion + (Environment.Is64BitOperatingSystem ? " x64" : ""));
            info.Add("CPU cores: " + Environment.ProcessorCount);
            info.Add("Created: " + DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss"));
            if (missing.Count > 0) info.Add("Not found: " + string.Join(", ", missing.ToArray()));
            File.WriteAllLines(Path.Combine(tmp, "info.txt"), info.ToArray());

            if (File.Exists(dest)) File.Delete(dest);
            System.IO.Compression.ZipFile.CreateFromDirectory(tmp, dest);
            Log("Diagnostics saved: " + dest);
            MessageBox.Show(this, "Diagnostics saved:\n" + dest + "\n\nYour users.json (which can hold account details) is not included.");
            Process.Start("explorer.exe", "/select,\"" + dest + "\"");
        }
        catch (Exception ex) { MessageBox.Show("Could not save diagnostics: " + ex.Message); }
        finally { try { Directory.Delete(tmp, true); } catch { } }
    }

    void ClearShaderCache()
    {
        if (GameRunning()) { MessageBox.Show("Close the game first."); return; }
        string cache = Path.Combine(UserDir(), "cache");
        if (!Directory.Exists(cache) || Directory.GetFileSystemEntries(cache).Length == 0) { MessageBox.Show("The shader cache is already empty."); return; }
        if (MessageBox.Show(this, "Delete the shader/pipeline cache?\n\n" + cache + "\n\nThe next launch will stutter more while shaders compile again.", "Clear shader cache", MessageBoxButtons.OKCancel) != DialogResult.OK) return;
        try
        {
            foreach (var d in Directory.GetDirectories(cache)) Directory.Delete(d, true);
            foreach (var file in Directory.GetFiles(cache)) File.Delete(file);
            Log("Shader cache cleared");
            MessageBox.Show("Shader cache cleared.");
        }
        catch (Exception ex) { MessageBox.Show("Could not clear the cache: " + ex.Message); }
    }

    void ExportSaves()
    {
        if (!Directory.Exists(HomeDir())) { MessageBox.Show("No saves found yet."); return; }
        string dest;
        using (var dlg = new SaveFileDialog
        {
            Title = "Export saves",
            Filter = "Zip file (*.zip)|*.zip",
            FileName = "NHL24Plus_saves_" + DateTime.Now.ToString("yyyyMMdd_HHmmss") + ".zip",
            InitialDirectory = Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments)
        })
        {
            if (dlg.ShowDialog(this) != DialogResult.OK) return;
            dest = dlg.FileName;
        }
        try
        {
            if (File.Exists(dest)) File.Delete(dest);
            System.IO.Compression.ZipFile.CreateFromDirectory(HomeDir(), dest, System.IO.Compression.CompressionLevel.Optimal, true);
            Log("Saves exported: " + dest);
            MessageBox.Show(this, "Saves exported:\n" + dest);
        }
        catch (Exception ex) { MessageBox.Show("Could not export saves: " + ex.Message); }
    }

    void ImportSaves()
    {
        if (GameRunning()) { MessageBox.Show("Close the game first."); return; }
        string src;
        using (var dlg = new OpenFileDialog { Title = "Import saves", Filter = "Saves zip (*.zip)|*.zip" })
        {
            if (dlg.ShowDialog(this) != DialogResult.OK) return;
            src = dlg.FileName;
        }
        try
        {
            using (var z = System.IO.Compression.ZipFile.OpenRead(src))
                if (!z.Entries.Any(e => e.FullName.Replace('\\', '/').StartsWith("home/") && e.FullName.Replace('\\', '/').Contains("/savedata/")))
                {
                    MessageBox.Show("That zip doesn't look like an NHL 24+ saves export.");
                    return;
                }
            if (MessageBox.Show(this, "Replace your current saves with:\n" + src + "\n\nYour current saves are backed up first.", "Import saves", MessageBoxButtons.OKCancel) != DialogResult.OK) return;
            string backup = null;
            if (Directory.Exists(HomeDir()))
            {
                backup = Path.Combine(gameDir, "launcher_backups", "saves_" + DateTime.Now.ToString("yyyyMMdd_HHmmss"));
                Directory.CreateDirectory(Path.GetDirectoryName(backup));
                Directory.Move(HomeDir(), backup);
            }
            try { System.IO.Compression.ZipFile.ExtractToDirectory(src, UserDir()); }
            catch
            {
                if (Directory.Exists(HomeDir())) Directory.Delete(HomeDir(), true);
                if (backup != null) Directory.Move(backup, HomeDir());
                throw;
            }
            try { if (File.Exists(PendingFile())) File.Delete(PendingFile()); } catch { }
            Log("Saves imported from " + src + (backup != null ? ", previous saves in " + backup : ""));
            MessageBox.Show(this, "Saves imported." + (backup != null ? "\n\nPrevious saves: " + backup : ""));
        }
        catch (Exception ex) { MessageBox.Show("Could not import saves: " + ex.Message); }
    }

    bool UseExistingInstall()
    {
        if (GameRunning()) { MessageBox.Show("Close the game first."); return false; }
        using (var dlg = new OpenFileDialog { Title = "Select eboot.bin in your extracted NHL 24 folder", Filter = "eboot.bin|eboot.bin" })
        {
            if (dlg.ShowDialog(this) != DialogResult.OK) return false;
            string dir = Path.GetDirectoryName(dlg.FileName);
            if (!File.Exists(Path.Combine(dir, "sce_sys", "param.sfo")))
            {
                MessageBox.Show("That folder has no sce_sys\\param.sfo next to eboot.bin. Pick the eboot.bin at the top of the extracted game.");
                return false;
            }
            Directory.CreateDirectory(Path.GetDirectoryName(GamePathFile()));
            File.WriteAllText(GamePathFile(), dlg.FileName);
            Log("Using existing game files: " + dlg.FileName);
            RefreshInstalled();
            MessageBox.Show(this, "The launcher now uses:\n" + dir + (Directory.Exists(dir + "-UPDATE") ? "\n\nThe update in " + dir + "-UPDATE is used too." : ""));
            return true;
        }
    }

    void ShowAdvanced()
    {
        if (!Ready()) return;
        ReadConfig();
        var white = System.Drawing.Color.White;
        var f = new Form
        {
            Text = "More options",
            FormBorderStyle = FormBorderStyle.FixedDialog,
            MaximizeBox = false,
            MinimizeBox = false,
            StartPosition = FormStartPosition.CenterParent,
            BackColor = System.Drawing.Color.FromArgb(14, 24, 44),
            ForeColor = white,
            Font = new System.Drawing.Font("Segoe UI", 10f)
        };
        int y = 12;
        Action<string> head = t =>
        {
            f.Controls.Add(new Label { Text = t, Left = 12, Top = y, Width = 416, Height = 22, ForeColor = System.Drawing.Color.FromArgb(150, 205, 255), Font = new System.Drawing.Font("Segoe UI Semibold", 10f) });
            y += 26;
        };
        Func<string, bool, CheckBox> chk = (t, v) =>
        {
            var c = new CheckBox { Text = t, Left = 24, Top = y, Width = 404, Height = 24, Checked = v };
            f.Controls.Add(c);
            y += 26;
            return c;
        };
        Func<string, int, int, int, NumericUpDown> num = (t, v, min, max) =>
        {
            f.Controls.Add(new Label { Text = t, Left = 24, Top = y + 2, Width = 180, Height = 22 });
            var n = new NumericUpDown { Left = 210, Top = y, Width = 90, Minimum = min, Maximum = max, Value = Math.Max(min, Math.Min(max, v)) };
            f.Controls.Add(n);
            y += 30;
            return n;
        };

        head("Profile");
        f.Controls.Add(new Label { Text = "PS4 profile name", Left = 24, Top = y + 2, Width = 180, Height = 22 });
        var nameBox = new TextBox { Left = 210, Top = y, Width = 210, MaxLength = 16, Text = ReadProfileName() };
        f.Controls.Add(nameBox);
        y += 34;

        head("Video");
        var ww = num("Window width", Cfg("GPU", "window_width", 1280), 640, 7680);
        var wh = num("Window height", Cfg("GPU", "window_height", 720), 360, 4320);
        f.Controls.Add(new Label { Text = "Frame pacing", Left = 24, Top = y + 2, Width = 180, Height = 22 });
        var present = new ComboBox { Left = 210, Top = y, Width = 210, DropDownStyle = ComboBoxStyle.DropDownList };
        string[] presentValues = { "Mailbox", "Fifo", "Immediate" };
        present.Items.AddRange(new object[] { "Mailbox (smooth)", "Fifo (VSync)", "Immediate (no VSync)" });
        present.SelectedIndex = Math.Max(0, Array.IndexOf(presentValues, Cfg("GPU", "present_mode", "Mailbox")));
        f.Controls.Add(present);
        y += 32;
        var fsr = chk("AMD FSR upscaling", Cfg("GPU", "fsr_enabled", false));
        var rcas = chk("Sharpening (RCAS)", Cfg("GPU", "rcas_enabled", false));
        var hdr = chk("HDR output (if your display supports it)", Cfg("GPU", "hdr_allowed", false));
        var fps = chk("Show FPS counter", Cfg("General", "show_fps_counter", false));

        head("Audio");
        var vol = num("Volume (0-100)", Cfg("General", "volume_slider", 100), 0, 100);

        head("Controllers");
        var bgInput = chk("Accept controller input when the window is in the background", Cfg("Input", "background_controller_input", true));
        var motion = chk("Motion controls", Cfg("Input", "motion_controls_enabled", true));

        head("Compatibility");
        var redzone = chk("Red zone protection (try this if the game crashes loading a match)", Cfg("General", "redzone_patches", true));
        var cache = chk("Shader pipeline cache (less stutter after the first run)", Cfg("Vulkan", "pipeline_cache_enabled", true));
        var trophy = chk("Hide trophy popups", Cfg("General", "trophy_popup_disabled", false));

        head("Troubleshooting");
        var uploads = chk("Log texture uploads (for stutter reports)", uploadLog);
        var skip = chk("Skip filling new render targets (less stutter)", skipFill);
        var lockr = chk("Lock resolution in replays and intros (game v1.00 only)", lockRes);
        var core = chk("Dedicated core for the main draw thread (experimental)", gpuCore);
        var dthread = chk("Record draws on a second thread (experimental)", drawThread);

        y += 6;
        var ok = new Button { Text = "OK", Left = 232, Top = y, Width = 96, Height = 32, DialogResult = DialogResult.OK };
        var cancel = new Button { Text = "Cancel", Left = 336, Top = y, Width = 96, Height = 32, DialogResult = DialogResult.Cancel };
        foreach (var b in new[] { ok, cancel })
        {
            b.FlatStyle = FlatStyle.Flat;
            b.BackColor = System.Drawing.Color.FromArgb(18, 40, 80);
            b.ForeColor = white;
            b.FlatAppearance.BorderColor = System.Drawing.Color.FromArgb(90, 170, 255);
            f.Controls.Add(b);
        }
        f.AcceptButton = ok;
        f.CancelButton = cancel;
        f.ClientSize = new System.Drawing.Size(440, y + 48);

        if (f.ShowDialog(this) != DialogResult.OK) return;
        string newName = nameBox.Text.Trim();
        if (!System.Text.RegularExpressions.Regex.IsMatch(newName, "^[A-Za-z][A-Za-z0-9_-]{2,15}$"))
        {
            MessageBox.Show("The profile name must be 3 to 16 characters: letters, numbers, - or _, starting with a letter. Nothing was saved.");
            return;
        }
        if (newName != ReadProfileName()) WriteProfileName(newName);
        ReadConfig();
        SetCfg("GPU", "window_width", (int)ww.Value);
        SetCfg("GPU", "window_height", (int)wh.Value);
        SetCfg("GPU", "present_mode", presentValues[present.SelectedIndex]);
        SetCfg("GPU", "fsr_enabled", fsr.Checked);
        SetCfg("GPU", "rcas_enabled", rcas.Checked);
        SetCfg("GPU", "hdr_allowed", hdr.Checked);
        SetCfg("General", "show_fps_counter", fps.Checked);
        SetCfg("General", "volume_slider", (int)vol.Value);
        SetCfg("Input", "background_controller_input", bgInput.Checked);
        SetCfg("Input", "motion_controls_enabled", motion.Checked);
        SetCfg("General", "redzone_patches", redzone.Checked);
        SetCfg("Vulkan", "pipeline_cache_enabled", cache.Checked);
        SetCfg("General", "trophy_popup_disabled", trophy.Checked);
        WriteConfig();
        uploadLog = uploads.Checked;
        skipFill = skip.Checked;
        lockRes = lockr.Checked;
        gpuCore = core.Checked;
        drawThread = dthread.Checked;
        Save();
    }

    void Play()
    {
        if (!Save()) return;
        var psi = new ProcessStartInfo(Path.Combine(gameDir, "nhl24.exe"))
        {
            WorkingDirectory = gameDir,
            UseShellExecute = false
        };
        psi.EnvironmentVariables["NHLPORT_VBLANK"] = unlocked.Checked ? "240" : "60";
        psi.EnvironmentVariables["NHLPORT_DIAG"] = diag.Checked || uploadLog ? "1" : "0";
        if (uploadLog) psi.EnvironmentVariables["NHLPORT_UPLOAD_PROF"] = "1";
        if (skipFill) psi.EnvironmentVariables["NHLPORT_SKIP_TARGET_FILL"] = "1";
        psi.EnvironmentVariables["NHLPORT_LOCK_RES"] = lockRes ? "1" : "0"; // the game turns it on when unset
        if (gpuCore) psi.EnvironmentVariables["NHLPORT_GPU_CORE"] = "1";
        if (drawThread) psi.EnvironmentVariables["NHLPORT_DRAW_THREAD"] = "1";
        if (!skipPasses.Checked) psi.EnvironmentVariables["NHLPORT_SKIP_PASS"] = "0";
        if (!profiling.Checked) psi.EnvironmentVariables["NHLPORT_RB_PROF"] = "0";
        string root = Root();
        string ts = Path.Combine(root, "test_settings.txt");
        if (File.Exists(ts))
            foreach (var line in File.ReadAllLines(ts))
            {
                var t = line.Trim();
                if (t.Length == 0 || t[0] == '#') continue;
                var kv = t.Split(new[] { '=' }, 2);
                if (kv.Length == 2) psi.EnvironmentVariables[kv[0].Trim()] = kv[1];
            }
        string winpos = Path.Combine(root, "winpos.ps1");
        if (File.Exists(winpos) && (string)display.SelectedItem == "Windowed")
            try
            {
                Process.Start(new ProcessStartInfo("powershell",
                    "-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File \"" + winpos + "\"")
                { UseShellExecute = false, CreateNoWindow = true });
            }
            catch { }
        if (File.Exists(PendingFile()) && ActivateRoster(null) == "active") File.Delete(PendingFile());
        Hide();
        ShowSplash();
        Log("Play: display=" + display.SelectedItem + " unlocked=" + unlocked.Checked + " diag=" + diag.Checked + " uploadlog=" + uploadLog + " skipfill=" + skipFill + " lockres=" + lockRes + " gpucore=" + gpuCore + " drawthread=" + drawThread);
        try { var game = Process.Start(psi); FocusGame(game); }
        catch (Exception ex) { CloseSplash(); Show(); Log("Play failed: " + ex.Message); MessageBox.Show("Could not start the game: " + ex.Message); }
    }
}
