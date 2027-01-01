// The aurora: a small picture, drawn enlarged and smoothed.
//
// SPDX-License-Identifier: GPL-2.0-or-later

pub const W: usize = 320;
pub const H: usize = 64;

type Rgb = [f32; 3];

const GREEN: Rgb = [0.10, 1.00, 0.52];
const TEAL: Rgb = [0.05, 0.72, 0.85];
const VIOLET: Rgb = [0.50, 0.24, 0.95];

fn mix(a: Rgb, b: Rgb, t: f32) -> Rgb {
    std::array::from_fn(|i| a[i] + (b[i] - a[i]) * t)
}

fn smooth(t: f32) -> f32 {
    let t = t.clamp(0.0, 1.0);
    t * t * (3.0 - 2.0 * t)
}

fn hash(i: i32) -> f32 {
    let mut h = (i as u32).wrapping_mul(0x9E37_79B1) ^ 0x5BD1_E995;
    h = (h ^ h >> 15).wrapping_mul(0x85EB_CA6B);
    h = (h ^ h >> 13).wrapping_mul(0xC2B2_AE35);
    ((h ^ h >> 16) & 0xFFFF) as f32 / 65535.0
}

/// smooth noise, 0 to 1
pub fn noise(x: f32) -> f32 {
    let i = x.floor();
    let (a, b) = (hash(i as i32), hash(i as i32 + 1));
    a + (b - a) * smooth(x - i)
}

/// One curtain of light at one place: where its lower edge is, how tall
/// it stands and how bright it is.
struct Ray {
    base: f32,
    tall: f32,
    light: f32,
}

fn ray(layer: usize, x: f32, t: f32) -> Ray {
    let l = layer as f32;
    let drift = x * (1.0 + 0.25 * l) + 7.3 * l + t * (0.020 - 0.013 * l);
    let fold = 0.10 * (drift * 5.1 + t * 0.11).sin() + 0.05 * (drift * 11.7 - t * 0.17).sin();
    let fine = noise(drift * 46.0 + t * 0.35);
    let wide = noise(drift * 6.5 - t * 0.09 + 31.0 * l);
    Ray {
        base: 0.80 - 0.17 * l + fold,
        tall: 0.34 + 0.30 * wide + 0.10 * fine,
        light: (0.30 + 0.70 * fine) * smooth(wide * 1.5 - 0.15) * (1.15 - 0.28 * l),
    }
}

/// the night sky behind it, y from 0 (top) to 1
fn night(y: f32) -> Rgb {
    mix([0.014, 0.028, 0.072], [0.030, 0.085, 0.130], y)
}

fn add(c: &mut Rgb, r: &Ray, y: f32) {
    let up = (r.base - y) / r.tall;
    // a crisp lower edge, a long fade upwards
    let glow = if up < 0.0 { (-(up * 9.0).powi(2)).exp() } else { (-up * 2.3).exp() };
    let hue = if up < 0.45 {
        mix(GREEN, TEAL, (up / 0.45).max(0.0))
    } else {
        mix(TEAL, VIOLET, ((up - 0.45) / 0.6).min(1.0))
    };
    for i in 0..3 {
        c[i] += hue[i] * glow * r.light;
    }
}

/// The sky t seconds in, as BGRA pixels.  It is darker on the left, where
/// the title is.
pub fn render(t: f32, px: &mut [u8]) {
    for x in 0..W {
        let u = (x as f32 + 0.5) / W as f32;
        let dim = 0.22 + 0.78 * smooth(u * 1.7 - 0.25);
        let rays: [Ray; 3] = std::array::from_fn(|l| {
            let mut r = ray(l, u, t);
            r.light *= dim;
            r
        });
        for y in 0..H {
            let v = (y as f32 + 0.5) / H as f32;
            let mut c = [0.0; 3];
            for r in &rays {
                add(&mut c, r, v);
            }
            let n = night(v);
            let p = &mut px[(y * W + x) * 4..][..4];
            for k in 0..3 {
                let light = n[2 - k] + (1.0 - (-c[2 - k]).exp()) * (1.0 - n[2 - k]);
                p[k] = (light * 255.0 + 0.5) as u8;
            }
            p[3] = 255;
        }
    }
}

/// for the program's icon (build.rs): one broad curtain
#[allow(dead_code)]
pub fn icon_colour(x: f32, y: f32) -> Rgb {
    let mut c = [0.0; 3];
    for (base, light, k) in [(0.64, 1.5, 5.0), (0.42, 0.7, 7.5)] {
        let fold = 0.09 * (x * k + 0.6).sin();
        let r = Ray { base: base + fold, tall: 0.50, light: light * (0.45 + 0.55 * noise(x * 7.0 + k)) };
        add(&mut c, &r, y);
    }
    let n = night(y);
    std::array::from_fn(|i| n[i] + (1.0 - (-c[i]).exp()) * (1.0 - n[i]))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn moves_and_stays_dark_behind_the_title() {
        let (mut a, mut b) = (vec![0; W * H * 4], vec![0; W * H * 4]);
        let light = |p: &[u8], x0: usize, x1: usize| {
            let l = (0..H).flat_map(|y| (x0..x1).map(move |x| (y * W + x) * 4));
            let s: u32 = l.map(|i| p[i] as u32 + p[i + 1] as u32 + p[i + 2] as u32).sum();
            s as f32 / ((x1 - x0) * H * 3) as f32
        };
        let (mut left, mut right) = (0.0, 0.0);
        for t in 0..60 {
            render(t as f32 * 10.0, &mut a);
            left += light(&a, 0, W / 3) / 60.0;
            right += light(&a, W / 2, W) / 60.0;
            assert!(a.chunks_exact(4).all(|p| p[3] == 255));
        }
        println!("light: left {left:.0}, right {right:.0}");
        assert!(left < 45.0 && right > left * 1.5 && right < 150.0);
        render(600.0, &mut a);
        render(601.0, &mut b);
        assert_ne!(a, b);
        // no jumps from one frame to the next
        render(600.033, &mut b);
        assert!(a.iter().zip(&b).all(|(a, b)| a.abs_diff(*b) < 12));
    }
}
