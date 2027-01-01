/*
 * Aurora360 Launcher: Xbox 360 hard disk images.  Makes an image whose
 * data partition (Hdd:\) is formatted, and adds files to it.  The same
 * format as contrib/xbox360/x360hdd.py reads and writes:
 *
 *   0x130EB0000  "XTAF", id, sectors per cluster, root cluster (all
 *                numbers big-endian)
 *   + 0x1000     the FAT, one entry per cluster, rounded up to 4 KiB
 *   then         clusters 1 (the root directory), 2, ...
 *
 * Directory entries are 64 bytes: name length (0xFF: end), attributes,
 * name (42 bytes), first cluster, size, three timestamps.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

namespace Aurora360
{
    public class Fatx : IDisposable
    {
        const long Partition = 0x130EB0000;
        const int Cluster = 0x4000;
        const byte Directory_ = 0x10;

        readonly FileStream f;
        readonly uint[] fat;            /* in host order */
        readonly bool wide;             /* 32-bit entries */
        readonly long data;             /* of cluster 1, in the image */
        readonly uint clusters;
        readonly int csize;
        readonly uint root;
        uint hint = 2;
        bool dirty;

        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool DeviceIoControl(Microsoft.Win32.SafeHandles.SafeFileHandle h,
            uint code, IntPtr inb, int inl, IntPtr outb, int outl, out int ret, IntPtr ov);

        static void Put32(byte[] b, int o, uint v)
        {
            b[o] = (byte)(v >> 24); b[o + 1] = (byte)(v >> 16);
            b[o + 2] = (byte)(v >> 8); b[o + 3] = (byte)v;
        }

        static uint Get32(byte[] b, int o)
        {
            return (uint)(b[o] << 24 | b[o + 1] << 16 | b[o + 2] << 8 | b[o + 3]);
        }

        static long FatBytes(long part, int csize, out bool wide)
        {
            long n = part / csize + 1;
            wide = n >= 0xFFF0;
            return (n * (wide ? 4 : 2) + 0xFFF) & ~0xFFFL;
        }

        /* A new image that takes disk space only as it fills up. */
        public static void Create(string path, long size)
        {
            using (FileStream f = new FileStream(path, FileMode.CreateNew)) {
                int ret;
                bool wide;
                long part = size - Partition, n = FatBytes(part, Cluster, out wide);
                if (!DeviceIoControl(f.SafeFileHandle, 0x900c4 /* FSCTL_SET_SPARSE */,
                                     IntPtr.Zero, 0, IntPtr.Zero, 0, out ret, IntPtr.Zero)) {
                    throw new IOException("This drive cannot hold a growing disk image " +
                                          "(it needs NTFS).");
                }
                f.SetLength(size);

                byte[] head = new byte[0x1000], first = new byte[8], dir = new byte[Cluster];
                Encoding.ASCII.GetBytes("XTAF").CopyTo(head, 0);
                Put32(head, 4, (uint)Environment.TickCount);
                Put32(head, 8, Cluster / 512);
                Put32(head, 12, 1);
                f.Position = Partition;
                f.Write(head, 0, head.Length);
                /* entry 0: the medium; entry 1: the root directory ends */
                Put32(first, 0, wide ? 0xFFFFFFF8 : 0xFFF8FFFF);
                Put32(first, 4, wide ? 0xFFFFFFFF : 0);
                f.Write(first, 0, 8);
                for (int i = 0; i < dir.Length; i++) {
                    dir[i] = 0xFF;
                }
                f.Position = Partition + 0x1000 + n;
                f.Write(dir, 0, dir.Length);
            }
        }

        public Fatx(string path)
        {
            f = new FileStream(path, FileMode.Open, FileAccess.ReadWrite, FileShare.Read);
            try {
                byte[] h = new byte[16];
                f.Position = Partition;
                if (f.Length < Partition + 0x100000 || f.Read(h, 0, 16) != 16 ||
                    Encoding.ASCII.GetString(h, 0, 4) != "XTAF") {
                    throw new IOException("This hard disk is not formatted yet. Format it in " +
                                          "the dashboard (Settings, System, Storage), or " +
                                          "create a new one here.");
                }
                csize = (int)Get32(h, 8) * 512;
                root = Get32(h, 12);
                long part = f.Length - Partition, n = FatBytes(part, csize, out wide);
                byte[] b = new byte[n];
                f.Position = Partition + 0x1000;
                for (int got = 0, k; got < n; got += k) {
                    if ((k = f.Read(b, got, (int)n - got)) <= 0) {
                        throw new EndOfStreamException();
                    }
                }
                data = Partition + 0x1000 + n;
                clusters = (uint)((part - 0x1000 - n) / csize);
                fat = new uint[Math.Min(n / (wide ? 4 : 2), (long)clusters + 1)];
                for (int i = 0; i < fat.Length; i++) {
                    fat[i] = wide ? Get32(b, i * 4) : (uint)(b[i * 2] << 8 | b[i * 2 + 1]);
                }
            } catch {
                f.Dispose();
                throw;
            }
        }

        long At(uint c) { return data + (long)(c - 1) * csize; }

        List<uint> Chain(uint c)
        {
            List<uint> l = new List<uint>();
            while (c >= 1 && c < fat.Length && l.Count < fat.Length) {
                l.Add(c);
                c = fat[c];
            }
            return l;
        }

        List<uint> Allocate(long n)
        {
            List<uint> l = new List<uint>();
            for (uint c = hint; c < fat.Length && l.Count < n; c++) {
                if (fat[c] == 0) {
                    l.Add(c);
                }
            }
            if (l.Count < n) {
                throw new IOException("The hard disk image is full.");
            }
            for (int i = 0; i < l.Count; i++) {
                fat[l[i]] = i + 1 < l.Count ? l[i + 1] : wide ? 0xFFFFFFFF : 0xFFFF;
            }
            hint = l[l.Count - 1] + 1;
            dirty = true;
            return l;
        }

        /* the entry called name, or null */
        byte[] Find(uint dir, string name)
        {
            byte[] b = new byte[csize];
            foreach (uint c in Chain(dir)) {
                f.Position = At(c);
                f.Read(b, 0, csize);
                for (int i = 0; i < csize; i += 64) {
                    int len = b[i];
                    if (len == 0 || len == 0xFF) {
                        return null;
                    }
                    if (len <= 42 && string.Equals(Encoding.ASCII.GetString(b, i + 2, len),
                                                   name, StringComparison.OrdinalIgnoreCase)) {
                        byte[] e = new byte[64];
                        Buffer.BlockCopy(b, i, e, 0, 64);
                        return e;
                    }
                }
            }
            return null;
        }

        void AddEntry(uint dir, string name, byte attr, uint first, uint size)
        {
            byte[] e = new byte[64], b = new byte[csize];
            DateTime t = DateTime.Now;
            uint stamp = (uint)((t.Year - 1980) << 25 | t.Month << 21 | t.Day << 16 |
                                t.Hour << 11 | t.Minute << 5 | t.Second / 2);
            for (int i = 2; i < 44; i++) {
                e[i] = 0xFF;
            }
            e[0] = (byte)name.Length;
            e[1] = attr;
            Encoding.ASCII.GetBytes(name).CopyTo(e, 2);
            Put32(e, 0x2C, first);
            Put32(e, 0x30, size);
            Put32(e, 0x34, stamp); Put32(e, 0x38, stamp); Put32(e, 0x3C, stamp);

            List<uint> chain = Chain(dir);
            foreach (uint c in chain) {
                f.Position = At(c);
                f.Read(b, 0, csize);
                for (int i = 0; i < csize; i += 64) {
                    if (b[i] == 0 || b[i] == 0xFF || b[i] == 0xE5) {
                        f.Position = At(c) + i;
                        f.Write(e, 0, 64);
                        return;
                    }
                }
            }
            uint more = Allocate(1)[0];     /* the directory grows */
            fat[chain[chain.Count - 1]] = more;
            Blank(more);
            f.Position = At(more);
            f.Write(e, 0, 64);
        }

        void Blank(uint c)
        {
            byte[] b = new byte[csize];
            for (int i = 0; i < csize; i++) {
                b[i] = 0xFF;
            }
            f.Position = At(c);
            f.Write(b, 0, csize);
        }

        static string Valid(string name)
        {
            if (name.Length == 0 || name.Length > 42) {
                throw new IOException("The Xbox allows names of up to 42 characters: " + name);
            }
            foreach (char c in name) {
                if (c < 0x20 || c > 0x7E || "\"*/:<>?\\|".IndexOf(c) >= 0) {
                    throw new IOException("The Xbox does not allow this name: " + name);
                }
            }
            return name;
        }

        uint MakeDirectory(string[] parts, int n)
        {
            uint dir = root;
            for (int i = 0; i < n; i++) {
                byte[] e = Find(dir, Valid(parts[i]));
                if (e == null) {
                    uint c = Allocate(1)[0];
                    Blank(c);
                    AddEntry(dir, parts[i], Directory_, c, 0);
                    dir = c;
                } else if ((e[1] & Directory_) != 0) {
                    dir = Get32(e, 0x2C);
                } else {
                    throw new IOException(parts[i] + " is a file on the hard disk.");
                }
            }
            return dir;
        }

        /* Copy a file to a path such as Apps\Name\default.xex; false: there. */
        public bool AddFile(string source, string path)
        {
            string[] parts = path.Split('\\');
            uint dir = MakeDirectory(parts, parts.Length - 1);
            string name = Valid(parts[parts.Length - 1]);

            if (Find(dir, name) != null) {
                return false;
            }
            using (FileStream s = File.OpenRead(source)) {
                if (s.Length > uint.MaxValue) {
                    throw new IOException("Too large for the Xbox: " + name);
                }
                List<uint> l = Allocate(Math.Max(1, (s.Length + csize - 1) / csize));
                byte[] b = new byte[csize];
                foreach (uint c in l) {
                    int n = s.Read(b, 0, csize);
                    f.Position = At(c);
                    f.Write(b, 0, n);
                }
                AddEntry(dir, name, 0, l[0], (uint)s.Length);
            }
            return true;
        }

        public void Dispose()
        {
            if (dirty) {
                int w = wide ? 4 : 2;
                byte[] b = new byte[fat.Length * w];
                for (int i = 0; i < fat.Length; i++) {
                    if (wide) {
                        Put32(b, i * 4, fat[i]);
                    } else {
                        b[i * 2] = (byte)(fat[i] >> 8);
                        b[i * 2 + 1] = (byte)fat[i];
                    }
                }
                f.Position = Partition + 0x1000;
                f.Write(b, 0, b.Length);
                dirty = false;
            }
            f.Dispose();
        }

        /*
         * Add an app and say where it went.  A package (XeXMenu comes as
         * one) goes where the dashboard looks for games; a program
         * (default.xex) goes to Apps with the files beside it, for a file
         * manager such as XeXMenu to start.
         */
        public static string AddApp(string image, string source)
        {
            byte[] h = new byte[0x1000];
            int got;
            using (FileStream s = File.OpenRead(source)) {
                got = s.Read(h, 0, h.Length);
            }
            string magic = Encoding.ASCII.GetString(h, 0, 4), name = Path.GetFileName(source);
            using (Fatx d = new Fatx(image)) {
                if (got > 0x500 && (magic == "CON " || magic == "LIVE" || magic == "PIRS")) {
                    string title = Encoding.BigEndianUnicode.GetString(h, 0x411, 0x80).Split('\0')[0];
                    string dir = string.Format(@"Content\0000000000000000\{0:X8}\{1:X8}",
                                               Get32(h, 0x360), Get32(h, 0x344));
                    bool added = d.AddFile(source, dir + "\\" + name);
                    title = title.Trim() == "" ? name : title.Trim();
                    return added ? title + " added. Look for it with the games."
                                 : title + " is already on the hard disk.";
                }
                if (magic == "XEX2" || magic == "XEX1") {
                    string from = Path.GetDirectoryName(Path.GetFullPath(source));
                    bool whole = name.ToLowerInvariant() == "default.xex";
                    string app = whole ? Path.GetFileName(from) : Path.GetFileNameWithoutExtension(name);
                    string[] files = whole ? Directory.GetFiles(from, "*", SearchOption.AllDirectories)
                                           : new string[] { source };
                    long total = 0;
                    foreach (string p in files) {
                        total += new FileInfo(p).Length;
                    }
                    if (files.Length > 2000 || total > 8L << 30) {
                        throw new IOException("The folder with " + name + " holds too much else. " +
                                              "Put the app in a folder of its own.");
                    }
                    foreach (string p in files) {
                        d.AddFile(p, @"Apps\" + app + "\\" +
                                  (whole ? p.Substring(from.Length).TrimStart('\\') : "default.xex"));
                    }
                    return app + @" added as Hdd:\Apps\" + app + ". Start it from XeXMenu.";
                }
            }
            throw new IOException("This is not an Xbox 360 package or program (.xex).");
        }
    }
}
