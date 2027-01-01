/*
 * Aurora360 Launcher: a window to pick your console's files and start
 * Aurora360.exe.  Built by windows\build.ps1 with the C# compiler that
 * comes with Windows (.NET Framework 4, C# 5).
 *
 * - The console writes settings to its flash, so it always runs on a copy
 *   of the NAND dump; the dump itself is only read.
 * - Settings are in %LOCALAPPDATA%\Aurora360.  Keys are stored only if
 *   "Remember" is ticked, encrypted for this Windows user (DPAPI).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Windows.Forms;

[assembly: AssemblyTitle("Aurora360 Launcher")]
[assembly: AssemblyProduct("Aurora360")]
[assembly: AssemblyCopyright("GPL-2.0-or-later")]

namespace Aurora360
{
    /* What the launcher reads from a NAND dump. */
    public class NandInfo
    {
        public string Console = "unknown console";
        public int Dashboard;               /* 0: not found */
        public string PatchName;            /* xeBuild's patch file for it */
        public string Problem;              /* not null: not usable */
        byte[] data;                        /* without the spare areas */

        static uint U32(byte[] b, long o)
        {
            return (uint)(b[o] << 24 | b[o + 1] << 16 | b[o + 2] << 8 | b[o + 3]);
        }

        static int U16(byte[] b, long o) { return b[o] << 8 | b[o + 1]; }

        static bool PowerOf2(long v) { return v > 0 && (v & (v - 1)) == 0; }

        public static NandInfo Read(string path)
        {
            NandInfo n = new NandInfo();
            byte[] raw;
            try {
                long len = new FileInfo(path).Length;
                if (len < 1 << 20 || len > 600L << 20) {
                    n.Problem = "This file is not the size of a NAND dump.";
                    return n;
                }
                raw = File.ReadAllBytes(path);
            } catch (Exception e) {
                n.Problem = e.Message;
                return n;
            }
            if (raw.Length % 0x210 == 0 && PowerOf2(raw.Length / 0x210 * 0x200L)) {
                int pages = raw.Length / 0x210;
                n.data = new byte[pages * 0x200];
                for (int p = 0; p < pages; p++) {
                    Buffer.BlockCopy(raw, p * 0x210, n.data, p * 0x200, 0x200);
                }
            } else {
                n.data = raw;
            }
            byte[] d = n.data;
            if (U16(d, 0) != 0xFF4F) {
                n.Problem = "This is not an Xbox 360 NAND dump.";
                return n;
            }
            long cb = U32(d, 8), cf = U32(d, 0xc);
            int build = cb + 0x20 < d.Length && d[cb] == 'C' && d[cb + 1] == 'B'
                ? U16(d, cb + 2) : 0;
            string board = null;
            if (d.Length > 16 << 20) {
                n.Console = "Jasper"; board = "jasper";
            } else if (build >= 13121) {
                n.Console = "Corona"; board = "corona";
            } else if (build >= 9188) {
                n.Console = "Trinity (not supported yet)";
            } else if (build != 0) {
                n.Console = "Falcon or Jasper"; board = "falcon";
            }
            if (cf + 0x20 < d.Length && d[cf] == 'C' && d[cf + 1] == 'F') {
                n.Dashboard = U16(d, cf + 0x14);    /* the update's version */
            }
            if (board != null) {
                n.PatchName = "patches_g2" + board + ".bin";
            }
            return n;
        }

        public string Describe()
        {
            return Console + (Dashboard > 0 ? ", dashboard " + Dashboard : "");
        }

        static void Rc4(byte[] key, byte[] d, int off)
        {
            byte[] s = new byte[256];
            int i, j = 0;
            byte t;
            for (i = 0; i < 256; i++) {
                s[i] = (byte)i;
            }
            for (i = 0; i < 256; i++) {
                j = (j + s[i] + key[i % key.Length]) & 255;
                t = s[i]; s[i] = s[j]; s[j] = t;
            }
            i = j = 0;
            for (int k = off; k < d.Length; k++) {
                i = (i + 1) & 255;
                j = (j + s[i]) & 255;
                t = s[i]; s[i] = s[j]; s[j] = t;
                d[k] ^= s[(s[i] + s[j]) & 255];
            }
        }

        /* decrypted code has far more zero bytes than noise (1 in 256) */
        static bool LooksLikeCode(byte[] d, int from)
        {
            int zeros = 0;
            for (int i = from; i < d.Length; i++) {
                zeros += d[i] == 0 ? 1 : 0;
            }
            return zeros * 32 > d.Length - from;
        }

        static byte[] Key(byte[] key, byte[] msg)
        {
            using (HMACSHA1 h = new HMACSHA1(key)) {
                byte[] r = new byte[16];
                Buffer.BlockCopy(h.ComputeHash(msg), 0, r, 0, 16);
                return r;
            }
        }

        /*
         * Do the keys open this dump's bootloaders?  Null: yes, or this
         * kind of dump cannot be checked here.
         */
        public string CheckKeys(byte[] onebl, byte[] cpu)
        {
            byte[] d = data;
            long a = U32(d, 8);
            if (a + 0x20 > d.Length || d[a] != 'C' || d[a + 1] != 'B') {
                return null;
            }
            uint asize = U32(d, a + 0xc);
            if (asize < 0x100 || asize > 0x10000 || a + asize > d.Length) {
                return null;
            }
            byte[] cba = new byte[asize], salt = new byte[16];
            Buffer.BlockCopy(d, (int)a, cba, 0, (int)asize);
            Buffer.BlockCopy(cba, 16, salt, 0, 16);
            byte[] akey = Key(onebl, salt);
            Rc4(akey, cba, 0x20);
            if (!LooksLikeCode(cba, 0x140)) {
                return "The 1BL key does not open this NAND dump.";
            }
            long b = a + ((asize + 15) & ~15u);
            if (b + 0x20 > d.Length || d[b] != 'C' || d[b + 1] != 'B') {
                return null;                /* a single CB: no CPU key in it */
            }
            uint bsize = (U32(d, b + 0xc) + 15) & ~15u;
            if (bsize < 0x200 || bsize > 0x20000 || b + bsize > d.Length) {
                return null;
            }
            for (int v = 0; v < 2; v++) {   /* newer, older key derivation */
                byte[] cbb = new byte[bsize], msg = new byte[v == 0 ? 32 : 48];
                Buffer.BlockCopy(d, (int)b, cbb, 0, (int)bsize);
                Buffer.BlockCopy(cbb, 16, msg, 0, 16);
                Buffer.BlockCopy(cpu, 0, msg, 16, 16);
                if (v == 1) {
                    Buffer.BlockCopy(d, (int)a, msg, 32, 16);
                    msg[38] = msg[39] = 0;
                }
                Rc4(Key(akey, msg), cbb, 0x20);
                if (LooksLikeCode(cbb, 0x140)) {
                    return null;
                }
            }
            return "The CPU key does not belong to this NAND dump.";
        }
    }

    /* Everything the window holds, and the command line made from it. */
    public class Settings
    {
        public string Nand = "", CpuKey = "", OneBl = "", Patches = "", Hdd = "";
        public bool Remember = true, Gpu = true, SkipAnim, FullScreen, Network;
        public int Scale = 1;               /* X360_D3D12_SCALE, 1 to 3 */

        public static string Home
        {
            get {
                return Path.Combine(Environment.GetFolderPath(
                    Environment.SpecialFolder.LocalApplicationData), "Aurora360");
            }
        }

        static string FilePath { get { return Path.Combine(Home, "launcher.ini"); } }

        static string Protect(string s)
        {
            return s == "" ? "" : Convert.ToBase64String(ProtectedData.Protect(
                Encoding.UTF8.GetBytes(s), null, DataProtectionScope.CurrentUser));
        }

        static string Unprotect(string s)
        {
            try {
                return s == "" ? "" : Encoding.UTF8.GetString(ProtectedData.Unprotect(
                    Convert.FromBase64String(s), null, DataProtectionScope.CurrentUser));
            } catch (Exception) {
                return "";                  /* another user's or PC's file */
            }
        }

        public void Save()
        {
            Directory.CreateDirectory(Home);
            File.WriteAllLines(FilePath, new string[] {
                "nand=" + Nand, "patches=" + Patches, "hdd=" + Hdd,
                "remember=" + Remember, "gpu=" + Gpu, "scale=" + Scale,
                "skipanim=" + SkipAnim,
                "fullscreen=" + FullScreen, "network=" + Network,
                "cpukey=" + (Remember ? Protect(CpuKey) : ""),
                "onebl=" + (Remember ? Protect(OneBl) : ""),
            });
        }

        public static Settings Load()
        {
            Settings s = new Settings();
            Dictionary<string, string> v = new Dictionary<string, string>();
            if (!File.Exists(FilePath)) {
                return s;
            }
            foreach (string l in File.ReadAllLines(FilePath)) {
                int i = l.IndexOf('=');
                if (i > 0) {
                    v[l.Substring(0, i)] = l.Substring(i + 1);
                }
            }
            Func<string, string> str = k => v.ContainsKey(k) ? v[k] : "";
            Func<string, bool, bool> flag = (k, d) => v.ContainsKey(k) ? v[k] == "True" : d;
            s.Nand = str("nand"); s.Patches = str("patches"); s.Hdd = str("hdd");
            s.Remember = flag("remember", true); s.Gpu = flag("gpu", true);
            s.Scale = str("scale") == "2" ? 2 : str("scale") == "3" ? 3 : 1;
            s.SkipAnim = flag("skipanim", false);
            s.FullScreen = flag("fullscreen", false);
            s.Network = flag("network", false);
            s.CpuKey = Unprotect(str("cpukey")); s.OneBl = Unprotect(str("onebl"));
            return s;
        }

        public static string CleanKey(string s)
        {
            return Regex.Replace(s ?? "", @"[\s-]", "").ToUpperInvariant();
        }

        public static bool IsKey(string s)
        {
            return Regex.IsMatch(s, "^[0-9A-F]{32}$");
        }

        public static byte[] KeyBytes(string s)
        {
            byte[] b = new byte[16];
            for (int i = 0; i < 16; i++) {
                b[i] = Convert.ToByte(s.Substring(i * 2, 2), 16);
            }
            return b;
        }

        /* The console's own copy of a dump, named after its contents. */
        public static string WorkingCopy(string nand)
        {
            string id;
            using (SHA256 h = SHA256.Create())
            using (FileStream f = File.OpenRead(nand)) {
                id = BitConverter.ToString(h.ComputeHash(f), 0, 6).Replace("-", "").ToLowerInvariant();
            }
            return Path.Combine(Home, "nand", id + ".bin");
        }

        /* a value inside a QEMU option list: commas are doubled */
        static string Opt(string s) { return s.Replace(",", ",,"); }

        /* quote one argument for CommandLineToArgvW */
        static string Quote(string s)
        {
            return "\"" + Regex.Replace(Regex.Replace(s, @"(\\*)" + "\"", "$1$1\\\""),
                                        @"(\\+)$", "$1$1") + "\"";
        }

        public string Arguments(string nandCopy, string serialLog)
        {
            List<string> a = new List<string>();
            string m = "xbox360,nand=" + Opt(nandCopy) + ",onebl-key=" + OneBl +
                       ",cpu-key=" + CpuKey + ",rsa-bypass=on";
            if (Patches != "") {
                m += ",glitch=on,rgh-patches=" + Opt(Patches);
            }
            if (SkipAnim) {
                m += ",skip-bootanim=on";
            }
            a.Add("-M"); a.Add(m);
            a.Add("-display"); a.Add("sdl");
            a.Add("-monitor"); a.Add("none");
            a.Add("-serial"); a.Add("file:" + Opt(serialLog));
            if (FullScreen) {
                a.Add("-full-screen");
            }
            if (Hdd != "") {
                a.Add("-drive");
                a.Add("if=none,id=x360hdd,format=raw,file=" + Opt(Hdd));
            }
            if (Network) {
                a.Add("-netdev"); a.Add("user,id=n0");
                a.Add("-net"); a.Add("nic,netdev=n0,model=xbox360-enet");
            } else {
                a.Add("-net"); a.Add("none");
            }
            StringBuilder b = new StringBuilder();
            foreach (string s in a) {
                b.Append(b.Length > 0 ? " " : "").Append(Quote(s));
            }
            return b.ToString();
        }
    }

    public class MainForm : Form
    {
        readonly TextBox nand, cpu, onebl, patches, hdd;
        readonly Label nandInfo, status;
        readonly ComboBox gpu, scale;
        readonly CheckBox remember, showKeys, skipAnim, fullScreen, network;
        readonly Button play;
        readonly TableLayoutPanel grid;
        readonly ToolTip tip = new ToolTip();
        NandInfo info;
        Process running;
        int row;

        public MainForm(Settings s)
        {
            Text = "Aurora360";
            Font = new Font("Segoe UI", 9f);
            AutoScaleDimensions = new SizeF(96f, 96f);
            AutoScaleMode = AutoScaleMode.Dpi;
            FormBorderStyle = FormBorderStyle.FixedSingle;
            MaximizeBox = false;
            StartPosition = FormStartPosition.CenterScreen;
            BackColor = SystemColors.Window;
            AutoSize = true;
            AutoSizeMode = AutoSizeMode.GrowAndShrink;
            Padding = new Padding(16);

            grid = new TableLayoutPanel();
            grid.ColumnCount = 3;
            grid.AutoSize = true;
            grid.AutoSizeMode = AutoSizeMode.GrowAndShrink;
            grid.Dock = DockStyle.Fill;
            grid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            grid.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, 400f));
            grid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            Controls.Add(grid);

            nand = PathRow("&NAND dump", s.Nand, "NAND dumps (*.bin)|*.bin|All files|*.*");
            nandInfo = Note("");
            cpu = TextRow("&CPU key", s.CpuKey);
            onebl = TextRow("&1BL key", s.OneBl);
            remember = Check("&Remember the keys on this PC (encrypted)", s.Remember);
            showKeys = Check("S&how keys", false);
            FlowRow(remember, showKeys);
            patches = PathRow("RGH &patches", s.Patches,
                              "xeBuild patches (patches_*.bin)|patches_*.bin|All files|*.*");
            Note("For RGH consoles. Leave it empty for an unmodified NAND.");
            hdd = PathRow("Hard &disk", s.Hdd, "Disk images (*.img)|*.img|All files|*.*");
            LinkLabel make = Link("Create a hard disk..."), add = Link("Add XeXMenu or another app...");
            make.LinkClicked += delegate { CreateDisk(); };
            add.LinkClicked += delegate { AddApp(); };
            FlowRow(make, add);

            gpu = new ComboBox();
            gpu.DropDownStyle = ComboBoxStyle.DropDownList;
            gpu.Items.Add("Graphics card (Direct3D 12)");
            gpu.Items.Add("Software (very slow)");
            gpu.SelectedIndex = s.Gpu ? 0 : 1;
            gpu.Dock = DockStyle.Fill;
            AddRow("&Graphics", gpu, null);
            scale = new ComboBox();
            scale.DropDownStyle = ComboBoxStyle.DropDownList;
            scale.Items.Add("As on the console");
            scale.Items.Add("2x: sharper (720p becomes 1440p)");
            scale.Items.Add("3x: sharpest (720p becomes 4K, needs a fast card)");
            scale.SelectedIndex = s.Scale - 1;
            scale.Dock = DockStyle.Fill;
            scale.Enabled = s.Gpu;
            gpu.SelectedIndexChanged += delegate { scale.Enabled = gpu.SelectedIndex == 0; };
            tip.SetToolTip(scale, "Draws more pixels than the console does. Shapes and their " +
                           "edges get sharper; text and pictures keep the detail they have.");
            AddRow("&Resolution", scale, null);

            skipAnim = Check("S&kip the boot animation", s.SkipAnim);
            fullScreen = Check("&Full screen", s.FullScreen);
            tip.SetToolTip(fullScreen, "The picture fills the screen. Ctrl+Alt+F " +
                           "switches between full screen and a window.");
            network = Check("Connect to the &internet", s.Network);
            tip.SetToolTip(network, "Off: the console cannot reach Xbox Live with your " +
                           "console's identity.");
            FlowRow(skipAnim, fullScreen, network);

            status = new Label();
            status.AutoSize = true;
            status.MaximumSize = new Size(400, 0);
            status.Margin = new Padding(3, 12, 3, 3);
            grid.Controls.Add(status, 1, row);
            play = new Button();
            play.Text = "Pla&y";
            play.Size = new Size(96, 32);
            play.Margin = new Padding(3, 10, 3, 3);
            play.Click += delegate { Play(); };
            grid.Controls.Add(play, 2, row++);
            AcceptButton = play;
            LinkLabel resetLink = new LinkLabel();
            resetLink.Text = "Undo everything the console saved...";
            resetLink.AutoSize = true;
            resetLink.LinkClicked += delegate { ResetCopy(); };
            grid.Controls.Add(resetLink, 1, row++);

            showKeys.CheckedChanged += delegate {
                cpu.UseSystemPasswordChar = onebl.UseSystemPasswordChar = !showKeys.Checked;
            };
            cpu.UseSystemPasswordChar = onebl.UseSystemPasswordChar = true;
            nand.TextChanged += delegate { NandChanged(true); };
            NandChanged(false);
        }

        void AddRow(string label, Control c, Control extra)
        {
            Label l = new Label();
            l.Text = label;
            l.AutoSize = true;
            l.Margin = new Padding(0, 7, 12, 3);
            grid.Controls.Add(l, 0, row);
            grid.Controls.Add(c, 1, row);
            if (extra != null) {
                grid.Controls.Add(extra, 2, row);
            }
            row++;
        }

        TextBox TextRow(string label, string value)
        {
            TextBox t = new TextBox();
            t.Text = value;
            t.Dock = DockStyle.Fill;
            AddRow(label, t, null);
            return t;
        }

        TextBox PathRow(string label, string value, string filter)
        {
            TextBox t = new TextBox();
            Button b = new Button();
            t.Text = value;
            t.Dock = DockStyle.Fill;
            b.Text = "Browse...";
            b.AccessibleName = "Browse for " + label.Replace("&", "");
            b.AutoSize = true;
            b.Click += delegate {
                using (OpenFileDialog d = new OpenFileDialog()) {
                    d.Filter = filter;
                    try {
                        d.InitialDirectory = Path.GetDirectoryName(t.Text);
                    } catch (Exception) { }
                    if (d.ShowDialog(this) == DialogResult.OK) {
                        t.Text = d.FileName;
                    }
                }
            };
            AddRow(label, t, b);
            return t;
        }

        Label Note(string text)
        {
            Label l = new Label();
            l.Text = text;
            l.AutoSize = true;
            l.ForeColor = SystemColors.GrayText;
            l.Margin = new Padding(3, 0, 3, 10);
            grid.Controls.Add(l, 1, row++);
            return l;
        }

        static CheckBox Check(string text, bool on)
        {
            CheckBox c = new CheckBox();
            c.Text = text;
            c.Checked = on;
            c.AutoSize = true;
            c.Margin = new Padding(3, 3, 12, 3);
            return c;
        }

        static LinkLabel Link(string text)
        {
            LinkLabel l = new LinkLabel();
            l.Text = text;
            l.AutoSize = true;
            l.Margin = new Padding(3, 0, 12, 0);
            return l;
        }

        void FlowRow(params Control[] cs)
        {
            FlowLayoutPanel f = new FlowLayoutPanel();
            f.AutoSize = true;
            f.WrapContents = false;
            f.Margin = new Padding(0, 0, 0, 10);
            f.Controls.AddRange(cs);
            grid.Controls.Add(f, 1, row);
            grid.SetColumnSpan(f, 2);
            row++;
        }

        /* describe the dump and fill in what lies next to it */
        void NandChanged(bool fill)
        {
            string path = nand.Text.Trim();
            info = null;
            if (path == "" || !File.Exists(path)) {
                nandInfo.Text = path == "" ? "Your own console's dump, for example updflash.bin"
                                           : "File not found";
                return;
            }
            info = NandInfo.Read(path);
            nandInfo.Text = info.Problem ?? info.Describe();
            if (!fill || info.Problem != null) {
                return;
            }
            string key = FindCpuKey(path), patch = FindPatches(path, info);
            if (key != null) {
                cpu.Text = key;
            }
            if (patch != null) {
                patches.Text = patch;
            }
        }

        /* J-Runner keeps cpukey.txt beside the dump */
        public static string FindCpuKey(string nandPath)
        {
            string f = Path.Combine(Path.GetDirectoryName(Path.GetFullPath(nandPath)), "cpukey.txt");
            try {
                string k = File.Exists(f) ? Settings.CleanKey(File.ReadAllText(f)) : "";
                return Settings.IsKey(k) ? k : null;
            } catch (Exception) {
                return null;
            }
        }

        /* ... and xeBuild's patches in a folder above it */
        public static string FindPatches(string nandPath, NandInfo n)
        {
            if (n.Dashboard == 0 || n.PatchName == null) {
                return null;
            }
            DirectoryInfo d = new DirectoryInfo(Path.GetDirectoryName(Path.GetFullPath(nandPath)));
            for (int up = 0; up < 3 && d != null; up++, d = d.Parent) {
                string f = Path.Combine(d.FullName, "xeBuild", n.Dashboard.ToString(), "bin", n.PatchName);
                if (File.Exists(f)) {
                    return f;
                }
            }
            return null;
        }

        Settings Current()
        {
            Settings s = new Settings();
            s.Nand = nand.Text.Trim();
            s.CpuKey = Settings.CleanKey(cpu.Text);
            s.OneBl = Settings.CleanKey(onebl.Text);
            s.Patches = patches.Text.Trim();
            s.Hdd = hdd.Text.Trim();
            s.Remember = remember.Checked;
            s.Gpu = gpu.SelectedIndex == 0;
            s.Scale = scale.SelectedIndex + 1;
            s.SkipAnim = skipAnim.Checked;
            s.FullScreen = fullScreen.Checked;
            s.Network = network.Checked;
            return s;
        }

        /* null: ready to start */
        string Problem(Settings s, out Control where)
        {
            where = nand;
            if (!File.Exists(s.Nand)) {
                return "Choose your console's NAND dump.";
            }
            if (info == null || info.Problem != null) {
                return info == null ? "The NAND dump could not be read." : info.Problem;
            }
            where = cpu;
            if (!Settings.IsKey(s.CpuKey)) {
                return "The CPU key has 32 digits (0-9, A-F).";
            }
            where = onebl;
            if (!Settings.IsKey(s.OneBl)) {
                return "The 1BL key has 32 digits (0-9, A-F).";
            }
            string k = info.CheckKeys(Settings.KeyBytes(s.OneBl), Settings.KeyBytes(s.CpuKey));
            if (k != null) {
                where = k.Contains("CPU") ? cpu : onebl;
                return k;
            }
            where = patches;
            if (s.Patches != "" && !File.Exists(s.Patches)) {
                return "The RGH patch file was not found.";
            }
            where = hdd;
            if (s.Hdd != "" && !File.Exists(s.Hdd)) {
                return "The hard disk image was not found.";
            }
            return null;
        }

        void Say(string text, bool error)
        {
            status.Text = text;
            status.ForeColor = error ? Color.Firebrick : SystemColors.WindowText;
        }

        void Play()
        {
            Settings s = Current();
            Control where;
            string dir = AppDomain.CurrentDomain.BaseDirectory;
            string exe = Path.Combine(dir, "Aurora360.exe");
            string bad = Problem(s, out where);

            if (bad != null) {
                Say(bad, true);
                where.Focus();
                return;
            }
            if (!File.Exists(exe)) {
                Say("Aurora360.exe is missing from " + dir, true);
                return;
            }
            try {
                string copy = Settings.WorkingCopy(s.Nand);
                string logs = Path.Combine(Settings.Home, "logs");
                s.Save();
                Directory.CreateDirectory(logs);
                Directory.CreateDirectory(Path.GetDirectoryName(copy));
                if (!File.Exists(copy)) {
                    File.Copy(s.Nand, copy + ".tmp", true);
                    File.SetAttributes(copy + ".tmp", FileAttributes.Normal);
                    File.Move(copy + ".tmp", copy);
                }

                ProcessStartInfo i = new ProcessStartInfo(exe,
                    s.Arguments(copy, Path.Combine(logs, "console.log")));
                i.UseShellExecute = false;
                i.CreateNoWindow = true;
                i.RedirectStandardError = true;
                i.WorkingDirectory = dir;
                i.EnvironmentVariables["X360_GPU"] = s.Gpu ? "d3d12" : "soft";
                i.EnvironmentVariables["X360_D3D12_SCALE"] = s.Scale.ToString();
                /* a 1080p TV, whatever size the window starts with */
                i.EnvironmentVariables["X360_FIXED_EDID"] = "1";
                i.EnvironmentVariables["SDL_VIDEO_MINIMIZE_ON_FOCUS_LOSS"] = "0";

                string log = Path.Combine(logs, "aurora360.log");
                StreamWriter w = new StreamWriter(log, false);
                w.AutoFlush = true;
                Process p = new Process();
                p.StartInfo = i;
                p.EnableRaisingEvents = true;
                p.ErrorDataReceived += delegate(object o, DataReceivedEventArgs e) {
                    if (e.Data != null) {
                        lock (w) { w.WriteLine(e.Data); }
                    }
                };
                p.Exited += delegate {
                    p.WaitForExit();        /* the rest of the log */
                    lock (w) { w.Close(); }
                    BeginInvoke((Action)delegate { Ended(p.ExitCode, log); });
                };
                p.Start();
                p.BeginErrorReadLine();
                running = p;
                play.Enabled = false;
                Say("Running. Close the console's window to switch it off.", false);
            } catch (Exception e) {
                Say(e.Message, true);
            }
        }

        void Ended(int code, string log)
        {
            running = null;
            play.Enabled = true;
            if (code == 0) {
                Say("Switched off.", false);
                return;
            }
            string last = "";
            foreach (string l in File.ReadAllLines(log)) {
                if (Regex.IsMatch(l, @"\.exe: (?!info:|warning:)")) {
                    last = Regex.Replace(l, @"^.*?\.exe: ", "");
                }
            }
            Say("Aurora360 stopped (code " + code + "). " + last + "\nLog: " + log, true);
        }

        void ResetCopy()
        {
            string n = nand.Text.Trim(), copy;
            if (running != null) {
                Say("Switch the console off first.", true);
                return;
            }
            if (!File.Exists(n) || !File.Exists(copy = Settings.WorkingCopy(n))) {
                Say("The console has not saved anything for this NAND dump.", false);
                return;
            }
            if (MessageBox.Show(this, "Start again from your NAND dump?\n\nSettings and " +
                    "updates the emulated console saved to its flash are lost. Your dump " +
                    "and the hard disk are not touched.", "Aurora360",
                    MessageBoxButtons.OKCancel, MessageBoxIcon.Warning,
                    MessageBoxDefaultButton.Button2) == DialogResult.OK) {
                File.Delete(copy);
                File.Delete(copy + ".orig");
                Say("The next start uses a fresh copy of your NAND dump.", false);
            }
        }

        void CreateDisk()
        {
            using (SaveFileDialog d = new SaveFileDialog()) {
                d.Filter = "Disk images (*.img)|*.img";
                d.FileName = "xbox360-hdd.img";
                d.OverwritePrompt = false;
                if (d.ShowDialog(this) != DialogResult.OK) {
                    return;
                }
                if (File.Exists(d.FileName)) {
                    Say("That file already exists. Choose another name.", true);
                    return;
                }
                try {
                    Fatx.Create(d.FileName, 20L << 30);
                    hdd.Text = d.FileName;
                    Say("Created, 20 GB. It takes space on your PC only as it fills up.", false);
                } catch (Exception e) {
                    File.Delete(d.FileName);
                    Say(e.Message, true);
                }
            }
        }

        void AddApp()
        {
            string image = hdd.Text.Trim();
            if (running != null) {
                Say("Switch the console off first.", true);
                return;
            }
            if (!File.Exists(image)) {
                Say("Create a hard disk first: apps are kept on it.", true);
                return;
            }
            using (OpenFileDialog d = new OpenFileDialog()) {
                d.Title = "Choose an Xbox 360 package (XeXMenu) or an app's default.xex";
                d.Filter = "Packages and programs|*|Programs (*.xex)|*.xex";
                if (d.ShowDialog(this) != DialogResult.OK) {
                    return;
                }
                try {
                    Cursor = Cursors.WaitCursor;
                    Say(Fatx.AddApp(image, d.FileName), false);
                } catch (Exception e) {
                    Say(e.Message, true);
                } finally {
                    Cursor = Cursors.Default;
                }
            }
        }

        protected override void OnFormClosing(FormClosingEventArgs e)
        {
            if (running != null && e.CloseReason == CloseReason.UserClosing) {
                /* it collects the emulator's messages: stay until the end */
                e.Cancel = true;
                WindowState = FormWindowState.Minimized;
                return;
            }
            try {
                Current().Save();
            } catch (Exception) { }
            base.OnFormClosing(e);
        }
    }

    static class Program
    {
        [DllImport("user32.dll")]
        static extern bool SetProcessDPIAware();

        [STAThread]
        static void Main()
        {
            SetProcessDPIAware();
            Application.EnableVisualStyles();
            Application.SetCompatibleTextRenderingDefault(false);
            Application.Run(new MainForm(Settings.Load()));
        }
    }
}
