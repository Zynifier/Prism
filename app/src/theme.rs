//! OLED-dark and light themes. Colors are blended when switching themes so the
//! change cross-fades instead of snapping.
//!
//! Surfaces are translucent (premultiplied alpha) so the cursor "flashlight"
//! glow painted behind them shows through, giving a layered, glassy look while
//! staying strictly black/white per theme.

use egui::epaint::{Mesh, Shadow};
use egui::{Color32, CornerRadius, Pos2, Rect, Shape, Stroke, Visuals, pos2};

use crate::config::ThemeKind;

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Palette {
    pub bg: Color32,
    pub panel: Color32,
    pub surface: Color32,
    pub surface_hover: Color32,
    pub surface_active: Color32,
    pub border: Color32,
    pub text: Color32,
    pub text_dim: Color32,
    pub accent: Color32,
    pub on_accent: Color32,
    pub success: Color32,
    pub warning: Color32,
    pub danger: Color32,
    pub json_key: Color32,
    pub json_string: Color32,
    pub json_number: Color32,
    pub json_keyword: Color32,
}

/// Premultiplied white with the given alpha (0-255).
const fn white(a: u8) -> Color32 {
    Color32::from_rgba_premultiplied(a, a, a, a)
}

/// Premultiplied black with the given alpha (0-255).
const fn black(a: u8) -> Color32 {
    Color32::from_rgba_premultiplied(0, 0, 0, a)
}

impl Palette {
    pub const OLED: Palette = Palette {
        bg: Color32::from_rgb(0, 0, 0),
        panel: black(150),
        surface: white(12),
        surface_hover: white(24),
        surface_active: white(38),
        border: white(26),
        text: Color32::from_rgb(236, 236, 236),
        text_dim: Color32::from_rgb(132, 132, 132),
        accent: Color32::from_rgb(255, 255, 255),
        on_accent: Color32::from_rgb(0, 0, 0),
        success: Color32::from_rgb(120, 220, 150),
        warning: Color32::from_rgb(240, 200, 110),
        danger: Color32::from_rgb(240, 110, 110),
        json_key: Color32::from_rgb(236, 236, 236),
        json_string: Color32::from_rgb(160, 200, 170),
        json_number: Color32::from_rgb(180, 180, 230),
        json_keyword: Color32::from_rgb(200, 170, 230),
    };

    pub const LIGHT: Palette = Palette {
        bg: Color32::from_rgb(255, 255, 255),
        panel: white(170),
        surface: black(8),
        surface_hover: black(16),
        surface_active: black(28),
        border: black(22),
        text: Color32::from_rgb(18, 18, 18),
        text_dim: Color32::from_rgb(118, 118, 118),
        accent: Color32::from_rgb(10, 10, 10),
        on_accent: Color32::from_rgb(255, 255, 255),
        success: Color32::from_rgb(30, 140, 70),
        warning: Color32::from_rgb(170, 110, 0),
        danger: Color32::from_rgb(200, 40, 40),
        json_key: Color32::from_rgb(18, 18, 18),
        json_string: Color32::from_rgb(30, 120, 60),
        json_number: Color32::from_rgb(40, 60, 180),
        json_keyword: Color32::from_rgb(130, 50, 170),
    };

    pub fn of(kind: ThemeKind) -> Palette {
        match kind {
            ThemeKind::OledDark => Self::OLED,
            ThemeKind::Light => Self::LIGHT,
        }
    }

    pub fn lerp(a: &Palette, b: &Palette, t: f32) -> Palette {
        let l = |x: Color32, y: Color32| lerp_color(x, y, t);
        Palette {
            bg: l(a.bg, b.bg),
            panel: l(a.panel, b.panel),
            surface: l(a.surface, b.surface),
            surface_hover: l(a.surface_hover, b.surface_hover),
            surface_active: l(a.surface_active, b.surface_active),
            border: l(a.border, b.border),
            text: l(a.text, b.text),
            text_dim: l(a.text_dim, b.text_dim),
            accent: l(a.accent, b.accent),
            on_accent: l(a.on_accent, b.on_accent),
            success: l(a.success, b.success),
            warning: l(a.warning, b.warning),
            danger: l(a.danger, b.danger),
            json_key: l(a.json_key, b.json_key),
            json_string: l(a.json_string, b.json_string),
            json_number: l(a.json_number, b.json_number),
            json_keyword: l(a.json_keyword, b.json_keyword),
        }
    }

    pub fn is_dark(&self) -> bool {
        self.bg.r() < 128
    }

    /// Mostly-opaque background for floating things (windows, popups, toasts).
    pub fn glass(&self) -> Color32 {
        self.bg.gamma_multiply(0.9)
    }
}

pub fn lerp_color(a: Color32, b: Color32, t: f32) -> Color32 {
    let t = t.clamp(0.0, 1.0);
    let f = |x: u8, y: u8| (x as f32 + (y as f32 - x as f32) * t).round() as u8;
    Color32::from_rgba_premultiplied(f(a.r(), b.r()), f(a.g(), b.g()), f(a.b(), b.b()), f(a.a(), b.a()))
}

/// Small widgets (buttons, inputs, rows).
pub const RADIUS: u8 = 8;
/// Cards and panels.
pub const CARD_RADIUS: u8 = 14;

/// Builds egui visuals from a palette: flat, translucent, rounded.
pub fn visuals(p: &Palette) -> Visuals {
    let mut v = if p.is_dark() { Visuals::dark() } else { Visuals::light() };
    let r = CornerRadius::same(RADIUS);

    v.override_text_color = Some(p.text);
    v.panel_fill = p.panel;
    v.window_fill = p.glass();
    v.extreme_bg_color = p.surface;
    v.faint_bg_color = p.surface;
    v.text_edit_bg_color = Some(p.surface);
    v.window_stroke = Stroke::new(1.0, p.border);
    v.window_corner_radius = CornerRadius::same(CARD_RADIUS);
    v.menu_corner_radius = CornerRadius::same(10);
    v.window_shadow = Shadow { offset: [0, 12], blur: 40, spread: 0, color: Color32::from_black_alpha(if p.is_dark() { 200 } else { 50 }) };
    v.popup_shadow = Shadow { offset: [0, 6], blur: 20, spread: 0, color: Color32::from_black_alpha(if p.is_dark() { 170 } else { 36 }) };
    v.hyperlink_color = p.accent;
    v.warn_fg_color = p.warning;
    v.error_fg_color = p.danger;
    v.selection.bg_fill = p.surface_active;
    v.selection.stroke = Stroke::new(1.0, p.accent);
    v.indent_has_left_vline = false;
    v.slider_trailing_fill = true;
    v.interact_cursor = Some(egui::CursorIcon::PointingHand);

    let w = &mut v.widgets;
    w.noninteractive.bg_fill = p.panel;
    w.noninteractive.weak_bg_fill = p.panel;
    w.noninteractive.bg_stroke = Stroke::new(1.0, p.border);
    w.noninteractive.fg_stroke = Stroke::new(1.0, p.text);
    w.noninteractive.corner_radius = r;

    w.inactive.bg_fill = p.surface;
    w.inactive.weak_bg_fill = p.surface;
    w.inactive.bg_stroke = Stroke::new(1.0, p.border);
    w.inactive.fg_stroke = Stroke::new(1.0, p.text);
    w.inactive.corner_radius = r;
    w.inactive.expansion = 0.0;

    w.hovered.bg_fill = p.surface_hover;
    w.hovered.weak_bg_fill = p.surface_hover;
    w.hovered.bg_stroke = Stroke::new(1.0, lerp_color(p.border, p.accent, 0.35));
    w.hovered.fg_stroke = Stroke::new(1.5, p.text);
    w.hovered.corner_radius = r;
    w.hovered.expansion = 0.0;

    w.active.bg_fill = p.surface_active;
    w.active.weak_bg_fill = p.surface_active;
    w.active.bg_stroke = Stroke::new(1.0, p.accent);
    w.active.fg_stroke = Stroke::new(2.0, p.accent);
    w.active.corner_radius = r;
    w.active.expansion = 0.0;

    w.open.bg_fill = p.surface_active;
    w.open.weak_bg_fill = p.surface_active;
    w.open.bg_stroke = Stroke::new(1.0, p.border);
    w.open.fg_stroke = Stroke::new(1.0, p.text);
    w.open.corner_radius = r;
    v
}

// ------------------------------------------------------------------ flashlight

/// Signed distance from `p` to a rounded rectangle (negative inside).
fn rounded_rect_sdf(p: Pos2, rect: Rect, radius: f32) -> f32 {
    let c = rect.center();
    let half = rect.size() * 0.5 - egui::vec2(radius, radius);
    let d = egui::vec2((p.x - c.x).abs() - half.x, (p.y - c.y).abs() - half.y);
    let outside = egui::vec2(d.x.max(0.0), d.y.max(0.0)).length();
    outside + d.x.max(d.y).min(0.0) - radius
}

/// A soft radial glow centered on `center`, confined to the rounded `clip` rect.
///
/// Built as a vertex-colored grid mesh so the falloff is smooth and the glow
/// respects rounded corners (vertices outside the shape are fully transparent).
pub fn radial_glow(center: Pos2, radius: f32, color: Color32, clip: Rect, corner: f32) -> Shape {
    let area = Rect::from_center_size(center, egui::Vec2::splat(radius * 2.0)).intersect(clip);
    if !area.is_positive() || color.a() == 0 {
        return Shape::Noop;
    }
    let step = (radius / 14.0).clamp(8.0, 28.0);
    let cols = ((area.width() / step).ceil() as usize).max(1);
    let rows = ((area.height() / step).ceil() as usize).max(1);
    let mut mesh = Mesh::default();
    mesh.reserve_vertices((cols + 1) * (rows + 1));
    mesh.reserve_triangles(cols * rows * 2);
    for y in 0..=rows {
        for x in 0..=cols {
            let p = pos2(
                (area.left() + x as f32 * step).min(area.right()),
                (area.top() + y as f32 * step).min(area.bottom()),
            );
            let d = (p - center).length() / radius;
            let falloff = (1.0 - d).clamp(0.0, 1.0);
            let falloff = falloff * falloff * (3.0 - 2.0 * falloff);
            let inside = if corner > 0.0 { (-rounded_rect_sdf(p, clip, corner) / 2.0).clamp(0.0, 1.0) } else { 1.0 };
            mesh.colored_vertex(p, color.gamma_multiply(falloff * inside));
        }
    }
    let stride = (cols + 1) as u32;
    for y in 0..rows as u32 {
        for x in 0..cols as u32 {
            let i = y * stride + x;
            mesh.add_triangle(i, i + 1, i + stride);
            mesh.add_triangle(i + 1, i + stride + 1, i + stride);
        }
    }
    Shape::mesh(mesh)
}
