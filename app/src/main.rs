//! Prism — a fast Unreal Engine asset browser and exporter built on CUE4Parse.

#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod app;
mod bridge;
mod codecs;
mod companion;
mod config;
mod index;
mod jobs;
mod material;
mod plugins;
mod rpc;
mod server;
mod theme;
mod ui;
mod usmap;
mod editor_mappings;
mod export;
mod game;
mod headless;

fn main() -> eframe::Result {
    let args: Vec<String> = std::env::args().collect();
    if let Some(code) = headless::run(&args) {
        std::process::exit(code);
    }
    let mut viewport = egui::ViewportBuilder::default()
        .with_title("Prism")
        .with_inner_size([1240.0, 780.0])
        .with_min_inner_size([880.0, 560.0]);
    // Prism draws its own title bar. macOS keeps the native traffic lights over a
    // full-size content view; elsewhere the window is borderless and transparent
    // so its corners can be rounded.
    #[cfg(target_os = "macos")]
    {
        viewport = viewport.with_fullsize_content_view(true).with_title_shown(false).with_titlebar_shown(false);
    }
    #[cfg(not(target_os = "macos"))]
    {
        viewport = viewport.with_decorations(false).with_transparent(true);
    }
    if let Ok(icon) = eframe::icon_data::from_png_bytes(include_bytes!("../../assets/logo/png/prism-dark-256.png")) {
        viewport = viewport.with_icon(icon);
    }
    let options = eframe::NativeOptions { viewport, ..Default::default() };
    eframe::run_native("Prism", options, Box::new(|cc| Ok(Box::new(app::PrismApp::new(cc)))))
}
