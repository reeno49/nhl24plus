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
    Label pathLabel, statusLabel;
    string displayMode = "Windowed";
    static readonly string[] DisplayModes = { "Windowed", "Fullscreen", "Fullscreen (Borderless)" };
    Dictionary<string, object> config = new Dictionary<string, object>();
    ProgressBar bar;
    Button play, install, browse, useExisting;
    LinkLabel discord;
    System.Drawing.Image bg;
    const string AppTitle = "nhl24plus v0.2.0-beta";
    // Options (launcher_settings.txt). Keys of removed options are ignored on load and never written.
    bool unlocked = true, diag = true;
    bool skipFill = true; // "Reduce stutter": on by default (back on 2026-12-17), also for settings files without the key; can leave new render targets empty where the game expects old contents
    bool lockRes = true; // on by default, also for settings files without the key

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
        Log("Launcher start: " + AppTitle + " (launcher build " + BuildId() + ")");
        try { Icon = System.Drawing.Icon.ExtractAssociatedIcon(Application.ExecutablePath); } catch { }
        ClientSize = new System.Drawing.Size(460, 318);
        FormBorderStyle = FormBorderStyle.FixedDialog;
        MaximizeBox = false;
        StartPosition = FormStartPosition.CenterScreen;

        play = new Button { Text = "Play", Left = 12, Top = 16, Width = 436, Height = 56 };
        play.Click += (s, e) => Play();

        install = new Button { Text = "Install game...", Left = 12, Top = 84, Width = 214, Height = 36 };
        install.Click += (s, e) => InstallGame();
        var roster = new Button { Text = "Install roster + CBA patch", Left = 234, Top = 84, Width = 214, Height = 36 };
        roster.Click += (s, e) => InstallRoster();
        var restore = new Button { Text = "Restore backup...", Left = 12, Top = 128, Width = 214, Height = 36 };
        restore.Click += (s, e) => Restore();
        var options = new Button { Text = "Options...", Left = 234, Top = 128, Width = 214, Height = 36 };
        options.Click += (s, e) => ShowOptions();
        var tools = new Button { Text = "Tools...", Left = 12, Top = 172, Width = 214, Height = 36 };
        tools.Click += (s, e) => ShowTools();

        pathLabel = new Label { Left = 12, Top = 228, Width = 336, Height = 22, AutoEllipsis = true };
        browse = new Button { Text = "Change...", Left = 352, Top = 224, Width = 96, Height = 28 };
        browse.Click += (s, e) => Browse();
        statusLabel = new Label { Left = 12, Top = 262, Width = 436, Height = 20 };
        bar = new ProgressBar { Left = 12, Top = 288, Width = 436, Height = 16, Maximum = 1000 };

        useExisting = new Button { Text = "Use existing game files...", Left = 234, Top = 16, Width = 214, Height = 104 };
        useExisting.Click += (s, e) => UseExistingInstall();

        discord = new LinkLabel { Text = "Discord", Left = 368, Top = 181, Width = 80, Height = 20, TextAlign = System.Drawing.ContentAlignment.MiddleRight };
        discord.LinkClicked += (s, e) =>
        {
            try { Process.Start("https://discord.gg/qFMUzy2NVd"); }
            catch (Exception ex) { MessageBox.Show("Could not open the browser: " + ex.Message + "\n\nhttps://discord.gg/qFMUzy2NVd"); }
        };

        Controls.AddRange(new Control[] { play, install, useExisting, roster, restore, options, tools, discord, pathLabel, browse, statusLabel, bar });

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
        play.Font = new System.Drawing.Font("Segoe UI Semibold", 15f);
        pathLabel.Font = new System.Drawing.Font("Segoe UI Semibold", 9.5f);
        discord.Font = new System.Drawing.Font("Segoe UI Semibold", 9.5f);
        discord.LinkColor = System.Drawing.Color.FromArgb(150, 205, 255);
        discord.ActiveLinkColor = System.Drawing.Color.White;
        discord.VisitedLinkColor = discord.LinkColor;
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
    [DllImport("user32.dll")] static extern bool AllowSetForegroundWindow(int processId);

    static void BringToFront(IntPtr h)
    {
        if (IsIconic(h)) ShowWindow(h, 9);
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
        // Dark veil so white text stays readable; heavier over the bright ice at the bottom.
        using (var shade = new System.Drawing.SolidBrush(System.Drawing.Color.FromArgb(150, 0, 0, 0)))
            e.Graphics.FillRectangle(shade, ClientRectangle);
        using (var grad = new System.Drawing.Drawing2D.LinearGradientBrush(ClientRectangle,
            System.Drawing.Color.FromArgb(0, 0, 0, 0), System.Drawing.Color.FromArgb(120, 0, 0, 0), 90f))
            e.Graphics.FillRectangle(grad, ClientRectangle);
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
            string m = Cfg("GPU", "full_screen_mode", "Windowed");
            displayMode = Array.IndexOf(DisplayModes, m) >= 0 ? m : "Windowed";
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
                case "unlocked": unlocked = on; break;
                case "diag": diag = on; break;
                case "skipfill": skipFill = on; break;
                case "lockres": lockRes = on; break;
            }
        }
    }

    bool Save()
    {
        string p = SettingsPath();
        if (p == null) { MessageBox.Show("Pick the game folder first."); return false; }
        File.WriteAllLines(p, new[] {
            "unlocked=" + (unlocked ? "1" : "0"),
            "diag=" + (diag ? "1" : "0"),
            "skipfill=" + (skipFill ? "1" : "0"),
            "lockres=" + (lockRes ? "1" : "0") });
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
        bool ok = GameInstalled() || UseBundledGameFiles();
        foreach (Control c in Controls)
            if (c != pathLabel && c != statusLabel && c != bar && c != install && c != discord && c.Text != "Change..." && c.Text != "Tools...")
                c.Visible = c == useExisting ? !ok : ok;
        play.Enabled = ok;
        if (ok) install.SetBounds(12, 84, 214, 36);
        else install.SetBounds(12, 16, 214, 104);
        statusLabel.Text = ok || gameDir == null ? "" : "Install the game from your package, or pick an already extracted game.";
    }

    // game_files\eboot.bin next to launcher.exe (e.g. kept from an earlier install): use it without asking.
    bool UseBundledGameFiles()
    {
        if (gameDir == null) return false;
        string eboot = Path.Combine(GameFilesDir(), "eboot.bin");
        if (!File.Exists(eboot) || !File.Exists(Path.Combine(GameFilesDir(), "sce_sys", "param.sfo"))) return false;
        try
        {
            Directory.CreateDirectory(Path.GetDirectoryName(GamePathFile()));
            File.WriteAllText(GamePathFile(), eboot);
            Log("Found game files next to the launcher: " + eboot);
            return true;
        }
        catch { return false; }
    }

    const long NeededBytes = 40L * 1024 * 1024 * 1024;

    [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)] static extern IntPtr LoadLibraryW(string name);
    [DllImport("kernel32", CharSet = CharSet.Ansi)] static extern IntPtr GetProcAddress(IntPtr module, string proc);
    [DllImport("kernel32")] static extern bool FreeLibrary(IntPtr module);
    delegate int VkCreateInstanceFn(IntPtr info, IntPtr alloc, out IntPtr instance);
    delegate int VkEnumPhysDevFn(IntPtr instance, ref uint count, IntPtr devices);
    delegate void VkGetPhysPropsFn(IntPtr device, IntPtr props);
    delegate void VkDestroyInstanceFn(IntPtr instance, IntPtr alloc);

    // Highest Vulkan version any graphics device reports. 0 = no Vulkan driver or no device; -1 = could not tell (never block on that).
    static int HighestVulkanVersion()
    {
        if (IntPtr.Size != 8) return -1;
        IntPtr lib = IntPtr.Zero, appInfo = IntPtr.Zero, ci = IntPtr.Zero, instance = IntPtr.Zero, devs = IntPtr.Zero, props = IntPtr.Zero;
        VkDestroyInstanceFn destroy = null;
        try
        {
            lib = LoadLibraryW("vulkan-1.dll");
            if (lib == IntPtr.Zero) return 0;
            IntPtr pCreate = GetProcAddress(lib, "vkCreateInstance"), pEnum = GetProcAddress(lib, "vkEnumeratePhysicalDevices"),
                   pProps = GetProcAddress(lib, "vkGetPhysicalDeviceProperties"), pDestroy = GetProcAddress(lib, "vkDestroyInstance");
            if (pCreate == IntPtr.Zero || pEnum == IntPtr.Zero || pProps == IntPtr.Zero || pDestroy == IntPtr.Zero) return -1;
            var create = (VkCreateInstanceFn)Marshal.GetDelegateForFunctionPointer(pCreate, typeof(VkCreateInstanceFn));
            var enumerate = (VkEnumPhysDevFn)Marshal.GetDelegateForFunctionPointer(pEnum, typeof(VkEnumPhysDevFn));
            var getProps = (VkGetPhysPropsFn)Marshal.GetDelegateForFunctionPointer(pProps, typeof(VkGetPhysPropsFn));
            destroy = (VkDestroyInstanceFn)Marshal.GetDelegateForFunctionPointer(pDestroy, typeof(VkDestroyInstanceFn));
            appInfo = Marshal.AllocHGlobal(48); ci = Marshal.AllocHGlobal(64);
            for (int i = 0; i < 48; i += 8) Marshal.WriteInt64(appInfo, i, 0);
            for (int i = 0; i < 64; i += 8) Marshal.WriteInt64(ci, i, 0);
            Marshal.WriteInt32(appInfo, 0, 0);            // VK_STRUCTURE_TYPE_APPLICATION_INFO
            Marshal.WriteInt32(appInfo, 44, 0x00403000);  // apiVersion 1.3
            Marshal.WriteInt32(ci, 0, 1);                 // VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO
            Marshal.WriteIntPtr(ci, 24, appInfo);
            if (create(ci, IntPtr.Zero, out instance) != 0 || instance == IntPtr.Zero)
            {
                Marshal.WriteInt32(appInfo, 44, 0);       // retry as plain 1.0 so an old loader still lists its devices
                if (create(ci, IntPtr.Zero, out instance) != 0 || instance == IntPtr.Zero) return 0;
            }
            uint count = 0;
            if (enumerate(instance, ref count, IntPtr.Zero) != 0 || count == 0) return 0;
            devs = Marshal.AllocHGlobal((int)count * IntPtr.Size);
            if (enumerate(instance, ref count, devs) < 0) return -1;
            props = Marshal.AllocHGlobal(2048);
            int best = 0;
            for (int i = 0; i < count; i++)
            {
                getProps(Marshal.ReadIntPtr(devs, i * IntPtr.Size), props);
                best = Math.Max(best, Marshal.ReadInt32(props, 0)); // apiVersion is the first member
            }
            return best;
        }
        catch { return -1; }
        finally
        {
            try { if (instance != IntPtr.Zero && destroy != null) destroy(instance, IntPtr.Zero); } catch { }
            if (devs != IntPtr.Zero) Marshal.FreeHGlobal(devs);
            if (props != IntPtr.Zero) Marshal.FreeHGlobal(props);
            if (appInfo != IntPtr.Zero) Marshal.FreeHGlobal(appInfo);
            if (ci != IntPtr.Zero) Marshal.FreeHGlobal(ci);
            if (lib != IntPtr.Zero) FreeLibrary(lib);
        }
    }

    // Checks run before the install starts, so it can't fail half way. Returns false after telling the user what is wrong.
    bool InstallPreflight(string target)
    {
        int vk = HighestVulkanVersion();
        Log("Install preflight: Vulkan " + (vk < 0 ? "unknown" : vk == 0 ? "none" : (vk >> 22) + "." + ((vk >> 12) & 0x3ff) + "." + (vk & 0xfff)));
        if (vk == 0)
        {
            MessageBox.Show(this, "Your PC doesn't seem to have a Vulkan graphics driver, which the game needs.\n\nInstall the latest driver for your graphics card from NVIDIA, AMD or Intel, restart your PC, then try again.", "Install game", MessageBoxButtons.OK, MessageBoxIcon.Warning);
            return false;
        }
        if (vk > 0 && vk < 0x00403000)
        {
            MessageBox.Show(this, "Your graphics card or driver is too old for this game. It needs Vulkan 1.3, and yours only supports " + (vk >> 22) + "." + ((vk >> 12) & 0x3ff) + ".\n\nUpdate your graphics driver from NVIDIA, AMD or Intel and try again. If it still says this, your graphics card can't run the game.", "Install game", MessageBoxButtons.OK, MessageBoxIcon.Warning);
            return false;
        }
        try
        {
            var drive = new DriveInfo(Path.GetPathRoot(Path.GetFullPath(target)));
            if (drive.AvailableFreeSpace < NeededBytes)
            {
                MessageBox.Show(this, "There isn't enough free disk space to install the game.\n\nIt needs about 40 GB free on drive " + drive.Name + ", and there is " + Math.Round(drive.AvailableFreeSpace / (1024.0 * 1024 * 1024), 1) + " GB.\n\nFree up some space, or move this launcher folder to a drive with more room, then try again.", "Install game", MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return false;
            }
        }
        catch { }
        return true;
    }

    void InstallGame()
    {
        if (!Ready()) return;
        if (!InstallPreflight(GameFilesDir())) return;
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
        string target = GameFilesDir();
        string msg = "Install the game from:\n" + baseFile + "\n\nInto: " + target;
        if (MessageBox.Show(msg, "Install game", MessageBoxButtons.OKCancel) != DialogResult.OK) return;
        install.Enabled = false;
        browse.Enabled = false;
        play.Enabled = false;
        var worker = new Thread(() =>
        {
            bool ok = RunExtract(baseFile, target, "Installing base game");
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
        if (r != null) return Path.Combine(Path.GetDirectoryName(r), "Profile0");
        string home = Path.Combine(gameDir, "user", "home");
        if (!Directory.Exists(home)) return null;
        foreach (var u in Directory.GetDirectories(home))
        {
            string sd = Path.Combine(u, "savedata");
            if (!Directory.Exists(sd)) continue;
            foreach (var t in Directory.GetDirectories(sd, "CUSA*"))
            {
                string pd = Path.Combine(t, "Profile0");
                if (Directory.Exists(pd)) return pd;
            }
        }
        return null;
    }

    bool HasProfile()
    {
        string pd = ProfileDir();
        return pd != null && File.Exists(Path.Combine(pd, "DATA")) && File.Exists(Path.Combine(pd, "INDEX"));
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

    // Game ID (CUSA37933 or CUSA37934) from param.sfo; falls back to CUSA37933 if unreadable.
    string TitleId()
    {
        try
        {
            string eboot = File.Exists(GamePathFile()) ? File.ReadAllText(GamePathFile()).Trim() : "";
            if (eboot.Length > 0)
            {
                string id = SfoString(Path.Combine(Path.GetDirectoryName(eboot), "sce_sys", "param.sfo"), "TITLE_ID");
                if (id != null && System.Text.RegularExpressions.Regex.IsMatch(id, @"^CUSA\d{5}$")) return id;
            }
        }
        catch { }
        return "CUSA37933";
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
        string title = TitleId();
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
        string msg = "Install the new roster and salary cap rules?\n\nYour Franchise saves will be removed. A backup is kept.";
        if (MessageBox.Show(msg, "Install roster", MessageBoxButtons.YesNo) != DialogResult.Yes) return;
        string backup = NewBackup();
        // 2026-12-18: Franchise saves (BeAGM*) are backed up and removed; the profile is kept and switched to the roster below.
        string titleDir = Path.GetDirectoryName(dest);
        string sb = Path.Combine(backup, "savedata");
        foreach (var d in Directory.Exists(titleDir) ? Directory.GetDirectories(titleDir) : new string[0])
        {
            string n = Path.GetFileName(d);
            if (!n.StartsWith("BeAGM")) continue;
            CopyDir(d, Path.Combine(sb, n), null);
            Directory.Delete(d, true);
        }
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
        string note;
        if (status == "active")
        {
            if (File.Exists(PendingFile())) File.Delete(PendingFile());
            note = "Done! Press Play.";
        }
        else if (status == "nodata") // no profile yet: switched on when the game closes after its first run
        {
            File.WriteAllText(PendingFile(), "1");
            note = "Done! Start the game once and close it. The new roster turns on after that.";
        }
        else note = "Done! In the game's Rosters menu, pick the custom roster.";
        Log("Roster installed, status=" + status + ", Franchise saves removed, backup=" + backup);
        MessageBox.Show(note, "Install roster");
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
        string titleDir = RosterDir() != null ? Path.GetDirectoryName(RosterDir()) : (File.Exists(createdMarker) ? Path.GetDirectoryName(File.ReadAllText(createdMarker).Trim()) : null);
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
        string sb = Path.Combine(b, "savedata"); // Franchise saves removed by Install roster (2026-12-18)
        if (Directory.Exists(sb) && titleDir != null)
        {
            foreach (var d in Directory.Exists(titleDir) ? Directory.GetDirectories(titleDir) : new string[0])
            {
                string n = Path.GetFileName(d);
                if (n.StartsWith("BeAGM") || Directory.Exists(Path.Combine(sb, n))) Directory.Delete(d, true);
            }
            foreach (var d in Directory.GetDirectories(sb)) CopyDir(d, Path.Combine(titleDir, Path.GetFileName(d)), null);
        }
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
        SetCfg("GPU", "full_screen_mode", displayMode);
        SetCfg("GPU", "full_screen", displayMode != "Windowed");
        // Removed options: fixed values so an old config can't keep them on.
        SetCfg("GPU", "window_width", 1280);
        SetCfg("GPU", "window_height", 720);
        SetCfg("Input", "motion_controls_enabled", false);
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
        return DefaultUserName;
    }

    const string DefaultUserName = "NHL24Plus";

    // Our default user name instead of the emulator's "shadPS4" (2026-12-18). A name the player picked is kept.
    void EnsureUserName()
    {
        try
        {
            string cur = File.Exists(UsersPath()) ? ReadProfileName() : null;
            if (cur == null || cur == "shadPS4") { WriteProfileName(DefaultUserName); Log("User name set to " + DefaultUserName); }
        }
        catch (Exception ex) { Log("Could not set user name: " + ex.Message); }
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
                    { "user_id", 1000 + k }, { "user_name", k == 0 ? DefaultUserName : DefaultUserName + "-" + (k + 1) }, { "user_color", k + 1 },
                    { "player_index", k + 1 }, { "shadnet_npid", "" }, { "shadnet_password", "" }, { "shadnet_token", "" },
                    { "shadnet_email", "" }, { "shadnet_enabled", false }, { "np_country", "us" }, { "np_language", "en" },
                    { "np_age", 30 }, { "np_date_of_birth", "1994-01-01" } });
            root = new Dictionary<string, object> { { "Users", new Dictionary<string, object> { { "user", list } } } };
        }
        foreach (var o in list)
        {
            var d = o as Dictionary<string, object>;
            if (d != null && d.ContainsKey("user_id") && Convert.ToInt32(d["user_id"]) == 1000) d["user_name"] = name;
            else if (d != null && d.ContainsKey("user_name") && Convert.ToString(d["user_name"]).StartsWith("shadPS4-"))
                d["user_name"] = DefaultUserName + Convert.ToString(d["user_name"]).Substring(7);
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
        string note, mode;
        if (!ReportDialog(out note, out mode)) return;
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
        try
        {
            BuildReport(dest, note, mode);
            Log("Diagnostics saved: " + dest);
            MessageBox.Show(this, "Diagnostics saved:\n" + dest + "\n\nYour users.json (which can hold account details) is not included.");
            Process.Start("explorer.exe", "/select,\"" + dest + "\"");
        }
        catch (Exception ex) { MessageBox.Show("Could not save diagnostics: " + ex.Message); }
    }

    // Replaces the Windows user name and user-profile folder name with <user> in text that goes into the diagnostics zip.
    class Redactor
    {
        readonly List<string[]> paths = new List<string[]>(); // {full profile path variant, replacement}
        readonly System.Text.RegularExpressions.Regex names;
        readonly string[] probes;
        public Redactor()
        {
            var probe = new List<string>();
            string prof = "";
            try { prof = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile); } catch { }
            var nameSet = new List<string>();
            string un = ""; try { un = Environment.UserName; } catch { }
            if (!string.IsNullOrEmpty(prof))
            {
                string leaf = Path.GetFileName(prof.TrimEnd('\\', '/'));
                string parent = prof.Substring(0, prof.TrimEnd('\\', '/').Length - leaf.Length);
                foreach (var v in new[] { prof, prof.Replace('\\', '/'), prof.Replace("\\", "\\\\") })
                {
                    string vp = v.TrimEnd('\\', '/');
                    string vparent = vp.Substring(0, vp.Length - (vp.Length - Math.Max(vp.LastIndexOf('\\'), vp.LastIndexOf('/')) - 1));
                    paths.Add(new[] { vp, vparent + "<user>" });
                    probe.Add(vp);
                }
                if (leaf.Length > 0) nameSet.Add(leaf);
            }
            if (un.Length > 0) nameSet.Add(un);
            var good = new List<string>();
            foreach (var n in nameSet)
                if (n.Length >= 3 && !good.Exists(x => string.Equals(x, n, StringComparison.OrdinalIgnoreCase))) good.Add(n);
            if (good.Count > 0)
            {
                names = new System.Text.RegularExpressions.Regex("(?<![A-Za-z0-9<])(" + string.Join("|", good.Select(System.Text.RegularExpressions.Regex.Escape).ToArray()) + ")(?![A-Za-z0-9>])",
                    System.Text.RegularExpressions.RegexOptions.IgnoreCase | System.Text.RegularExpressions.RegexOptions.Compiled);
                probe.AddRange(good);
            }
            probes = probe.ToArray();
        }
        public string Apply(string line)
        {
            if (string.IsNullOrEmpty(line)) return line;
            bool hit = false;
            foreach (var pr in probes) if (line.IndexOf(pr, StringComparison.OrdinalIgnoreCase) >= 0) { hit = true; break; }
            if (!hit) return line;
            foreach (var pp in paths)
            {
                int at;
                while ((at = line.IndexOf(pp[0], StringComparison.OrdinalIgnoreCase)) >= 0)
                    line = line.Substring(0, at) + pp[1] + line.Substring(at + pp[0].Length);
            }
            return names == null ? line : names.Replace(line, "<user>");
        }
    }

    static readonly string[] RedactExt = { ".txt", ".log", ".json", ".xml", ".ini", ".csv", ".old", ".cfg" };

    static void CopyRedacted(string src, string dst, Redactor red)
    {
        using (var i = new FileStream(src, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
        using (var r = new StreamReader(i))
        using (var w = new StreamWriter(dst))
        {
            string line;
            while ((line = r.ReadLine()) != null) w.WriteLine(red.Apply(line));
        }
    }

    // Counts the distinct "_hang.st.dat" files the game created (EA error-report hang files) across the game logs.
    int CountHangReports()
    {
        var seen = new HashSet<string>();
        try
        {
            string logDir = Path.Combine(UserDir(), "log");
            if (!Directory.Exists(logDir)) return 0;
            var rx = new System.Text.RegularExpressions.Regex(@"open: path = (.*_hang\.st\.dat) flags = 0x([0-9a-fA-F]+)");
            foreach (var file in Directory.GetFiles(logDir, "shad_log*.txt"))
            {
                try
                {
                    using (var fs = new FileStream(file, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
                    using (var r = new StreamReader(fs))
                    {
                        string line;
                        while ((line = r.ReadLine()) != null)
                        {
                            if (line.IndexOf("_hang.st.dat", StringComparison.Ordinal) < 0) continue;
                            var m = rx.Match(line);
                            if (!m.Success) continue;
                            int flags; if (!int.TryParse(m.Groups[2].Value, System.Globalization.NumberStyles.HexNumber, null, out flags)) continue;
                            if ((flags & 0x200) != 0) seen.Add(m.Groups[1].Value); // O_CREAT
                        }
                    }
                }
                catch { }
            }
        }
        catch { }
        return seen.Count;
    }

    void BuildReport(string dest, string note, string mode)
    {
        var red = new Redactor();
        string tmp = Path.Combine(Path.GetTempPath(), "nhl24plus_diag_" + Guid.NewGuid().ToString("N"));
        try
        {
            Directory.CreateDirectory(tmp);
            var missing = new List<string>();
            Action<string, string> grab = (src, name) =>
            {
                try
                {
                    if (!File.Exists(src)) missing.Add(name);
                    else if (Array.IndexOf(RedactExt, Path.GetExtension(src).ToLowerInvariant()) >= 0) CopyRedacted(src, Path.Combine(tmp, name), red);
                    else CopyShared(src, Path.Combine(tmp, name));
                }
                catch (Exception ex) { missing.Add(name + " (" + ex.Message + ")"); }
            };
            string logDir = Path.Combine(UserDir(), "log");
            if (Directory.Exists(logDir))
                foreach (var file in Directory.GetFiles(logDir))
                {
                    string ext = Path.GetExtension(file).ToLowerInvariant();
                    if (ext == ".txt" || ext == ".log")
                    {
                        try { HeadTail(file, Path.Combine(tmp, "log_" + Path.GetFileName(file)), 200, 3000, red); }
                        catch (Exception ex) { missing.Add("log_" + Path.GetFileName(file) + " (" + ex.Message + ")"); }
                    }
                    else if (new FileInfo(file).Length < 200L * 1024 * 1024) grab(file, "log_" + Path.GetFileName(file));
                }
            grab(Path.Combine(UserDir(), "config.json"), "config.json");
            grab(Path.Combine(UserDir(), "game_path.txt"), "game_path.txt");
            grab(Path.Combine(UserDir(), "patches", "nhl24.xml"), "nhl24.xml");
            grab(SettingsPath(), SettingsFile);
            grab(LogPath(), "launcher.log");
            grab(LogPath() + ".old", "launcher.log.old");

            var info = ReportHeader();
            info.Insert(info.Count - 1, "hang reports: " + CountHangReports());
            info.Add("");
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
            info.Add("");
            info.Add("--- " + SettingsFile + " ---");
            try
            {
                string sp = SettingsPath();
                if (sp != null && File.Exists(sp)) info.AddRange(File.ReadAllLines(sp)); else info.Add("(none saved yet: defaults in use)");
            }
            catch (Exception ex) { info.Add("(could not read: " + ex.Message + ")"); }
            File.WriteAllLines(Path.Combine(tmp, "info.txt"), info.Select(l => red.Apply(l)).ToArray());
            File.WriteAllLines(Path.Combine(tmp, "user-note.txt"), new[] { "Game mode: " + mode, "What happened:", note.Length > 0 ? red.Apply(note) : "(left empty)" });

            if (File.Exists(dest)) File.Delete(dest);
            System.IO.Compression.ZipFile.CreateFromDirectory(tmp, dest);
        }
        finally { try { Directory.Delete(tmp, true); } catch { } }
    }

    bool ReportDialog(out string note, out string mode)
    {
        var f = new Form
        {
            Text = "Save diagnostics zip", FormBorderStyle = FormBorderStyle.FixedDialog, MaximizeBox = false, MinimizeBox = false,
            StartPosition = FormStartPosition.CenterParent, Font = new System.Drawing.Font("Segoe UI", 9.5f), ClientSize = new System.Drawing.Size(440, 318)
        };
        f.Controls.Add(new Label
        {
            Text = "The zip holds logs and crash files. Your Windows user name and profile folder name are replaced with <user> in the text files, but crash dump files (.dmp) can't be cleaned, and PC details are included, so only send it to someone you trust.",
            Left = 12, Top = 10, Width = 416, Height = 54
        });
        f.Controls.Add(new Label { Text = "Game mode:", Left = 12, Top = 72, Width = 90 });
        var modeBox = new ComboBox { Left = 104, Top = 68, Width = 160, DropDownStyle = ComboBoxStyle.DropDownList };
        modeBox.Items.AddRange(new object[] { "Play Now", "Franchise", "Other" });
        modeBox.SelectedIndex = 0;
        f.Controls.Add(modeBox);
        f.Controls.Add(new Label { Text = "What happened? (optional)", Left = 12, Top = 104, Width = 416 });
        var text = new TextBox { Left = 12, Top = 126, Width = 416, Height = 140, Multiline = true, ScrollBars = ScrollBars.Vertical, AcceptsReturn = true };
        f.Controls.Add(text);
        var ok = new Button { Text = "Save...", Left = 252, Top = 280, Width = 84, DialogResult = DialogResult.OK };
        var cancel = new Button { Text = "Cancel", Left = 344, Top = 280, Width = 84, DialogResult = DialogResult.Cancel };
        f.Controls.Add(ok);
        f.Controls.Add(cancel);
        f.AcceptButton = ok;
        f.CancelButton = cancel;
        bool go = f.ShowDialog(this) == DialogResult.OK;
        note = text.Text.Trim();
        mode = (string)modeBox.SelectedItem;
        return go;
    }

    static void HeadTail(string src, string dst, int head, int tail, Redactor red)
    {
        var first = new List<string>();
        var last = new Queue<string>();
        long total = 0;
        using (var fs = new FileStream(src, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
        using (var r = new StreamReader(fs))
        {
            string line;
            while ((line = r.ReadLine()) != null)
            {
                total++;
                line = red.Apply(line);
                if (first.Count < head) { first.Add(line); continue; }
                last.Enqueue(line);
                if (last.Count > tail) last.Dequeue();
            }
        }
        using (var w = new StreamWriter(dst))
        {
            foreach (var l in first) w.WriteLine(l);
            long skipped = total - first.Count - last.Count;
            if (skipped > 0) w.WriteLine("[... omitted " + skipped + " lines ...]");
            foreach (var l in last) w.WriteLine(l);
        }
    }

    static List<Dictionary<string, string>> WmiRows(string query)
    {
        var rows = new List<Dictionary<string, string>>();
        using (var s = new System.Management.ManagementObjectSearcher(query))
            foreach (System.Management.ManagementObject o in s.Get())
            {
                var row = new Dictionary<string, string>();
                foreach (var p in o.Properties) row[p.Name] = p.Value == null ? "" : p.Value.ToString().Trim();
                rows.Add(row);
            }
        return rows;
    }

    static string WmiDate(string v)
    {
        return v.Length >= 8 ? v.Substring(0, 4) + "-" + v.Substring(4, 2) + "-" + v.Substring(6, 2) : v;
    }

    [DllImport("xinput1_4.dll")] static extern int XInputGetState(int index, byte[] state);

    static string Controllers()
    {
        int xinput = 0;
        try { for (int i = 0; i < 4; i++) if (XInputGetState(i, new byte[16]) == 0) xinput++; } catch { }
        var names = new List<string>();
        try
        {
            foreach (var r in WmiRows("SELECT Name, PNPClass FROM Win32_PnPEntity WHERE Status='OK'"))
            {
                string n = r["Name"], low = n.ToLowerInvariant(), cls = r["PNPClass"];
                if (cls == "XnaComposite" || cls == "XboxComposite" || low.Contains("game controller") || low.Contains("gamepad") ||
                    low.Contains("joystick") || low.Contains("wireless controller") || low.Contains("dualsense") || low.Contains("xbox"))
                    if (!names.Contains(n)) names.Add(n);
            }
        }
        catch (Exception ex) { names.Add("(device list failed: " + ex.Message + ")"); }
        return "XInput slots connected " + xinput + "; devices " + names.Count + (names.Count > 0 ? " (" + string.Join(", ", names.ToArray()) + ")" : "");
    }

    string LaunchOptions()
    {
        var o = "display=" + displayMode + " unlocked=" + unlocked + " diag=" + diag + " reduce_stutter=" + skipFill + " lockres=" + lockRes;
        try
        {
            string ts = Path.Combine(Root(), "test_settings.txt");
            if (File.Exists(ts))
                foreach (var line in File.ReadAllLines(ts))
                {
                    var t = line.Trim();
                    if (t.Length > 0 && t[0] != '#' && t.Contains("=")) o += " override:" + t;
                }
        }
        catch { }
        return o;
    }

    static string FileHash(string path)
    {
        using (var sha = System.Security.Cryptography.SHA256.Create())
        using (var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
            return BitConverter.ToString(sha.ComputeHash(fs)).Replace("-", "").Substring(0, 12);
    }

    string EmulatorBuild()
    {
        var parts = new List<string>();
        string log = Path.Combine(UserDir(), "log", "shad_log.txt");
        try
        {
            if (File.Exists(log))
                using (var fs = new FileStream(log, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
                using (var r = new StreamReader(fs))
                {
                    string line;
                    for (int i = 0; i < 400 && (line = r.ReadLine()) != null; i++)
                        foreach (var key in new[] { "Starting shadps4 emulator", "Revision ", "Branch ", "Description " })
                        {
                            int at = line.IndexOf(key);
                            if (at >= 0) parts.Add(line.Substring(at).Trim());
                        }
                }
        }
        catch { }
        string exe = Path.Combine(gameDir, "nhl24.exe");
        try { if (File.Exists(exe)) parts.Add("nhl24.exe sha256 " + FileHash(exe) + ", " + File.GetLastWriteTime(exe).ToString("yyyy-MM-dd HH:mm")); } catch { }
        return parts.Count == 0 ? "unknown (no game log yet)" : string.Join("; ", parts.ToArray());
    }

    string RosterVersion()
    {
        try
        {
            string r = RosterDir();
            if (r == null || !File.Exists(Path.Combine(r, "DATA"))) return "no custom roster installed";
            string data = Path.Combine(r, "DATA");
            string h = FileHash(data);
            string pkg = Path.Combine(PayloadDir(), "roster", "DATA");
            string match = File.Exists(pkg) ? (FileHash(pkg) == h ? " (matches the packaged roster)" : " (differs from the packaged roster)") : "";
            return "DATA sha256 " + h + ", " + File.GetLastWriteTime(data).ToString("yyyy-MM-dd HH:mm") + match + ", active=" + !File.Exists(PendingFile());
        }
        catch (Exception ex) { return "unknown (" + ex.Message + ")"; }
    }

    List<string> ReportHeader()
    {
        var h = new List<string>();
        h.Add("===== NHL 24+ report =====");
        h.Add("Launcher: " + AppTitle + " (build " + BuildId() + ")");
        h.Add("Emulator: " + EmulatorBuild());
        h.Add("Roster: " + RosterVersion());
        try
        {
            foreach (var r in WmiRows("SELECT Caption, Version, BuildNumber, OSArchitecture FROM Win32_OperatingSystem"))
            {
                string dv = "";
                try { dv = Convert.ToString(Microsoft.Win32.Registry.GetValue(@"HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows NT\CurrentVersion", "DisplayVersion", "")); } catch { }
                h.Add("Windows: " + r["Caption"] + " " + dv + " (" + r["Version"] + ", " + r["OSArchitecture"] + ")");
            }
        }
        catch (Exception ex) { h.Add("Windows: " + Environment.OSVersion + " (WMI failed: " + ex.Message + ")"); }
        try { foreach (var r in WmiRows("SELECT Name, NumberOfCores, NumberOfLogicalProcessors FROM Win32_Processor")) h.Add("CPU: " + r["Name"] + " (" + r["NumberOfCores"] + " cores, " + r["NumberOfLogicalProcessors"] + " threads)"); }
        catch (Exception ex) { h.Add("CPU: " + Environment.ProcessorCount + " threads (WMI failed: " + ex.Message + ")"); }
        try { foreach (var r in WmiRows("SELECT TotalPhysicalMemory FROM Win32_ComputerSystem")) h.Add("RAM: " + Math.Round(double.Parse(r["TotalPhysicalMemory"]) / (1024.0 * 1024 * 1024), 1) + " GB"); }
        catch (Exception ex) { h.Add("RAM: unknown (" + ex.Message + ")"); }
        try { foreach (var r in WmiRows("SELECT Name, DriverVersion, DriverDate FROM Win32_VideoController")) h.Add("GPU: " + r["Name"] + ", driver " + r["DriverVersion"] + " (" + WmiDate(r["DriverDate"]) + ")"); }
        catch (Exception ex) { h.Add("GPU: unknown (" + ex.Message + ")"); }
        h.Add("Controllers now: " + Controllers());
        h.Add("Launch options: " + LaunchOptions());
        h.Add("==========================");
        return h;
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

    void ShowOptions()
    {
        if (!Ready()) return;
        ReadConfig();
        var white = System.Drawing.Color.White;
        var f = new Form
        {
            Text = "Options",
            FormBorderStyle = FormBorderStyle.FixedDialog,
            MaximizeBox = false,
            MinimizeBox = false,
            StartPosition = FormStartPosition.CenterParent,
            BackColor = System.Drawing.Color.FromArgb(14, 24, 44),
            ForeColor = white,
            Font = new System.Drawing.Font("Segoe UI", 10f)
        };
        bool loading = true;
        Action commit = null;
        int y = 12;
        Action<string> head = t =>
        {
            if (y > 12) y += 6;
            f.Controls.Add(new Label { Text = t, Left = 12, Top = y, Width = 416, Height = 22, ForeColor = System.Drawing.Color.FromArgb(150, 205, 255), Font = new System.Drawing.Font("Segoe UI Semibold", 10f) });
            y += 26;
        };
        Func<string, bool, CheckBox> chk = (t, v) =>
        {
            var c = new CheckBox { Text = t, Left = 24, Top = y, Width = 404, Height = 24, Checked = v };
            c.CheckedChanged += (o, e) => { if (!loading) commit(); };
            f.Controls.Add(c);
            y += 26;
            return c;
        };

        head("Display");
        var mode = new ComboBox { Left = 24, Top = y, Width = 220, DropDownStyle = ComboBoxStyle.DropDownList };
        mode.Items.AddRange(DisplayModes);
        mode.SelectedIndex = Math.Max(0, Array.IndexOf(DisplayModes, displayMode));
        mode.SelectedIndexChanged += (o, e) => { if (!loading) commit(); };
        f.Controls.Add(mode);
        y += 32;
        var vsync = chk("V-Sync", Cfg("GPU", "present_mode", "Mailbox") == "Fifo");
        var unl = chk("Unlocked frame rate", unlocked);
        var hdr = chk("HDR (if your display supports it)", Cfg("GPU", "hdr_allowed", false));
        var fps = chk("FPS counter", Cfg("General", "show_fps_counter", false));

        head("Picture");
        var fsr = chk("FSR upscaling (not for 1080p screens)", Cfg("GPU", "fsr_enabled", false));
        var rcas = chk("Sharpening (not for 1080p screens)", Cfg("GPU", "rcas_enabled", false));

        y += 8;
        f.Controls.Add(new Label { Text = "Volume", Left = 24, Top = y + 4, Width = 70, Height = 22 });
        var vol = new TrackBar { Left = 96, Top = y, Width = 280, Minimum = 0, Maximum = 100, TickFrequency = 10, Value = Math.Max(0, Math.Min(100, Cfg("General", "volume_slider", 100))) };
        var volText = new Label { Left = 380, Top = y + 4, Width = 48, Height = 22, Text = vol.Value.ToString() };
        vol.ValueChanged += (o, e) => { volText.Text = vol.Value.ToString(); if (!loading) commit(); };
        f.Controls.Add(vol);
        f.Controls.Add(volText);
        y += 40;

        head("Game");
        f.Controls.Add(new Label { Text = "PS4 profile name", Left = 24, Top = y + 2, Width = 150, Height = 22 });
        string oldName = ReadProfileName();
        var nameBox = new TextBox { Left = 180, Top = y, Width = 200, MaxLength = 16, Text = oldName };
        f.Controls.Add(nameBox);
        y += 32;
        var trophy = chk("Hide trophy popups", Cfg("General", "trophy_popup_disabled", false));
        var bgInput = chk("Background controller input", Cfg("Input", "background_controller_input", true));

        head("Performance and fixes");
        var lockr = chk("Lock resolution in replays and intros", lockRes);
        var skip = chk("Reduce stutter", skipFill);
        var cache = chk("Shader cache", Cfg("Vulkan", "pipeline_cache_enabled", true));
        var redzone = chk("Crash fix for loading matches", Cfg("General", "redzone_patches", true));

        y += 12;
        var dg = chk("Diagnostic logging", diag);

        commit = () =>
        {
            ReadConfig();
            SetCfg("GPU", "present_mode", vsync.Checked ? "Fifo" : "Mailbox");
            SetCfg("GPU", "hdr_allowed", hdr.Checked);
            SetCfg("General", "show_fps_counter", fps.Checked);
            SetCfg("GPU", "fsr_enabled", fsr.Checked);
            SetCfg("GPU", "rcas_enabled", rcas.Checked);
            SetCfg("General", "volume_slider", vol.Value);
            SetCfg("General", "trophy_popup_disabled", trophy.Checked);
            SetCfg("Input", "background_controller_input", bgInput.Checked);
            SetCfg("Vulkan", "pipeline_cache_enabled", cache.Checked);
            SetCfg("General", "redzone_patches", redzone.Checked);
            WriteConfig();
            displayMode = (string)mode.SelectedItem;
            unlocked = unl.Checked;
            lockRes = lockr.Checked;
            skipFill = skip.Checked;
            diag = dg.Checked;
            Save();
        };

        y += 6;
        var close = new Button { Text = "Close", Left = 332, Top = y, Width = 96, Height = 32, DialogResult = DialogResult.OK };
        close.FlatStyle = FlatStyle.Flat;
        close.BackColor = System.Drawing.Color.FromArgb(18, 40, 80);
        close.ForeColor = white;
        close.FlatAppearance.BorderColor = System.Drawing.Color.FromArgb(90, 170, 255);
        f.Controls.Add(close);
        f.Controls.Add(new Label { Text = "Changes are saved automatically.", Left = 12, Top = y + 7, Width = 300, Height = 22, ForeColor = System.Drawing.Color.FromArgb(140, 150, 170), Font = new System.Drawing.Font("Segoe UI", 9f) });
        f.AcceptButton = close;
        f.CancelButton = close;
        f.ClientSize = new System.Drawing.Size(440, y + 48);

        f.FormClosing += (o, e) =>
        {
            string newName = nameBox.Text.Trim();
            if (newName == oldName) return;
            if (!System.Text.RegularExpressions.Regex.IsMatch(newName, "^[A-Za-z][A-Za-z0-9_-]{2,15}$"))
            {
                if (MessageBox.Show(f, "The profile name must be 3 to 16 characters: letters, numbers, - or _, starting with a letter.\n\nClose without changing the name?", "Options", MessageBoxButtons.YesNo) != DialogResult.Yes)
                    e.Cancel = true;
                return;
            }
            WriteProfileName(newName);
        };

        loading = false;
        f.ShowDialog(this);
    }

    // True when the shader/pipeline cache is on but empty or missing, so this start compiles everything from scratch.
    bool ColdShaderCache()
    {
        try
        {
            if (!Cfg("Vulkan", "pipeline_cache_enabled", true)) return false; // cache off: every start is cold, don't nag
            string cache = Path.Combine(UserDir(), "cache");
            if (!Directory.Exists(cache)) return true;
            foreach (var f in Directory.EnumerateFiles(cache, "*.spv", SearchOption.AllDirectories)) return false;
            return true;
        }
        catch { return false; }
    }

    // Small non-blocking notice (no focus steal, closes itself or on click) so it stays visible over the game window.
    void ShowColdCacheNotice()
    {
        var f = new NoActivateForm
        {
            FormBorderStyle = FormBorderStyle.None, StartPosition = FormStartPosition.Manual, TopMost = true, ShowInTaskbar = false,
            BackColor = System.Drawing.Color.FromArgb(32, 32, 32), ClientSize = new System.Drawing.Size(460, 74)
        };
        var wa = Screen.PrimaryScreen.WorkingArea;
        f.Location = new System.Drawing.Point(wa.Left + (wa.Width - f.Width) / 2, wa.Bottom - f.Height - 24);
        var lbl = new Label
        {
            Text = "First launch compiles shaders. Expect freezing for a few minutes. Don't close the game.",
            Left = 14, Top = 10, Width = 432, Height = 54, ForeColor = System.Drawing.Color.White, BackColor = System.Drawing.Color.Transparent,
            Font = new System.Drawing.Font("Segoe UI", 10.5f), TextAlign = System.Drawing.ContentAlignment.MiddleCenter
        };
        f.Controls.Add(lbl);
        f.Paint += (o, e) => { using (var pen = new System.Drawing.Pen(System.Drawing.Color.FromArgb(120, 255, 255, 255))) e.Graphics.DrawRectangle(pen, 0, 0, f.ClientSize.Width - 1, f.ClientSize.Height - 1); };
        EventHandler close = (o, e) => { try { f.Close(); } catch { } };
        f.Click += close; lbl.Click += close;
        var t = new System.Windows.Forms.Timer { Interval = 45000 };
        t.Tick += (o, e) => { t.Stop(); t.Dispose(); close(o, e); };
        f.FormClosed += (o, e) => { t.Stop(); t.Dispose(); f.Dispose(); };
        f.Show();
        t.Start();
    }

    class NoActivateForm : Form
    {
        protected override bool ShowWithoutActivation { get { return true; } }
        protected override CreateParams CreateParams
        {
            get { var cp = base.CreateParams; cp.ExStyle |= 0x08000000 | 0x80; return cp; } // WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW
        }
    }

    // Saves made on one game version crash Franchise on another (1.00 saves on 1.60: null read in the game, 2026-12-18).
    // user\saves_version.txt remembers the version the saves belong to; on a change the saves are backed up and reset.
    static string SfoString(string sfo, string key)
    {
        try
        {
            byte[] d = File.ReadAllBytes(sfo);
            if (d.Length < 0x14 || d[1] != (byte)'P' || d[2] != (byte)'S' || d[3] != (byte)'F') return null;
            int keys = BitConverter.ToInt32(d, 0x08), data = BitConverter.ToInt32(d, 0x0C), n = BitConverter.ToInt32(d, 0x10);
            for (int i = 0; i < n; i++)
            {
                int e = 0x14 + 16 * i;
                int ko = keys + BitConverter.ToUInt16(d, e);
                int ke = Array.IndexOf(d, (byte)0, ko);
                if (System.Text.Encoding.ASCII.GetString(d, ko, ke - ko) != key) continue;
                int len = BitConverter.ToInt32(d, e + 4), off = data + BitConverter.ToInt32(d, e + 12);
                return System.Text.Encoding.UTF8.GetString(d, off, len).TrimEnd('\0').Trim();
            }
        }
        catch { }
        return null;
    }

    string GameVersion()
    {
        string eboot = File.Exists(GamePathFile()) ? File.ReadAllText(GamePathFile()).Trim() : "";
        if (eboot.Length == 0) return null;
        string dir = Path.GetDirectoryName(eboot);
        string up = Path.Combine(dir + "-UPDATE", "sce_sys", "param.sfo");
        return SfoString(File.Exists(up) ? up : Path.Combine(dir, "sce_sys", "param.sfo"), "APP_VER");
    }

    List<string> GameSaveDirs()
    {
        var r = new List<string>();
        if (!Directory.Exists(HomeDir())) return r;
        foreach (var u in Directory.GetDirectories(HomeDir()))
        {
            string t = Path.Combine(u, "savedata", TitleId());
            if (Directory.Exists(t) && Directory.GetFileSystemEntries(t).Length > 0) r.Add(t);
        }
        return r;
    }

    // 1.60 is not supported yet (2026-12-18: our roster crashes Franchise on 1.60). Offer to switch the update off.
    bool UpdateCheck()
    {
        string eboot = File.Exists(GamePathFile()) ? File.ReadAllText(GamePathFile()).Trim() : "";
        if (eboot.Length == 0) return true;
        string up = Path.GetDirectoryName(eboot) + "-UPDATE";
        if (!Directory.Exists(up)) return true;
        string ver = GameVersion() ?? "?";
        var res = MessageBox.Show(this,
            "Your game has the " + ver + " update. It isn't supported yet (Franchise crashes).\n\nTurn the update off?",
            "Game update", MessageBoxButtons.YesNo, MessageBoxIcon.Warning);
        if (res != DialogResult.Yes) return true;
        try
        {
            string off = up + ".off";
            if (Directory.Exists(off)) off += "_" + DateTime.Now.ToString("yyyyMMdd_HHmmss");
            Directory.Move(up, off);
            Log("Update turned off: " + up + " -> " + off);
        }
        catch (Exception ex) { MessageBox.Show("Could not turn the update off: " + ex.Message); return false; }
        return true;
    }

    bool SavesVersionCheck()
    {
        string cur = GameVersion();
        if (cur == null) return true;
        string stampFile = Path.Combine(UserDir(), "saves_version.txt");
        string stamp = File.Exists(stampFile) ? File.ReadAllText(stampFile).Trim() : null;
        var saves = GameSaveDirs();
        if (saves.Count == 0 || stamp == cur)
        {
            if (stamp != cur) { Directory.CreateDirectory(UserDir()); File.WriteAllText(stampFile, cur); }
            return true;
        }
        string old = stamp ?? "old version";
        var res = MessageBox.Show(this,
            "The game was updated (" + old + " to " + cur + ").\n\nYour old saves don't work with it. Start fresh?\n\nA backup is kept.",
            "Game updated", MessageBoxButtons.YesNo, MessageBoxIcon.Warning);
        if (res == DialogResult.Cancel) return false;
        if (res == DialogResult.Yes)
        {
            try
            {
                string bdir = Path.Combine(gameDir, "launcher_backups");
                Directory.CreateDirectory(bdir);
                string zip = Path.Combine(bdir, "saves_v" + (stamp ?? "old").Replace('.', '_') + "_" + DateTime.Now.ToString("yyyyMMdd_HHmmss") + ".zip");
                System.IO.Compression.ZipFile.CreateFromDirectory(HomeDir(), zip, System.IO.Compression.CompressionLevel.Optimal, true);
                foreach (var t in saves) Directory.Delete(t, true);
                Log("Game version " + old + " -> " + cur + ": saves backed up to " + zip + " and reset");
                MessageBox.Show(this, "Done. If you use the custom roster, install it again after this game session.");
            }
            catch (Exception ex) { MessageBox.Show("Could not back up the saves, nothing was removed: " + ex.Message); return false; }
        }
        else Log("Game version " + old + " -> " + cur + ": user kept the old saves");
        File.WriteAllText(stampFile, cur);
        return true;
    }

    void Play()
    {
        if (!Save()) return;
        if (!UpdateCheck()) return;
        EnsureUserName();
        if (File.Exists(PendingFile()) && ActivateRoster(null) == "active") File.Delete(PendingFile());
        if (!SavesVersionCheck()) return;
        var psi = new ProcessStartInfo(Path.Combine(gameDir, "nhl24.exe"))
        {
            WorkingDirectory = gameDir,
            UseShellExecute = false
        };
        psi.EnvironmentVariables["NHLPORT_VBLANK"] = unlocked ? "240" : "60";
        psi.EnvironmentVariables["NHLPORT_DIAG"] = diag ? "1" : "0";
        psi.EnvironmentVariables["NHLPORT_SKIP_TARGET_FILL"] = skipFill ? "1" : "0";
        psi.EnvironmentVariables["NHLPORT_LOCK_RES"] = lockRes ? "1" : "0"; // the game turns it on when unset
        // Removed options: always off, whatever an old settings file or the environment says.
        psi.EnvironmentVariables["NHLPORT_UPLOAD_PROF"] = "0";
        psi.EnvironmentVariables["NHLPORT_GPU_CORE"] = "0";
        psi.EnvironmentVariables["NHLPORT_DRAW_THREAD"] = "0";
        psi.EnvironmentVariables["NHLPORT_SKIP_PASS"] = "0";
        psi.EnvironmentVariables["NHLPORT_RB_PROF"] = "0";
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
        Hide();
        ShowSplash();
        Log("Play: " + LaunchOptions());
        new Thread(() => Log("Controllers: " + Controllers())) { IsBackground = true }.Start();
        try
        {
            var game = Process.Start(psi);
            AllowSetForegroundWindow(game.Id); // lets the game bring its own window to the front
            FocusGame(game);
        }
        catch (Exception ex) { CloseSplash(); Show(); Log("Play failed: " + ex.Message); MessageBox.Show("Could not start the game: " + ex.Message); }
    }
}
