// The window: an aurora over the fields.  The fields, buttons and labels
// are Windows' own controls, painted here, so that the keyboard, the
// clipboard and screen readers work as everywhere else.
//
// SPDX-License-Identifier: GPL-2.0-or-later

use crate::draw::{self, at, colour, rect, wide, Canvas};
use crate::nand::{self, BadKey, Nand};
use crate::settings::{self, Settings};
use crate::fatx;
use std::cell::{Cell, RefCell};
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::Instant;
use windows::core::{w, BOOL, PCWSTR, PWSTR};
use windows::Win32::Foundation::*;
use windows::Win32::Graphics::Dwm::*;
use windows::Win32::Graphics::Gdi::*;
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::UI::Controls::Dialogs::*;
use windows::Win32::UI::Controls::*;
use windows::Win32::UI::HiDpi::*;
use windows::Win32::UI::Input::KeyboardAndMouse::{EnableWindow, GetFocus, SetFocus};
use windows::Win32::UI::WindowsAndMessaging::*;

// The layout, in 1/96 inch
const W: i32 = 680;
const H: i32 = 618;
const SKY: i32 = 132;
const LEFT: i32 = 132;
const RIGHT: i32 = 652;
const BROWSE: i32 = 90;
const FIELD: i32 = 28;
const NAND_Y: i32 = 148;
const CPU_Y: i32 = 204;
const ONEBL_Y: i32 = 240;
const KEYS_Y: i32 = 272;
const PATCHES_Y: i32 = 304;
const HDD_Y: i32 = 360;
const LINKS_Y: i32 = 391;
const GPU_Y: i32 = 420;
const SCALE_Y: i32 = 448;
const CHECKS_Y: i32 = 476;
const BOTTOM_Y: i32 = 516;

const ENDED: u32 = WM_APP + 1;
const ADDED: u32 = WM_APP + 2;
const PLAY: usize = IDOK.0 as usize;
const DOTS: usize = 0x25CF;

// winuser.h
const SS_NOPREFIX: u32 = 0x80;
const SS_CENTERIMAGE: u32 = 0x200;
const SS_EDITCONTROL: u32 = 0x2000;

#[derive(Clone, Copy, PartialEq)]
enum Kind {
    Label,
    Note,
    Edit,
    Browse,
    Play,
    Check,
    Radio,
    Link,
}

struct Ui {
    window: HWND,
    controls: RefCell<Vec<(HWND, Kind)>>,
    nand: Cell<HWND>,
    note: Cell<HWND>,
    cpu: Cell<HWND>,
    onebl: Cell<HWND>,
    remember: Cell<HWND>,
    show: Cell<HWND>,
    patches: Cell<HWND>,
    hdd: Cell<HWND>,
    create: Cell<HWND>,
    add: Cell<HWND>,
    card: Cell<HWND>,
    software: Cell<HWND>,
    resolution: Cell<[HWND; 3]>,
    skip: Cell<HWND>,
    full: Cell<HWND>,
    network: Cell<HWND>,
    status: Cell<HWND>,
    reset: Cell<HWND>,
    play: Cell<HWND>,
    focus: Cell<HWND>,

    canvas: RefCell<Canvas>,
    scale: Cell<f32>,
    fonts: Cell<[HFONT; 3]>,
    panel: HBRUSH,
    field: HBRUSH,
    time: Cell<f32>,
    tick: Cell<Instant>,
    moving: bool,

    info: RefCell<Option<Result<Nand, String>>>,
    note_bad: Cell<bool>,
    status_bad: Cell<bool>,
    running: Cell<bool>,
    adding: Cell<bool>,
}

fn px(scale: f32, v: i32) -> i32 {
    (v as f32 * scale).round() as i32
}

// SAFETY, for this file: everything runs on the window's one thread, with
// live window handles, and strings passed to Windows are zero-terminated
// and outlive the calls.

fn get_text(h: HWND) -> String {
    unsafe {
        let mut b = vec![0; GetWindowTextLengthW(h) as usize + 1];
        let n = GetWindowTextW(h, &mut b);
        String::from_utf16_lossy(&b[..n as usize])
    }
}

fn set_text(h: HWND, s: &str) {
    let s = wide(s);
    let _ = unsafe { SetWindowTextW(h, PCWSTR(s.as_ptr())) };
}

fn send(h: HWND, message: u32, a: usize, b: isize) -> isize {
    unsafe { SendMessageW(h, message, Some(WPARAM(a)), Some(LPARAM(b))).0 }
}

fn checked(h: HWND) -> bool {
    send(h, BM_GETCHECK, 0, 0) == 1
}

fn redraw(h: HWND) {
    let _ = unsafe { InvalidateRect(Some(h), None, false) };
}

fn client(h: HWND) -> RECT {
    let mut r = RECT::default();
    let _ = unsafe { GetClientRect(h, &mut r) };
    r
}

impl Ui {
    fn control(&self, kind: Kind, text: &str, first: bool) -> HWND {
        let (class, style) = match kind {
            Kind::Label => (w!("STATIC"), SS_CENTERIMAGE),
            Kind::Note => (w!("STATIC"), SS_NOPREFIX | SS_EDITCONTROL),
            Kind::Edit => (w!("EDIT"), WS_TABSTOP.0 | ES_AUTOHSCROLL as u32),
            Kind::Browse | Kind::Link => (w!("BUTTON"), WS_TABSTOP.0),
            Kind::Play => (w!("BUTTON"), WS_TABSTOP.0 | BS_DEFPUSHBUTTON as u32),
            Kind::Check => (w!("BUTTON"), WS_TABSTOP.0 | BS_AUTOCHECKBOX as u32),
            Kind::Radio => (w!("BUTTON"), WS_TABSTOP.0 | BS_AUTORADIOBUTTON as u32),
        };
        let group = if first { WS_GROUP } else { WINDOW_STYLE(0) };
        let mut all = self.controls.borrow_mut();
        let id = if kind == Kind::Play { PLAY } else { 100 + all.len() };
        let text = wide(text);
        let h = unsafe {
            CreateWindowExW(
                WINDOW_EX_STYLE(0),
                class,
                PCWSTR(text.as_ptr()),
                WINDOW_STYLE(style) | WS_CHILD | WS_VISIBLE | group,
                0,
                0,
                0,
                0,
                Some(self.window),
                Some(HMENU(id as _)),
                None,
                None,
            )
        }
        .unwrap_or_default();
        all.push((h, kind));
        h
    }

    fn add_controls(&self, s: &Settings) {
        let edit = |label: &str, value: &str| {
            self.control(Kind::Label, label, true);
            self.control(Kind::Edit, value, false)
        };
        let check = |kind, text: &str, on: bool, first| {
            let h = self.control(kind, text, first);
            send(h, BM_SETCHECK, on as usize, 0);
            h
        };
        let browse = || self.control(Kind::Browse, "Browse...", false);
        self.nand.set(edit("&NAND dump", &s.nand));
        browse();
        self.note.set(self.control(Kind::Note, "", false));
        self.cpu.set(edit("&CPU key", &s.cpu_key));
        self.onebl.set(edit("&1BL key", &s.onebl));
        let t = "&Remember the keys on this PC (encrypted)";
        self.remember.set(check(Kind::Check, t, s.remember, true));
        self.show.set(check(Kind::Check, "S&how keys", false, true));
        self.patches.set(edit("RGH &patches", &s.patches));
        browse();
        self.control(Kind::Note, "For RGH consoles. Leave it empty for an unmodified NAND.", false);
        self.hdd.set(edit("Hard &disk", &s.hdd));
        browse();
        self.create.set(self.control(Kind::Link, "Create a hard disk...", true));
        self.add.set(self.control(Kind::Link, "Add XeXMenu or another app...", true));
        self.control(Kind::Label, "Graphics", true);
        let t = "&Graphics card (Direct3D 12)";
        self.card.set(check(Kind::Radio, t, s.gpu, true));
        self.software.set(check(Kind::Radio, "Soft&ware (very slow)", !s.gpu, false));
        self.control(Kind::Label, "Resolution", true);
        let names = ["As on the c&onsole", "&2x (1440p)", "&3x (4K, needs a fast card)"];
        let mut n = 0;
        self.resolution.set(names.map(|t| {
            n += 1;
            check(Kind::Radio, t, s.scale == n, n == 1)
        }));
        self.graphics_changed();
        let t = "S&kip the boot animation";
        self.skip.set(check(Kind::Check, t, s.skip_anim, true));
        self.full.set(check(Kind::Check, "&Full screen", s.full_screen, true));
        self.network.set(check(Kind::Check, "Connect to the &internet", s.network, true));
        self.status.set(self.control(Kind::Note, "", true));
        let t = "&Undo everything the console saved...";
        self.reset.set(self.control(Kind::Link, t, true));
        self.play.set(self.control(Kind::Play, "Pla&y", true));
        self.mask();
        for h in self.resolution.get() {
            self.tip(
                h,
                "Draws more pixels than the console does. Shapes and their edges get sharper; \
                 text and pictures keep the detail they have.",
            );
        }
        self.tip(
            self.full.get(),
            "The picture fills the screen. Ctrl+Alt+F switches between full screen and a window.",
        );
        self.tip(
            self.network.get(),
            "Off: the console cannot reach Xbox Live with your console's identity.",
        );
    }

    fn tip(&self, h: HWND, text: &str) {
        let mut text = wide(text);
        unsafe {
            let Ok(t) = CreateWindowExW(
                WS_EX_TOPMOST,
                TOOLTIPS_CLASSW,
                None,
                WS_POPUP | WINDOW_STYLE(TTS_ALWAYSTIP | TTS_NOPREFIX),
                0,
                0,
                0,
                0,
                Some(self.window),
                None,
                None,
                None,
            ) else {
                return;
            };
            let info = TTTOOLINFOW {
                cbSize: size_of::<TTTOOLINFOW>() as u32,
                uFlags: TTF_IDISHWND | TTF_SUBCLASS,
                hwnd: self.window,
                uId: h.0 as usize,
                lpszText: PWSTR(text.as_mut_ptr()),
                ..Default::default()
            };
            send(t, TTM_ADDTOOLW, 0, &raw const info as isize);
            send(t, TTM_SETMAXTIPWIDTH, 0, px(self.scale.get(), 320) as isize);
        }
    }

    /// only the graphics card draws at another resolution
    fn graphics_changed(&self) {
        for h in self.resolution.get() {
            let _ = unsafe { EnableWindow(h, checked(self.card.get())) };
        }
    }

    /// dots in place of the keys, unless "Show keys" is ticked
    fn mask(&self) {
        for h in [self.cpu.get(), self.onebl.get()] {
            send(h, EM_SETPASSWORDCHAR, if checked(self.show.get()) { 0 } else { DOTS }, 0);
            redraw(h);
        }
    }

    /// where the frames around the text fields are
    fn frames(&self) -> [(HWND, [i32; 4]); 5] {
        let path = RIGHT - BROWSE - 8 - LEFT;
        let whole = RIGHT - LEFT;
        [
            (self.nand.get(), [LEFT, NAND_Y, path, FIELD]),
            (self.cpu.get(), [LEFT, CPU_Y, whole, FIELD]),
            (self.onebl.get(), [LEFT, ONEBL_Y, whole, FIELD]),
            (self.patches.get(), [LEFT, PATCHES_Y, path, FIELD]),
            (self.hdd.get(), [LEFT, HDD_Y, path, FIELD]),
        ]
    }

    /// fonts and places for the display's scale
    fn layout(&self, scale: f32) {
        self.scale.set(scale);
        let new = [
            draw::font(13.0 * scale, 400, "Segoe UI"),
            draw::font(16.0 * scale, 600, "Segoe UI"),
            draw::font(38.0 * scale, 350, "Segoe UI Semilight"),
        ];
        let old = self.fonts.replace(new);
        let p = |v| px(scale, v);
        let place = |h: HWND, x: i32, y: i32, w: i32, t: i32| {
            let how = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS;
            let _ = unsafe { SetWindowPos(h, None, x, y, w, t, how) };
        };
        let all = self.controls.borrow();
        for &(h, kind) in all.iter() {
            let f = new[(kind == Kind::Play) as usize];
            send(h, WM_SETFONT, f.0 as usize, 0);
        }
        for f in old {
            let _ = unsafe { DeleteObject(f.into()) };
        }

        let line = (13.0 * scale * 1.36).ceil() as i32;
        for (h, [x, y, w, t]) in self.frames() {
            place(h, p(x + 10), p(y) + (p(t) - line) / 2, p(w - 20), line);
        }
        let of = |k: Kind| all.iter().filter(move |c| c.1 == k).map(|c| c.0);
        let rows = [NAND_Y, CPU_Y, ONEBL_Y, PATCHES_Y, HDD_Y, GPU_Y - 2, SCALE_Y - 2];
        for (h, y) in of(Kind::Label).zip(rows) {
            place(h, p(28), p(y), p(LEFT - 36), p(FIELD));
        }
        for (h, y) in of(Kind::Browse).zip([NAND_Y, PATCHES_Y, HDD_Y]) {
            place(h, p(RIGHT - BROWSE), p(y), p(BROWSE), p(FIELD));
        }
        for (h, y) in of(Kind::Note).zip([NAND_Y + FIELD + 3, PATCHES_Y + FIELD + 3]) {
            place(h, p(LEFT + 1), p(y), p(RIGHT - LEFT), p(19));
        }

        // things side by side, as wide as their text
        let canvas = self.canvas.borrow();
        let flow = |mut x: i32, y: i32, list: &[HWND]| {
            for &h in list {
                let mark = if of(Kind::Link).any(|l| l == h) { 2 } else { 26 };
                let w = draw::text_width(canvas.dc, new[0], &get_text(h)) + p(mark + 4);
                place(h, x, p(y), w, p(24));
                x += w + p(16);
            }
        };
        flow(p(LEFT), KEYS_Y, &[self.remember.get(), self.show.get()]);
        flow(p(LEFT), LINKS_Y, &[self.create.get(), self.add.get()]);
        flow(p(LEFT), GPU_Y, &[self.card.get(), self.software.get()]);
        flow(p(LEFT), SCALE_Y, &self.resolution.get());
        flow(p(LEFT), CHECKS_Y, &[self.skip.get(), self.full.get(), self.network.get()]);
        flow(p(28), BOTTOM_Y + 70, &[self.reset.get()]);
        place(self.status.get(), p(28), p(BOTTOM_Y), p(460), line * 4);
        place(self.play.get(), p(RIGHT - 150), p(BOTTOM_Y - 2), p(154), p(50));
        redraw(self.window);
    }

    // ---- painting

    fn paint(&self) {
        let mut ps = PAINTSTRUCT::default();
        let dc = unsafe { BeginPaint(self.window, &mut ps) };
        let scale = self.scale.get();
        let sky = ps.rcPaint.top < px(scale, SKY);
        let focus = unsafe { GetFocus() };
        let _ = self.canvas.borrow_mut().draw(
            dc,
            ps.rcPaint,
            scale,
            |pen| {
                pen.clear(draw::PANEL);
                if sky {
                    pen.sky(W as f32, SKY as f32, self.time.get())?;
                }
                for (h, [x, y, w, t]) in self.frames() {
                    let r = rect(x as f32 + 0.5, y as f32 + 0.5, w as f32 - 1.0, t as f32 - 1.0);
                    let (c, width) = if h == focus { (draw::AURORA, 1.5) } else { (draw::BORDER, 1.0) };
                    pen.fill(r, 5.0, colour(draw::FIELD, 1.0))?;
                    pen.frame(r, 5.0, width, colour(c, 1.0))?;
                }
                let y = BOTTOM_Y as f32 - 12.0;
                pen.fill(rect(28.0, y, (RIGHT - 28) as f32, 1.0), 0.0, colour(draw::BORDER, 0.7))
            },
            |dc| {
                if sky {
                    let [small, _, title] = self.fonts.get();
                    let line = |y: i32, t: i32| RECT {
                        left: px(scale, 28),
                        top: px(scale, y),
                        right: px(scale, W),
                        bottom: px(scale, y + t),
                    };
                    let how = DT_SINGLELINE | DT_NOPREFIX;
                    draw::text(dc, title, "Aurora360", line(24, 54), 0xFFFFFF, how);
                    draw::text(dc, small, "Your Xbox 360, on this PC", line(77, 20), 0xC9DAEA, how);
                }
            },
        );
        let _ = unsafe { EndPaint(self.window, &ps) };
    }

    fn paint_button(&self, kind: Kind, d: &NMCUSTOMDRAW) {
        let h = d.hdr.hwndFrom;
        let scale = self.scale.get();
        let r = client(h);
        let (w, t) = (r.right as f32 / scale, r.bottom as f32 / scale);
        let is = |s: NMCUSTOMDRAW_DRAW_STATE_FLAGS| d.uItemState.0 & s.0 != 0;
        let (hot, down, off) = (is(CDIS_HOT), is(CDIS_SELECTED), is(CDIS_DISABLED));
        let cues = is(CDIS_SHOWKEYBOARDCUES);
        let focus = is(CDIS_FOCUS) && cues;
        let on = matches!(kind, Kind::Check | Kind::Radio) && checked(h);
        let label = get_text(h);
        let [small, big, _] = self.fonts.get();

        let middle = DT_SINGLELINE | DT_VCENTER | if cues { DT_LEFT } else { DT_HIDEPREFIX };
        let (font, c, how, indent) = match kind {
            Kind::Play if off => (big, draw::DIM, middle | DT_CENTER, 0),
            Kind::Play => (big, 0x04141A, middle | DT_CENTER, 0),
            Kind::Browse => (small, draw::TEXT, middle | DT_CENTER, 0),
            Kind::Link if off => (small, draw::DIM, middle, 2),
            Kind::Link if hot => (small, 0xB4F5D4, middle, 2),
            Kind::Link => (small, draw::AURORA, middle, 2),
            _ if off => (small, draw::DIM, middle, 26),
            _ => (small, draw::TEXT, middle, 26),
        };
        let _ = self.canvas.borrow_mut().draw(
            d.hdc,
            r,
            scale,
            |pen| {
                pen.clear(draw::PANEL);
                let accent = colour(draw::AURORA, 1.0);
                let line = colour(if hot { draw::HOT } else { draw::BORDER }, 1.0);
                let (bx, by) = (2.0, ((t - 16.0) / 2.0).round());
                match kind {
                    Kind::Play => {
                        let b = rect(4.0, 4.0, w - 8.0, t - 8.0);
                        if off {
                            pen.fill(b, 8.0, colour(draw::BORDER, 1.0))?;
                        } else {
                            pen.glow(b, 8.0)?;
                            if down {
                                pen.fill(b, 8.0, colour(0x000000, 0.18))?;
                            } else if hot {
                                pen.fill(b, 8.0, colour(0xFFFFFF, 0.22))?;
                            }
                        }
                        if is(CDIS_FOCUS) {
                            pen.frame(rect(1.0, 1.0, w - 2.0, t - 2.0), 10.5, 1.5, accent)?;
                        }
                        return Ok(());
                    }
                    Kind::Browse => {
                        let b = rect(0.5, 0.5, w - 1.0, t - 1.0);
                        pen.fill(b, 5.0, colour(if down { draw::FIELD } else { 0x1A2942 }, 1.0))?;
                        pen.frame(b, 5.0, 1.0, if is(CDIS_FOCUS) { accent } else { line })?;
                        return Ok(());
                    }
                    Kind::Check => {
                        let b = rect(bx + 0.5, by + 0.5, 15.0, 15.0);
                        pen.fill(b, 3.5, if on { accent } else { colour(draw::FIELD, 1.0) })?;
                        if on {
                            pen.tick(bx, by, colour(0x04141A, 1.0))?;
                        } else {
                            pen.frame(b, 3.5, 1.0, colour(draw::HOT, 1.0))?;
                        }
                    }
                    Kind::Radio => {
                        let p = at(bx + 8.0, by + 8.0);
                        let (mark, edge) = if off {
                            (colour(draw::DIM, 1.0), colour(draw::BORDER, 1.0))
                        } else {
                            (accent, if on { accent } else { colour(draw::HOT, 1.0) })
                        };
                        pen.dot(p, 7.5, colour(draw::FIELD, 1.0))?;
                        pen.ring(p, 7.5, edge)?;
                        if on {
                            pen.dot(p, 4.0, mark)?;
                        }
                    }
                    _ => {}
                }
                if focus {
                    pen.frame(rect(0.5, 0.5, w - 1.0, t - 1.0), 4.0, 1.0, accent)?;
                }
                Ok(())
            },
            |dc| {
                let r = RECT { left: px(scale, indent), ..r };
                draw::text(dc, font, &label, r, c, how);
                if kind == Kind::Link && hot {
                    let y = (r.bottom + px(scale, 15)) / 2;
                    let under = RECT { top: y, bottom: y + 1, right: r.right - px(scale, 3), ..r };
                    unsafe {
                        let b = CreateSolidBrush(draw::gdi(c));
                        FillRect(dc, &under, b);
                        let _ = DeleteObject(b.into());
                    }
                }
            },
        );
    }

    fn animate(&self) {
        let now = Instant::now();
        let passed = (now - self.tick.replace(now)).as_secs_f32();
        let front = unsafe { GetForegroundWindow() } == self.window;
        // still while a game or the console is in front
        if self.moving && front && !self.running.get() {
            self.time.set(self.time.get() + passed.min(0.1));
            let r = RECT { left: 0, top: 0, right: px(self.scale.get(), W), bottom: px(self.scale.get(), SKY) };
            let _ = unsafe { InvalidateRect(Some(self.window), Some(&r), false) };
        }
    }

    // ---- what it does

    fn say(&self, text: &str, bad: bool) {
        self.status_bad.set(bad);
        set_text(self.status.get(), text);
        redraw(self.status.get());
    }

    fn done(&self, r: std::io::Result<String>) {
        match r {
            Ok(t) => self.say(&t, false),
            Err(e) => self.say(&e.to_string(), true),
        }
    }

    fn focus_on(&self, h: HWND) {
        let _ = unsafe { SetFocus(Some(h)) };
    }

    /// the same, or once the window is in front again
    fn return_to(&self, h: HWND) {
        if unsafe { GetForegroundWindow() } == self.window {
            self.focus_on(h);
        } else {
            self.focus.set(h);
        }
    }

    /// describe the dump and fill in what lies next to it
    fn nand_changed(&self, fill: bool) {
        let text = get_text(self.nand.get());
        let path = Path::new(text.trim());
        let (note, bad) = if text.trim().is_empty() {
            self.info.replace(None);
            ("Your own console's dump, for example updflash.bin".to_string(), false)
        } else if !path.is_file() {
            self.info.replace(None);
            ("File not found".to_string(), true)
        } else {
            let info = Nand::read(path);
            let note = match &info {
                Ok(n) => (n.describe(), false),
                Err(e) => (e.clone(), true),
            };
            let found = info.as_ref().ok().filter(|_| fill);
            let found = found.map(|n| (nand::find_cpu_key(path), nand::find_patches(path, n)));
            self.info.replace(Some(info));
            if let Some((key, patches)) = found {
                if let Some(k) = key {
                    set_text(self.cpu.get(), &k);
                }
                if let Some(p) = patches {
                    set_text(self.patches.get(), &p.to_string_lossy());
                }
            }
            note
        };
        self.note_bad.set(bad);
        set_text(self.note.get(), &note);
        redraw(self.note.get());
    }

    fn current(&self) -> Settings {
        let text = |h: &Cell<HWND>| get_text(h.get()).trim().to_string();
        Settings {
            nand: text(&self.nand),
            cpu_key: nand::clean_key(&get_text(self.cpu.get())),
            onebl: nand::clean_key(&get_text(self.onebl.get())),
            patches: text(&self.patches),
            hdd: text(&self.hdd),
            remember: checked(self.remember.get()),
            gpu: checked(self.card.get()),
            scale: self.resolution.get().iter().position(|&h| checked(h)).map_or(1, |i| i as u8 + 1),
            skip_anim: checked(self.skip.get()),
            full_screen: checked(self.full.get()),
            network: checked(self.network.get()),
        }
    }

    /// what keeps the console from starting, and the field it is in
    fn problem(&self, s: &Settings) -> Option<(String, HWND)> {
        let is_file = |p: &str| Path::new(p).is_file();
        let no = |t: &str, h: &Cell<HWND>| Some((t.to_string(), h.get()));
        if !is_file(&s.nand) {
            return no("Choose your console's NAND dump.", &self.nand);
        }
        let info = self.info.borrow();
        let n = match &*info {
            None => return no("The NAND dump could not be read.", &self.nand),
            Some(Err(e)) => return no(e, &self.nand),
            Some(Ok(n)) => n,
        };
        let Some(cpu) = nand::key_bytes(&s.cpu_key) else {
            return no("The CPU key has 32 digits (0-9, A-F).", &self.cpu);
        };
        let Some(onebl) = nand::key_bytes(&s.onebl) else {
            return no("The 1BL key has 32 digits (0-9, A-F).", &self.onebl);
        };
        if let Err(k) = n.check_keys(&onebl, &cpu) {
            return no(k.text(), if k == BadKey::Cpu { &self.cpu } else { &self.onebl });
        }
        if !s.patches.is_empty() && !is_file(&s.patches) {
            return no("The RGH patch file was not found.", &self.patches);
        }
        if !s.hdd.is_empty() && !is_file(&s.hdd) {
            return no("The hard disk image was not found.", &self.hdd);
        }
        None
    }

    fn play(&self) {
        if self.running.get() || self.adding.get() {
            return;
        }
        let s = self.current();
        if let Some((text, h)) = self.problem(&s) {
            self.say(&text, true);
            self.focus_on(h);
            return;
        }
        let exe = std::env::current_exe().unwrap_or_default();
        let dir = exe.parent().unwrap_or(Path::new("."));
        let exe = dir.join("Aurora360.exe");
        if !exe.is_file() {
            self.say(&format!("Aurora360.exe is missing from {}", dir.display()), true);
            return;
        }
        match self.start(&s, dir, &exe) {
            Ok(()) => {
                self.running.set(true);
                // a greyed-out button cannot keep the keyboard
                self.focus_on(self.reset.get());
                let _ = unsafe { EnableWindow(self.play.get(), false) };
                set_text(self.play.get(), "Running");
                self.say("Running. Close the console's window to switch it off.", false);
            }
            Err(e) => self.say(&e.to_string(), true),
        }
    }

    fn start(&self, s: &Settings, dir: &Path, exe: &Path) -> std::io::Result<()> {
        let logs = settings::home().join("logs");
        let copy = settings::working_copy(Path::new(&s.nand))?;
        s.save()?;
        std::fs::create_dir_all(&logs)?;
        std::fs::create_dir_all(copy.parent().unwrap())?;
        if !copy.exists() {
            let new = copy.with_extension("bin.tmp");
            std::fs::copy(&s.nand, &new)?;
            // the dump may be write-protected, its copy must not be
            let mut p = std::fs::metadata(&new)?.permissions();
            #[allow(clippy::permissions_set_readonly_false)]
            p.set_readonly(false);
            std::fs::set_permissions(&new, p)?;
            std::fs::rename(&new, &copy)?;
        }
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        let mut child = Command::new(exe)
            .args(s.arguments(&copy, &logs.join("console.log")))
            .current_dir(dir)
            .env("X360_GPU", if s.gpu { "d3d12" } else { "soft" })
            .env("X360_D3D12_SCALE", s.scale.to_string())
            // a 1080p TV, whatever size the window starts with
            .env("X360_FIXED_EDID", "1")
            .env("SDL_VIDEO_MINIMIZE_ON_FOCUS_LOSS", "0")
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(std::fs::File::create(logs.join("aurora360.log"))?)
            .creation_flags(CREATE_NO_WINDOW)
            .spawn()?;
        let window = self.window.0 as isize;
        std::thread::spawn(move || {
            let code = child.wait().ok().and_then(|s| s.code()).unwrap_or(-1);
            post(window, ENDED, code as usize, 0);
        });
        Ok(())
    }

    fn ended(&self, code: i32) {
        self.running.set(false);
        set_text(self.play.get(), "Pla&y");
        let _ = unsafe { EnableWindow(self.play.get(), true) };
        self.return_to(self.play.get());
        if code == 0 {
            self.say("Switched off.", false);
            return;
        }
        let log = settings::home().join("logs").join("aurora360.log");
        let text = std::fs::read(&log).unwrap_or_default();
        let text = String::from_utf8_lossy(&text);
        let last = last_error(&text);
        let text = format!("Aurora360 stopped (code {code}). {last}\r\nLog: {}", log.display());
        self.say(&text, true);
    }

    fn reset_copy(&self) {
        if self.running.get() {
            self.say("Switch the console off first.", true);
            return;
        }
        let text = get_text(self.nand.get());
        let copy = settings::working_copy(Path::new(text.trim())).ok();
        let Some(copy) = copy.filter(|c| c.exists()) else {
            self.say("The console has not saved anything for this NAND dump.", false);
            return;
        };
        let sure = unsafe {
            MessageBoxW(
                Some(self.window),
                w!(
                    "Start again from your NAND dump?\n\nSettings and updates the emulated \
                     console saved to its flash are lost. Your dump and the hard disk are \
                     not touched."
                ),
                w!("Aurora360"),
                MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2,
            )
        };
        if sure == IDOK {
            let _ = std::fs::remove_file(copy.with_extension("bin.orig"));
            self.done(
                std::fs::remove_file(copy)
                    .map(|_| "The next start uses a fresh copy of your NAND dump.".into()),
            );
        }
    }

    fn create_disk(&self) {
        let kinds = "Disk images (*.img)|*.img|";
        let Some(f) = self.choose(None, kinds, "xbox360-hdd.img", true) else {
            return;
        };
        if f.exists() {
            self.say("That file already exists. Choose another name.", true);
            return;
        }
        self.done(fatx::create(&f, fatx::DISK_SIZE).map(|_| {
            set_text(self.hdd.get(), &f.to_string_lossy());
            "Created, 20 GB. It takes space on your PC only as it fills up.".into()
        }));
    }

    fn add_app(&self) {
        if self.running.get() {
            self.say("Switch the console off first.", true);
            return;
        }
        let image = PathBuf::from(get_text(self.hdd.get()).trim());
        if !image.is_file() {
            self.say("Create a hard disk first: apps are kept on it.", true);
            return;
        }
        let title = "Choose an Xbox 360 package (XeXMenu) or an app's default.xex";
        let kinds = "Packages and programs|*|Programs (*.xex)|*.xex|";
        let Some(f) = self.choose(Some(title), kinds, "", false) else {
            return;
        };
        self.adding.set(true);
        self.focus_on(self.hdd.get());
        self.adding_buttons(false);
        self.say("Adding it to the hard disk...", false);
        let window = self.window.0 as isize;
        std::thread::spawn(move || {
            let r = Box::new(fatx::add_app(&image, &f));
            post(window, ADDED, 0, Box::into_raw(r) as isize);
        });
    }

    fn adding_buttons(&self, on: bool) {
        for h in [self.add.get(), self.create.get(), self.play.get()] {
            let _ = unsafe { EnableWindow(h, on) };
        }
    }

    /// Windows' dialog for opening or saving a file
    fn choose(&self, title: Option<&str>, kinds: &str, now: &str, save: bool) -> Option<PathBuf> {
        let mut name = vec![0u16; 32768];
        let now = Path::new(now);
        let folder = now.parent().filter(|p| p.is_dir()).map(|p| wide(&p.to_string_lossy()));
        if save {
            let n = wide(&now.to_string_lossy());
            name[..n.len()].copy_from_slice(&n);
        }
        let kinds = wide(&kinds.replace('|', "\0"));
        let title = title.map(wide);
        let ptr = |s: &Option<Vec<u16>>| PCWSTR(s.as_ref().map_or(std::ptr::null(), |s| s.as_ptr()));
        let must = if save { OFN_PATHMUSTEXIST } else { OFN_FILEMUSTEXIST };
        let mut d = OPENFILENAMEW {
            lStructSize: size_of::<OPENFILENAMEW>() as u32,
            hwndOwner: self.window,
            lpstrFilter: PCWSTR(kinds.as_ptr()),
            lpstrFile: PWSTR(name.as_mut_ptr()),
            nMaxFile: name.len() as u32,
            lpstrInitialDir: ptr(&folder),
            lpstrTitle: ptr(&title),
            lpstrDefExt: if save { w!("img") } else { PCWSTR::null() },
            Flags: OFN_EXPLORER | OFN_HIDEREADONLY | OFN_NOCHANGEDIR | must,
            ..Default::default()
        };
        let ok = unsafe { if save { GetSaveFileNameW(&mut d) } else { GetOpenFileNameW(&mut d) } };
        let end = name.iter().position(|&c| c == 0)?;
        ok.as_bool().then(|| PathBuf::from(String::from_utf16_lossy(&name[..end])))
    }

    fn browse(&self, which: usize) {
        let (h, kinds) = [
            (self.nand.get(), "NAND dumps (*.bin)|*.bin|All files|*.*|"),
            (self.patches.get(), "xeBuild patches (patches_*.bin)|patches_*.bin|All files|*.*|"),
            (self.hdd.get(), "Disk images (*.img)|*.img|All files|*.*|"),
        ][which];
        if let Some(f) = self.choose(None, kinds, get_text(h).trim(), false) {
            set_text(h, &f.to_string_lossy());
        }
    }

    // ---- messages

    fn clicked(&self, h: HWND) {
        let all = self.controls.borrow();
        let browse = all.iter().filter(|c| c.1 == Kind::Browse).position(|c| c.0 == h);
        drop(all);
        if let Some(i) = browse {
            self.browse(i);
        } else if h == self.play.get() {
            self.play();
        } else if h == self.show.get() {
            self.mask();
        } else if h == self.card.get() || h == self.software.get() {
            self.graphics_changed();
        } else if h == self.create.get() {
            self.create_disk();
        } else if h == self.add.get() {
            self.add_app();
        } else if h == self.reset.get() {
            self.reset_copy();
        }
    }

    fn kind(&self, h: HWND) -> Option<Kind> {
        self.controls.borrow().iter().find(|c| c.0 == h).map(|c| c.1)
    }

    /// None: let Windows handle it
    fn message(&self, message: u32, a: WPARAM, b: LPARAM) -> Option<isize> {
        let from = HWND(b.0 as _);
        match message {
            WM_PAINT => self.paint(),
            WM_ERASEBKGND => return Some(1),
            WM_TIMER => self.animate(),
            WM_CTLCOLOREDIT | WM_CTLCOLORSTATIC | WM_CTLCOLORBTN => {
                let edit = message == WM_CTLCOLOREDIT;
                let (c, back, brush) = if edit {
                    (draw::TEXT, draw::FIELD, self.field)
                } else if from == self.status.get() {
                    (if self.status_bad.get() { draw::ERROR } else { draw::TEXT }, draw::PANEL, self.panel)
                } else if from == self.note.get() && self.note_bad.get() {
                    (draw::ERROR, draw::PANEL, self.panel)
                } else if self.kind(from) == Some(Kind::Note) {
                    (draw::DIM, draw::PANEL, self.panel)
                } else {
                    (draw::TEXT, draw::PANEL, self.panel)
                };
                unsafe {
                    SetTextColor(HDC(a.0 as _), draw::gdi(c));
                    SetBkColor(HDC(a.0 as _), draw::gdi(back));
                }
                return Some(brush.0 as isize);
            }
            WM_NOTIFY => {
                // SAFETY: NM_CUSTOMDRAW from a button comes with this struct
                let d = unsafe { &*(b.0 as *const NMHDR) };
                let kind = self.kind(d.hwndFrom).filter(|_| d.code == NM_CUSTOMDRAW)?;
                let d = unsafe { &*(b.0 as *const NMCUSTOMDRAW) };
                if d.dwDrawStage != CDDS_PREPAINT {
                    return Some(CDRF_DODEFAULT as isize);
                }
                self.paint_button(kind, d);
                return Some(CDRF_SKIPDEFAULT as isize);
            }
            WM_COMMAND => match (a.0 >> 16) as u32 {
                _ if b.0 == 0 && a.0 & 0xFFFF == PLAY => self.play(),
                BN_CLICKED if b.0 != 0 => self.clicked(from),
                EN_CHANGE if from == self.nand.get() => self.nand_changed(true),
                EN_SETFOCUS | EN_KILLFOCUS => redraw(self.window),
                _ => return None,
            },
            WM_LBUTTONDOWN => {
                // the frame around a field belongs to the field
                let s = self.scale.get();
                let (x, y) = (b.0 as i16 as i32, (b.0 >> 16) as i16 as i32);
                for (h, [l, t, w, d]) in self.frames() {
                    if (px(s, l)..px(s, l + w)).contains(&x) && (px(s, t)..px(s, t + d)).contains(&y) {
                        self.focus_on(h);
                    }
                }
            }
            WM_SETCURSOR if self.kind(HWND(a.0 as _)) == Some(Kind::Link) => unsafe {
                SetCursor(LoadCursorW(None, IDC_HAND).ok());
                return Some(1);
            },
            WM_ACTIVATE if a.0 & 0xFFFF == 0 => {
                self.focus.set(unsafe { GetFocus() });
                return None;
            }
            WM_SETFOCUS => self.focus_on(self.focus.get()),
            WM_DPICHANGED => {
                // SAFETY: lParam points to the window's new place
                let r = unsafe { *(b.0 as *const RECT) };
                self.place((a.0 & 0xFFFF) as u32, Some((r.left, r.top)));
            }
            ENDED => self.ended(a.0 as i32),
            ADDED => {
                self.adding.set(false);
                self.adding_buttons(true);
                self.return_to(self.add.get());
                // SAFETY: the pointer comes from Box::into_raw in add_app
                self.done(*unsafe { Box::from_raw(b.0 as *mut std::io::Result<String>) });
            }
            // the console reports back here when it stops
            WM_CLOSE if self.running.get() || self.adding.get() => {
                let _ = unsafe { ShowWindow(self.window, SW_MINIMIZE) };
            }
            WM_CLOSE => {
                let _ = self.current().save();
                let _ = unsafe { DestroyWindow(self.window) };
            }
            WM_ENDSESSION if a.0 != 0 => {
                let _ = self.current().save();
            }
            WM_DESTROY => unsafe { PostQuitMessage(0) },
            _ => return None,
        }
        Some(0)
    }

    /// the window's size for a display, smaller if it would not fit;
    /// without a position, in the middle
    fn place(&self, dpi: u32, to: Option<(i32, i32)>) {
        unsafe {
            let m = MonitorFromWindow(self.window, MONITOR_DEFAULTTOPRIMARY);
            let mut info = MONITORINFO { cbSize: size_of::<MONITORINFO>() as u32, ..Default::default() };
            let _ = GetMonitorInfoW(m, &mut info);
            let area = info.rcWork;
            let mut edge = RECT::default();
            let style = WINDOW_STYLE(GetWindowLongW(self.window, GWL_STYLE) as u32);
            let _ = AdjustWindowRectExForDpi(&mut edge, style, false, WINDOW_EX_STYLE(0), dpi);
            let (ew, eh) = (edge.right - edge.left, edge.bottom - edge.top);
            let mut scale = dpi as f32 / 96.0;
            if area.bottom > area.top + eh + 200 {
                scale = scale.min((area.bottom - area.top - eh) as f32 / H as f32);
            }
            let (w, h) = (px(scale, W) + ew, px(scale, H) + eh);
            let (x, y) = to.unwrap_or((
                (area.left + area.right - w) / 2,
                (area.top + area.bottom - h) / 2,
            ));
            self.layout(scale);
            let _ = SetWindowPos(self.window, None, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
}

fn post(window: isize, message: u32, a: usize, b: isize) {
    // SAFETY: posting to a window that is gone only fails
    let _ = unsafe { PostMessageW(Some(HWND(window as _)), message, WPARAM(a), LPARAM(b)) };
}

/// the last thing Aurora360 complained about: "...exe: text"
fn last_error(log: &str) -> &str {
    log.lines()
        .filter_map(|l| l.split_once(".exe: "))
        .map(|(_, t)| t)
        .filter(|t| !t.starts_with("info:") && !t.starts_with("warning:"))
        .last()
        .unwrap_or("")
}

extern "system" fn window_proc(h: HWND, message: u32, a: WPARAM, b: LPARAM) -> LRESULT {
    // SAFETY: the pointer is null or the Ui that run() leaked
    unsafe {
        let ui = GetWindowLongPtrW(h, GWLP_USERDATA) as *const Ui;
        match ui.as_ref().and_then(|u| u.message(message, a, b)) {
            Some(r) => LRESULT(r),
            None => DefWindowProcW(h, message, a, b),
        }
    }
}

pub fn run() {
    if let Err(e) = open() {
        let text = wide(&format!("Aurora360 Launcher could not start.\n\n{e}"));
        unsafe { MessageBoxW(None, PCWSTR(text.as_ptr()), w!("Aurora360"), MB_ICONERROR) };
    }
}

fn open() -> windows::core::Result<()> {
    unsafe {
        let program = HINSTANCE::from(GetModuleHandleW(None)?);
        let kinds = ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES;
        let size = size_of::<INITCOMMONCONTROLSEX>() as u32;
        let _ = InitCommonControlsEx(&INITCOMMONCONTROLSEX { dwSize: size, dwICC: kinds });
        let class = WNDCLASSW {
            lpfnWndProc: Some(window_proc),
            hInstance: program,
            hIcon: LoadIconW(Some(program), PCWSTR(1 as _)).unwrap_or_default(),
            hCursor: LoadCursorW(None, IDC_ARROW)?,
            lpszClassName: w!("Aurora360Launcher"),
            ..Default::default()
        };
        RegisterClassW(&class);
        let window = CreateWindowExW(
            WS_EX_CONTROLPARENT,
            class.lpszClassName,
            w!("Aurora360"),
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
            CW_USEDEFAULT,
            CW_USEDEFAULT,
            W,
            H,
            None,
            None,
            Some(program),
            None,
        )?;
        let caption = |what: DWMWINDOWATTRIBUTE, v: u32| {
            let _ = DwmSetWindowAttribute(window, what, &raw const v as _, 4);
        };
        caption(DWMWA_USE_IMMERSIVE_DARK_MODE, 1);
        caption(DWMWA_CAPTION_COLOR, draw::gdi(0x040712).0);

        let mut moving = BOOL(1);
        let ask = SPI_GETCLIENTAREAANIMATION;
        let flags = SYSTEM_PARAMETERS_INFO_UPDATE_FLAGS(0);
        let _ = SystemParametersInfoW(ask, 0, Some(&raw mut moving as _), flags);
        let day = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map_or(0, |t| t.as_secs() % 3600);
        let none = || Cell::new(HWND::default());
        let ui: &'static Ui = Box::leak(Box::new(Ui {
            window,
            controls: RefCell::default(),
            nand: none(),
            note: none(),
            cpu: none(),
            onebl: none(),
            remember: none(),
            show: none(),
            patches: none(),
            hdd: none(),
            create: none(),
            add: none(),
            card: none(),
            software: none(),
            resolution: Cell::default(),
            skip: none(),
            full: none(),
            network: none(),
            status: none(),
            reset: none(),
            play: none(),
            focus: none(),
            canvas: RefCell::new(Canvas::new()?),
            scale: Cell::new(1.0),
            fonts: Cell::default(),
            panel: CreateSolidBrush(draw::gdi(draw::PANEL)),
            field: CreateSolidBrush(draw::gdi(draw::FIELD)),
            time: Cell::new(day as f32), // a different sky each time
            tick: Cell::new(Instant::now()),
            moving: moving.as_bool(),
            info: RefCell::default(),
            note_bad: Cell::new(false),
            status_bad: Cell::new(false),
            running: Cell::new(false),
            adding: Cell::new(false),
        }));
        ui.scale.set(GetDpiForWindow(window) as f32 / 96.0);
        ui.add_controls(&Settings::load());
        ui.place(GetDpiForWindow(window), None);
        SetWindowLongPtrW(window, GWLP_USERDATA, ui as *const Ui as isize);
        ui.nand_changed(false);
        let first = if matches!(&*ui.info.borrow(), Some(Ok(_))) { &ui.play } else { &ui.nand };
        ui.focus.set(first.get());
        let _ = ShowWindow(window, SW_SHOWNORMAL);
        SetTimer(Some(window), 1, 50, None);

        let mut m = MSG::default();
        while GetMessageW(&mut m, None, 0, 0).0 > 0 {
            if !IsDialogMessageW(window, &m).as_bool() {
                let _ = TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    #[test]
    fn finds_the_last_error() {
        let log = "x.exe: info: a\nx.exe: -M xbox360: no such file\nperf: 1\nx.exe: warning: b\n";
        assert_eq!(super::last_error(log), "-M xbox360: no such file");
        assert_eq!(super::last_error("nothing\n"), "");
    }
}
