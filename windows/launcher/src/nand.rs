// What the launcher reads from a NAND dump, and whether the keys open it.
//
// SPDX-License-Identifier: GPL-2.0-or-later

use std::path::{Path, PathBuf};
use windows::Win32::Security::Cryptography::{
    BCryptHash, BCRYPT_ALG_HANDLE, BCRYPT_HMAC_SHA1_ALG_HANDLE, BCRYPT_SHA256_ALG_HANDLE,
};

pub struct Nand {
    pub console: &'static str,
    /// 0: not found
    pub dashboard: u16,
    /// xeBuild's patch file for it
    patch_name: Option<String>,
    /// without the spare areas
    data: Vec<u8>,
}

fn u32be(b: &[u8], o: usize) -> u32 {
    b.get(o..o + 4)
        .map_or(0, |s| u32::from_be_bytes([s[0], s[1], s[2], s[3]]))
}

fn u16be(b: &[u8], o: usize) -> u16 {
    b.get(o..o + 2)
        .map_or(0, |s| u16::from_be_bytes([s[0], s[1]]))
}

fn has_magic(b: &[u8], o: usize, magic: &[u8; 2]) -> bool {
    b.len() > o.saturating_add(0x20) && b[o..o + 2] == magic[..]
}

impl Nand {
    pub fn read(path: &Path) -> Result<Nand, String> {
        let len = std::fs::metadata(path).map_err(|e| e.to_string())?.len();
        if !(1 << 20..=600 << 20).contains(&len) {
            return Err("This file is not the size of a NAND dump.".into());
        }
        Nand::parse(std::fs::read(path).map_err(|e| e.to_string())?)
    }

    fn parse(raw: Vec<u8>) -> Result<Nand, String> {
        let pages = raw.len() / 0x210;
        let data = if raw.len() % 0x210 == 0 && pages.is_power_of_two() {
            raw.chunks_exact(0x210).flat_map(|p| &p[..0x200]).copied().collect()
        } else {
            raw
        };
        if u16be(&data, 0) != 0xFF4F {
            return Err("This is not an Xbox 360 NAND dump.".into());
        }
        let (cb, cf) = (u32be(&data, 8) as usize, u32be(&data, 0xc) as usize);
        let build = if has_magic(&data, cb, b"CB") { u16be(&data, cb + 2) } else { 0 };
        let (console, board) = if data.len() > 16 << 20 {
            ("Jasper", Some("jasper"))
        } else if build >= 13121 {
            ("Corona", Some("corona"))
        } else if build >= 9188 {
            ("Trinity (not supported yet)", None)
        } else if build != 0 {
            ("Falcon or Jasper", Some("falcon"))
        } else {
            ("unknown console", None)
        };
        // the version of the update
        let dashboard = if has_magic(&data, cf, b"CF") { u16be(&data, cf + 0x14) } else { 0 };
        Ok(Nand {
            console,
            dashboard,
            patch_name: board.map(|b| format!("patches_g2{b}.bin")),
            data,
        })
    }

    pub fn describe(&self) -> String {
        match self.dashboard {
            0 => self.console.into(),
            v => format!("{}, dashboard {v}", self.console),
        }
    }

    /// Do the keys open this dump's bootloaders?  Ok: yes, or this kind of
    /// dump cannot be checked here.
    pub fn check_keys(&self, onebl: &[u8; 16], cpu: &[u8; 16]) -> Result<(), BadKey> {
        let d = &self.data;
        let a = u32be(d, 8) as usize;
        if !has_magic(d, a, b"CB") {
            return Ok(());
        }
        let asize = u32be(d, a + 0xc) as usize;
        if !(0x100..=0x10000).contains(&asize) || a + asize > d.len() {
            return Ok(());
        }
        let mut cba = d[a..a + asize].to_vec();
        let akey = hmac(onebl, &cba[16..32]);
        rc4(&akey, &mut cba[0x20..]);
        if !looks_like_code(&cba) {
            return Err(BadKey::OneBl);
        }
        let b = a + ((asize + 15) & !15);
        if !has_magic(d, b, b"CB") {
            return Ok(()); // a single CB: no CPU key in it
        }
        let bsize = (u32be(d, b + 0xc) as usize).saturating_add(15) & !15;
        if !(0x200..=0x20000).contains(&bsize) || b + bsize > d.len() {
            return Ok(());
        }
        // the newer key derivation, then the older one
        let newer = [&d[b + 16..b + 32], &cpu[..]].concat();
        let mut older = [&newer[..], &d[a..a + 16]].concat();
        older[38..40].fill(0);
        for msg in [newer, older] {
            let mut cbb = d[b..b + bsize].to_vec();
            rc4(&hmac(&akey, &msg), &mut cbb[0x20..]);
            if looks_like_code(&cbb) {
                return Ok(());
            }
        }
        Err(BadKey::Cpu)
    }
}

#[derive(Debug, PartialEq, Clone, Copy)]
pub enum BadKey {
    OneBl,
    Cpu,
}

impl BadKey {
    pub fn text(self) -> &'static str {
        match self {
            BadKey::OneBl => "The 1BL key does not open this NAND dump.",
            BadKey::Cpu => "The CPU key does not belong to this NAND dump.",
        }
    }
}

fn rc4(key: &[u8], d: &mut [u8]) {
    let mut s: [u8; 256] = std::array::from_fn(|i| i as u8);
    let mut j = 0u8;
    for i in 0..256 {
        j = j.wrapping_add(s[i]).wrapping_add(key[i % key.len()]);
        s.swap(i, j as usize);
    }
    let (mut i, mut j) = (0u8, 0u8);
    for b in d {
        i = i.wrapping_add(1);
        j = j.wrapping_add(s[i as usize]);
        s.swap(i as usize, j as usize);
        *b ^= s[s[i as usize].wrapping_add(s[j as usize]) as usize];
    }
}

/// Decrypted code has far more zero bytes than noise (1 in 256).
fn looks_like_code(d: &[u8]) -> bool {
    let d = d.get(0x140..).unwrap_or(&[]);
    d.iter().filter(|&&b| b == 0).count() * 32 > d.len()
}

fn hash<const N: usize>(alg: BCRYPT_ALG_HANDLE, key: Option<&[u8]>, msg: &[u8]) -> [u8; N] {
    let mut out = [0; N];
    // SAFETY: the slices outlive the call
    let r = unsafe { BCryptHash(alg, key, msg, &mut out) };
    assert!(r.is_ok(), "BCryptHash");
    out
}

/// the first 16 bytes of HMAC-SHA1
fn hmac(key: &[u8], msg: &[u8]) -> [u8; 16] {
    let h: [u8; 20] = hash(BCRYPT_HMAC_SHA1_ALG_HANDLE, Some(key), msg);
    h[..16].try_into().unwrap()
}

pub fn sha256(msg: &[u8]) -> [u8; 32] {
    hash(BCRYPT_SHA256_ALG_HANDLE, None, msg)
}

/// "0011-2233 ..." as it is copied from files and web pages
pub fn clean_key(s: &str) -> String {
    s.chars()
        .filter(|c| !c.is_whitespace() && *c != '-' && *c != '\u{feff}')
        .collect::<String>()
        .to_ascii_uppercase()
}

pub fn key_bytes(s: &str) -> Option<[u8; 16]> {
    if s.len() != 32 || !s.bytes().all(|c| c.is_ascii_hexdigit()) {
        return None;
    }
    let mut k = [0; 16];
    for (i, b) in k.iter_mut().enumerate() {
        *b = u8::from_str_radix(&s[i * 2..i * 2 + 2], 16).ok()?;
    }
    Some(k)
}

/// J-Runner keeps cpukey.txt beside the dump ...
pub fn find_cpu_key(nand: &Path) -> Option<String> {
    let k = clean_key(&std::fs::read_to_string(nand.parent()?.join("cpukey.txt")).ok()?);
    key_bytes(&k).map(|_| k)
}

/// ... and xeBuild's patches in a folder above it.
pub fn find_patches(nand: &Path, n: &Nand) -> Option<PathBuf> {
    let name = n.patch_name.as_ref().filter(|_| n.dashboard != 0)?;
    let full = std::path::absolute(nand).ok()?;
    full.ancestors()
        .skip(1)
        .take(3)
        .map(|d| d.join("xeBuild").join(n.dashboard.to_string()).join("bin").join(name))
        .find(|f| f.is_file())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn known_hashes() {
        // RFC 2202 test case 2, FIPS 180-2 "abc", RFC 6229-era RC4 "Key"/"Plaintext"
        assert_eq!(
            hmac(b"Jefe", b"what do ya want for nothing?")[..4],
            [0xef, 0xfc, 0xdf, 0x6a]
        );
        assert_eq!(sha256(b"abc")[..4], [0xba, 0x78, 0x16, 0xbf]);
        let mut d = *b"Plaintext";
        rc4(b"Key", &mut d);
        assert_eq!(d, [0xBB, 0xF3, 0x16, 0xE8, 0xD9, 0x40, 0xAF, 0x0A, 0xD3]);
    }

    #[test]
    fn keys() {
        assert_eq!(clean_key(" 0011-2233 44ab\r\n"), "0011223344AB");
        assert!(key_bytes("001122").is_none());
        assert!(key_bytes(&"G".repeat(32)).is_none());
        assert!(key_bytes(&"é".repeat(16)).is_none());
        assert_eq!(key_bytes(&"0F".repeat(16)), Some([15; 16]));
    }

    #[test]
    fn not_a_dump() {
        assert!(Nand::parse(vec![0; 16 << 20]).is_err());
        // the offsets point outside the file
        let mut d = vec![0xFF; 1 << 20];
        d[1] = 0x4F;
        let n = Nand::parse(d).unwrap();
        assert_eq!((n.console, n.dashboard), ("unknown console", 0));
        assert_eq!(n.check_keys(&[0; 16], &[0; 16]), Ok(()));
    }

    /// With a real dump: AURORA_NAND, AURORA_KEYS (a file: 1BL key, CPU key)
    #[test]
    #[ignore]
    fn real_dump() {
        let p = PathBuf::from(std::env::var("AURORA_NAND").unwrap());
        let keys = std::fs::read_to_string(std::env::var("AURORA_KEYS").unwrap()).unwrap();
        let k: Vec<_> = keys.lines().map(|l| key_bytes(&clean_key(l)).unwrap()).collect();
        let n = Nand::read(&p).unwrap();
        println!("{}", n.describe());
        assert!(n.check_keys(&k[0], &k[1]).is_ok());
        let (mut one, mut cpu) = (k[0], k[1]);
        one[15] ^= 128;
        cpu[3] ^= 1;
        assert!(n.check_keys(&k[0], &cpu) == Err(BadKey::Cpu));
        assert!(n.check_keys(&one, &k[1]) == Err(BadKey::OneBl));
        assert!(n.check_keys(&k[1], &k[0]) == Err(BadKey::OneBl));
        assert!(find_cpu_key(&p).is_some_and(|s| key_bytes(&s) == Some(k[1])));
        let f = find_patches(&p, &n).unwrap();
        println!("{}", f.file_name().unwrap().to_string_lossy());
    }
}
