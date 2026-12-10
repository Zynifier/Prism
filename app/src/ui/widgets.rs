//! Small custom widgets: vector icons, nav buttons, animated tabs, toggles, cards.

use egui::{
    Align2, Color32, CornerRadius, FontId, Frame, Id, Margin, Rect, Response, RichText, Sense, Shape, Stroke,
    StrokeKind, Ui, Vec2, pos2, vec2,
};

use crate::theme::{CARD_RADIUS, Palette, RADIUS, lerp_color, radial_glow};

pub const ANIM: f32 = 0.16;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Icon {
    Home,
    Folder,
    FolderOpen,
    Gear,
    File,
    Map,
    Search,
    Export,
    Code,
    Up,
    Back,
    Forward,
    Plus,
    Trash,
    Copy,
    Check,
    Close,
    #[allow(dead_code)]
    Profile,
}

/// Paints a minimal line icon into `rect`.
pub fn paint_icon(painter: &egui::Painter, rect: Rect, icon: Icon, color: Color32) {
    let s = rect.width().min(rect.height());
    let c = rect.center();
    let st = Stroke::new((s * 0.085).max(1.2), color);
    let p = |x: f32, y: f32| pos2(c.x + x * s, c.y + y * s);
    match icon {
        Icon::Home => {
            painter.add(Shape::line(vec![p(-0.36, -0.02), p(0.0, -0.34), p(0.36, -0.02)], st));
            painter.add(Shape::line(vec![p(-0.26, -0.1), p(-0.26, 0.32), p(0.26, 0.32), p(0.26, -0.1)], st));
            painter.add(Shape::line(vec![p(-0.07, 0.32), p(-0.07, 0.1), p(0.07, 0.1), p(0.07, 0.32)], st));
        }
        Icon::Folder | Icon::FolderOpen => {
            let pts = vec![p(-0.38, -0.26), p(-0.12, -0.26), p(-0.04, -0.17), p(0.38, -0.17), p(0.38, 0.28), p(-0.38, 0.28)];
            painter.add(Shape::closed_line(pts, st));
            if icon == Icon::FolderOpen {
                painter.line_segment([p(-0.38, -0.05), p(0.38, -0.05)], st);
            }
        }
        Icon::Gear => {
            painter.circle_stroke(c, s * 0.13, st);
            painter.circle_stroke(c, s * 0.27, st);
            for i in 0..8 {
                let a = i as f32 * std::f32::consts::TAU / 8.0;
                let d = vec2(a.cos(), a.sin());
                painter.line_segment([c + d * s * 0.27, c + d * s * 0.38], st);
            }
        }
        Icon::File | Icon::Code | Icon::Map => {
            let pts = vec![p(-0.26, -0.36), p(0.1, -0.36), p(0.28, -0.18), p(0.28, 0.36), p(-0.26, 0.36)];
            painter.add(Shape::closed_line(pts, st));
            painter.add(Shape::line(vec![p(0.1, -0.36), p(0.1, -0.18), p(0.28, -0.18)], st));
            match icon {
                Icon::Code => {
                    painter.add(Shape::line(vec![p(-0.05, 0.0), p(-0.14, 0.1), p(-0.05, 0.2)], st));
                    painter.add(Shape::line(vec![p(0.07, 0.0), p(0.16, 0.1), p(0.07, 0.2)], st));
                }
                Icon::Map => {
                    painter.add(Shape::line(vec![p(-0.14, 0.2), p(-0.03, 0.02), p(0.05, 0.12), p(0.16, -0.02)], st));
                }
                _ => {}
            }
        }
        Icon::Search => {
            painter.circle_stroke(p(-0.06, -0.06), s * 0.22, st);
            painter.line_segment([p(0.1, 0.1), p(0.32, 0.32)], st);
        }
        Icon::Export => {
            painter.line_segment([p(0.0, 0.14), p(0.0, -0.34)], st);
            painter.add(Shape::line(vec![p(-0.16, -0.18), p(0.0, -0.34), p(0.16, -0.18)], st));
            painter.add(Shape::line(vec![p(-0.32, 0.0), p(-0.32, 0.32), p(0.32, 0.32), p(0.32, 0.0)], st));
        }
        Icon::Up => {
            painter.line_segment([p(0.0, 0.3), p(0.0, -0.3)], st);
            painter.add(Shape::line(vec![p(-0.22, -0.08), p(0.0, -0.3), p(0.22, -0.08)], st));
        }
        Icon::Back => {
            painter.line_segment([p(0.3, 0.0), p(-0.3, 0.0)], st);
            painter.add(Shape::line(vec![p(-0.08, -0.22), p(-0.3, 0.0), p(-0.08, 0.22)], st));
        }
        Icon::Forward => {
            painter.line_segment([p(-0.3, 0.0), p(0.3, 0.0)], st);
            painter.add(Shape::line(vec![p(0.08, -0.22), p(0.3, 0.0), p(0.08, 0.22)], st));
        }
        Icon::Plus => {
            painter.line_segment([p(0.0, -0.3), p(0.0, 0.3)], st);
            painter.line_segment([p(-0.3, 0.0), p(0.3, 0.0)], st);
        }
        Icon::Trash => {
            painter.line_segment([p(-0.32, -0.22), p(0.32, -0.22)], st);
            painter.add(Shape::line(vec![p(-0.1, -0.22), p(-0.1, -0.34), p(0.1, -0.34), p(0.1, -0.22)], st));
            painter.add(Shape::line(vec![p(-0.24, -0.22), p(-0.2, 0.34), p(0.2, 0.34), p(0.24, -0.22)], st));
        }
        Icon::Copy => {
            painter.rect_stroke(Rect::from_min_max(p(-0.3, -0.18), p(0.14, 0.34)), 1.5, st, StrokeKind::Middle);
            painter.add(Shape::line(vec![p(-0.14, -0.18), p(-0.14, -0.34), p(0.3, -0.34), p(0.3, 0.18), p(0.14, 0.18)], st));
        }
        Icon::Check => {
            painter.add(Shape::line(vec![p(-0.3, 0.0), p(-0.08, 0.22), p(0.3, -0.2)], st));
        }
        Icon::Close => {
            painter.line_segment([p(-0.24, -0.24), p(0.24, 0.24)], st);
            painter.line_segment([p(0.24, -0.24), p(-0.24, 0.24)], st);
        }
        Icon::Profile => {
            painter.circle_stroke(p(0.0, -0.12), s * 0.15, st);
            painter.add(Shape::line(vec![p(-0.3, 0.34), p(-0.24, 0.14), p(0.0, 0.08), p(0.24, 0.14), p(0.3, 0.34)], st));
        }
    }
}

pub fn file_icon(ext: &str) -> Icon {
    match ext.to_ascii_lowercase().as_str() {
        "umap" => Icon::Map,
        "json" | "ini" | "txt" | "xml" | "uplugin" | "uproject" | "lua" | "csv" => Icon::Code,
        _ => Icon::File,
    }
}

/// Smoothly animated 0..1 hover factor for a widget.
pub fn hover_t(ui: &Ui, id: Id, hovered: bool) -> f32 {
    ui.ctx().animate_bool_with_time(id.with("hover"), hovered, ANIM)
}

/// Sidebar navigation button (icon + small caption).
pub fn nav_button(ui: &mut Ui, pal: &Palette, icon: Icon, label: &str, selected: bool) -> Response {
    let (rect, resp) = ui.allocate_exact_size(vec2(ui.available_width(), 54.0), Sense::click());
    let t = hover_t(ui, resp.id, resp.hovered() || selected);
    let inner = rect.shrink2(vec2(10.0, 3.0));
    ui.painter().rect_filled(inner, CornerRadius::same(12), lerp_color(Color32::TRANSPARENT, pal.surface_hover, t * if selected { 1.0 } else { 0.8 }));
    let (glow, _) = flashlight(ui, pal, resp.id, inner, 12.0, 70.0, 0.10);
    ui.painter().add(glow);
    let painter = ui.painter();
    let color = lerp_color(pal.text_dim, pal.text, t);
    let icon_rect = Rect::from_center_size(pos2(rect.center().x, rect.top() + 21.0), Vec2::splat(20.0));
    paint_icon(painter, icon_rect, icon, color);
    painter.text(pos2(rect.center().x, rect.top() + 40.0), Align2::CENTER_CENTER, label, FontId::proportional(10.0), color);
    resp.on_hover_cursor(egui::CursorIcon::PointingHand)
}

/// Clickable icon-only button.
pub fn icon_button(ui: &mut Ui, pal: &Palette, icon: Icon, tooltip: &str) -> Response {
    let (rect, resp) = ui.allocate_exact_size(Vec2::splat(26.0), Sense::click());
    let t = hover_t(ui, resp.id, resp.hovered());
    let enabled = ui.is_enabled();
    ui.painter().rect_filled(rect, CornerRadius::same(RADIUS), lerp_color(Color32::TRANSPARENT, pal.surface_hover, t));
    let col = if enabled { lerp_color(pal.text_dim, pal.text, t) } else { pal.border };
    paint_icon(ui.painter(), rect.shrink(5.0), icon, col);
    resp.on_hover_text(tooltip)
}

/// Accent-filled button (white on OLED, black on light).
pub fn primary_button(ui: &mut Ui, pal: &Palette, text: &str, width: Option<f32>) -> Response {
    let galley = ui.painter().layout_no_wrap(text.to_owned(), FontId::proportional(13.0), pal.on_accent);
    let w = width.unwrap_or(galley.size().x + 28.0);
    let (rect, resp) = ui.allocate_exact_size(vec2(w, 32.0), Sense::click());
    let enabled = ui.is_enabled();
    let t = hover_t(ui, resp.id, resp.hovered() && enabled);
    let press = if resp.is_pointer_button_down_on() { 0.92 } else { 1.0 };
    let fill = if enabled { lerp_color(pal.accent, pal.text_dim, t * 0.25) } else { pal.surface_active };
    let r = Rect::from_center_size(rect.center(), rect.size() * press);
    ui.painter().rect_filled(r, CornerRadius::same(RADIUS), fill);
    let text_col = if enabled { pal.on_accent } else { pal.text_dim };
    ui.painter().text(r.center(), Align2::CENTER_CENTER, text, FontId::proportional(13.0), text_col);
    resp.on_hover_cursor(egui::CursorIcon::PointingHand)
}

/// Outlined secondary button with optional icon.
pub fn secondary_button(ui: &mut Ui, pal: &Palette, icon: Option<Icon>, text: &str) -> Response {
    let font = FontId::proportional(13.0);
    let tw = ui.painter().layout_no_wrap(text.to_owned(), font.clone(), pal.text).size().x;
    let iw = if icon.is_some() { 20.0 } else { 0.0 };
    let (rect, resp) = ui.allocate_exact_size(vec2(tw + iw + 26.0, 32.0), Sense::click());
    let enabled = ui.is_enabled();
    let t = hover_t(ui, resp.id, resp.hovered() && enabled);
    ui.painter().rect_filled(rect, CornerRadius::same(RADIUS), lerp_color(pal.surface, pal.surface_hover, t));
    ui.painter().rect_stroke(rect, CornerRadius::same(RADIUS), Stroke::new(1.0, lerp_color(pal.border, pal.text_dim, t * 0.6)), StrokeKind::Inside);
    let col = if enabled { pal.text } else { pal.text_dim };
    let mut x = rect.left() + 12.0;
    if let Some(i) = icon {
        paint_icon(ui.painter(), Rect::from_center_size(pos2(x + 7.0, rect.center().y), Vec2::splat(15.0)), i, col);
        x += iw;
    }
    ui.painter().text(pos2(x, rect.center().y), Align2::LEFT_CENTER, text, font, col);
    resp.on_hover_cursor(egui::CursorIcon::PointingHand)
}

/// Horizontal tab strip with a sliding underline. Returns true when the selection changed.
pub fn tab_bar(ui: &mut Ui, pal: &Palette, id: Id, tabs: &[&str], selected: &mut usize) -> bool {
    let mut changed = false;
    let font = FontId::proportional(13.0);
    let mut rects = Vec::with_capacity(tabs.len());
    let (bar_rect, _) = ui.allocate_exact_size(vec2(ui.available_width(), 34.0), Sense::hover());
    let mut x = bar_rect.left();
    for (i, tab) in tabs.iter().enumerate() {
        let w = ui.painter().layout_no_wrap((*tab).to_owned(), font.clone(), pal.text).size().x + 24.0;
        let r = Rect::from_min_size(pos2(x, bar_rect.top()), vec2(w, bar_rect.height()));
        let resp = ui.interact(r, id.with(i), Sense::click());
        if resp.clicked() && *selected != i {
            *selected = i;
            changed = true;
        }
        let t = hover_t(ui, resp.id, resp.hovered() || *selected == i);
        ui.painter().text(r.center(), Align2::CENTER_CENTER, *tab, font.clone(), lerp_color(pal.text_dim, pal.text, t));
        rects.push(r);
        x += w;
    }
    ui.painter().line_segment([bar_rect.left_bottom(), bar_rect.right_bottom()], Stroke::new(1.0, pal.border));
    if let Some(sel) = rects.get(*selected) {
        let ctx = ui.ctx();
        let lx = ctx.animate_value_with_time(id.with("ul_x"), sel.left() - bar_rect.left(), 0.2);
        let lw = ctx.animate_value_with_time(id.with("ul_w"), sel.width(), 0.2);
        let r = Rect::from_min_size(pos2(bar_rect.left() + lx + 8.0, bar_rect.bottom() - 2.0), vec2((lw - 16.0).max(0.0), 2.0));
        ui.painter().rect_filled(r, CornerRadius::same(1), pal.accent);
    }
    ui.add_space(8.0);
    changed
}

/// Animated on/off switch.
pub fn toggle(ui: &mut Ui, pal: &Palette, on: &mut bool) -> Response {
    let size = vec2(34.0, 18.0);
    let (rect, mut resp) = ui.allocate_exact_size(size, Sense::click());
    if resp.clicked() {
        *on = !*on;
        resp.mark_changed();
    }
    let t = ui.ctx().animate_bool_with_time(resp.id, *on, ANIM);
    let r = rect.height() / 2.0;
    let track = lerp_color(pal.surface_active, pal.accent, t);
    ui.painter().rect_filled(rect, CornerRadius::same(r as u8), track);
    ui.painter().rect_stroke(rect, CornerRadius::same(r as u8), Stroke::new(1.0, pal.border), StrokeKind::Inside);
    let cx = egui::lerp((rect.left() + r)..=(rect.right() - r), t);
    let knob = lerp_color(pal.text_dim, pal.on_accent, t);
    ui.painter().circle_filled(pos2(cx, rect.center().y), r - 3.0, knob);
    resp.on_hover_cursor(egui::CursorIcon::PointingHand)
}

/// A labelled settings row: title + description on the left, a control on the right.
pub fn setting_row(ui: &mut Ui, pal: &Palette, title: &str, desc: &str, control: impl FnOnce(&mut Ui)) {
    // Hairline separator between consecutive rows (not above the first one).
    if ui.cursor().top() > ui.min_rect().top() + 1.0 {
        let r = ui.available_rect_before_wrap();
        ui.painter().line_segment([pos2(r.left(), r.top()), pos2(r.right(), r.top())], Stroke::new(1.0, pal.border));
    }
    Frame::new().inner_margin(Margin::symmetric(0, 10)).show(ui, |ui| {
        ui.horizontal(|ui| {
            ui.vertical(|ui| {
                ui.label(RichText::new(title).size(13.5).color(pal.text));
                if !desc.is_empty() {
                    ui.label(RichText::new(desc).size(11.5).color(pal.text_dim));
                }
            });
            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), control);
        });
    });
}

pub fn bool_row(ui: &mut Ui, pal: &Palette, title: &str, desc: &str, value: &mut bool) {
    setting_row(ui, pal, title, desc, |ui| {
        toggle(ui, pal, value);
    });
}

/// Glassy card with a cursor-following flashlight glow and a lit border.
pub fn card<R>(ui: &mut Ui, pal: &Palette, add: impl FnOnce(&mut Ui) -> R) -> R {
    let id = ui.next_auto_id().with("card");
    let out = Frame::new()
        .fill(pal.surface)
        .stroke(Stroke::new(1.0, pal.border))
        .corner_radius(CornerRadius::same(CARD_RADIUS))
        .inner_margin(Margin::same(18))
        .show(ui, |ui| {
            // Reserved slot: painted after the frame fill but beneath the content.
            let slot = ui.painter().add(Shape::Noop);
            (slot, add(ui))
        });
    let (slot, inner) = out.inner;
    let rect = out.response.rect;
    let (glow, t) = flashlight(ui, pal, id, rect, CARD_RADIUS as f32, 320.0, 0.06);
    ui.painter().set(slot, glow);
    if t > 0.0 {
        ui.painter().rect_stroke(rect, CornerRadius::same(CARD_RADIUS), Stroke::new(1.0, pal.accent.gamma_multiply(0.12 * t)), StrokeKind::Inside);
    }
    inner
}

const FLASHLIGHT_KEY: &str = "prism_flashlight_enabled";

/// Globally enables/disables the flashlight effect (set once per frame by the app).
pub fn set_flashlight_enabled(ctx: &egui::Context, on: bool) {
    ctx.data_mut(|d| d.insert_temp(Id::unique(FLASHLIGHT_KEY), on));
}

/// Cursor-following glow confined to `rect`. Returns the shape and the 0..1 fade.
///
/// The last pointer position is remembered so the glow fades out where the
/// cursor left instead of jumping.
pub fn flashlight(ui: &Ui, pal: &Palette, id: Id, rect: Rect, corner: f32, radius: f32, strength: f32) -> (Shape, f32) {
    let ctx = ui.ctx();
    let enabled = ctx.data(|d| d.get_temp::<bool>(Id::unique(FLASHLIGHT_KEY))).unwrap_or(true);
    let pos_id = id.with("flash_pos");
    let hovered = enabled && ui.rect_contains_pointer(rect);
    if hovered {
        if let Some(p) = ctx.pointer_hover_pos() {
            ctx.data_mut(|d| d.insert_temp(pos_id, p));
        }
    }
    let t = ctx.animate_bool_with_time(id.with("flash_t"), hovered, 0.25);
    if t <= 0.0 {
        return (Shape::Noop, 0.0);
    }
    let Some(center) = ctx.data(|d| d.get_temp::<egui::Pos2>(pos_id)) else { return (Shape::Noop, 0.0) };
    // Black-on-white glows read as shadows, so keep them fainter in the light theme.
    let strength = if pal.is_dark() { strength } else { strength * 0.45 };
    (radial_glow(center, radius, pal.accent.gamma_multiply(strength * t), rect, corner), t)
}

pub fn section_label(ui: &mut Ui, pal: &Palette, text: &str) {
    ui.label(RichText::new(text.to_uppercase()).size(10.5).strong().color(pal.text_dim));
    ui.add_space(4.0);
}

pub fn page_title(ui: &mut Ui, pal: &Palette, title: &str, subtitle: &str) {
    ui.label(RichText::new(title).size(22.0).strong().color(pal.text));
    if !subtitle.is_empty() {
        ui.label(RichText::new(subtitle).size(12.5).color(pal.text_dim));
    }
    ui.add_space(14.0);
}

/// Thin animated progress bar. `progress` None = indeterminate.
pub fn progress_bar(ui: &mut Ui, pal: &Palette, id: Id, progress: Option<f32>) {
    let (rect, _) = ui.allocate_exact_size(vec2(ui.available_width(), 4.0), Sense::hover());
    ui.painter().rect_filled(rect, CornerRadius::same(2), pal.surface_active);
    match progress {
        Some(p) => {
            let shown = ui.ctx().animate_value_with_time(id, p.clamp(0.0, 1.0), 0.3);
            let r = Rect::from_min_size(rect.min, vec2(rect.width() * shown, rect.height()));
            ui.painter().rect_filled(r, CornerRadius::same(2), pal.accent);
        }
        None => {
            let t = (ui.input(|i| i.time) * 0.8).fract() as f32;
            let w = rect.width() * 0.3;
            let x0 = rect.left() - w + (rect.width() + w) * t;
            let r = Rect::from_min_max(pos2(x0.max(rect.left()), rect.top()), pos2((x0 + w).min(rect.right()), rect.bottom()));
            ui.painter().rect_filled(r, CornerRadius::same(2), pal.accent);
            ui.ctx().request_repaint();
        }
    }
}

/// Small rounded pill/badge.
pub fn badge(ui: &mut Ui, pal: &Palette, text: &str, color: Color32) {
    let font = FontId::proportional(10.5);
    let g = ui.painter().layout_no_wrap(text.to_owned(), font, color);
    let (rect, _) = ui.allocate_exact_size(g.size() + vec2(12.0, 6.0), Sense::hover());
    ui.painter().rect_filled(rect, CornerRadius::same(8), lerp_color(pal.surface, color, 0.12));
    ui.painter().rect_stroke(rect, CornerRadius::same(8), Stroke::new(1.0, lerp_color(pal.border, color, 0.4)), StrokeKind::Inside);
    ui.painter().galley(rect.min + vec2(6.0, 3.0), g, color);
}

/// Key/value line used in detail panels; the value is selectable and wraps.
pub fn detail_field(ui: &mut Ui, pal: &Palette, key: &str, value: &str, highlight: bool) {
    ui.label(RichText::new(key).size(11.0).color(pal.text_dim));
    let rt = RichText::new(value).size(12.5).color(if highlight { pal.accent } else { pal.text });
    ui.add(egui::Label::new(if highlight { rt.strong() } else { rt }).selectable(true).wrap());
    ui.add_space(8.0);
}

pub fn ease_out(t: f32) -> f32 {
    1.0 - (1.0 - t.clamp(0.0, 1.0)).powi(3)
}
