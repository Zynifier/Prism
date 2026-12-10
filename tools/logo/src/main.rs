//! Generates the Prism logo in both theme variants.
//!
//! The mark is a faceted triangular prism: one beam enters the left face and
//! leaves the right face as three diverging rays. Facets and rays use opacity
//! steps of a single color, so each variant stays strictly monochrome.
//!
//! Output (in `assets/logo/`):
//!   prism-dark.svg / prism-light.svg     tile: mark on a rounded square
//!   prism-mark-dark.svg / -light.svg     mark only, transparent background
//!   png/<variant>-<size>.png             rasterized tiles and marks
//!   prism.ico                            Windows icon (dark tile)
//!   prism.iconset/                       macOS iconset (dark tile on Apple's icon grid), for iconutil
//!
//! Run with: cargo run --release --manifest-path tools/logo/Cargo.toml

use std::fs;
use std::path::{Path, PathBuf};

/// Geometry of the mark, in a 512x512 canvas.
mod geo {
    pub const A: (f32, f32) = (256.0, 112.0); // apex
    pub const B: (f32, f32) = (112.0, 362.0); // bottom left
    pub const C: (f32, f32) = (400.0, 362.0); // bottom right
    pub const G: (f32, f32) = (256.0, 279.0); // inner vertex of the facets
    /// Incoming beam: from the left, ending on the left face.
    pub const BEAM: [(f32, f32); 2] = [(38.0, 296.0), (170.0, 263.0)];
    /// Rays leave the right face at staggered points so they never overlap:
    /// (start, end, opacity).
    pub const RAYS: [((f32, f32), (f32, f32), f32); 3] = [
        ((331.0, 242.0), (470.0, 194.0), 1.0),
        ((342.0, 262.0), (476.0, 258.0), 0.6),
        ((354.0, 282.0), (470.0, 322.0), 0.28),
    ];
}

struct Variant {
    name: &'static str,
    bg: &'static str,
    fg: &'static str,
}

const DARK: Variant = Variant { name: "dark", bg: "#000000", fg: "#ffffff" };
const LIGHT: Variant = Variant { name: "light", bg: "#ffffff", fg: "#0a0a0a" };

/// Blends the foreground toward the background: `t` = 0 is pure foreground.
fn shade(v: &Variant, t: f32) -> String {
    let hex = |s: &str, i: usize| u8::from_str_radix(&s[1 + i * 2..3 + i * 2], 16).unwrap() as f32;
    let c: Vec<u8> = (0..3).map(|i| (hex(v.fg, i) + (hex(v.bg, i) - hex(v.fg, i)) * t).round() as u8).collect();
    format!("#{:02x}{:02x}{:02x}", c[0], c[1], c[2])
}

fn mark(v: &Variant) -> String {
    use geo::*;
    let p = |(x, y): (f32, f32)| format!("{x},{y}");
    let mut s = String::new();
    // Beam and rays first: the prism is drawn on top, hiding their inner ends.
    s += &format!(
        r#"<line x1="{}" y1="{}" x2="{}" y2="{}" stroke="{}" stroke-width="15" stroke-linecap="round"/>"#,
        BEAM[0].0, BEAM[0].1, BEAM[1].0 + 20.0, BEAM[1].1 - 5.0, v.fg
    );
    for ((x1, y1), (x2, y2), op) in RAYS {
        let (x1, y1) = (x1 - 14.0, y1);
        s += &format!(
            r#"<line x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}" stroke="{}" stroke-width="13" stroke-linecap="round"/>"#,
            shade(v, 1.0 - op)
        );
    }
    // Facets: lit left face, half-lit right face, dim base. Solid shades, so nothing shows through.
    let facet = |a, b, t: f32| {
        let c = shade(v, t);
        format!(r#"<polygon points="{} {} {}" fill="{c}" stroke="{c}" stroke-width="1.5" stroke-linejoin="round"/>"#, p(a), p(b), p(G))
    };
    s += &facet(A, B, 0.0);
    s += &facet(A, C, 0.5);
    s += &facet(B, C, 0.8);
    s
}

fn svg(v: &Variant, tile: bool) -> String {
    let bg = if tile { format!(r#"<rect width="512" height="512" rx="116" fill="{}"/>"#, v.bg) } else { String::new() };
    format!(
        r#"<svg xmlns="http://www.w3.org/2000/svg" width="512" height="512" viewBox="0 0 512 512">{bg}<g transform="translate(0 6)">{}</g></svg>"#,
        mark(v)
    )
}

/// macOS app icon: the tile on Apple's icon grid. The body is 824 of 1024 px,
/// centred with a transparent margin and a soft shadow, so it matches the size
/// of other apps in the Dock and Finder.
fn macos_svg(v: &Variant) -> String {
    const SCALE: f32 = 824.0 / 1024.0;
    let offset = 512.0 * (1.0 - SCALE) / 2.0;
    format!(
        concat!(
            r#"<svg xmlns="http://www.w3.org/2000/svg" width="512" height="512" viewBox="0 0 512 512">"#,
            r#"<defs><filter id="s" x="-20%" y="-20%" width="140%" height="140%"><feGaussianBlur stdDeviation="5"/></filter></defs>"#,
            r#"<g transform="translate({o} {o}) scale({k})">"#,
            r##"<rect y="6" width="512" height="512" rx="116" fill="#000" opacity="0.28" filter="url(#s)"/>"##,
            r#"<rect width="512" height="512" rx="116" fill="{bg}"/><g transform="translate(0 6)">{mark}</g></g></svg>"#
        ),
        o = offset,
        k = SCALE,
        bg = v.bg,
        mark = mark(v)
    )
}

fn render(svg: &str, size: u32) -> Vec<u8> {
    let tree = resvg::usvg::Tree::from_str(svg, &resvg::usvg::Options::default(), &resvg::usvg::Resolvers::default()).expect("valid svg");
    let mut pixmap = resvg::tiny_skia::Pixmap::new(size, size).unwrap();
    let scale = size as f32 / 512.0;
    resvg::render(&tree, resvg::tiny_skia::Transform::from_scale(scale, scale), &mut pixmap.as_mut());
    pixmap.encode_png().unwrap()
}

/// ICO with PNG-compressed entries (supported since Windows Vista).
fn ico(images: &[(u32, Vec<u8>)]) -> Vec<u8> {
    let mut out = Vec::new();
    out.extend_from_slice(&[0, 0, 1, 0]);
    out.extend_from_slice(&(images.len() as u16).to_le_bytes());
    let mut offset = 6 + 16 * images.len() as u32;
    for (size, png) in images {
        let dim = if *size >= 256 { 0 } else { *size as u8 };
        out.extend_from_slice(&[dim, dim, 0, 0]);
        out.extend_from_slice(&1u16.to_le_bytes()); // planes
        out.extend_from_slice(&32u16.to_le_bytes()); // bpp
        out.extend_from_slice(&(png.len() as u32).to_le_bytes());
        out.extend_from_slice(&offset.to_le_bytes());
        offset += png.len() as u32;
    }
    for (_, png) in images {
        out.extend_from_slice(png);
    }
    out
}

fn write(path: &Path, bytes: &[u8]) {
    if let Some(dir) = path.parent() {
        fs::create_dir_all(dir).unwrap();
    }
    fs::write(path, bytes).unwrap();
    println!("wrote {}", path.display());
}

fn main() {
    let root: PathBuf = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../assets/logo");
    for v in [&DARK, &LIGHT] {
        let tile = svg(v, true);
        let bare = svg(v, false);
        write(&root.join(format!("prism-{}.svg", v.name)), tile.as_bytes());
        write(&root.join(format!("prism-mark-{}.svg", v.name)), bare.as_bytes());
        for size in [1024, 512, 256, 128, 64, 32] {
            write(&root.join(format!("png/prism-{}-{size}.png", v.name)), &render(&tile, size));
        }
        write(&root.join(format!("png/prism-mark-{}-512.png", v.name)), &render(&bare, 512));
    }

    let dark = svg(&DARK, true);
    let entries: Vec<(u32, Vec<u8>)> = [16, 24, 32, 48, 64, 128, 256].iter().map(|&s| (s, render(&dark, s))).collect();
    write(&root.join("prism.ico"), &ico(&entries));

    // macOS iconset; build.sh turns it into AppIcon.icns with iconutil.
    let mac = macos_svg(&DARK);
    write(&root.join("prism-macos.svg"), mac.as_bytes());
    for (base, name) in [(16, "16x16"), (32, "32x32"), (128, "128x128"), (256, "256x256"), (512, "512x512")] {
        write(&root.join(format!("prism.iconset/icon_{name}.png")), &render(&mac, base));
        write(&root.join(format!("prism.iconset/icon_{name}@2x.png")), &render(&mac, base * 2));
    }
}
