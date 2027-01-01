// Aurora360 Launcher: pick your console's files, keep them, and start
// Aurora360.exe with them.
//
// SPDX-License-Identifier: GPL-2.0-or-later

#![cfg_attr(not(test), windows_subsystem = "windows")]

mod draw;
mod fatx;
mod nand;
mod settings;
mod sky;
mod ui;

fn main() {
    ui::run();
}
