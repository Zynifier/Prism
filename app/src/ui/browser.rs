//! File browser: folder tree, virtualized asset list, and detail panel.

use std::collections::{HashMap, HashSet};
use std::sync::Arc;

use egui::{Align, Align2, Color32, FontId, Frame, Id, Key, Layout, Margin, Rect, RichText, ScrollArea, Sense, Stroke, Ui, Vec2, pos2, vec2};
use serde_json::Value;

use crate::app::{PrismApp, ToastKind, row_background};
use crate::config::to_ue_package_path;
use crate::index::{FileIndex, ROOT, human_size};
use crate::jobs::target_path;
use crate::theme::Palette;
use crate::ui::widgets::{self, Icon, file_icon, paint_icon};

const ROW_H: f32 = 24.0;
const TREE_ROW_H: f32 = 22.0;

pub enum Info {
    Loading,
    Ready(Value),
    Failed(String),
}

struct SearchResults {
    query: String,
    ids: Vec<u32>,
    truncated: bool,
}

#[derive(Default)]
pub struct BrowserState {
    dir: u32,
    expanded: HashSet<u32>,
    selected: Option<u32>,
    selected_dir: Option<u32>,
    back: Vec<u32>,
    forward: Vec<u32>,
    search: String,
    search_dirty_at: Option<f64>,
    searching: bool,
    results: Option<SearchResults>,
    info: HashMap<u32, Info>,
    reset_list_scroll: bool,
    scroll_to_row: Option<usize>,
}

impl BrowserState {
    pub fn info_ready(&mut self, file: u32, result: Result<Value, String>) {
        self.info.insert(
            file,
            match result {
                Ok(v) => Info::Ready(v),
                Err(e) => Info::Failed(e),
            },
        );
    }

    pub fn search_ready(&mut self, query: String, ids: Vec<u32>, truncated: bool) {
        if query == self.search.trim() {
            self.searching = false;
            self.results = Some(SearchResults { query, ids, truncated });
            self.reset_list_scroll = true;
        }
    }

    fn navigate(&mut self, index: &FileIndex, dir: u32, record: bool) {
        if dir == self.dir && self.results.is_none() {
            return;
        }
        if record && dir != self.dir {
            self.back.push(self.dir);
            self.forward.clear();
        }
        self.dir = dir;
        self.search.clear();
        self.results = None;
        self.search_dirty_at = None;
        self.selected = None;
        self.selected_dir = None;
        self.reset_list_scroll = true;
        let mut cur = index.dirs[dir as usize].parent;
        while let Some(p) = cur {
            self.expanded.insert(p);
            cur = index.dirs[p as usize].parent;
        }
    }

    /// Rows of the list: (is_dir, id).
    fn row_count(&self, index: &FileIndex) -> usize {
        match &self.results {
            Some(r) => r.ids.len(),
            None => {
                let d = &index.dirs[self.dir as usize];
                d.dirs.len() + d.files.len()
            }
        }
    }

    fn row(&self, index: &FileIndex, i: usize) -> (bool, u32) {
        match &self.results {
            Some(r) => (false, r.ids[i]),
            None => {
                let d = &index.dirs[self.dir as usize];
                if i < d.dirs.len() { (true, d.dirs[i]) } else { (false, d.files[i - d.dirs.len()]) }
            }
        }
    }

    fn selected_row(&self, index: &FileIndex) -> Option<usize> {
        match (&self.results, self.selected, self.selected_dir) {
            (Some(r), Some(f), _) => r.ids.iter().position(|&x| x == f),
            (None, Some(f), _) => {
                let d = &index.dirs[self.dir as usize];
                d.files.iter().position(|&x| x == f).map(|p| p + d.dirs.len())
            }
            (None, None, Some(sd)) => index.dirs[self.dir as usize].dirs.iter().position(|&x| x == sd),
            _ => None,
        }
    }
}

enum Action {
    Navigate(u32),
    Back,
    Forward,
    Up,
    Toggle(u32),
    SelectFile(u32),
    SelectDir(u32),
    OpenJson(u32),
    ExportFile(u32),
    ExportDir(u32),
    Copy(String),
    Reveal(u32),
}

impl PrismApp {
    pub fn browser_page(&mut self, ui: &mut Ui) {
        let pal = self.pal;
        let Some(game) = &self.game else {
            empty_state(ui, &pal, self.loading.is_some());
            return;
        };
        let index = game.index.clone();
        let generation = self.generation;
        let mut actions: Vec<Action> = Vec::new();

        // Debounced background search.
        if let Some(at) = self.browser.search_dirty_at {
            if self.now - at > 0.18 {
                self.browser.search_dirty_at = None;
                let q = self.browser.search.trim().to_string();
                if q.is_empty() {
                    self.browser.results = None;
                    self.browser.searching = false;
                    self.browser.reset_list_scroll = true;
                } else {
                    self.browser.searching = true;
                    self.worker.search(generation, index.clone(), q);
                }
            } else {
                ui.ctx().request_repaint_after(std::time::Duration::from_millis(60));
            }
        }

        // ------------------------------------------------ toolbar
        egui::Panel::top("browser_toolbar")
            .exact_size(48.0)
            .resizable(false)
            .show_separator_line(true)
            .frame(Frame::new().fill(pal.panel).inner_margin(Margin::symmetric(14, 0)))
            .show(ui, |ui| {
                ui.horizontal_centered(|ui| {
                    ui.add_enabled_ui(!self.browser.back.is_empty(), |ui| {
                        if widgets::icon_button(ui, &pal, Icon::Back, "Back").clicked() {
                            actions.push(Action::Back);
                        }
                    });
                    ui.add_enabled_ui(!self.browser.forward.is_empty(), |ui| {
                        let r = widgets::icon_button(ui, &pal, Icon::Forward, "Forward");
                        if r.clicked() {
                            actions.push(Action::Forward);
                        }
                    });
                    ui.add_enabled_ui(self.browser.dir != ROOT, |ui| {
                        if widgets::icon_button(ui, &pal, Icon::Up, "Parent folder").clicked() {
                            actions.push(Action::Up);
                        }
                    });
                    ui.add_space(6.0);
                    breadcrumb(ui, &pal, &index, self.browser.dir, self.browser.results.is_some(), &mut actions);

                    ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                        let edit = egui::TextEdit::singleline(&mut self.browser.search)
                            .hint_text("Search all files…")
                            .desired_width(280.0)
                            .frame(Frame::new().fill(pal.surface).stroke(Stroke::new(1.0, pal.border)).corner_radius(10).inner_margin(Margin::symmetric(28, 6)));
                        let r = ui.add(edit);
                        paint_icon(ui.painter(), Rect::from_center_size(pos2(r.rect.left() + 13.0, r.rect.center().y), Vec2::splat(14.0)), Icon::Search, pal.text_dim);
                        if r.changed() {
                            self.browser.search_dirty_at = Some(self.now);
                        }
                        if ui.input(|i| i.modifiers.command && i.key_pressed(Key::F)) {
                            r.request_focus();
                        }
                        if self.browser.searching {
                            ui.add(egui::Spinner::new().size(14.0).color(pal.text_dim));
                        }
                    });
                });
            });

        // ------------------------------------------------ folder tree
        egui::Panel::left("browser_tree")
            .default_size(240.0)
            .size_range(160.0..=(ui.available_width() * 0.28).max(160.0))
            .frame(Frame::new().fill(pal.panel).inner_margin(Margin::symmetric(6, 8)))
            .show(ui, |ui| {
                folder_tree(ui, &pal, &index, &self.browser, &mut actions);
            });

        // ------------------------------------------------ details
        egui::Panel::right("browser_details")
            .default_size(300.0)
            .size_range(230.0..=(ui.available_width() * 0.34).max(230.0))
            .frame(Frame::new().fill(pal.panel).inner_margin(Margin::same(16)))
            .show(ui, |ui| {
                self.details_panel(ui, &index, &mut actions);
            });

        // ------------------------------------------------ list
        egui::CentralPanel::default().frame(Frame::new().inner_margin(Margin::symmetric(10, 6))).show(ui, |ui| {
            asset_list(ui, &pal, &index, &mut self.browser, &mut actions);
        });

        self.apply_browser_actions(actions, &index);
    }

    fn details_panel(&mut self, ui: &mut Ui, index: &FileIndex, actions: &mut Vec<Action>) {
        let pal = self.pal;
        let generation = self.generation;
        if let Some(f) = self.browser.selected {
            if !self.browser.info.contains_key(&f) {
                self.browser.info.insert(f, Info::Loading);
                self.worker.asset_info(generation, f, index.path(f).to_string());
            }
            let path = index.path(f);
            let ext = index.extension(f);
            let ue = to_ue_package_path(path);
            let redirected = target_path(&self.cfg.redirects, path);
            let info = self.browser.info.get(&f);

            ScrollArea::vertical().id_salt("details_scroll").auto_shrink([false, false]).show(ui, |ui| {
                ui.horizontal(|ui| {
                    let (r, _) = ui.allocate_exact_size(vec2(36.0, 36.0), Sense::hover());
                    ui.painter().rect_filled(r, 6.0, pal.surface);
                    paint_icon(ui.painter(), r.shrink(7.0), file_icon(ext), pal.text);
                    ui.vertical(|ui| {
                        ui.add(egui::Label::new(RichText::new(index.name(f)).size(14.5).strong().color(pal.text)).wrap());
                        ui.label(RichText::new(ext.to_uppercase()).size(11.0).color(pal.text_dim));
                    });
                });
                ui.add_space(12.0);

                let (type_text, exports) = match info {
                    Some(Info::Ready(v)) => (v["mainType"].as_str().unwrap_or("Unknown").to_string(), v["exports"].as_array().cloned()),
                    Some(Info::Failed(e)) => (format!("Error: {e}"), None),
                    _ => ("Reading…".to_string(), None),
                };
                widgets::detail_field(ui, &pal, "Asset type", &type_text, false);
                widgets::detail_field(ui, &pal, "Path", path, false);
                widgets::detail_field(ui, &pal, "Package path", &ue, false);
                widgets::detail_field(ui, &pal, "Redirected path", &redirected, redirected != ue);
                widgets::detail_field(ui, &pal, "Size", &human_size(index.files[f as usize].shown_size), false);
                if let Some(Info::Ready(v)) = info {
                    if let Some(c) = v["compression"].as_str().filter(|c| !c.is_empty() && *c != "None") {
                        widgets::detail_field(ui, &pal, "Compression", c, false);
                    }
                }

                ui.add_space(4.0);
                if widgets::primary_button(ui, &pal, "Export to UE", Some(ui.available_width())).clicked() {
                    actions.push(Action::ExportFile(f));
                }
                ui.add_space(6.0);
                ui.horizontal(|ui| {
                    if widgets::secondary_button(ui, &pal, Some(Icon::Code), "Open JSON").clicked() {
                        actions.push(Action::OpenJson(f));
                    }
                    if widgets::secondary_button(ui, &pal, Some(Icon::Copy), "Copy path").clicked() {
                        actions.push(Action::Copy(path.to_string()));
                    }
                });

                if let Some(exports) = exports.filter(|e| !e.is_empty()) {
                    ui.add_space(16.0);
                    widgets::section_label(ui, &pal, &format!("Exports ({})", exports.len()));
                    for e in exports.iter().take(300) {
                        ui.horizontal(|ui| {
                            ui.add(egui::Label::new(RichText::new(e["name"].as_str().unwrap_or("")).size(12.0).color(pal.text)).truncate());
                            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                ui.label(RichText::new(e["type"].as_str().unwrap_or("")).size(11.0).color(pal.text_dim));
                            });
                        });
                    }
                    if exports.len() > 300 {
                        ui.label(RichText::new(format!("… and {} more", exports.len() - 300)).size(11.0).color(pal.text_dim));
                    }
                }
            });
        } else {
            let d = self.browser.selected_dir.unwrap_or(self.browser.dir);
            let dir = &index.dirs[d as usize];
            let name = if d == ROOT { "All files" } else { dir.name.as_str() };
            ui.horizontal(|ui| {
                let (r, _) = ui.allocate_exact_size(vec2(36.0, 36.0), Sense::hover());
                ui.painter().rect_filled(r, 6.0, pal.surface);
                paint_icon(ui.painter(), r.shrink(7.0), Icon::Folder, pal.text);
                ui.vertical(|ui| {
                    ui.label(RichText::new(name).size(14.5).strong().color(pal.text));
                    ui.label(RichText::new("Folder").size(11.0).color(pal.text_dim));
                });
            });
            ui.add_space(12.0);
            if d != ROOT {
                widgets::detail_field(ui, &pal, "Path", &dir.path, false);
                let ue = to_ue_package_path(&format!("{}/", dir.path));
                let redirected = self.cfg.redirects.redirect_path(&ue);
                widgets::detail_field(ui, &pal, "Package path", &ue, false);
                widgets::detail_field(ui, &pal, "Redirected path", &redirected, redirected != ue);
            }
            widgets::detail_field(ui, &pal, "Files", &format!("{}", dir.total_files), false);
            widgets::detail_field(ui, &pal, "Subfolders", &format!("{}", dir.dirs.len()), false);
            if d != ROOT {
                ui.add_space(4.0);
                let label = format!("Export folder ({} files)", dir.total_files);
                if widgets::primary_button(ui, &pal, &label, Some(ui.available_width())).clicked() {
                    actions.push(Action::ExportDir(d));
                }
            }
            ui.add_space(14.0);
            ui.label(RichText::new("Select an asset to see its details. Double-click to open the JSON viewer.").size(11.5).color(pal.text_dim));
        }
    }

    fn apply_browser_actions(&mut self, actions: Vec<Action>, index: &Arc<FileIndex>) {
        for a in actions {
            let b = &mut self.browser;
            match a {
                Action::Navigate(d) => b.navigate(index, d, true),
                Action::Back => {
                    if let Some(d) = b.back.pop() {
                        b.forward.push(b.dir);
                        b.navigate(index, d, false);
                    }
                }
                Action::Forward => {
                    if let Some(d) = b.forward.pop() {
                        b.back.push(b.dir);
                        b.navigate(index, d, false);
                    }
                }
                Action::Up => {
                    if let Some(p) = index.dirs[b.dir as usize].parent {
                        b.navigate(index, p, true);
                    }
                }
                Action::Toggle(d) => {
                    if !b.expanded.remove(&d) {
                        b.expanded.insert(d);
                    }
                }
                Action::SelectFile(f) => {
                    b.selected = Some(f);
                    b.selected_dir = None;
                }
                Action::SelectDir(d) => {
                    b.selected = None;
                    b.selected_dir = Some(d);
                }
                Action::OpenJson(f) => self.open_json(index.path(f).to_string()),
                Action::ExportFile(f) => {
                    let name = index.name(f).to_string();
                    self.export(name, vec![index.path(f).to_string()]);
                }
                Action::ExportDir(d) => {
                    let mut files = Vec::new();
                    collect_files(index, d, &mut files);
                    let name = format!("{}/ ({} files)", index.dirs[d as usize].name, files.len());
                    let paths = files.into_iter().map(|f| index.path(f).to_string()).collect();
                    self.export(name, paths);
                }
                Action::Copy(text) => {
                    self.toast(ToastKind::Info, "Copied to clipboard");
                    self.ctx.copy_text(text);
                }
                Action::Reveal(f) => {
                    let dir = index.files[f as usize].dir;
                    let b = &mut self.browser;
                    b.navigate(index, dir, true);
                    b.selected = Some(f);
                    b.scroll_to_row = b.selected_row(index);
                }
            }
        }
    }
}

fn collect_files(index: &FileIndex, d: u32, out: &mut Vec<u32>) {
    let dir = &index.dirs[d as usize];
    out.extend_from_slice(&dir.files);
    for &c in &dir.dirs {
        collect_files(index, c, out);
    }
}

fn empty_state(ui: &mut Ui, pal: &Palette, loading: bool) {
    ui.add_space(ui.available_height() * 0.35);
    ui.vertical_centered(|ui| {
        let (r, _) = ui.allocate_exact_size(vec2(48.0, 48.0), Sense::hover());
        paint_icon(ui.painter(), r, Icon::FolderOpen, pal.text_dim);
        ui.add_space(8.0);
        if loading {
            ui.label(RichText::new("Loading game…").size(15.0).color(pal.text));
            ui.add(egui::Spinner::new().size(18.0).color(pal.text_dim));
        } else {
            ui.label(RichText::new("No game loaded").size(15.0).color(pal.text));
            ui.label(RichText::new("Load a profile from Home to browse its files.").size(12.0).color(pal.text_dim));
        }
    });
}

fn breadcrumb(ui: &mut Ui, pal: &Palette, index: &FileIndex, dir: u32, searching: bool, actions: &mut Vec<Action>) {
    let crumb = |ui: &mut Ui, text: &str, current: bool| -> bool {
        let color = if current { pal.text } else { pal.text_dim };
        ui.add(egui::Label::new(RichText::new(text).size(12.5).color(color)).sense(Sense::click()))
            .on_hover_cursor(egui::CursorIcon::PointingHand)
            .clicked()
    };
    if searching {
        ui.label(RichText::new("Search results").size(12.5).color(pal.text));
        return;
    }
    if crumb(ui, "Root", dir == ROOT) {
        actions.push(Action::Navigate(ROOT));
    }
    let chain = index.breadcrumb(dir);
    // Keep long chains readable by eliding the middle.
    let skip = chain.len().saturating_sub(5);
    if skip > 0 {
        ui.label(RichText::new("›  …").size(12.5).color(pal.text_dim));
    }
    for (i, &d) in chain.iter().enumerate().skip(skip) {
        ui.label(RichText::new("›").size(12.5).color(pal.text_dim));
        if crumb(ui, &index.dirs[d as usize].name, i + 1 == chain.len()) {
            actions.push(Action::Navigate(d));
        }
    }
}

fn folder_tree(ui: &mut Ui, pal: &Palette, index: &FileIndex, state: &BrowserState, actions: &mut Vec<Action>) {
    // Flatten the visible part of the tree, then render only on-screen rows.
    let mut rows: Vec<(u32, u16)> = Vec::new();
    fn walk(index: &FileIndex, expanded: &HashSet<u32>, d: u32, depth: u16, rows: &mut Vec<(u32, u16)>) {
        for &c in &index.dirs[d as usize].dirs {
            rows.push((c, depth));
            if expanded.contains(&c) {
                walk(index, expanded, c, depth + 1, rows);
            }
        }
    }
    walk(index, &state.expanded, ROOT, 0, &mut rows);

    ScrollArea::both().id_salt("tree_scroll").auto_shrink([false, false]).show_rows(ui, TREE_ROW_H, rows.len(), |ui, range| {
        for &(d, depth) in &rows[range] {
            let dir = &index.dirs[d as usize];
            let indent = depth as f32 * 12.0;
            let label_w = super::super::app::text_size(ui, &dir.name, 12.5).x;
            let width = ui.available_width().max(indent + label_w + 60.0);
            let (rect, _) = ui.allocate_exact_size(vec2(width, TREE_ROW_H), Sense::hover());
            let resp = ui.interact(rect, Id::unique(("tree_row", d)), Sense::click());
            let selected = state.dir == d && state.results.is_none();
            row_background(ui, pal, rect, resp.id, resp.hovered(), selected);

            let chevron = Rect::from_min_size(pos2(rect.left() + indent, rect.top()), vec2(16.0, TREE_ROW_H));
            let open = state.expanded.contains(&d);
            if !dir.dirs.is_empty() {
                let cresp = ui.interact(chevron, Id::unique(("tree_chev", d)), Sense::click());
                let t = ui.ctx().animate_bool_with_time(Id::unique(("tree_chev_anim", d)), open, 0.12);
                paint_chevron(ui, chevron.center(), t, if cresp.hovered() { pal.text } else { pal.text_dim });
                if cresp.clicked() {
                    actions.push(Action::Toggle(d));
                }
            }
            let icon_rect = Rect::from_center_size(pos2(chevron.right() + 8.0, rect.center().y), Vec2::splat(14.0));
            paint_icon(ui.painter(), icon_rect, if open { Icon::FolderOpen } else { Icon::Folder }, if selected { pal.text } else { pal.text_dim });
            ui.painter().text(
                pos2(icon_rect.right() + 6.0, rect.center().y),
                Align2::LEFT_CENTER,
                &dir.name,
                FontId::proportional(12.5),
                if selected { pal.text } else { lerp_dim(pal, resp.hovered()) },
            );
            if resp.clicked() {
                actions.push(Action::Navigate(d));
            }
            if resp.double_clicked() && !dir.dirs.is_empty() {
                actions.push(Action::Toggle(d));
            }
        }
    });
}

fn lerp_dim(pal: &Palette, hovered: bool) -> Color32 {
    if hovered { pal.text } else { crate::theme::lerp_color(pal.text_dim, pal.text, 0.6) }
}

fn paint_chevron(ui: &Ui, c: egui::Pos2, open_t: f32, color: Color32) {
    let a = open_t * std::f32::consts::FRAC_PI_2;
    let rot = |x: f32, y: f32| pos2(c.x + x * a.cos() - y * a.sin(), c.y + x * a.sin() + y * a.cos());
    ui.painter().add(egui::Shape::line(vec![rot(-2.0, -4.0), rot(2.0, 0.0), rot(-2.0, 4.0)], Stroke::new(1.4, color)));
}

fn asset_list(ui: &mut Ui, pal: &Palette, index: &FileIndex, state: &mut BrowserState, actions: &mut Vec<Action>) {
    let total = state.row_count(index);

    // Header.
    ui.horizontal(|ui| {
        let w = ui.available_width();
        let (rect, _) = ui.allocate_exact_size(vec2(w, 26.0), Sense::hover());
        let (type_x, size_x) = columns(rect);
        let f = FontId::proportional(11.0);
        let summary = match &state.results {
            Some(r) => format!("Name  ·  {}{} results for \"{}\"", r.ids.len(), if r.truncated { "+" } else { "" }, r.query),
            None => format!("Name  ·  {} items", total),
        };
        ui.painter().text(pos2(rect.left() + 8.0, rect.center().y), Align2::LEFT_CENTER, summary, f.clone(), pal.text_dim);
        ui.painter().text(pos2(type_x, rect.center().y), Align2::LEFT_CENTER, "Type", f.clone(), pal.text_dim);
        ui.painter().text(pos2(size_x, rect.center().y), Align2::RIGHT_CENTER, "Size", f, pal.text_dim);
        ui.painter().line_segment([rect.left_bottom(), rect.right_bottom()], Stroke::new(1.0, pal.border));
    });

    // Keyboard navigation (when no text field has focus).
    if !ui.ctx().text_edit_focused() && total > 0 {
        let (down, up, enter, back) = ui.input(|i| (i.key_pressed(Key::ArrowDown), i.key_pressed(Key::ArrowUp), i.key_pressed(Key::Enter), i.key_pressed(Key::Backspace)));
        if down || up {
            let cur = state.selected_row(index);
            let next = match cur {
                None => 0,
                Some(c) if down => (c + 1).min(total - 1),
                Some(c) => c.saturating_sub(1),
            };
            let (is_dir, id) = state.row(index, next);
            actions.push(if is_dir { Action::SelectDir(id) } else { Action::SelectFile(id) });
            state.scroll_to_row = Some(next);
        }
        if enter {
            if let Some(f) = state.selected {
                actions.push(Action::OpenJson(f));
            } else if let Some(d) = state.selected_dir {
                actions.push(Action::Navigate(d));
            }
        }
        if back && state.results.is_none() {
            actions.push(Action::Up);
        }
    }

    if total == 0 {
        ui.add_space(40.0);
        ui.vertical_centered(|ui| {
            ui.label(RichText::new(if state.results.is_some() { "No matches" } else { "Empty folder" }).color(pal.text_dim));
        });
        return;
    }

    let mut area = ScrollArea::vertical().id_salt(("list_scroll", state.dir)).auto_shrink([false, false]);
    if std::mem::take(&mut state.reset_list_scroll) {
        area = area.vertical_scroll_offset(0.0);
    }
    if let Some(row) = state.scroll_to_row.take() {
        // Keep the selected row in view: center it if it is far away.
        let h = ui.available_height();
        let y = row as f32 * (ROW_H + ui.spacing().item_spacing.y);
        let current = ui.ctx().data(|d| d.get_temp::<f32>(Id::unique("list_offset"))).unwrap_or(0.0);
        if y < current || y + ROW_H > current + h - ROW_H {
            area = area.vertical_scroll_offset((y - h * 0.4).max(0.0));
        }
    }
    let searching = state.results.is_some();
    let out = area.show_rows(ui, ROW_H, total, |ui, range| {
        for i in range {
            let (is_dir, id) = state.row(index, i);
            let (rect, _) = ui.allocate_exact_size(vec2(ui.available_width(), ROW_H), Sense::hover());
            let resp = ui.interact(rect, Id::unique(("list_row", is_dir, id)), Sense::click());
            let selected = if is_dir { state.selected_dir == Some(id) } else { state.selected == Some(id) };
            row_background(ui, pal, rect, resp.id, resp.hovered(), selected);
            let (type_x, size_x) = columns(rect);
            let icon_rect = Rect::from_center_size(pos2(rect.left() + 16.0, rect.center().y), Vec2::splat(15.0));
            let name_font = FontId::proportional(12.5);
            let clip = Rect::from_min_max(rect.min, pos2(type_x - 10.0, rect.max.y));
            let painter = ui.painter().with_clip_rect(clip);
            if is_dir {
                let d = &index.dirs[id as usize];
                paint_icon(ui.painter(), icon_rect, Icon::Folder, pal.text);
                painter.text(pos2(rect.left() + 32.0, rect.center().y), Align2::LEFT_CENTER, &d.name, name_font, pal.text);
                ui.painter().text(pos2(type_x, rect.center().y), Align2::LEFT_CENTER, "Folder", FontId::proportional(11.5), pal.text_dim);
                ui.painter().text(pos2(size_x, rect.center().y), Align2::RIGHT_CENTER, format!("{} files", d.total_files), FontId::proportional(11.5), pal.text_dim);
            } else {
                let ext = index.extension(id);
                paint_icon(ui.painter(), icon_rect, file_icon(ext), pal.text_dim);
                let name_rect = painter.text(pos2(rect.left() + 32.0, rect.center().y), Align2::LEFT_CENTER, index.name(id), name_font, pal.text);
                if searching {
                    let dir = &index.dirs[index.files[id as usize].dir as usize].path;
                    painter.text(pos2(name_rect.right() + 10.0, rect.center().y), Align2::LEFT_CENTER, dir, FontId::proportional(11.0), pal.text_dim);
                }
                ui.painter().text(pos2(type_x, rect.center().y), Align2::LEFT_CENTER, ext.to_uppercase(), FontId::proportional(11.5), pal.text_dim);
                ui.painter().text(pos2(size_x, rect.center().y), Align2::RIGHT_CENTER, human_size(index.files[id as usize].shown_size), FontId::proportional(11.5), pal.text_dim);
            }

            if resp.clicked() {
                actions.push(if is_dir { Action::SelectDir(id) } else { Action::SelectFile(id) });
            }
            if resp.double_clicked() {
                actions.push(if is_dir { Action::Navigate(id) } else { Action::OpenJson(id) });
            }
            resp.context_menu(|ui| {
                if is_dir {
                    if ui.button("Open").clicked() {
                        actions.push(Action::Navigate(id));
                        ui.close();
                    }
                    if ui.button("Export folder to UE").clicked() {
                        actions.push(Action::ExportDir(id));
                        ui.close();
                    }
                    if ui.button("Copy path").clicked() {
                        actions.push(Action::Copy(index.dirs[id as usize].path.clone()));
                        ui.close();
                    }
                } else {
                    actions.push(Action::SelectFile(id));
                    if ui.button("Open JSON").clicked() {
                        actions.push(Action::OpenJson(id));
                        ui.close();
                    }
                    if ui.button("Export to UE").clicked() {
                        actions.push(Action::ExportFile(id));
                        ui.close();
                    }
                    if ui.button("Copy path").clicked() {
                        actions.push(Action::Copy(index.path(id).to_string()));
                        ui.close();
                    }
                    if searching && ui.button("Show in folder").clicked() {
                        actions.push(Action::Reveal(id));
                        ui.close();
                    }
                }
            });
        }
    });
    ui.ctx().data_mut(|d| d.insert_temp(Id::unique("list_offset"), out.state.clamped_offset().y));
}

/// X positions of the Type (left-aligned) and Size (right-aligned) columns.
fn columns(rect: Rect) -> (f32, f32) {
    let size_x = rect.right() - 10.0;
    let type_x = (size_x - 190.0).max(rect.left() + 160.0);
    (type_x, size_x)
}
