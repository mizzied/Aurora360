// What the window holds, where it is kept, and the command line made from
// it.  Keys are stored only if "Remember" is ticked, encrypted for this
// Windows user (DPAPI).
//
// SPDX-License-Identifier: GPL-2.0-or-later

use crate::nand;
use std::io;
use std::path::{Path, PathBuf};
use windows::core::PCWSTR;
use windows::Win32::Foundation::{LocalFree, HLOCAL};
use windows::Win32::Security::Cryptography::{
    CryptProtectData, CryptUnprotectData, CRYPTPROTECT_UI_FORBIDDEN, CRYPT_INTEGER_BLOB,
};

#[derive(Clone, PartialEq, Debug)]
pub struct Settings {
    pub nand: String,
    pub cpu_key: String,
    pub onebl: String,
    pub patches: String,
    pub hdd: String,
    pub remember: bool,
    pub gpu: bool,
    /// X360_D3D12_SCALE, 1 to 3
    pub scale: u8,
    pub skip_anim: bool,
    pub full_screen: bool,
    pub network: bool,
}

impl Default for Settings {
    fn default() -> Self {
        Settings {
            nand: String::new(),
            cpu_key: String::new(),
            onebl: String::new(),
            patches: String::new(),
            hdd: String::new(),
            remember: true,
            gpu: true,
            scale: 1,
            skip_anim: false,
            full_screen: false,
            network: false,
        }
    }
}

/// %LOCALAPPDATA%\Aurora360, or AURORA360_HOME
pub fn home() -> PathBuf {
    match std::env::var_os("AURORA360_HOME") {
        Some(h) if !h.is_empty() => h.into(),
        _ => PathBuf::from(std::env::var_os("LOCALAPPDATA").unwrap_or_default()).join("Aurora360"),
    }
}

impl Settings {
    pub fn load() -> Settings {
        std::fs::read_to_string(home().join("launcher.ini"))
            .map_or_else(|_| Settings::default(), |t| Settings::parse(&t))
    }

    fn parse(text: &str) -> Settings {
        let get = |k: &str| {
            text.trim_start_matches('\u{feff}')
                .lines()
                .filter_map(|l| l.split_once('='))
                .find(|(n, _)| *n == k)
                .map_or("", |(_, v)| v)
        };
        let flag = |k: &str, d: bool| match get(k) {
            "" => d,
            v => v == "True",
        };
        let text = |k: &str| get(k).to_string();
        Settings {
            nand: text("nand"),
            patches: text("patches"),
            hdd: text("hdd"),
            remember: flag("remember", true),
            gpu: flag("gpu", true),
            scale: get("scale").parse().ok().filter(|n| (1..=3).contains(n)).unwrap_or(1),
            skip_anim: flag("skipanim", false),
            full_screen: flag("fullscreen", false),
            network: flag("network", false),
            cpu_key: unprotect(get("cpukey")),
            onebl: unprotect(get("onebl")),
        }
    }

    fn format(&self) -> String {
        let flag = |b| if b { "True" } else { "False" };
        let key = |k: &str| if self.remember { protect(k) } else { String::new() };
        format!(
            "nand={}\r\npatches={}\r\nhdd={}\r\nremember={}\r\ngpu={}\r\nscale={}\r\n\
             skipanim={}\r\nfullscreen={}\r\nnetwork={}\r\ncpukey={}\r\nonebl={}\r\n",
            self.nand,
            self.patches,
            self.hdd,
            flag(self.remember),
            flag(self.gpu),
            self.scale,
            flag(self.skip_anim),
            flag(self.full_screen),
            flag(self.network),
            key(&self.cpu_key),
            key(&self.onebl)
        )
    }

    pub fn save(&self) -> io::Result<()> {
        std::fs::create_dir_all(home())?;
        std::fs::write(home().join("launcher.ini"), self.format())
    }

    /// Aurora360.exe's arguments
    pub fn arguments(&self, nand_copy: &Path, serial_log: &Path) -> Vec<String> {
        // a value inside a QEMU option list: commas are doubled
        let opt = |s: &str| s.replace(',', ",,");
        let path = |p: &Path| opt(&p.to_string_lossy());
        let mut m = format!(
            "xbox360,nand={},onebl-key={},cpu-key={},rsa-bypass=on",
            path(nand_copy),
            self.onebl,
            self.cpu_key
        );
        if !self.patches.is_empty() {
            m += &format!(",glitch=on,rgh-patches={}", opt(&self.patches));
        }
        if self.skip_anim {
            m += ",skip-bootanim=on";
        }
        let serial = format!("file:{}", path(serial_log));
        let mut a = vec![
            "-M", &m, "-display", "sdl", "-monitor", "none", "-serial", &serial,
        ];
        if self.full_screen {
            a.push("-full-screen");
        }
        let drive = format!("if=none,id=x360hdd,format=raw,file={}", opt(&self.hdd));
        if !self.hdd.is_empty() {
            a.extend(["-drive", &drive]);
        }
        if self.network {
            a.extend(["-netdev", "user,id=n0", "-net", "nic,netdev=n0,model=xbox360-enet"]);
        } else {
            a.extend(["-net", "none"]);
        }
        a.into_iter().map(String::from).collect()
    }
}

/// The console's own copy of a dump, named after its contents.
pub fn working_copy(dump: &Path) -> io::Result<PathBuf> {
    let id: String = nand::sha256(&std::fs::read(dump)?)[..6]
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect();
    Ok(home().join("nand").join(id + ".bin"))
}

fn crypt(data: &[u8], protect: bool) -> Option<Vec<u8>> {
    let src = CRYPT_INTEGER_BLOB { cbData: data.len() as u32, pbData: data.as_ptr() as *mut u8 };
    let mut out = CRYPT_INTEGER_BLOB::default();
    // SAFETY: src points into data; on success out is ours to copy and free
    unsafe {
        if protect {
            let name = PCWSTR::null();
            CryptProtectData(&src, name, None, None, None, CRYPTPROTECT_UI_FORBIDDEN, &mut out)
        } else {
            CryptUnprotectData(&src, None, None, None, None, CRYPTPROTECT_UI_FORBIDDEN, &mut out)
        }
        .ok()?;
        let v = std::slice::from_raw_parts(out.pbData, out.cbData as usize).to_vec();
        LocalFree(Some(HLOCAL(out.pbData as _)));
        Some(v)
    }
}

fn protect(s: &str) -> String {
    match s {
        "" => String::new(),
        _ => crypt(s.as_bytes(), true).map_or_else(String::new, |v| base64(&v)),
    }
}

/// empty for another user's or PC's file
fn unprotect(s: &str) -> String {
    unbase64(s)
        .filter(|v| !v.is_empty())
        .and_then(|v| crypt(&v, false))
        .and_then(|v| String::from_utf8(v).ok())
        .unwrap_or_default()
}

const B64: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

fn base64(d: &[u8]) -> String {
    let mut s = String::new();
    for c in d.chunks(3) {
        let v = c.iter().fold(0u32, |v, &b| v << 8 | b as u32) << (8 * (3 - c.len()));
        for i in 0..4 {
            s.push(if i <= c.len() { B64[(v >> (18 - 6 * i)) as usize & 63] as char } else { '=' });
        }
    }
    s
}

fn unbase64(s: &str) -> Option<Vec<u8>> {
    let s = s.trim().trim_end_matches('=');
    let (mut out, mut v, mut bits) = (Vec::new(), 0u32, 0);
    for c in s.bytes() {
        v = v << 6 | B64.iter().position(|&b| b == c)? as u32;
        bits += 6;
        if bits >= 8 {
            bits -= 8;
            out.push((v >> bits) as u8);
        }
    }
    Some(out)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sample() -> Settings {
        Settings {
            nand: r"C:\a=b\n.bin".into(),
            cpu_key: "A".repeat(32),
            onebl: "B".repeat(32),
            patches: r#"C:\a, b\p.bin"#.into(),
            hdd: r"C:\d\h.img".into(),
            scale: 3,
            skip_anim: true,
            full_screen: true,
            ..Settings::default()
        }
    }

    #[test]
    fn base64_matches_rfc4648() {
        for (a, b) in [("", ""), ("f", "Zg=="), ("fo", "Zm8="), ("foo", "Zm9v"), ("foobar", "Zm9vYmFy")] {
            assert_eq!(base64(a.as_bytes()), b);
            assert_eq!(unbase64(b).unwrap(), a.as_bytes());
        }
        assert!(unbase64("a!b").is_none());
    }

    #[test]
    fn round_trip() {
        let mut s = sample();
        let t = s.format();
        assert!(!t.contains("AAAAAAAA") && !t.contains("BBBBBBBB"));
        assert_eq!(Settings::parse(&t), s);
        s.remember = false;
        let l = Settings::parse(&s.format());
        assert!(l.cpu_key.is_empty() && l.onebl.is_empty() && l.nand == s.nand);
        assert_eq!(Settings::parse(""), Settings::default());
        // out of range, or not a number
        for (t, n) in [("2", 2), ("0", 1), ("4", 1), ("-1", 1), ("300", 1), ("x", 1)] {
            assert_eq!(Settings::parse(&format!("scale={t}\r\n")).scale, n);
        }
    }

    #[test]
    fn arguments() {
        let s = sample();
        let a = s.arguments(Path::new(r"C:\n, 1\c.bin"), Path::new(r"C:\l\c.log"));
        assert_eq!(
            a[1],
            format!(
                r"xbox360,nand=C:\n,, 1\c.bin,onebl-key={},cpu-key={},rsa-bypass=on,glitch=on,rgh-patches=C:\a,, b\p.bin,skip-bootanim=on",
                s.onebl, s.cpu_key
            )
        );
        assert!(a.contains(&r"if=none,id=x360hdd,format=raw,file=C:\d\h.img".to_string()));
        assert!(a.contains(&"-full-screen".to_string()));
        // offline unless asked for
        assert_eq!(a[a.len() - 2..], ["-net", "none"]);
        assert!(!a.iter().any(|x| x.contains("user")));
    }
}
