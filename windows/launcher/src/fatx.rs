// Xbox 360 hard disk images.  Makes an image whose data partition (the
// console's Hdd:) is formatted, and adds files to it.  The same format as
// contrib/xbox360/x360hdd.py reads and writes:
//
//   0x130EB0000  "XTAF", id, sectors per cluster, root cluster (all
//                numbers big-endian)
//   + 0x1000     the FAT, one entry per cluster, rounded up to 4 KiB
//   then         clusters 1 (the root directory), 2 and up
//
// Directory entries are 64 bytes: name length (0xFF: end), attributes,
// name (42 bytes), first cluster, size, three timestamps.
//
// SPDX-License-Identifier: GPL-2.0-or-later

use std::fs::{File, OpenOptions};
use std::io::{self, Read, Seek, SeekFrom, Write};
use std::os::windows::{fs::OpenOptionsExt, io::AsRawHandle};
use std::path::{Path, PathBuf};
use windows::Win32::Foundation::HANDLE;
use windows::Win32::Storage::FileSystem::FILE_SHARE_READ;
use windows::Win32::System::Ioctl::FSCTL_SET_SPARSE;
use windows::Win32::System::SystemInformation::GetLocalTime;
use windows::Win32::System::IO::DeviceIoControl;

const PARTITION: u64 = 0x1_30EB_0000;
const CLUSTER: u32 = 0x4000;
const DIRECTORY: u8 = 0x10;
pub const DISK_SIZE: u64 = 20 << 30;

fn err<T>(s: impl Into<String>) -> io::Result<T> {
    Err(io::Error::other(s.into()))
}

fn get32(b: &[u8], o: usize) -> u32 {
    u32::from_be_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]])
}

fn put32(b: &mut [u8], o: usize, v: u32) {
    b[o..o + 4].copy_from_slice(&v.to_be_bytes());
}

/// size of the FAT, and whether its entries have 32 bits
fn fat_bytes(part: u64, csize: u32) -> (u64, bool) {
    let n = part / csize as u64 + 1;
    let wide = n >= 0xFFF0;
    ((n * if wide { 4 } else { 2 } + 0xFFF) & !0xFFF, wide)
}

/// A new image that takes disk space only as it fills up.
pub fn create(path: &Path, size: u64) -> io::Result<()> {
    let f = OpenOptions::new().write(true).create_new(true).open(path)?;
    let r = format(f, size);
    if r.is_err() {
        let _ = std::fs::remove_file(path);
    }
    r
}

fn format(mut f: File, size: u64) -> io::Result<()> {
    // SAFETY: f is open; no buffers are passed
    let sparse = unsafe {
        let h = HANDLE(f.as_raw_handle());
        DeviceIoControl(h, FSCTL_SET_SPARSE, None, 0, None, 0, Some(&mut 0), None)
    };
    if sparse.is_err() {
        return err("This drive cannot hold a growing disk image (it needs NTFS).");
    }
    f.set_len(size)?;

    let (n, wide) = fat_bytes(size - PARTITION, CLUSTER);
    let id = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map_or(0, |t| t.as_millis() as u32);
    let mut head = [0; 0x1008];
    head[..4].copy_from_slice(b"XTAF");
    put32(&mut head, 4, id);
    put32(&mut head, 8, CLUSTER / 512);
    put32(&mut head, 12, 1);
    // entry 0: the medium; entry 1: the root directory ends
    put32(&mut head, 0x1000, if wide { 0xFFFF_FFF8 } else { 0xFFF8_FFFF });
    put32(&mut head, 0x1004, if wide { 0xFFFF_FFFF } else { 0 });
    f.seek(SeekFrom::Start(PARTITION))?;
    f.write_all(&head)?;
    f.seek(SeekFrom::Start(PARTITION + 0x1000 + n))?;
    f.write_all(&[0xFF; CLUSTER as usize])
}

pub struct Fatx {
    f: File,
    fat: Vec<u32>,
    wide: bool,
    /// of cluster 1, in the image
    data: u64,
    csize: u32,
    root: u32,
    hint: u32,
    dirty: bool,
}

impl Fatx {
    pub fn open(path: &Path) -> io::Result<Fatx> {
        let mut f = OpenOptions::new()
            .read(true)
            .write(true)
            .share_mode(FILE_SHARE_READ.0)
            .open(path)?;
        let len = f.metadata()?.len();
        let mut h = [0; 16];
        if len >= PARTITION + 0x10_0000 {
            f.seek(SeekFrom::Start(PARTITION))?;
            f.read_exact(&mut h)?;
        }
        if h[..4] != *b"XTAF" {
            return err(
                "This hard disk is not formatted yet. Format it in the dashboard \
                 (Settings, System, Storage), or create a new one here.",
            );
        }
        let sectors = get32(&h, 8);
        if !sectors.is_power_of_two() || sectors > 0x1000 {
            return err("This hard disk has an unknown format.");
        }
        let csize = sectors * 512;
        let part = len - PARTITION;
        let (n, wide) = fat_bytes(part, csize);
        if part < 0x1000 + n + csize as u64 {
            return err("This hard disk image is cut off.");
        }
        let mut b = vec![0; n as usize];
        f.seek(SeekFrom::Start(PARTITION + 0x1000))?;
        f.read_exact(&mut b)?;
        let clusters = (part - 0x1000 - n) / csize as u64;
        let mut fat: Vec<u32> = if wide {
            b.chunks_exact(4).map(|c| get32(c, 0)).collect()
        } else {
            b.chunks_exact(2)
                .map(|c| u16::from_be_bytes([c[0], c[1]]) as u32)
                .collect()
        };
        fat.truncate(clusters as usize + 1);
        let data = PARTITION + 0x1000 + n;
        let root = get32(&h, 12);
        Ok(Fatx { f, fat, wide, data, csize, root, hint: 2, dirty: false })
    }

    fn at(&self, c: u32) -> u64 {
        self.data + (c - 1) as u64 * self.csize as u64
    }

    fn read_cluster(&mut self, c: u32) -> io::Result<Vec<u8>> {
        let mut b = vec![0; self.csize as usize];
        self.f.seek(SeekFrom::Start(self.at(c)))?;
        self.f.read_exact(&mut b)?;
        Ok(b)
    }

    fn write_at(&mut self, pos: u64, b: &[u8]) -> io::Result<()> {
        self.f.seek(SeekFrom::Start(pos))?;
        self.f.write_all(b)
    }

    fn chain(&self, mut c: u32) -> Vec<u32> {
        let mut l = Vec::new();
        while c >= 1 && (c as usize) < self.fat.len() && l.len() < self.fat.len() {
            l.push(c);
            c = self.fat[c as usize];
        }
        l
    }

    fn allocate(&mut self, n: usize) -> io::Result<Vec<u32>> {
        let l: Vec<u32> = (self.hint..self.fat.len() as u32)
            .filter(|&c| self.fat[c as usize] == 0)
            .take(n)
            .collect();
        if l.len() < n {
            return err("The hard disk image is full.");
        }
        let end = if self.wide { 0xFFFF_FFFF } else { 0xFFFF };
        for (i, &c) in l.iter().enumerate() {
            self.fat[c as usize] = l.get(i + 1).copied().unwrap_or(end);
        }
        self.hint = l[n - 1] + 1;
        self.dirty = true;
        Ok(l)
    }

    /// attributes and first cluster of the entry called name
    fn find(&mut self, dir: u32, name: &str) -> io::Result<Option<(u8, u32)>> {
        for c in self.chain(dir) {
            for e in self.read_cluster(c)?.chunks_exact(64) {
                match e[0] as usize {
                    0 | 0xFF => return Ok(None),
                    n if n <= 42 && e[2..2 + n].eq_ignore_ascii_case(name.as_bytes()) => {
                        return Ok(Some((e[1], get32(e, 0x2C))));
                    }
                    _ => {}
                }
            }
        }
        Ok(None)
    }

    fn blank(&mut self, c: u32) -> io::Result<()> {
        self.write_at(self.at(c), &vec![0xFF; self.csize as usize])
    }

    fn add_entry(
        &mut self,
        dir: u32,
        name: &str,
        attr: u8,
        first: u32,
        size: u32,
    ) -> io::Result<()> {
        let mut e = [0xFF; 64];
        e[0] = name.len() as u8;
        e[1] = attr;
        e[2..2 + name.len()].copy_from_slice(name.as_bytes());
        put32(&mut e, 0x2C, first);
        put32(&mut e, 0x30, size);
        for o in [0x34, 0x38, 0x3C] {
            put32(&mut e, o, stamp());
        }
        let chain = self.chain(dir);
        for &c in &chain {
            let b = self.read_cluster(c)?;
            let free = b.chunks_exact(64).position(|e| matches!(e[0], 0 | 0xE5 | 0xFF));
            if let Some(i) = free {
                return self.write_at(self.at(c) + i as u64 * 64, &e);
            }
        }
        let Some(&last) = chain.last() else {
            return err("The hard disk image is damaged.");
        };
        let more = self.allocate(1)?[0]; // the directory grows
        self.fat[last as usize] = more;
        self.blank(more)?;
        self.write_at(self.at(more), &e)
    }

    fn make_directory(&mut self, parts: &[&str]) -> io::Result<u32> {
        let mut dir = self.root;
        for p in parts {
            dir = match self.find(dir, valid(p)?)? {
                Some((a, c)) if a & DIRECTORY != 0 => c,
                Some(_) => return err(format!("{p} is a file on the hard disk.")),
                None => {
                    let c = self.allocate(1)?[0];
                    self.blank(c)?;
                    self.add_entry(dir, p, DIRECTORY, c, 0)?;
                    c
                }
            };
        }
        Ok(dir)
    }

    /// Copy a file to a path such as Apps\Name\default.xex; false: there.
    pub fn add_file(&mut self, source: &Path, path: &str) -> io::Result<bool> {
        let parts: Vec<&str> = path.split('\\').collect();
        let (name, dirs) = parts.split_last().unwrap();
        let dir = self.make_directory(dirs)?;
        if self.find(dir, valid(name)?)?.is_some() {
            return Ok(false);
        }
        let mut s = File::open(source)?;
        let Ok(len) = u32::try_from(s.metadata()?.len()) else {
            return err(format!("Too large for the Xbox: {name}"));
        };
        let l = self.allocate(len.div_ceil(self.csize).max(1) as usize)?;
        // clusters in a row go out in one write
        let per = (4 << 20) / self.csize as usize;
        let mut left = len as usize;
        let mut i = 0;
        while i < l.len() && left > 0 {
            let mut n = 1;
            while n < per && i + n < l.len() && l[i + n] == l[i] + n as u32 {
                n += 1;
            }
            let mut b = vec![0; left.min(n * self.csize as usize)];
            s.read_exact(&mut b)?;
            self.write_at(self.at(l[i]), &b)?;
            left -= b.len();
            i += n;
        }
        self.add_entry(dir, name, 0, l[0], len)?;
        Ok(true)
    }

    /// Write the FAT back.  Without this, nothing that was added exists.
    pub fn finish(mut self) -> io::Result<()> {
        if self.dirty {
            let b: Vec<u8> = if self.wide {
                self.fat.iter().flat_map(|v| v.to_be_bytes()).collect()
            } else {
                self.fat.iter().flat_map(|&v| (v as u16).to_be_bytes()).collect()
            };
            self.write_at(PARTITION + 0x1000, &b)?;
        }
        self.f.sync_all()
    }
}

fn stamp() -> u32 {
    // SAFETY: no arguments
    let t = unsafe { GetLocalTime() };
    (t.wYear as u32).saturating_sub(1980) << 25
        | (t.wMonth as u32) << 21
        | (t.wDay as u32) << 16
        | (t.wHour as u32) << 11
        | (t.wMinute as u32) << 5
        | (t.wSecond as u32 / 2)
}

fn valid(name: &str) -> io::Result<&str> {
    if name.is_empty() || name.len() > 42 {
        return err(format!("The Xbox allows names of up to 42 characters: {name}"));
    }
    let ok = |c: char| (' '..='~').contains(&c) && !r#""*/:<>?|\"#.contains(c);
    if !name.chars().all(ok) {
        return err(format!("The Xbox does not allow this name: {name}"));
    }
    Ok(name)
}

fn files_below(dir: &Path, out: &mut Vec<PathBuf>) -> io::Result<()> {
    for e in std::fs::read_dir(dir)? {
        let e = e?;
        if e.file_type()?.is_dir() {
            files_below(&e.path(), out)?;
        } else {
            out.push(e.path());
        }
        if out.len() > 2000 {
            break;
        }
    }
    Ok(())
}

/// Add an app and say where it went.  A package (XeXMenu comes as one)
/// goes where the dashboard looks for games; a program (default.xex) goes
/// to Apps with the files beside it, for a file manager such as XeXMenu to
/// start.
pub fn add_app(image: &Path, source: &Path) -> io::Result<String> {
    let mut h = Vec::new();
    File::open(source)?.take(0x1000).read_to_end(&mut h)?;
    let magic = h.get(..4).unwrap_or(&[]);
    let name = source.file_name().unwrap_or_default().to_string_lossy();

    if h.len() > 0x500 && [b"CON ", b"LIVE", b"PIRS"].iter().any(|m| m[..] == *magic) {
        let text: Vec<u16> = h[0x411..0x491]
            .chunks_exact(2)
            .map(|c| u16::from_be_bytes([c[0], c[1]]))
            .take_while(|&c| c != 0)
            .collect();
        let text = String::from_utf16_lossy(&text);
        let title = if text.trim().is_empty() { &*name } else { text.trim() };
        let to = format!(
            r"Content\0000000000000000\{:08X}\{:08X}\{name}",
            get32(&h, 0x360),
            get32(&h, 0x344)
        );
        let mut d = Fatx::open(image)?;
        let added = d.add_file(source, &to)?;
        d.finish()?;
        return Ok(if added {
            format!("{title} added. Look for it with the games.")
        } else {
            format!("{title} is already on the hard disk.")
        });
    }
    if magic == b"XEX2" || magic == b"XEX1" {
        let source = std::path::absolute(source)?;
        let from = source.parent().unwrap_or(&source);
        let mut files = Vec::new();
        let whole = name.eq_ignore_ascii_case("default.xex");
        let app = if whole {
            files_below(from, &mut files)?;
            from.file_name()
        } else {
            files.push(source.clone());
            source.file_stem()
        };
        let app = app.unwrap_or_default().to_string_lossy();
        let mut total = 0;
        for p in &files {
            total += std::fs::metadata(p)?.len();
        }
        if files.len() > 2000 || total > 8 << 30 {
            return err(format!(
                "The folder with {name} holds too much else. Put the app in a folder of its own."
            ));
        }
        let mut d = Fatx::open(image)?;
        for p in &files {
            let rel = match p.strip_prefix(from) {
                Ok(r) if whole => r.to_string_lossy(),
                _ => "default.xex".into(),
            };
            d.add_file(p, &format!(r"Apps\{app}\{rel}"))?;
        }
        d.finish()?;
        return Ok(format!(r"{app} added as Hdd:\Apps\{app}. Start it from XeXMenu."));
    }
    err("This is not an Xbox 360 package or program (.xex).")
}

#[cfg(test)]
mod tests {
    use super::*;

    fn folder(name: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("aurora360-{name}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&d);
        std::fs::create_dir_all(&d).unwrap();
        d
    }

    fn read(d: &mut Fatx, path: &str) -> Option<Vec<u8>> {
        let mut c = d.root;
        for p in path.split('\\') {
            c = d.find(c, p).unwrap()?.1;
        }
        let l = d.chain(c);
        Some(l.iter().flat_map(|&c| d.read_cluster(c).unwrap()).collect())
    }

    #[test]
    fn add_and_read_back() {
        let t = folder("fatx");
        let img = t.join("d.img");
        create(&img, 6 << 30).unwrap();
        assert!(create(&img, 6 << 30).is_err(), "never overwrites");

        let app = t.join("My App");
        std::fs::create_dir_all(app.join("sub")).unwrap();
        let empty = app.join("sub").join("empty.txt");
        let mut xex: Vec<u8> = (0..300_001u32).map(|i| (i * 7 >> 3) as u8).collect();
        xex[..4].copy_from_slice(b"XEX2");
        std::fs::write(app.join("default.xex"), &xex).unwrap();
        std::fs::write(&empty, []).unwrap();
        let m = add_app(&img, &app.join("default.xex")).unwrap();
        assert!(m.contains(r"Hdd:\Apps\My App"), "{m}");

        let mut pkg = vec![0u8; 0x5000];
        pkg[..4].copy_from_slice(b"LIVE");
        put32(&mut pkg, 0x344, 0x0008_0000);
        put32(&mut pkg, 0x360, 0xC0DE_9999);
        pkg[0x411..0x415].copy_from_slice(b"\0H\0i");
        let p = t.join("PKG");
        std::fs::write(&p, &pkg).unwrap();
        assert_eq!(add_app(&img, &p).unwrap(), "Hi added. Look for it with the games.");
        assert_eq!(add_app(&img, &p).unwrap(), "Hi is already on the hard disk.");

        // more entries than a directory's first cluster holds
        let mut d = Fatx::open(&img).unwrap();
        for i in 0..300 {
            assert!(d.add_file(&empty, &format!(r"Many\f{i}")).unwrap());
        }
        assert!(d.add_file(&p, "bad:name").is_err());
        d.finish().unwrap();

        let mut d = Fatx::open(&img).unwrap();
        assert_eq!(read(&mut d, r"apps\my app\DEFAULT.xex").unwrap()[..xex.len()], xex[..]);
        assert!(read(&mut d, r"Apps\My App\sub\empty.txt").is_some());
        let b = read(&mut d, r"Content\0000000000000000\C0DE9999\00080000\PKG").unwrap();
        assert_eq!(b[..pkg.len()], pkg[..]);
        for i in 0..300 {
            assert!(read(&mut d, &format!(r"Many\f{i}")).is_some(), "f{i}");
        }
        drop(d);
        std::fs::remove_dir_all(&t).unwrap();
    }

    #[test]
    fn refuses_other_files() {
        let t = folder("other");
        std::fs::write(t.join("a.txt"), "notes").unwrap();
        std::fs::write(t.join("blank.img"), [0; 64]).unwrap();
        assert!(add_app(&t.join("blank.img"), &t.join("a.txt")).is_err());
        let e = Fatx::open(&t.join("blank.img")).err().unwrap();
        assert!(e.to_string().contains("not formatted"));
        std::fs::remove_dir_all(&t).unwrap();
    }

    /// Make an image for contrib/xbox360/x360hdd.py to check:
    /// AURORA_IMG (new), AURORA_APP
    #[test]
    #[ignore]
    fn real_disk() {
        let i = PathBuf::from(std::env::var("AURORA_IMG").unwrap());
        let a = PathBuf::from(std::env::var("AURORA_APP").unwrap());
        create(&i, DISK_SIZE).unwrap();
        println!("{}", add_app(&i, &a).unwrap());
    }
}
