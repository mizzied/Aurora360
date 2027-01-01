// The program's icon (an aurora over a ridge) and manifest, written as a
// .res file: no resource compiler or picture files needed.
//
// SPDX-License-Identifier: GPL-2.0-or-later

#[path = "src/sky.rs"]
#[allow(dead_code)]
mod sky;

const MANIFEST: &str = r#"<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <dependency><dependentAssembly>
    <assemblyIdentity type="win32" name="Microsoft.Windows.Common-Controls" version="6.0.0.0"
      processorArchitecture="*" publicKeyToken="6595b64144ccf1df" language="*"/>
  </dependentAssembly></dependency>
  <trustInfo xmlns="urn:schemas-microsoft-com:asm.v3"><security><requestedPrivileges>
    <requestedExecutionLevel level="asInvoker" uiAccess="false"/>
  </requestedPrivileges></security></trustInfo>
  <compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1"><application>
    <supportedOS Id="{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}"/>
  </application></compatibility>
  <application xmlns="urn:schemas-microsoft-com:asm.v3"><windowsSettings>
    <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2, PerMonitor</dpiAwareness>
    <longPathAware xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">true</longPathAware>
  </windowsSettings></application>
</assembly>
"#;

fn resource(out: &mut Vec<u8>, kind: u16, id: u16, data: &[u8]) {
    let mut w = |v: &[u8]| out.extend_from_slice(v);
    w(&(data.len() as u32).to_le_bytes());
    w(&32u32.to_le_bytes());
    for v in [0xFFFF, kind, 0xFFFF, id] {
        w(&v.to_le_bytes());
    }
    w(&[0; 4]); // data version
    w(&0x1030u16.to_le_bytes());
    w(&0x409u16.to_le_bytes());
    w(&[0; 8]);
    w(data);
    while out.len() % 4 != 0 {
        out.push(0);
    }
}

/// a 32-bit icon picture: a rounded square of sky
fn icon(n: usize) -> Vec<u8> {
    let mut b = Vec::new();
    for v in [40, n as u32, 2 * n as u32, 1 | 32 << 16, 0, 0, 0, 0, 0, 0] {
        b.extend_from_slice(&v.to_le_bytes());
    }
    let size = n as f32;
    for y in (0..n).rev() {
        for x in 0..n {
            let (u, v) = ((x as f32 + 0.5) / size, (y as f32 + 0.5) / size);
            let ridge = 0.80 - 0.13 * (1.0 - (u - 0.66).abs() * 3.2).max(0.0)
                - 0.07 * (1.0 - (u - 0.24).abs() * 4.0).max(0.0);
            let c = if v > ridge { [0.03, 0.06, 0.11] } else { sky::icon_colour(u, v) };
            // distance to the rounded square's edge
            let d = |t: f32| ((t - 0.5).abs() - 0.28).max(0.0);
            let edge = 0.22 - d(u).hypot(d(v));
            let a = (edge * size + 0.5).clamp(0.0, 1.0);
            for k in [2, 1, 0] {
                b.push((c[k] * 255.0) as u8);
            }
            b.push((a * 255.0) as u8);
        }
    }
    b.resize(b.len() + n.div_ceil(32) * 4 * n, 0); // the unused mask
    b
}

fn main() {
    println!("cargo:rerun-if-changed=build.rs");
    println!("cargo:rerun-if-changed=src/sky.rs");
    let mut res = Vec::new();
    res.extend_from_slice(&[0, 0, 0, 0, 32, 0, 0, 0, 0xFF, 0xFF, 0, 0, 0xFF, 0xFF, 0, 0]);
    res.resize(32, 0);
    let sizes = [16usize, 20, 24, 32, 40, 48, 64];
    let mut group = Vec::new();
    for v in [0, 1, sizes.len() as u16] {
        group.extend_from_slice(&v.to_le_bytes());
    }
    for (i, &n) in sizes.iter().enumerate() {
        let b = icon(n);
        resource(&mut res, 3, i as u16 + 1, &b);
        group.extend_from_slice(&[n as u8, n as u8, 0, 0, 1, 0, 32, 0]);
        group.extend_from_slice(&(b.len() as u32).to_le_bytes());
        group.extend_from_slice(&(i as u16 + 1).to_le_bytes());
    }
    resource(&mut res, 14, 1, &group);
    resource(&mut res, 24, 1, MANIFEST.as_bytes());
    let f = std::path::Path::new(&std::env::var("OUT_DIR").unwrap()).join("launcher.res");
    std::fs::write(&f, res).unwrap();
    println!("cargo:rustc-link-arg-bins={}", f.display());
    println!("cargo:rustc-link-arg-bins=/MANIFEST:NO");
}
