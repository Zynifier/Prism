//! Application state, frame loop, sidebar, status bar and toasts.

use std::sync::Arc;

use egui::{
    Align, Align2, Color32, CornerRadius, FontId, Frame, Id, Layout, Margin, Rect, RichText, Sense, Stroke, StrokeKind,
    Ui, UiBuilder, Vec2, ViewportCommand, pos2, vec2,
};
use serde_json::Value;

use crate::bridge::Bridge;
use crate::config::{Config, ThemeKind, now_secs};
use crate::index::FileIndex;
use crate::jobs::{ExportRequest, JobHandle, JobState, Msg, Worker};
use crate::theme::{Palette, lerp_color, radial_glow, visuals};
use crate::ui::browser::BrowserState;
use crate::ui::json_view::JsonViewer;
use crate::ui::settings::SettingsState;
use crate::ui::widgets::{self, Icon};

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Page {
    Home,
    Browser,
    Settings,
}

pub struct Game {
    pub profile_id: u64,
    pub name: String,
    pub version: String,
    pub index: Arc<FileIndex>,
    pub context: Arc<crate::game::GameContext>,
    pub summary: Value,
    pub seconds: f32,
}

pub struct Loading {
    pub profile_id: u64,
    pub name: String,
    pub stage: String,
}

#[derive(Clone, Copy, PartialEq)]
pub enum ToastKind {
    Info,
    Success,
    Error,
}

struct Toast {
    text: String,
    kind: ToastKind,
    born: f64,
}

pub struct PrismApp {
    pub ctx: egui::Context,
    pub cfg: Config,
    saved_cfg: Config,
    cfg_changed_at: f64,
    pub bridge_error: Option<String>,
    pub bridge_version: String,
    pub worker: Worker,
    pub versions: Vec<String>,
    pub natives_warning: Option<String>,
    /// Bumped on every load/unload so stale worker results are ignored.
    pub generation: u64,
    pub game: Option<Game>,
    pub loading: Option<Loading>,
    pub jobs: Vec<JobHandle>,
    /// The import log window, when open.
    pub log_view: Option<crate::ui::import_log::LogView>,
    pub page: Page,
    page_changed_at: f64,
    pub browser: BrowserState,
    pub settings: SettingsState,
    pub viewers: Vec<JsonViewer>,
    next_viewer: u64,
    toasts: Vec<Toast>,
    pub pal: Palette,
    applied_pal: Option<Palette>,
    applied_zoom: f32,
    pub now: f64,
    fitted: bool,
    ambient: egui::Pos2,
    pub presence: crate::rpc::Presence,
    presence_sent: Option<crate::rpc::PresenceInput>,
    pub server: Option<crate::server::Server>,
    pub server_error: Option<String>,
    server_settings: Option<serde_json::Value>,
    had_client: bool,
    /// Profile named with `--profile <name>` on the command line, loaded on the first frame.
    autoload: Option<String>,
}

impl PrismApp {
    pub fn new(cc: &eframe::CreationContext<'_>) -> Self {
        let ctx = cc.egui_ctx.clone();
        let cfg = Config::load();
        let (bridge, bridge_error) = match Bridge::locate() {
            Ok(b) => (Some(Arc::new(b)), None),
            Err(e) => (None, Some(e)),
        };
        let bridge_version = bridge.as_ref().map(|b| b.version()).unwrap_or_default();
        let (server, server_error) = if cfg.refraction.enabled {
            match crate::server::Server::start(cfg.refraction.port, bridge.clone(), ctx.clone()) {
                Ok(s) => (Some(s), None),
                Err(e) => (None, Some(e)),
            }
        } else {
            (None, None)
        };
        let worker = Worker::new(bridge, ctx.clone());
        worker.startup();

        ctx.all_styles_mut(|s| {
            s.spacing.item_spacing = vec2(8.0, 6.0);
            s.spacing.button_padding = vec2(10.0, 5.0);
            s.spacing.interact_size.y = 26.0;
            s.spacing.scroll.bar_width = 6.0;
            s.spacing.scroll.floating = true;
            s.animation_time = 0.14;
        });

        let pal = Palette::of(cfg.theme.kind);
        let settings = SettingsState::new(&cfg);
        Self {
            ctx,
            saved_cfg: cfg.clone(),
            cfg,
            cfg_changed_at: 0.0,
            bridge_error,
            bridge_version,
            worker,
            versions: Vec::new(),
            natives_warning: None,
            generation: 0,
            game: None,
            loading: None,
            jobs: Vec::new(),
            log_view: None,
            page: Page::Home,
            page_changed_at: -10.0,
            browser: BrowserState::default(),
            settings,
            viewers: Vec::new(),
            next_viewer: 1,
            toasts: Vec::new(),
            pal,
            applied_pal: None,
            applied_zoom: 0.0,
            now: 0.0,
            fitted: false,
            ambient: egui::Pos2::ZERO,
            presence: crate::rpc::Presence::start(),
            presence_sent: None,
            server,
            server_error,
            server_settings: None,
            had_client: false,
            autoload: {
                let args: Vec<String> = std::env::args().collect();
                args.iter().position(|a| a == "--profile").and_then(|i| args.get(i + 1).cloned())
            },
        }
    }

    // ------------------------------------------------------------------ actions

    pub fn go(&mut self, page: Page) {
        if self.page != page {
            self.page = page;
            self.page_changed_at = self.now;
        }
    }

    pub fn toast(&mut self, kind: ToastKind, text: impl Into<String>) {
        self.toasts.push(Toast { text: text.into(), kind, born: self.now });
        if self.toasts.len() > 4 {
            self.toasts.remove(0);
        }
    }

    pub fn load_profile(&mut self, id: u64) {
        if self.worker.bridge().is_none() {
            self.toast(ToastKind::Error, "CUE4Parse bridge is not available");
            return;
        }
        let Some(profile) = self.cfg.profile_mut(id) else { return };
        if profile.game_dir.trim().is_empty() {
            let name = profile.name.clone();
            self.settings.open_profile(id);
            self.go(Page::Settings);
            self.toast(ToastKind::Error, format!("Set a game directory for \"{name}\" first"));
            return;
        }
        profile.last_opened = Some(now_secs());
        let profile = profile.clone();
        self.cfg.active_profile = Some(id);
        self.generation += 1;
        self.game = None;
        self.browser = BrowserState::default();
        self.loading = Some(Loading { profile_id: id, name: profile.name.clone(), stage: "Starting".into() });
        self.worker.load(profile, self.generation);
    }

    pub fn unload(&mut self) {
        self.generation += 1;
        self.game = None;
        self.loading = None;
        self.browser = BrowserState::default();
        self.worker.unload();
    }

    /// The settings Refraction imports with: everything under Asset Settings
    /// plus the redirects that apply to the loaded profile.
    fn import_settings(&self) -> serde_json::Value {
        let profile = self.game.as_ref().map(|g| g.name.clone());
        let redirects = self.cfg.redirects.for_profile(profile.as_deref().unwrap_or(""));
        serde_json::json!({
            "profile": profile,
            "assets": self.cfg.assets,
            "redirects": redirects,
        })
    }

    /// Keeps the Refraction server in step with the loaded game and settings.
    fn sync_server(&mut self, ctx: &egui::Context) {
        let Some(server) = &self.server else { return };
        server.set_game(self.game.as_ref().map(|g| g.context.clone()));
        let settings = self.import_settings();
        if self.server_settings.as_ref() != Some(&settings) {
            server.set_settings(settings.clone());
            self.server_settings = Some(settings);
        }
        // Notice editors connecting and leaving without a busy repaint loop.
        let connected = server.client();
        if connected.is_some() != self.had_client {
            self.had_client = connected.is_some();
            if let Some(c) = connected {
                self.toast(ToastKind::Success, format!("Refraction connected: {}", c.project));
            }
        }
        ctx.request_repaint_after(std::time::Duration::from_secs(2));
    }

    /// Sends the given container paths to the connected editor, or exports them
    /// to disk when no editor is connected.
    pub fn export(&mut self, name: String, paths: Vec<String>) {
        let Some(game) = &self.game else { return };
        if paths.is_empty() {
            return;
        }
        if let Some(server) = &self.server {
            if let Some(client) = server.client() {
                let g = &self.cfg.assets.generic;
                let depth = if g.import_references { crate::config::ALL_REFERENCES } else { 0 };
                let job = server.queue_import(&name, &game.name, paths, depth);
                self.jobs.push(job);
                self.toast(ToastKind::Info, format!("Importing {name} into {}", client.project));
                return;
            }
        }
        let request = ExportRequest {
            name: name.clone(),
            profile_name: game.name.clone(),
            paths,
            assets: self.cfg.assets.clone(),
            redirects: self.cfg.redirects.for_profile(&game.name),
            game: game.context.clone(),
        };
        if let Some(job) = self.worker.export(request) {
            self.jobs.push(job);
            let note = if self.server.is_some() { " (no editor connected, writing to disk)" } else { "" };
            self.toast(ToastKind::Info, format!("Exporting {name}{note}"));
        }
    }

    pub fn open_json(&mut self, path: String) {
        if let Some(v) = self.viewers.iter_mut().find(|v| v.path == path) {
            v.focus = true;
            return;
        }
        let id = self.next_viewer;
        self.next_viewer += 1;
        let Some(game) = &self.game else { return };
        self.worker.asset_json(id, game.context.clone(), path.clone());
        self.viewers.push(JsonViewer::new(id, path));
    }

    // ------------------------------------------------------------------ messages

    fn drain_messages(&mut self) {
        while let Ok(msg) = self.worker.rx.try_recv() {
            match msg {
                Msg::Versions(v) => self.versions = v,
                Msg::Natives(r) => match r {
                    Ok(None) => {}
                    Ok(Some(w)) => self.natives_warning = Some(w),
                    Err(e) => self.natives_warning = Some(e),
                },
                Msg::LoadStage { generation, stage } => {
                    if generation == self.generation {
                        if let Some(l) = &mut self.loading {
                            l.stage = stage;
                        }
                    }
                }
                Msg::Loaded { generation, result } => {
                    if generation != self.generation {
                        continue;
                    }
                    let Some(loading) = self.loading.take() else { continue };
                    match result {
                        Ok(game) => {
                            let version = self.cfg.profile(loading.profile_id).map(|p| p.version.clone()).unwrap_or_default();
                            let count = game.index.files.len();
                            let missing = game.summary["requiredKeys"].as_array().map(|a| a.len()).unwrap_or(0);
                            self.game = Some(Game {
                                profile_id: loading.profile_id,
                                name: loading.name.clone(),
                                version,
                                index: game.index,
                                context: game.game,
                                summary: game.summary,
                                seconds: game.seconds,
                            });
                            self.toast(ToastKind::Success, format!("Loaded {} ({count} files)", loading.name));
                            if missing > 0 {
                                self.toast(ToastKind::Error, format!("{missing} container(s) need an AES key"));
                            }
                        }
                        Err(e) => self.toast(ToastKind::Error, format!("Load failed: {e}")),
                    }
                }
                Msg::Info { generation, file, result } => {
                    if generation == self.generation {
                        self.browser.info_ready(file, result);
                    }
                }
                Msg::Json { viewer, result } => {
                    if let Some(v) = self.viewers.iter_mut().find(|v| v.id == viewer) {
                        v.set_result(result);
                    }
                }
                Msg::Search { generation, query, ids, truncated } => {
                    if generation == self.generation {
                        self.browser.search_ready(query, ids, truncated);
                    }
                }
            }
        }
    }

    // ------------------------------------------------------------------ theme / persistence

    fn apply_theme(&mut self, ctx: &egui::Context) {
        let light = self.cfg.theme.kind == ThemeKind::Light;
        let time = if self.cfg.theme.animations { 0.35 } else { 0.0 };
        let t = ctx.animate_bool_with_time(Id::unique("prism_theme"), light, time);
        self.pal = Palette::lerp(&Palette::OLED, &Palette::LIGHT, t);
        if self.applied_pal != Some(self.pal) {
            let v = visuals(&self.pal);
            ctx.set_visuals_of(egui::Theme::Dark, v.clone());
            ctx.set_visuals_of(egui::Theme::Light, v);
            self.applied_pal = Some(self.pal);
        }
        let zoom = self.cfg.theme.ui_scale.clamp(0.7, 2.0);
        if (zoom - self.applied_zoom).abs() > f32::EPSILON {
            ctx.set_zoom_factor(zoom);
            self.applied_zoom = zoom;
        }
        ctx.all_styles_mut(|s| s.animation_time = if self.cfg.theme.animations { 0.14 } else { 0.0 });
    }

    fn autosave(&mut self, ctx: &egui::Context) {
        if self.cfg != self.saved_cfg {
            if self.cfg_changed_at == 0.0 {
                self.cfg_changed_at = self.now;
            }
            if self.now - self.cfg_changed_at > 0.6 {
                if let Err(e) = self.cfg.save() {
                    self.toast(ToastKind::Error, format!("Could not save settings: {e}"));
                }
                self.saved_cfg = self.cfg.clone();
                self.cfg_changed_at = 0.0;
            } else {
                ctx.request_repaint_after(std::time::Duration::from_millis(650));
            }
        }
    }

    /// Feeds input activity and the current state to the Discord presence thread.
    fn update_presence(&mut self, ctx: &egui::Context) {
        let interacted = ctx.input(|i| {
            i.pointer.is_moving()
                || i.events.iter().any(|e| {
                    matches!(
                        e,
                        egui::Event::Key { .. }
                            | egui::Event::Text(_)
                            | egui::Event::PointerButton { .. }
                            | egui::Event::MouseWheel { .. }
                            | egui::Event::Paste(_)
                    )
                })
        });
        if interacted {
            self.presence.touch();
        }

        let running = self.jobs.iter().any(|j| j.lock().unwrap().state == JobState::Running);
        let activity = if self.loading.is_some() {
            "Loading a profile"
        } else if running {
            "Exporting assets"
        } else {
            match self.page {
                Page::Home => "On the home page",
                Page::Browser => "Browsing files",
                Page::Settings => "Adjusting settings",
            }
        };
        let profile = self
            .loading
            .as_ref()
            .map(|l| l.name.clone())
            .or_else(|| self.game.as_ref().map(|g| g.name.clone()));
        let d = &self.cfg.discord;
        let input = crate::rpc::PresenceInput {
            enabled: d.enabled,
            show_profile: d.show_profile,
            profile,
            activity: activity.to_string(),
        };
        if self.presence_sent.as_ref() != Some(&input) {
            self.presence.update(input.clone());
            self.presence_sent = Some(input);
        }
    }

    // ------------------------------------------------------------------ chrome

    fn sidebar(&mut self, ui: &mut Ui) {
        let pal = self.pal;
        ui.add_space(6.0);

        let mut selected_rect: Option<Rect> = None;
        let items = [(Page::Home, Icon::Home, "Home"), (Page::Browser, Icon::Folder, "Files")];
        for (page, icon, label) in items {
            let r = widgets::nav_button(ui, &pal, icon, label, self.page == page);
            if r.clicked() {
                self.go(page);
            }
            if self.page == page {
                selected_rect = Some(r.rect);
            }
        }

        ui.with_layout(Layout::bottom_up(Align::Center), |ui| {
            ui.add_space(10.0);
            let r = widgets::nav_button(ui, &pal, Icon::Gear, "Settings", self.page == Page::Settings);
            if r.clicked() {
                self.go(Page::Settings);
            }
            if self.page == Page::Settings {
                selected_rect = Some(r.rect);
            }
        });

        // Sliding selection indicator on the left edge.
        if let Some(r) = selected_rect {
            let ctx = ui.ctx().clone();
            let y = ctx.animate_value_with_time(Id::unique("nav_indicator"), r.center().y, 0.22);
            let left = ui.max_rect().left();
            let bar = Rect::from_center_size(pos2(left + 2.0, y), vec2(3.0, 22.0));
            ui.painter().rect_filled(bar, CornerRadius::same(2), pal.accent);
        }
    }

    fn title_bar(&mut self, ui: &mut Ui) {
        let pal = self.pal;
        let ctx = ui.ctx().clone();
        let rect = ui.max_rect();
        let maximized = ctx.input(|i| i.viewport().maximized.unwrap_or(false));

        // Empty space drags the window; double-click toggles maximize.
        let drag = ui.interact(rect, Id::unique("prism_title_drag"), Sense::click_and_drag());
        if drag.double_clicked() {
            ctx.send_viewport_cmd(ViewportCommand::Maximized(!maximized));
        } else if drag.drag_started_by(egui::PointerButton::Primary) {
            ctx.send_viewport_cmd(ViewportCommand::StartDrag);
        }

        ui.horizontal_centered(|ui| {
            // macOS keeps its native traffic lights at the left.
            ui.add_space(if cfg!(target_os = "macos") { 78.0 } else { 16.0 });
            let (logo, _) = ui.allocate_exact_size(vec2(22.0, 22.0), Sense::hover());
            paint_logo(ui.painter(), logo.center(), 30.0, &pal);
            ui.add_space(4.0);
            ui.label(RichText::new("Prism").size(13.0).strong().color(pal.text));
            let page = match self.page {
                Page::Home => "Home",
                Page::Browser => "Files",
                Page::Settings => "Settings",
            };
            ui.label(RichText::new(format!("/  {page}")).size(12.5).color(pal.text_dim));
            if let Some(g) = &self.game {
                ui.add_space(6.0);
                widgets::badge(ui, &pal, &g.name, pal.text_dim);
            }

            if !cfg!(target_os = "macos") {
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    ui.spacing_mut().item_spacing.x = 0.0;
                    let h = rect.height();
                    if window_button(ui, &pal, WindowButton::Close, h).clicked() {
                        ctx.send_viewport_cmd(ViewportCommand::Close);
                    }
                    let max_kind = if maximized { WindowButton::Restore } else { WindowButton::Maximize };
                    if window_button(ui, &pal, max_kind, h).clicked() {
                        ctx.send_viewport_cmd(ViewportCommand::Maximized(!maximized));
                    }
                    if window_button(ui, &pal, WindowButton::Minimize, h).clicked() {
                        ctx.send_viewport_cmd(ViewportCommand::Minimized(true));
                    }
                });
            }
        });
    }

    /// Edge/corner hit-testing so the borderless window stays resizable.
    fn resize_edges(&self, ctx: &egui::Context) {
        if cfg!(target_os = "macos") || ctx.input(|i| i.viewport().maximized.unwrap_or(false)) {
            return;
        }
        let rect = ctx.content_rect();
        let Some(p) = ctx.input(|i| i.pointer.hover_pos()) else { return };
        let m = 6.0;
        let (l, r, t, b) = (p.x < rect.left() + m, p.x > rect.right() - m, p.y < rect.top() + m, p.y > rect.bottom() - m);
        use egui::{CursorIcon as C, ResizeDirection as D};
        let hit = match (l, r, t, b) {
            (true, _, true, _) => Some((D::NorthWest, C::ResizeNorthWest)),
            (_, true, true, _) => Some((D::NorthEast, C::ResizeNorthEast)),
            (true, _, _, true) => Some((D::SouthWest, C::ResizeSouthWest)),
            (_, true, _, true) => Some((D::SouthEast, C::ResizeSouthEast)),
            (true, ..) => Some((D::West, C::ResizeWest)),
            (_, true, ..) => Some((D::East, C::ResizeEast)),
            (_, _, true, _) => Some((D::North, C::ResizeNorth)),
            (.., true) => Some((D::South, C::ResizeSouth)),
            _ => None,
        };
        if let Some((dir, cursor)) = hit {
            ctx.set_cursor_icon(cursor);
            if ctx.input(|i| i.pointer.primary_pressed()) {
                ctx.send_viewport_cmd(ViewportCommand::BeginResize(dir));
            }
        }
    }

    /// Shrinks and centers the window once if its default size does not fit the
    /// monitor (for example a 1080p screen at 150% scaling).
    fn fit_to_monitor(&mut self, ctx: &egui::Context) {
        if self.fitted {
            return;
        }
        let (monitor, outer) = ctx.input(|i| (i.viewport().monitor_size, i.viewport().outer_rect));
        let (Some(monitor), Some(outer)) = (monitor, outer) else { return };
        self.fitted = true;
        if outer.width() > monitor.x * 0.94 || outer.height() > monitor.y * 0.9 {
            let size = vec2((monitor.x * 0.86).max(720.0), (monitor.y * 0.84).max(480.0));
            ctx.send_viewport_cmd(ViewportCommand::InnerSize(size));
            ctx.send_viewport_cmd(ViewportCommand::OuterPosition(pos2((monitor.x - size.x) * 0.5, (monitor.y - size.y) * 0.45)));
        }
    }

    fn status_bar(&mut self, ui: &mut Ui) {
        let pal = self.pal;
        ui.horizontal_centered(|ui| {
            let (dot, text) = if let Some(e) = &self.bridge_error {
                (pal.danger, format!("Bridge unavailable: {e}"))
            } else if let Some(l) = &self.loading {
                (pal.warning, format!("Loading {} — {}", l.name, l.stage))
            } else if let Some(g) = &self.game {
                (pal.success, format!("{}  ·  {}  ·  {} files", g.name, g.version, g.index.files.len()))
            } else {
                (pal.text_dim, format!("CUE4Parse bridge {}  ·  No profile loaded", self.bridge_version))
            };
            let (r, _) = ui.allocate_exact_size(vec2(8.0, 8.0), Sense::hover());
            ui.painter().circle_filled(r.center(), 3.5, dot);
            ui.add(egui::Label::new(RichText::new(text).size(11.5).color(pal.text_dim)).truncate());
            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                let running = self.jobs.iter().filter(|j| j.lock().unwrap().state == JobState::Running).count();
                if running > 0 {
                    ui.label(RichText::new(format!("{running} job(s) running")).size(11.5).color(pal.text));
                }
                if let Some(w) = &self.natives_warning {
                    ui.label(RichText::new("Codec warning").size(11.5).color(pal.warning)).on_hover_text(w);
                }
                match (&self.server, &self.server_error) {
                    (Some(s), _) => match s.client() {
                        Some(c) => {
                            let engine = if c.engine.is_empty() { String::new() } else { format!(" (UE {})", c.engine) };
                            ui.label(RichText::new(format!("Refraction: {}{engine}", c.project)).size(11.5).color(pal.success))
                                .on_hover_text(format!("Export to UE imports straight into this editor. Server on port {}.", s.port));
                        }
                        None => {
                            ui.label(RichText::new("Refraction: no editor").size(11.5).color(pal.text_dim))
                                .on_hover_text(format!("Open a project with the Refraction plugin. Server on port {}.", s.port));
                        }
                    },
                    (None, Some(e)) => {
                        ui.label(RichText::new("Refraction server off").size(11.5).color(pal.warning)).on_hover_text(e.as_str());
                    }
                    _ => {}
                }
            });
        });
    }

    fn toasts(&mut self, ctx: &egui::Context) {
        let life = 4.5;
        self.toasts.retain(|t| self.now - t.born < life);
        if self.toasts.is_empty() {
            return;
        }
        let pal = self.pal;
        let screen = ctx.content_rect();
        let mut y = screen.bottom() - 44.0;
        let now = self.now;
        let mut dismiss = None;
        for (i, t) in self.toasts.iter().enumerate().rev() {
            let age = (now - t.born) as f32;
            let fade_in = widgets::ease_out(age / 0.2);
            let fade_out = ((life as f32 - age) / 0.4).clamp(0.0, 1.0);
            let alpha = fade_in.min(fade_out);
            let slide = (1.0 - fade_in) * 16.0;
            let color = match t.kind {
                ToastKind::Info => pal.accent,
                ToastKind::Success => pal.success,
                ToastKind::Error => pal.danger,
            };
            let resp = egui::Area::new(Id::unique(("toast", t.born.to_bits())))
                .order(egui::Order::Foreground)
                .pivot(Align2::RIGHT_BOTTOM)
                .fixed_pos(pos2(screen.right() - 16.0 + slide, y))
                .interactable(true)
                .show(ctx, |ui| {
                    ui.set_opacity(alpha);
                    Frame::new()
                        .fill(pal.glass())
                        .stroke(Stroke::new(1.0, pal.border))
                        .corner_radius(CornerRadius::same(12))
                        .shadow(ctx.global_style().visuals.popup_shadow)
                        .inner_margin(Margin::symmetric(12, 9))
                        .show(ui, |ui| {
                            ui.set_max_width(ui.available_width().min(360.0));
                            ui.horizontal(|ui| {
                                let (r, _) = ui.allocate_exact_size(vec2(3.0, 16.0), Sense::hover());
                                ui.painter().rect_filled(r, CornerRadius::same(1), color);
                                ui.add(egui::Label::new(RichText::new(&t.text).size(12.5).color(pal.text)).wrap());
                            });
                        });
                })
                .response;
            if resp.interact(Sense::click()).clicked() {
                dismiss = Some(i);
            }
            y = resp.rect.top() - 8.0;
        }
        if let Some(i) = dismiss {
            self.toasts.remove(i);
        }
        ctx.request_repaint();
    }

    fn page(&mut self, ui: &mut Ui) {
        // Fade + short slide whenever the page changes.
        let t = if self.cfg.theme.animations { widgets::ease_out(((self.now - self.page_changed_at) / 0.22) as f32) } else { 1.0 };
        if t < 1.0 {
            ui.ctx().request_repaint();
        }
        let rect = ui.available_rect_before_wrap().translate(vec2(0.0, (1.0 - t) * 10.0));
        ui.scope_builder(UiBuilder::new().max_rect(rect), |ui| {
            ui.multiply_opacity(t);
            match self.page {
                Page::Home => self.home_page(ui),
                Page::Browser => self.browser_page(ui),
                Page::Settings => self.settings_page(ui),
            }
        });
    }
}

impl eframe::App for PrismApp {
    fn ui(&mut self, ui: &mut Ui, _frame: &mut eframe::Frame) {
        let ctx = ui.ctx().clone();
        self.now = ctx.input(|i| i.time);
        self.fit_to_monitor(&ctx);
        self.drain_messages();
        if let Some(name) = self.autoload.take() {
            match self.cfg.profiles.iter().find(|p| p.name.eq_ignore_ascii_case(&name)).map(|p| p.id) {
                Some(id) => self.load_profile(id),
                None => self.toast(ToastKind::Error, format!("No profile named \"{name}\"")),
            }
        }
        self.apply_theme(&ctx);
        widgets::set_flashlight_enabled(&ctx, self.cfg.theme.flashlight);
        self.update_presence(&ctx);
        self.sync_server(&ctx);
        if self.jobs.iter().any(|j| j.lock().unwrap().state == JobState::Running) {
            ctx.request_repaint_after(std::time::Duration::from_millis(100));
        }

        let pal = self.pal;
        let screen = ui.max_rect();
        let maximized = ctx.input(|i| i.viewport().maximized.unwrap_or(false));
        let r = if cfg!(target_os = "macos") || maximized { 0 } else { WINDOW_RADIUS };
        let painter = ui.painter().clone();

        // Window background + ambient flashlight that the translucent panels sit on.
        painter.rect_filled(screen, CornerRadius::same(r), pal.bg);
        if self.cfg.theme.flashlight {
            let pointer = ctx.input(|i| i.pointer.hover_pos()).filter(|p| screen.contains(*p));
            let t = ctx.animate_bool_with_time(Id::unique("ambient_t"), pointer.is_some(), 0.4);
            if let Some(p) = pointer {
                self.ambient = p;
            }
            if t > 0.0 {
                let x = ctx.animate_value_with_time(Id::unique("ambient_x"), self.ambient.x, 0.18);
                let y = ctx.animate_value_with_time(Id::unique("ambient_y"), self.ambient.y, 0.18);
                let strength = if pal.is_dark() { 0.032 } else { 0.018 };
                painter.add(radial_glow(pos2(x, y), 620.0, pal.accent.gamma_multiply(strength * t), screen, r as f32));
            }
        }
        let title_slot = painter.add(egui::Shape::Noop);
        let status_slot = painter.add(egui::Shape::Noop);
        let nav_slot = painter.add(egui::Shape::Noop);

        let title = egui::Panel::top("prism_title")
            .exact_size(TITLE_H)
            .resizable(false)
            .frame(Frame::NONE)
            .show(ui, |ui| self.title_bar(ui))
            .response
            .rect;
        let status = egui::Panel::bottom("prism_status")
            .exact_size(26.0)
            .resizable(false)
            .frame(Frame::NONE.inner_margin(Margin::symmetric(14, 0)))
            .show(ui, |ui| self.status_bar(ui))
            .response
            .rect;
        let nav = egui::Panel::left("prism_nav")
            .exact_size(78.0)
            .resizable(false)
            .frame(Frame::NONE.inner_margin(Margin::symmetric(0, 10)))
            .show(ui, |ui| self.sidebar(ui))
            .response
            .rect;
        egui::CentralPanel::default().frame(Frame::NONE).show(ui, |ui| self.page(ui));
        self.import_log_window(&ctx);

        // Panel tints, rounded where they meet the window corners.
        let top = CornerRadius { nw: r, ne: r, sw: 0, se: 0 };
        let bottom = CornerRadius { nw: 0, ne: 0, sw: r, se: r };
        painter.set(title_slot, egui::Shape::rect_filled(title, top, pal.panel));
        painter.set(status_slot, egui::Shape::rect_filled(status, bottom, pal.panel));
        painter.set(nav_slot, egui::Shape::rect_filled(nav, 0, pal.panel));
        if r > 0 {
            painter.rect_stroke(screen, CornerRadius::same(r), Stroke::new(1.0, pal.border), StrokeKind::Inside);
        }

        self.json_windows(&ctx);
        self.toasts(&ctx);
        self.resize_edges(&ctx);
        self.autosave(&ctx);
    }

    fn clear_color(&self, _visuals: &egui::Visuals) -> [f32; 4] {
        // Transparent so the rounded window corners are see-through.
        [0.0; 4]
    }

    fn on_exit(&mut self, _gl: Option<&eframe::glow::Context>) {
        let _ = self.cfg.save();
    }
}

const TITLE_H: f32 = 38.0;
const WINDOW_RADIUS: u8 = 12;

#[derive(Clone, Copy, PartialEq)]
enum WindowButton {
    Minimize,
    Maximize,
    Restore,
    Close,
}

fn window_button(ui: &mut Ui, pal: &Palette, kind: WindowButton, height: f32) -> egui::Response {
    let (rect, resp) = ui.allocate_exact_size(vec2(46.0, height), Sense::click());
    let t = widgets::hover_t(ui, resp.id, resp.hovered());
    let (fill, fg) = if kind == WindowButton::Close {
        (lerp_color(Color32::TRANSPARENT, Color32::from_rgb(220, 50, 50), t), lerp_color(pal.text_dim, Color32::WHITE, t))
    } else {
        (lerp_color(Color32::TRANSPARENT, pal.surface_hover, t), lerp_color(pal.text_dim, pal.text, t))
    };
    // The close button sits in the window's top-right corner, so round that corner.
    let maximized = ui.ctx().input(|i| i.viewport().maximized.unwrap_or(false));
    let corner = if kind == WindowButton::Close && !maximized { CornerRadius { ne: WINDOW_RADIUS, ..Default::default() } } else { CornerRadius::ZERO };
    ui.painter().rect_filled(rect, corner, fill);
    let c = rect.center();
    let s = Stroke::new(1.1, fg);
    let p = ui.painter();
    match kind {
        WindowButton::Minimize => {
            p.line_segment([pos2(c.x - 5.0, c.y), pos2(c.x + 5.0, c.y)], s);
        }
        WindowButton::Maximize => {
            p.rect_stroke(Rect::from_center_size(c, vec2(10.0, 10.0)), 2.0, s, StrokeKind::Middle);
        }
        WindowButton::Restore => {
            p.rect_stroke(Rect::from_center_size(c + vec2(-1.5, 1.5), vec2(8.0, 8.0)), 2.0, s, StrokeKind::Middle);
            p.add(egui::Shape::line(vec![pos2(c.x - 2.5, c.y - 4.5), pos2(c.x + 4.5, c.y - 4.5), pos2(c.x + 4.5, c.y + 2.5)], s));
        }
        WindowButton::Close => {
            p.line_segment([pos2(c.x - 5.0, c.y - 5.0), pos2(c.x + 5.0, c.y + 5.0)], s);
            p.line_segment([pos2(c.x + 5.0, c.y - 5.0), pos2(c.x - 5.0, c.y + 5.0)], s);
        }
    }
    resp
}

/// The Prism mark (same geometry as `tools/logo`), drawn in theme colors.
/// `size` is the edge of the 512-unit design square in points.
fn paint_logo(painter: &egui::Painter, c: egui::Pos2, size: f32, pal: &Palette) {
    let k = size / 512.0;
    let p = |x: f32, y: f32| pos2(c.x + (x - 256.0) * k, c.y + (y - 250.0) * k);
    let shade = |t: f32| lerp_color(pal.text, pal.bg, t);
    let line = |a: egui::Pos2, b: egui::Pos2, w: f32, col: Color32| {
        painter.line_segment([a, b], Stroke::new(w * k, col));
        painter.circle_filled(a, w * k * 0.5, col);
        painter.circle_filled(b, w * k * 0.5, col);
    };
    line(p(38.0, 296.0), p(190.0, 258.0), 15.0, shade(0.0));
    line(p(317.0, 242.0), p(470.0, 194.0), 13.0, shade(0.0));
    line(p(328.0, 262.0), p(476.0, 258.0), 13.0, shade(0.4));
    line(p(340.0, 282.0), p(470.0, 322.0), 13.0, shade(0.72));
    let (a, b, cc, g) = (p(256.0, 112.0), p(112.0, 362.0), p(400.0, 362.0), p(256.0, 279.0));
    let tri = |x, y, col: Color32| painter.add(egui::Shape::convex_polygon(vec![x, y, g], col, Stroke::new(0.6, col)));
    tri(a, b, shade(0.0));
    tri(a, cc, shade(0.5));
    tri(b, cc, shade(0.8));
}

/// "3m ago" style relative time.
pub fn relative_time(ts: Option<i64>) -> String {
    let Some(ts) = ts else { return "Never opened".into() };
    let d = (now_secs() - ts).max(0);
    match d {
        0..=59 => "Just now".into(),
        60..=3599 => format!("{}m ago", d / 60),
        3600..=86_399 => format!("{}h ago", d / 3600),
        _ => format!("{}d ago", d / 86_400),
    }
}

/// Paints a full-row hover/selection background with animation.
pub fn row_background(ui: &Ui, pal: &Palette, rect: Rect, id: Id, hovered: bool, selected: bool) {
    let t = ui.ctx().animate_bool_with_time(id.with("row"), hovered, 0.1);
    let fill = if selected { pal.surface_active } else { lerp_color(Color32::TRANSPARENT, pal.surface_hover, t) };
    if fill != Color32::TRANSPARENT {
        ui.painter().rect_filled(rect, CornerRadius::same(7), fill);
    }
    if selected {
        ui.painter().rect_stroke(rect, CornerRadius::same(7), Stroke::new(1.0, lerp_color(pal.border, pal.accent, 0.25)), StrokeKind::Inside);
    }
}

pub fn text_size(ui: &Ui, text: &str, size: f32) -> Vec2 {
    ui.painter().layout_no_wrap(text.to_owned(), FontId::proportional(size), Color32::WHITE).size()
}
