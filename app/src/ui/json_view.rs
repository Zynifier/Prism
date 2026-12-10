//! Floating JSON viewer windows: a virtualized, syntax-colored raw view with
//! find, and a lazily parsed collapsible tree view.

use egui::text::LayoutJob;
use egui::{Align, Color32, FontId, Frame, Id, Layout, Margin, RichText, ScrollArea, Sense, Stroke, TextFormat, Ui, vec2};
use serde_json::Value;

use crate::app::{PrismApp, ToastKind};
use crate::theme::Palette;
use crate::ui::widgets::{self, Icon};

const LINE_H: f32 = 17.0;
const MAX_LINE_CHARS: usize = 4000;
const ARRAY_CHUNK: usize = 100;

enum State {
    Loading,
    Ready,
    Failed(String),
}

pub struct JsonViewer {
    pub id: u64,
    pub path: String,
    pub focus: bool,
    open: bool,
    state: State,
    text: String,
    line_starts: Vec<usize>,
    mode: usize,
    tree: Option<Result<Value, String>>,
    find: String,
    find_applied: String,
    matches: Vec<usize>,
    match_cur: usize,
    scroll_to_line: Option<usize>,
    opened_at: Option<f64>,
}

impl JsonViewer {
    pub fn new(id: u64, path: String) -> Self {
        Self {
            id,
            path,
            focus: true,
            open: true,
            state: State::Loading,
            text: String::new(),
            line_starts: Vec::new(),
            mode: 0,
            tree: None,
            find: String::new(),
            find_applied: String::new(),
            matches: Vec::new(),
            match_cur: 0,
            scroll_to_line: None,
            opened_at: None,
        }
    }

    pub fn set_result(&mut self, result: Result<String, String>) {
        match result {
            Ok(text) => {
                self.line_starts = std::iter::once(0).chain(text.match_indices('\n').map(|(i, _)| i + 1)).collect();
                self.text = text;
                self.state = State::Ready;
            }
            Err(e) => self.state = State::Failed(e),
        }
    }

    fn line(&self, i: usize) -> &str {
        let start = self.line_starts[i];
        let end = self.line_starts.get(i + 1).map(|e| e - 1).unwrap_or(self.text.len());
        self.text[start..end].trim_end_matches('\r')
    }

    fn title(&self) -> String {
        let name = self.path.rsplit('/').next().unwrap_or(&self.path);
        format!("{name}  —  JSON")
    }

    fn update_find(&mut self) {
        if self.find == self.find_applied {
            return;
        }
        self.find_applied = self.find.clone();
        self.matches.clear();
        self.match_cur = 0;
        let needle = self.find.to_lowercase();
        if needle.len() < 2 {
            return;
        }
        for i in 0..self.line_starts.len() {
            if self.line(i).to_lowercase().contains(&needle) {
                self.matches.push(i);
            }
        }
        if let Some(&first) = self.matches.first() {
            self.scroll_to_line = Some(first);
        }
    }

    fn step_match(&mut self, forward: bool) {
        if self.matches.is_empty() {
            return;
        }
        let n = self.matches.len();
        self.match_cur = if forward { (self.match_cur + 1) % n } else { (self.match_cur + n - 1) % n };
        self.scroll_to_line = Some(self.matches[self.match_cur]);
    }
}

impl PrismApp {
    pub fn json_windows(&mut self, ctx: &egui::Context) {
        let pal = self.pal;
        let now = self.now;
        let mut toasts: Vec<(ToastKind, String)> = Vec::new();
        for v in &mut self.viewers {
            let opened = *v.opened_at.get_or_insert(now);
            let t = widgets::ease_out(((now - opened) / 0.18) as f32);
            if t < 1.0 {
                ctx.request_repaint();
            }
            let mut open = v.open;
            let resp = egui::Window::new(v.title())
                .id(Id::unique(("json_window", v.id)))
                .open(&mut open)
                .default_size([860.0, 620.0])
                .min_size([420.0, 260.0])
                .collapsible(false)
                .frame(Frame::window(&ctx.global_style()).fill(pal.glass()).inner_margin(Margin::same(12)).multiply_with_opacity(t))
                .show(ctx, |ui| {
                    ui.multiply_opacity(t);
                    viewer_ui(ui, &pal, v, &mut toasts);
                });
            v.open = open;
            if std::mem::take(&mut v.focus) {
                if let Some(r) = resp {
                    ctx.move_to_top(r.response.layer_id);
                }
            }
        }
        self.viewers.retain(|v| v.open);
        for (k, t) in toasts {
            self.toast(k, t);
        }
    }
}

fn viewer_ui(ui: &mut Ui, pal: &Palette, v: &mut JsonViewer, toasts: &mut Vec<(ToastKind, String)>) {
    // Toolbar.
    ui.horizontal(|ui| {
        ui.allocate_ui(vec2(170.0, 34.0), |ui| {
            widgets::tab_bar(ui, pal, Id::unique(("json_tabs", v.id)), &["Raw", "Tree"], &mut v.mode);
        });
        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
            let ready = matches!(v.state, State::Ready);
            ui.add_enabled_ui(ready, |ui| {
                if widgets::icon_button(ui, pal, Icon::Export, "Save as…").clicked() {
                    let name = v.path.rsplit('/').next().unwrap_or("asset").split('.').next().unwrap_or("asset").to_string();
                    if let Some(dest) = rfd::FileDialog::new().set_file_name(format!("{name}.json")).add_filter("JSON", &["json"]).save_file() {
                        match std::fs::write(&dest, v.text.as_bytes()) {
                            Ok(()) => toasts.push((ToastKind::Success, format!("Saved {}", dest.display()))),
                            Err(e) => toasts.push((ToastKind::Error, format!("Save failed: {e}"))),
                        }
                    }
                }
                if widgets::icon_button(ui, pal, Icon::Copy, "Copy all").clicked() {
                    ui.ctx().copy_text(v.text.clone());
                    toasts.push((ToastKind::Info, "JSON copied to clipboard".into()));
                }
                if v.mode == 0 {
                    ui.add_space(6.0);
                    if widgets::icon_button(ui, pal, Icon::Up, "Previous match").clicked() {
                        v.step_match(false);
                    }
                    let label = if v.matches.is_empty() { "0/0".to_string() } else { format!("{}/{}", v.match_cur + 1, v.matches.len()) };
                    ui.label(RichText::new(label).size(11.0).color(pal.text_dim));
                    let r = ui.add(
                        egui::TextEdit::singleline(&mut v.find)
                            .hint_text("Find")
                            .desired_width(180.0)
                            .frame(Frame::new().fill(pal.surface).stroke(Stroke::new(1.0, pal.border)).corner_radius(8).inner_margin(Margin::symmetric(8, 4))),
                    );
                    if r.lost_focus() && ui.input(|i| i.key_pressed(egui::Key::Enter)) {
                        let back = ui.input(|i| i.modifiers.shift);
                        v.step_match(!back);
                        r.request_focus();
                    }
                }
            });
        });
    });

    ui.add(egui::Label::new(RichText::new(&v.path).size(11.0).color(pal.text_dim)).truncate());
    ui.add_space(4.0);

    match &v.state {
        State::Loading => {
            ui.add_space(40.0);
            ui.vertical_centered(|ui| {
                ui.add(egui::Spinner::new().size(20.0).color(pal.text_dim));
                ui.label(RichText::new("Parsing asset…").color(pal.text_dim));
            });
            return;
        }
        State::Failed(e) => {
            ui.add_space(20.0);
            ui.label(RichText::new("Could not read this asset").strong().color(pal.danger));
            ui.add(egui::Label::new(RichText::new(e).size(12.0).color(pal.text_dim)).wrap().selectable(true));
            return;
        }
        State::Ready => {}
    }

    Frame::new().fill(pal.surface).stroke(Stroke::new(1.0, pal.border)).corner_radius(10).inner_margin(Margin::same(6)).show(ui, |ui| {
        ui.set_min_size(ui.available_size());
        if v.mode == 0 {
            v.update_find();
            raw_view(ui, pal, v);
        } else {
            if v.tree.is_none() {
                v.tree = Some(serde_json::from_str::<Value>(&v.text).map_err(|e| e.to_string()));
            }
            match v.tree.as_ref().unwrap() {
                Ok(value) => {
                    ScrollArea::both().id_salt(("json_tree", v.id)).auto_shrink([false, false]).show(ui, |ui| {
                        tree_value(ui, pal, "root", value, Id::unique(("jt", v.id)), 0);
                    });
                }
                Err(e) => {
                    ui.label(RichText::new(format!("Not valid JSON: {e}")).color(pal.danger));
                }
            }
        }
    });
}

fn raw_view(ui: &mut Ui, pal: &Palette, v: &mut JsonViewer) {
    let total = v.line_starts.len();
    let gutter_w = format!("{total}").len() as f32 * 7.5 + 14.0;
    let font = FontId::monospace(12.5);
    let mut area = ScrollArea::both().id_salt(("json_raw", v.id)).auto_shrink([false, false]);
    if let Some(line) = v.scroll_to_line.take() {
        let h = ui.available_height();
        let row = LINE_H + ui.spacing().item_spacing.y * 0.0;
        area = area.vertical_scroll_offset((line as f32 * row - h * 0.35).max(0.0));
    }
    let current = v.matches.get(v.match_cur).copied();
    ui.spacing_mut().item_spacing.y = 0.0;
    area.show_rows(ui, LINE_H, total, |ui, range| {
        for i in range {
            let line = v.line(i);
            let job = highlight_line(line, pal, &font);
            let galley = ui.painter().layout_job(job);
            let width = gutter_w + galley.size().x + 16.0;
            let (rect, _) = ui.allocate_exact_size(vec2(width.max(ui.available_width()), LINE_H), Sense::hover());
            let is_match = v.matches.binary_search(&i).is_ok();
            if is_match {
                let col = if Some(i) == current { crate::theme::lerp_color(pal.surface, pal.warning, 0.35) } else { crate::theme::lerp_color(pal.surface, pal.warning, 0.14) };
                ui.painter().rect_filled(rect, 2.0, col);
            }
            ui.painter().text(
                egui::pos2(rect.left() + gutter_w - 10.0, rect.center().y),
                egui::Align2::RIGHT_CENTER,
                format!("{}", i + 1),
                FontId::monospace(11.0),
                pal.text_dim,
            );
            ui.painter().galley(egui::pos2(rect.left() + gutter_w, rect.center().y - galley.size().y / 2.0), galley, pal.text);
        }
    });
}

/// Tokenizes one pretty-printed JSON line into colored spans.
fn highlight_line(line: &str, pal: &Palette, font: &FontId) -> LayoutJob {
    let mut job = LayoutJob::default();
    let fmt = |c: Color32| TextFormat { font_id: font.clone(), color: c, ..Default::default() };
    let truncated = line.len() > MAX_LINE_CHARS;
    let line = if truncated {
        let mut cut = MAX_LINE_CHARS;
        while !line.is_char_boundary(cut) {
            cut -= 1;
        }
        &line[..cut]
    } else {
        line
    };
    let bytes = line.as_bytes();
    let mut i = 0;
    while i < bytes.len() {
        let c = bytes[i];
        let start = i;
        let color = match c {
            b'"' => {
                i += 1;
                while i < bytes.len() {
                    match bytes[i] {
                        b'\\' => i += 2,
                        b'"' => {
                            i += 1;
                            break;
                        }
                        _ => i += 1,
                    }
                }
                i = i.min(bytes.len());
                let rest = line[i..].trim_start();
                if rest.starts_with(':') { pal.json_key } else { pal.json_string }
            }
            b'-' | b'0'..=b'9' => {
                i += 1;
                while i < bytes.len() && matches!(bytes[i], b'0'..=b'9' | b'.' | b'e' | b'E' | b'+' | b'-') {
                    i += 1;
                }
                pal.json_number
            }
            b't' | b'f' | b'n' if line[i..].starts_with("true") || line[i..].starts_with("false") || line[i..].starts_with("null") => {
                i += if line[i..].starts_with("false") { 5 } else { 4 };
                pal.json_keyword
            }
            b' ' | b'\t' => {
                while i < bytes.len() && matches!(bytes[i], b' ' | b'\t') {
                    i += 1;
                }
                pal.text
            }
            _ => {
                i += line[i..].chars().next().map(|c| c.len_utf8()).unwrap_or(1);
                pal.text_dim
            }
        };
        job.append(&line[start..i], 0.0, fmt(color));
    }
    if truncated {
        job.append(" …", 0.0, fmt(pal.text_dim));
    }
    job
}

fn tree_value(ui: &mut Ui, pal: &Palette, key: &str, value: &Value, id: Id, depth: usize) {
    match value {
        Value::Object(map) => {
            let header = RichText::new(format!("{key}  {{{}}}", map.len())).color(pal.json_key).monospace();
            egui::CollapsingHeader::new(header).id_salt(id).default_open(depth < 2).show(ui, |ui| {
                for (k, v) in map {
                    tree_value(ui, pal, k, v, id.with(k), depth + 1);
                }
            });
        }
        Value::Array(items) => {
            let header = RichText::new(format!("{key}  [{}]", items.len())).color(pal.json_key).monospace();
            egui::CollapsingHeader::new(header).id_salt(id).default_open(depth < 2 && items.len() <= ARRAY_CHUNK).show(ui, |ui| {
                if items.len() <= ARRAY_CHUNK {
                    for (i, v) in items.iter().enumerate() {
                        tree_value(ui, pal, &i.to_string(), v, id.with(i), depth + 1);
                    }
                } else {
                    // Large arrays are grouped so opening them stays cheap.
                    for chunk in 0..items.len().div_ceil(ARRAY_CHUNK) {
                        let start = chunk * ARRAY_CHUNK;
                        let end = (start + ARRAY_CHUNK).min(items.len());
                        let cid = id.with(("chunk", chunk));
                        egui::CollapsingHeader::new(RichText::new(format!("[{start} … {}]", end - 1)).color(pal.text_dim).monospace())
                            .id_salt(cid)
                            .default_open(false)
                            .show(ui, |ui| {
                                for (i, v) in items[start..end].iter().enumerate() {
                                    tree_value(ui, pal, &(start + i).to_string(), v, cid.with(i), depth + 1);
                                }
                            });
                    }
                }
            });
        }
        scalar => {
            ui.horizontal(|ui| {
                ui.spacing_mut().item_spacing.x = 4.0;
                ui.label(RichText::new(format!("{key}:")).color(pal.json_key).monospace());
                let (text, color) = match scalar {
                    Value::String(s) => (format!("\"{s}\""), pal.json_string),
                    Value::Number(n) => (n.to_string(), pal.json_number),
                    Value::Bool(b) => (b.to_string(), pal.json_keyword),
                    _ => ("null".to_string(), pal.json_keyword),
                };
                ui.add(egui::Label::new(RichText::new(text).color(color).monospace()).selectable(true));
            });
        }
    }
}
