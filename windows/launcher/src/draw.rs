// Drawing: shapes with Direct2D on the CPU (the graphics card is left to
// the emulator and to games), text with GDI, both off-screen first.
//
// SPDX-License-Identifier: GPL-2.0-or-later

use crate::sky;
use windows::core::{Result, PCWSTR};
use windows::Win32::Foundation::{COLORREF, RECT};
use windows::Win32::Graphics::Direct2D::Common::*;
use windows::Win32::Graphics::Direct2D::*;
use windows::Win32::Graphics::Dxgi::Common::DXGI_FORMAT_B8G8R8A8_UNORM;
use windows::Win32::Graphics::Gdi::*;
use windows_numerics::{Matrix3x2, Vector2};

pub const PANEL: u32 = 0x0A1220;
pub const FIELD: u32 = 0x121D30;
pub const BORDER: u32 = 0x2A3B57;
pub const HOT: u32 = 0x46628A;
pub const TEXT: u32 = 0xE8EFF8;
pub const DIM: u32 = 0x93A6BD;
pub const AURORA: u32 = 0x5BE49B;
pub const TEAL: u32 = 0x38C6D9;
pub const ERROR: u32 = 0xFF9A90;

pub fn wide(s: &str) -> Vec<u16> {
    s.encode_utf16().chain([0]).collect()
}

pub fn gdi(c: u32) -> COLORREF {
    COLORREF(c.swap_bytes() >> 8)
}

pub fn colour(c: u32, a: f32) -> D2D1_COLOR_F {
    let f = |s: u32| (c >> s & 255) as f32 / 255.0;
    D2D1_COLOR_F { r: f(16), g: f(8), b: f(0), a }
}

pub fn at(x: f32, y: f32) -> Vector2 {
    Vector2 { X: x, Y: y }
}

pub fn rect(x: f32, y: f32, w: f32, h: f32) -> D2D_RECT_F {
    D2D_RECT_F { left: x, top: y, right: x + w, bottom: y + h }
}

fn round(r: D2D_RECT_F, radius: f32) -> D2D1_ROUNDED_RECT {
    D2D1_ROUNDED_RECT { rect: r, radiusX: radius, radiusY: radius }
}

/// what the shapes are drawn with; positions are in 1/96 inch
pub struct Pen<'a> {
    rt: &'a ID2D1RenderTarget,
}

// SAFETY, for all of it: plain calls on a live render target between
// BeginDraw and EndDraw, with pointers to values that outlive each call
impl Pen<'_> {
    pub fn brush(&self, c: D2D1_COLOR_F) -> Result<ID2D1SolidColorBrush> {
        unsafe { self.rt.CreateSolidColorBrush(&c, None) }
    }

    pub fn clear(&self, c: u32) {
        unsafe { self.rt.Clear(Some(&colour(c, 1.0))) }
    }

    pub fn fill(&self, r: D2D_RECT_F, radius: f32, c: D2D1_COLOR_F) -> Result<()> {
        unsafe { self.rt.FillRoundedRectangle(&round(r, radius), &self.brush(c)?) };
        Ok(())
    }

    pub fn frame(&self, r: D2D_RECT_F, radius: f32, width: f32, c: D2D1_COLOR_F) -> Result<()> {
        unsafe { self.rt.DrawRoundedRectangle(&round(r, radius), &self.brush(c)?, width, None) };
        Ok(())
    }

    pub fn dot(&self, p: Vector2, r: f32, c: D2D1_COLOR_F) -> Result<()> {
        let e = D2D1_ELLIPSE { point: p, radiusX: r, radiusY: r };
        unsafe { self.rt.FillEllipse(&e, &self.brush(c)?) };
        Ok(())
    }

    pub fn ring(&self, p: Vector2, r: f32, c: D2D1_COLOR_F) -> Result<()> {
        let e = D2D1_ELLIPSE { point: p, radiusX: r, radiusY: r };
        unsafe { self.rt.DrawEllipse(&e, &self.brush(c)?, 1.0, None) };
        Ok(())
    }

    pub fn tick(&self, x: f32, y: f32, c: D2D1_COLOR_F) -> Result<()> {
        let b = self.brush(c)?;
        unsafe {
            self.rt.DrawLine(at(x + 3.5, y + 8.0), at(x + 6.8, y + 11.3), &b, 2.0, None);
            self.rt.DrawLine(at(x + 6.2, y + 11.3), at(x + 12.3, y + 4.8), &b, 2.0, None);
        }
        Ok(())
    }

    /// the colours of an aurora, from left to right
    pub fn glow(&self, r: D2D_RECT_F, radius: f32) -> Result<()> {
        let stop = |position, c| D2D1_GRADIENT_STOP { position, color: colour(c, 1.0) };
        unsafe {
            let stops = self.rt.CreateGradientStopCollection(
                &[stop(0.0, AURORA), stop(1.0, TEAL)],
                D2D1_GAMMA_2_2,
                D2D1_EXTEND_MODE_CLAMP,
            )?;
            let line = D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES {
                startPoint: at(r.left, r.top),
                endPoint: at(r.right, r.bottom),
            };
            let b = self.rt.CreateLinearGradientBrush(&line, None, &stops)?;
            self.rt.FillRoundedRectangle(&round(r, radius), &b);
        }
        Ok(())
    }

    /// the aurora t seconds in, over two ridges; the nearer one is the panel
    pub fn sky(&self, w: f32, h: f32, t: f32) -> Result<()> {
        let mut px = vec![0u8; sky::W * sky::H * 4];
        sky::render(t, &mut px);
        let size = D2D_SIZE_U { width: sky::W as u32, height: sky::H as u32 };
        let kind = D2D1_BITMAP_PROPERTIES {
            pixelFormat: D2D1_PIXEL_FORMAT {
                format: DXGI_FORMAT_B8G8R8A8_UNORM,
                alphaMode: D2D1_ALPHA_MODE_IGNORE,
            },
            dpiX: 96.0,
            dpiY: 96.0,
        };
        unsafe {
            let pitch = sky::W as u32 * 4;
            let b = self.rt.CreateBitmap(size, Some(px.as_ptr() as _), pitch, &kind)?;
            let all = rect(0.0, 0.0, w, h);
            let smooth = D2D1_BITMAP_INTERPOLATION_MODE_LINEAR;
            self.rt.DrawBitmap(&b, Some(&all), 1.0, smooth, None);
        }
        for i in 0..70 {
            let r = |k: i32| sky::noise((i * 7 + k) as f32);
            let twinkle = 0.75 + 0.25 * (t * (0.5 + r(4)) + 6.3 * r(5)).sin();
            let y = r(1) * h * 0.72;
            let light = (0.15 + 0.60 * r(3) * r(3)) * twinkle * (1.0 - y / h);
            self.dot(at(r(0) * w, y), 0.55 + 0.55 * r(2), colour(0xFFFFFF, light))?;
        }
        let far = |x: f32| 15.0 + 15.0 * sky::noise(x / 92.0 + 3.0) + 4.0 * sky::noise(x / 21.0);
        let near = |x: f32| 3.0 + 13.0 * sky::noise(x / 74.0 + 9.0) + 3.0 * sky::noise(x / 17.0);
        self.ridge(w, h, &far, 0x0B1A2B)?;
        self.ridge(w, h, &near, PANEL)
    }

    fn ridge(&self, w: f32, h: f32, height: &dyn Fn(f32) -> f32, c: u32) -> Result<()> {
        unsafe {
            let path = self.rt.GetFactory()?.CreatePathGeometry()?;
            let s = path.Open()?;
            s.BeginFigure(at(0.0, h + 1.0), D2D1_FIGURE_BEGIN_FILLED);
            for i in 0..=(w / 4.0) as i32 {
                let x = i as f32 * 4.0;
                s.AddLine(at(x, h - height(x)));
            }
            s.AddLine(at(w, h + 1.0));
            s.EndFigure(D2D1_FIGURE_END_CLOSED);
            s.Close()?;
            self.rt.FillGeometry(&path, &self.brush(colour(c, 1.0))?, None);
        }
        Ok(())
    }
}

/// An off-screen picture and the means to draw on it.
pub struct Canvas {
    rt: ID2D1DCRenderTarget,
    pub dc: HDC,
    bitmap: HBITMAP,
    size: (i32, i32),
}

impl Canvas {
    pub fn new() -> Result<Canvas> {
        let kind = D2D1_RENDER_TARGET_PROPERTIES {
            r#type: D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            pixelFormat: D2D1_PIXEL_FORMAT {
                format: DXGI_FORMAT_B8G8R8A8_UNORM,
                alphaMode: D2D1_ALPHA_MODE_IGNORE,
            },
            dpiX: 96.0,
            dpiY: 96.0,
            ..Default::default()
        };
        // SAFETY: kind outlives the call; the target keeps its factory
        unsafe {
            let f: ID2D1Factory = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, None)?;
            let rt = f.CreateDCRenderTarget(&kind)?;
            let dc = CreateCompatibleDC(None);
            SetBkMode(dc, TRANSPARENT);
            Ok(Canvas { rt, dc, bitmap: HBITMAP::default(), size: (0, 0) })
        }
    }

    fn grow(&mut self, w: i32, h: i32) -> Result<()> {
        if w <= self.size.0 && h <= self.size.1 {
            return Ok(());
        }
        let (w, h) = (w.max(self.size.0), h.max(self.size.1));
        let info = BITMAPINFO {
            bmiHeader: BITMAPINFOHEADER {
                biSize: size_of::<BITMAPINFOHEADER>() as u32,
                biWidth: w,
                biHeight: -h,
                biPlanes: 1,
                biBitCount: 32,
                ..Default::default()
            },
            ..Default::default()
        };
        // SAFETY: the old bitmap is deselected before it is deleted
        unsafe {
            let mut bits = std::ptr::null_mut();
            let b = CreateDIBSection(None, &info, DIB_RGB_COLORS, &mut bits, None, 0)?;
            SelectObject(self.dc, b.into());
            let _ = DeleteObject(self.bitmap.into());
            self.bitmap = b;
        }
        self.size = (w, h);
        Ok(())
    }

    /// Draw the part r of a window: shapes, then text (in pixels), then
    /// copy the result to the window.
    pub fn draw(
        &mut self,
        to: HDC,
        r: RECT,
        scale: f32,
        shapes: impl FnOnce(&Pen) -> Result<()>,
        text: impl FnOnce(HDC),
    ) -> Result<()> {
        let (w, h) = (r.right - r.left, r.bottom - r.top);
        if w <= 0 || h <= 0 {
            return Ok(());
        }
        self.grow(w, h)?;
        // SAFETY: self.dc holds a bitmap of at least w by h
        unsafe {
            self.rt.BindDC(self.dc, &RECT { left: 0, top: 0, right: w, bottom: h })?;
            self.rt.BeginDraw();
            self.rt.SetTransform(&Matrix3x2 {
                M11: scale,
                M12: 0.0,
                M21: 0.0,
                M22: scale,
                M31: -r.left as f32,
                M32: -r.top as f32,
            });
            let drawn = shapes(&Pen { rt: &self.rt });
            self.rt.EndDraw(None, None)?;
            drawn?;
            let _ = SetViewportOrgEx(self.dc, -r.left, -r.top, None);
            text(self.dc);
            let _ = SetViewportOrgEx(self.dc, 0, 0, None);
            BitBlt(to, r.left, r.top, w, h, Some(self.dc), 0, 0, SRCCOPY)
        }
    }
}

pub fn font(height: f32, weight: u32, face: &str) -> HFONT {
    let face = wide(face);
    // SAFETY: face is zero-terminated and outlives the call
    unsafe {
        CreateFontW(
            -height.round() as i32,
            0,
            0,
            0,
            weight as i32,
            0,
            0,
            0,
            DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS,
            CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY,
            0,
            PCWSTR(face.as_ptr()),
        )
    }
}

pub fn text(dc: HDC, f: HFONT, s: &str, mut r: RECT, c: u32, how: DRAW_TEXT_FORMAT) {
    let mut s: Vec<u16> = s.encode_utf16().collect();
    // SAFETY: the font stays alive; s and r outlive the calls
    unsafe {
        SelectObject(dc, f.into());
        SetTextColor(dc, gdi(c));
        DrawTextW(dc, &mut s, &mut r, how);
    }
}

pub fn text_width(dc: HDC, f: HFONT, s: &str) -> i32 {
    let s: Vec<u16> = s.replace('&', "").encode_utf16().collect();
    let mut size = Default::default();
    // SAFETY: as above
    unsafe {
        SelectObject(dc, f.into());
        let _ = GetTextExtentPoint32W(dc, &s, &mut size);
    }
    size.cx
}
