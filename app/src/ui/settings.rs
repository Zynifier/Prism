//! Settings page: profiles, asset import settings, redirection, and themes.

use egui::{Align, Align2, Color32, CornerRadius, FontId, Frame, Id, Layout, Margin, Rect, RichText, ScrollArea, Sense, Stroke, StrokeKind, Ui, pos2, vec2};

use crate::app::{PrismApp, row_background};
use crate::config::{ActorMode, NaniteSource, ClassRedirect, Config, DynamicKey, PathRedirect, PropertyRedirect, ThemeKind, to_ue_package_path};
use crate::theme::{Palette, lerp_color};
use crate::ui::widgets::{self, Icon};

const CATEGORIES: [&str; 6] = ["Profiles", "Asset Settings", "Redirection", "Refraction", "Themes", "Discord"];
const ASSET_TABS: [&str; 10] = ["Generic", "Textures", "Meshes", "Animation", "Audio", "Materials", "Tables", "Levels", "Blueprints", "Blacklist"];
const LABEL_W: f32 = 150.0;

pub struct SettingsState {
    category: usize,
    profile: Option<u64>,
    profile_tab: usize,
    asset_tab: usize,
    redirect_tab: usize,
    version_filter: String,
    show_keys: bool,
    confirm_delete: Option<u64>,
    redirect_test: String,
    install_result: Option<Result<String, String>>,
}

impl SettingsState {
    pub fn new(cfg: &Config) -> Self {
        Self {
            category: 0,
            profile: cfg.active_profile.or_else(|| cfg.profiles.first().map(|p| p.id)),
            profile_tab: 0,
            asset_tab: 0,
            install_result: None,
            redirect_tab: 0,
            version_filter: String::new(),
            show_keys: false,
            confirm_delete: None,
            redirect_test: "/Game/".into(),
        }
    }

    pub fn open_profile(&mut self, id: u64) {
        self.category = 0;
        self.profile = Some(id);
        self.profile_tab = 0;
    }
}

impl PrismApp {
    pub fn settings_page(&mut self, ui: &mut Ui) {
        let pal = self.pal;

        // Category picker.
        egui::Panel::left("settings_categories")
            .exact_size(if ui.available_width() < 980.0 { 168.0 } else { 200.0 })
            .resizable(false)
            .frame(Frame::new().fill(pal.panel).inner_margin(Margin::symmetric(10, 24)))
            .show(ui, |ui| {
                ui.label(RichText::new("Settings").size(20.0).strong().color(pal.text));
                ui.add_space(16.0);
                let mut sel_rect = None;
                for (i, name) in CATEGORIES.iter().enumerate() {
                    let (rect, _) = ui.allocate_exact_size(vec2(ui.available_width(), 32.0), Sense::hover());
                    let resp = ui.interact(rect, Id::unique(("settings_cat", i)), Sense::click());
                    let selected = self.settings.category == i;
                    row_background(ui, &pal, rect, resp.id, resp.hovered(), false);
                    if selected {
                        sel_rect = Some(rect);
                    }
                    let t = widgets::hover_t(ui, resp.id, resp.hovered() || selected);
                    ui.painter().text(pos2(rect.left() + 14.0, rect.center().y), Align2::LEFT_CENTER, *name, FontId::proportional(13.0), lerp_color(pal.text_dim, pal.text, t));
                    if resp.clicked() {
                        self.settings.category = i;
                    }
                }
                if let Some(r) = sel_rect {
                    let ctx = ui.ctx().clone();
                    let y = ctx.animate_value_with_time(Id::unique("settings_cat_ind"), r.center().y, 0.2);
                    let bg = Rect::from_center_size(pos2(r.center().x, y), r.size());
                    ui.painter().rect_filled(bg, CornerRadius::same(4), lerp_color(Color32::TRANSPARENT, pal.surface_active, 0.8));
                    ui.painter().text(
                        pos2(bg.left() + 14.0, bg.center().y),
                        Align2::LEFT_CENTER,
                        CATEGORIES[self.settings.category],
                        FontId::proportional(13.0),
                        pal.text,
                    );
                    ui.painter().rect_filled(Rect::from_center_size(pos2(bg.left() + 3.0, y), vec2(2.5, 16.0)), CornerRadius::same(1), pal.accent);
                }
            });

        egui::CentralPanel::default().frame(Frame::new().inner_margin(Margin::symmetric(28, 24))).show(ui, |ui| match self.settings.category {
            0 => self.profiles_settings(ui),
            1 => self.asset_settings(ui),
            2 => self.redirect_settings(ui),
            3 => self.refraction_settings(ui),
            4 => self.theme_settings(ui),
            _ => self.discord_settings(ui),
        });
    }

    // ------------------------------------------------------------------ profiles

    fn profiles_settings(&mut self, ui: &mut Ui) {
        let pal = self.pal;
        if self.settings.profile.and_then(|id| self.cfg.profile(id)).is_none() {
            self.settings.profile = self.cfg.profiles.first().map(|p| p.id);
        }

        egui::Panel::left("profile_list")
            .exact_size(if ui.available_width() < 720.0 { 170.0 } else { 220.0 })
            .resizable(false)
            .show_separator_line(false)
            .frame(Frame::new().inner_margin(Margin { left: 0, right: 16, top: 0, bottom: 0 }))
            .show(ui, |ui| {
                ui.horizontal(|ui| {
                    widgets::section_label(ui, &pal, "Profiles");
                    ui.with_layout(Layout::right_to_left(Align::Min), |ui| {
                        if widgets::icon_button(ui, &pal, Icon::Plus, "New profile").clicked() {
                            let id = self.cfg.new_profile();
                            self.settings.open_profile(id);
                        }
                    });
                });
                ScrollArea::vertical().id_salt("profile_list_scroll").auto_shrink([false, false]).show(ui, |ui| {
                    let loaded = self.game.as_ref().map(|g| g.profile_id);
                    for p in &self.cfg.profiles {
                        let (rect, _) = ui.allocate_exact_size(vec2(ui.available_width(), 40.0), Sense::hover());
                        let resp = ui.interact(rect, Id::unique(("profile_row", p.id)), Sense::click());
                        let selected = self.settings.profile == Some(p.id);
                        row_background(ui, &pal, rect, resp.id, resp.hovered(), selected);
                        ui.painter().text(pos2(rect.left() + 10.0, rect.top() + 13.0), Align2::LEFT_CENTER, &p.name, FontId::proportional(13.0), pal.text);
                        let sub = if loaded == Some(p.id) { "Loaded".to_string() } else { p.version.trim_start_matches("GAME_").to_string() };
                        ui.painter().text(pos2(rect.left() + 10.0, rect.top() + 28.0), Align2::LEFT_CENTER, sub, FontId::proportional(10.5), if loaded == Some(p.id) { pal.success } else { pal.text_dim });
                        if resp.clicked() {
                            self.settings.profile = Some(p.id);
                            self.settings.confirm_delete = None;
                        }
                    }
                });
            });

        egui::CentralPanel::default().frame(Frame::new()).show(ui, |ui| {
            let Some(id) = self.settings.profile else {
                ui.add_space(40.0);
                ui.vertical_centered(|ui| {
                    ui.label(RichText::new("No profiles yet").size(15.0).color(pal.text));
                    ui.add_space(8.0);
                    if widgets::primary_button(ui, &pal, "Create profile", None).clicked() {
                        let id = self.cfg.new_profile();
                        self.settings.open_profile(id);
                    }
                });
                return;
            };

            // Header with actions.
            let mut load = false;
            let mut duplicate = false;
            let mut delete = false;
            ui.horizontal(|ui| {
                let name = self.cfg.profile(id).map(|p| p.name.clone()).unwrap_or_default();
                ui.label(RichText::new(name).size(20.0).strong().color(pal.text));
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    let confirming = self.settings.confirm_delete == Some(id);
                    if widgets::secondary_button(ui, &pal, Some(Icon::Trash), if confirming { "Confirm delete" } else { "Delete" }).clicked() {
                        if confirming { delete = true } else { self.settings.confirm_delete = Some(id) }
                    }
                    if widgets::secondary_button(ui, &pal, Some(Icon::Copy), "Duplicate").clicked() {
                        duplicate = true;
                    }
                    let is_loaded = self.game.as_ref().map(|g| g.profile_id) == Some(id);
                    if widgets::primary_button(ui, &pal, if is_loaded { "Reload" } else { "Load" }, None).clicked() {
                        load = true;
                    }
                });
            });
            ui.add_space(10.0);
            // AES is intentionally the last tab.
            widgets::tab_bar(ui, &pal, Id::unique("profile_tabs"), &["General", "AES"], &mut self.settings.profile_tab);

            ScrollArea::vertical().id_salt("profile_scroll").auto_shrink([false, false]).show(ui, |ui| {
                ui.set_max_width(ui.available_width().min(820.0));
                widgets::card(ui, &pal, |ui| {
                    if self.settings.profile_tab == 0 {
                        self.profile_general(ui, id);
                    } else {
                        self.profile_aes(ui, id);
                    }
                });
            });

            if load {
                self.load_profile(id);
            }
            if duplicate {
                if let Some(src) = self.cfg.profile(id).cloned() {
                    let new_id = self.cfg.new_profile();
                    if let Some(p) = self.cfg.profile_mut(new_id) {
                        *p = crate::config::Profile { id: new_id, name: format!("{} copy", src.name), last_opened: None, ..src };
                    }
                    self.settings.open_profile(new_id);
                }
            }
            if delete {
                self.cfg.profiles.retain(|p| p.id != id);
                if self.cfg.active_profile == Some(id) {
                    self.cfg.active_profile = None;
                }
                self.settings.profile = self.cfg.profiles.first().map(|p| p.id);
                self.settings.confirm_delete = None;
            }
        });
    }

    fn profile_general(&mut self, ui: &mut Ui, id: u64) {
        let pal = self.pal;
        let versions = &self.versions;
        let filter = &mut self.settings.version_filter;
        let Some(p) = self.cfg.profile_mut(id) else { return };

        form_row(ui, &pal, "Name", "Shown on the home page.", |ui| {
            ui.add(egui::TextEdit::singleline(&mut p.name).desired_width(f32::INFINITY));
        });
        form_row(ui, &pal, "Game directory", "Folder containing the .pak / .utoc files (usually …/Content/Paks).", |ui| {
            if widgets::secondary_button(ui, &pal, Some(Icon::Folder), "Browse").clicked() {
                if let Some(dir) = rfd::FileDialog::new().pick_folder() {
                    p.game_dir = dir.to_string_lossy().into_owned();
                }
            }
            ui.add(egui::TextEdit::singleline(&mut p.game_dir).hint_text("C:/Games/MyGame/Content/Paks").desired_width(f32::INFINITY));
        });
        form_row(ui, &pal, "Engine version", "The Unreal Engine version (or game) the files were cooked with.", |ui| {
            if versions.is_empty() {
                ui.add(egui::TextEdit::singleline(&mut p.version).desired_width(f32::INFINITY));
                return;
            }
            egui::ComboBox::from_id_salt(("version_combo", id))
                .selected_text(p.version.clone())
                .width(ui.available_width())
                .height(320.0)
                .show_ui(ui, |ui| {
                    ui.add(egui::TextEdit::singleline(filter).hint_text("Filter…").desired_width(f32::INFINITY));
                    let f = filter.to_ascii_lowercase();
                    for v in versions.iter().filter(|v| f.is_empty() || v.to_ascii_lowercase().contains(&f)) {
                        ui.selectable_value(&mut p.version, v.clone(), v.as_str());
                    }
                });
        });
        form_row(ui, &pal, "Mappings", "Optional .usmap file, required for unversioned UE5 games.", |ui| {
            if !p.mappings_path.is_empty() && widgets::icon_button(ui, &pal, Icon::Close, "Clear").clicked() {
                p.mappings_path.clear();
            }
            if widgets::secondary_button(ui, &pal, Some(Icon::File), "Browse").clicked() {
                if let Some(f) = rfd::FileDialog::new().add_filter("Mappings", &["usmap"]).pick_file() {
                    p.mappings_path = f.to_string_lossy().into_owned();
                }
            }
            ui.add(egui::TextEdit::singleline(&mut p.mappings_path).hint_text("None").desired_width(f32::INFINITY));
        });
    }

    fn profile_aes(&mut self, ui: &mut Ui, id: u64) {
        let pal = self.pal;
        let show = self.settings.show_keys;
        let required: Vec<String> = match &self.game {
            Some(g) if g.profile_id == id => g.summary["requiredKeys"].as_array().map(|a| a.iter().filter_map(|v| v.as_str().map(str::to_owned)).collect()).unwrap_or_default(),
            _ => Vec::new(),
        };
        let mut toggle_show = false;
        let Some(p) = self.cfg.profile_mut(id) else { return };

        form_row(ui, &pal, "Main key", "The AES-256 key for the main containers (hex, 0x…).", |ui| {
            if widgets::icon_button(ui, &pal, if show { Icon::Close } else { Icon::Search }, if show { "Hide keys" } else { "Show keys" }).clicked() {
                toggle_show = true;
            }
            ui.add(egui::TextEdit::singleline(&mut p.main_key).password(!show).font(egui::TextStyle::Monospace).hint_text("0x0000…").desired_width(f32::INFINITY));
        });

        ui.add_space(14.0);
        ui.horizontal(|ui| {
            widgets::section_label(ui, &pal, "Dynamic keys");
            ui.with_layout(Layout::right_to_left(Align::Min), |ui| {
                if widgets::secondary_button(ui, &pal, Some(Icon::Plus), "Add key").clicked() {
                    p.dynamic_keys.push(DynamicKey::default());
                }
            });
        });
        if p.dynamic_keys.is_empty() {
            ui.label(RichText::new("No dynamic keys. Add one for each encrypted container GUID.").size(12.0).color(pal.text_dim));
        }
        let mut remove = None;
        for (i, k) in p.dynamic_keys.iter_mut().enumerate() {
            ui.horizontal(|ui| {
                ui.add(egui::TextEdit::singleline(&mut k.guid).font(egui::TextStyle::Monospace).hint_text("GUID").desired_width(290.0));
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    if widgets::icon_button(ui, &pal, Icon::Trash, "Remove").clicked() {
                        remove = Some(i);
                    }
                    ui.add(egui::TextEdit::singleline(&mut k.key).password(!show).font(egui::TextStyle::Monospace).hint_text("0x…").desired_width(f32::INFINITY));
                });
            });
        }
        if let Some(i) = remove {
            p.dynamic_keys.remove(i);
        }

        if !required.is_empty() {
            ui.add_space(18.0);
            widgets::section_label(ui, &pal, &format!("Locked containers ({})", required.len()));
            ui.label(RichText::new("These containers were found but could not be mounted. Add their keys and reload.").size(12.0).color(pal.text_dim));
            ui.add_space(4.0);
            for guid in &required {
                let have = p.dynamic_keys.iter().any(|k| k.guid.eq_ignore_ascii_case(guid));
                ui.horizontal(|ui| {
                    ui.label(RichText::new(guid).monospace().size(12.0).color(pal.text));
                    ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                        if have {
                            widgets::badge(ui, &pal, "Added", pal.success);
                        } else if widgets::secondary_button(ui, &pal, Some(Icon::Plus), "Add").clicked() {
                            p.dynamic_keys.push(DynamicKey { guid: guid.clone(), key: String::new() });
                        }
                    });
                });
            }
        }
        ui.add_space(14.0);
        ui.label(RichText::new("Key changes apply the next time the profile is loaded.").size(11.5).color(pal.text_dim));
        if toggle_show {
            self.settings.show_keys = !self.settings.show_keys;
        }
    }

    // ------------------------------------------------------------------ asset settings

    fn asset_settings(&mut self, ui: &mut Ui) {
        let pal = self.pal;
        widgets::page_title(ui, &pal, "Asset Settings", "How Refraction imports each kind of asset into Unreal.");
        widgets::tab_bar(ui, &pal, Id::unique("asset_tabs"), &ASSET_TABS, &mut self.settings.asset_tab);
        let a = &mut self.cfg.assets;
        ScrollArea::vertical().id_salt("asset_scroll").auto_shrink([false, false]).show(ui, |ui| {
            ui.set_max_width(ui.available_width().min(820.0));
            widgets::card(ui, &pal, |ui| match self.settings.asset_tab {
                0 => {
                    let g = &mut a.generic;
                    widgets::bool_row(ui, &pal, "Save assets on import", "Save every imported package in the editor right away.", &mut g.save_assets_on_import);
                    widgets::bool_row(ui, &pal, "Keep packages dirty", "Leave imported assets unsaved so you can review them first.", &mut g.keep_packages_dirty);
                    widgets::bool_row(ui, &pal, "Import references", "Also import the packages the selected assets reference.", &mut g.import_references);
                    form_row(ui, &pal, "Reference depth", "How many levels of references to follow (1 = direct references).", |ui| {
                        ui.add_enabled(g.import_references, egui::DragValue::new(&mut g.reference_depth).range(1..=128));
                    });
                    widgets::bool_row(ui, &pal, "Overwrite existing", "Re-import assets that already exist in the project.", &mut g.overwrite_existing);
                    widgets::bool_row(ui, &pal, "Redirect engine content", "Import the game's /Engine assets into a project folder instead of using the project's own.", &mut g.redirect_engine_content);
                    form_row(ui, &pal, "Engine content folder", "Where redirected engine content goes.", |ui| {
                        ui.add_enabled(g.redirect_engine_content, egui::TextEdit::singleline(&mut g.engine_content_folder).desired_width(f32::INFINITY));
                    });
                    widgets::bool_row(ui, &pal, "Redirect only missing", "Apply path redirects only to assets missing at their original path.", &mut g.redirect_only_missing);
                    form_row(ui, &pal, "Export folder", "Used by \"Export to disk\" when no editor is connected.", |ui| {
                        if widgets::secondary_button(ui, &pal, Some(Icon::Folder), "Browse").clicked() {
                            if let Some(dir) = rfd::FileDialog::new().pick_folder() {
                                g.export_dir = dir.to_string_lossy().into_owned();
                            }
                        }
                        ui.add(egui::TextEdit::singleline(&mut g.export_dir).desired_width(f32::INFINITY));
                    });
                    widgets::bool_row(ui, &pal, "Open folder after export", "Reveal the output folder when an export to disk finishes.", &mut g.open_folder_after_export);
                }
                1 => {
                    let t = &mut a.textures;
                    widgets::bool_row(ui, &pal, "Skip existing textures", "Leave textures that already exist in the project untouched.", &mut t.skip_existing);
                    widgets::bool_row(ui, &pal, "Defer compression", "Compress imported textures when they are first used instead of during the import.", &mut t.defer_compression);
                    widgets::bool_row(ui, &pal, "Keep virtual texturing", "Keep virtual texturing on textures that were virtual in the game.", &mut t.keep_virtual_texturing);
                }
                2 => {
                    let m = &mut a.meshes;
                    widgets::bool_row(ui, &pal, "Best LOD only", "Import only the highest-detail LOD.", &mut m.best_lod_only);
                    form_row(ui, &pal, "Nanite source", "Which geometry Nanite meshes are rebuilt from.", |ui| {
                        egui::ComboBox::from_id_salt("nanite_source")
                            .selected_text(match m.nanite_source {
                                NaniteSource::PreferNanite => "Nanite data, else LODs",
                                NaniteSource::FallbackOnly => "Fallback LODs only",
                            })
                            .show_ui(ui, |ui| {
                                ui.selectable_value(&mut m.nanite_source, NaniteSource::PreferNanite, "Nanite data, else LODs");
                                ui.selectable_value(&mut m.nanite_source, NaniteSource::FallbackOnly, "Fallback LODs only");
                            });
                    });
                    widgets::bool_row(ui, &pal, "Enable Nanite", "Turn Nanite on for meshes that used it in the game.", &mut m.enable_nanite);
                    widgets::bool_row(ui, &pal, "Collision", "Import simple collision and complex-collision settings.", &mut m.import_collision);
                    widgets::bool_row(ui, &pal, "Morph targets", "Import skeletal mesh morph targets.", &mut m.import_morph_targets);
                    widgets::bool_row(ui, &pal, "Sockets", "Import mesh and skeleton sockets.", &mut m.import_sockets);
                    widgets::bool_row(ui, &pal, "Physics assets", "Import the physics assets of skeletal meshes.", &mut m.import_physics_assets);
                }
                3 => {
                    let n = &mut a.animation;
                    widgets::bool_row(ui, &pal, "Curves", "Import animation curves.", &mut n.import_curves);
                    widgets::bool_row(ui, &pal, "Notifies", "Import notifies and notify states.", &mut n.import_notifies);
                    widgets::bool_row(ui, &pal, "Rebuild additives", "Rebuild additive animations on their base pose so the editor can recompute them.", &mut n.rebuild_additive);
                }
                4 => {
                    let s = &mut a.audio;
                    widgets::bool_row(ui, &pal, "Audio data", "Decode sound waves to PCM. Off imports sound settings without audio.", &mut s.import_audio_data);
                    widgets::bool_row(ui, &pal, "Sound cue graphs", "Rebuild Sound Cue editor graphs.", &mut s.rebuild_cue_graphs);
                }
                5 => {
                    let m = &mut a.materials;
                    widgets::bool_row(ui, &pal, "Parameter graphs", "For cooked materials without editor data, build a graph of every parameter wired to its output.", &mut m.rebuild_parameter_graph);
                    widgets::bool_row(ui, &pal, "Material instances", "Import material instances.", &mut m.import_instances);
                }
                6 => {
                    let t = &mut a.tables;
                    form_row(ui, &pal, "Native types folder", "Game structs and enums the project lacks are rebuilt here so table rows keep every field.", |ui| {
                        ui.add(egui::TextEdit::singleline(&mut t.native_types_folder).desired_width(f32::INFINITY));
                    });
                }
                7 => {
                    let l = &mut a.levels;
                    form_row(ui, &pal, "Actors", "Which placed actors are imported.", |ui| {
                        egui::ComboBox::from_id_salt("actor_mode")
                            .selected_text(actor_mode_label(l.actor_mode))
                            .show_ui(ui, |ui| {
                                for mode in [ActorMode::Everything, ActorMode::NoBlueprints, ActorMode::StaticMeshesOnly, ActorMode::HlodsOnly, ActorMode::Nothing] {
                                    ui.selectable_value(&mut l.actor_mode, mode, actor_mode_label(mode));
                                }
                            });
                    });
                    widgets::bool_row(ui, &pal, "Sublevels", "Import streaming sublevels.", &mut l.import_sublevels);
                    widgets::bool_row(ui, &pal, "Terrain", "Import landscapes and their layers.", &mut l.import_terrain);
                    widgets::bool_row(ui, &pal, "Foliage", "Import instanced foliage.", &mut l.import_foliage);
                    widgets::bool_row(ui, &pal, "Lighting", "Import lights, sky and post-process volumes.", &mut l.import_lighting);
                    widgets::bool_row(ui, &pal, "World settings", "Apply the level's world settings.", &mut l.import_world_settings);
                    widgets::bool_row(ui, &pal, "HLOD", "Import hierarchical LOD actors.", &mut l.import_hlod);
                }
                8 => {
                    let b = &mut a.blueprints;
                    widgets::bool_row(ui, &pal, "Logic", "Rebuild event graphs and functions from compiled code.", &mut b.import_logic);
                    widgets::bool_row(ui, &pal, "Variables", "Recreate member variables.", &mut b.import_variables);
                    widgets::bool_row(ui, &pal, "Components", "Recreate the component hierarchy.", &mut b.import_components);
                    widgets::bool_row(ui, &pal, "Functions", "Recreate function signatures.", &mut b.import_functions);
                    widgets::bool_row(ui, &pal, "Default values", "Apply class default object values.", &mut b.import_default_values);
                    widgets::bool_row(ui, &pal, "Animation graphs", "Rebuild Animation Blueprint graphs from their compiled nodes.", &mut b.import_anim_graphs);
                    widgets::bool_row(ui, &pal, "Widget trees", "Rebuild Widget Blueprint designer trees.", &mut b.import_widget_trees);
                    widgets::bool_row(ui, &pal, "Compile on import", "Compile blueprints after import.", &mut b.compile_on_import);
                }
                _ => {
                    let b = &mut a.blacklist;
                    hint(ui, &pal, "One entry per line. Types are class names (Texture2D); assets and folders are Unreal paths (/Game/UI/).");
                    form_row(ui, &pal, "Types", "Asset classes that are never imported.", |ui| list_edit(ui, &mut b.types, "Texture2D"));
                    widgets::bool_row(ui, &pal, "Include child types", "Also skip subclasses of the listed types.", &mut b.include_child_types);
                    form_row(ui, &pal, "Assets", "Assets that are never imported.", |ui| list_edit(ui, &mut b.assets, "/Game/Maps/Lobby"));
                    form_row(ui, &pal, "Folders", "Folders whose assets are never imported.", |ui| list_edit(ui, &mut b.folders, "/Game/UI/"));
                }
            });
        });
    }

    // ------------------------------------------------------------------ refraction

    fn refraction_settings(&mut self, ui: &mut Ui) {
        let pal = self.pal;
        widgets::page_title(ui, &pal, "Refraction", "The Unreal Editor plugin that imports from Prism.");
        let status = match (&self.server, &self.server_error) {
            (Some(server), _) => match server.client() {
                Some(c) => format!("Connected: {} (UE {})", c.project, c.engine),
                None => "Waiting for an editor with Refraction".to_string(),
            },
            (None, Some(e)) => format!("Server not running: {e}"),
            (None, None) => "Server off".to_string(),
        };
        ScrollArea::vertical().id_salt("refraction_scroll").auto_shrink([false, false]).show(ui, |ui| {
            ui.set_max_width(ui.available_width().min(820.0));
            widgets::card(ui, &pal, |ui| {
                form_row(ui, &pal, "Status", "", |ui| {
                    ui.label(RichText::new(&status).color(pal.text));
                });
                let r = &mut self.cfg.refraction;
                widgets::bool_row(ui, &pal, "Serve imports", "Let the Refraction plugin import from Prism. Takes effect after a restart.", &mut r.enabled);
                form_row(ui, &pal, "Port", "Loopback port; the next free one is used if it is taken. Takes effect after a restart.", |ui| {
                    ui.add(egui::DragValue::new(&mut r.port).range(1024..=65535));
                });
                form_row(ui, &pal, "Install into project", "Copy the Refraction plugin into a project's Plugins folder.", |ui| {
                    if widgets::secondary_button(ui, &pal, Some(Icon::Folder), "Choose .uproject").clicked() {
                        if let Some(project) = rfd::FileDialog::new().add_filter("Unreal project", &["uproject"]).pick_file() {
                            self.settings.install_result = Some(install_plugin(&project));
                            if matches!(self.settings.install_result, Some(Ok(_))) {
                                r.last_project = project.to_string_lossy().into_owned();
                            }
                        }
                    }
                });
                match &self.settings.install_result {
                    Some(Ok(dest)) => hint(ui, &pal, &format!("Installed to {dest}. Restart the editor to load it.")),
                    Some(Err(e)) => hint(ui, &pal, &format!("Install failed: {e}")),
                    None if !r.last_project.is_empty() => hint(ui, &pal, &format!("Last installed into {}", r.last_project)),
                    None => {}
                }
            });
        });
    }

    // ------------------------------------------------------------------ redirection

    fn redirect_settings(&mut self, ui: &mut Ui) {
        let pal = self.pal;
        widgets::page_title(ui, &pal, "Redirection", "Change where assets, properties and classes land in the editor.");
        widgets::tab_bar(ui, &pal, Id::unique("redirect_tabs"), &["Asset paths", "Properties", "Classes"], &mut self.settings.redirect_tab);
        let r = &mut self.cfg.redirects;
        let test = &mut self.settings.redirect_test;
        ScrollArea::vertical().id_salt("redirect_scroll").auto_shrink([false, false]).show(ui, |ui| {
            ui.set_max_width(ui.available_width().min(900.0));
            widgets::card(ui, &pal, |ui| match self.settings.redirect_tab {
                0 => {
                    hint(ui, &pal, "Moves assets to a different package path. The longest matching prefix wins. Example: /Game/Athena/ → /Game/Imported/BR/");
                    let mut remove = None;
                    for (i, rule) in r.paths.iter_mut().enumerate() {
                        rule_row(ui, &pal, &mut rule.enabled, &mut remove, i, |ui| {
                            edit(ui, &mut rule.from, "/Game/From/", 0.5);
                            arrow(ui, &pal);
                            edit(ui, &mut rule.to, "/Game/To/", 1.0);
                        });
                    }
                    if let Some(i) = remove {
                        r.paths.remove(i);
                    }
                    if widgets::secondary_button(ui, &pal, Some(Icon::Plus), "Add path redirect").clicked() {
                        r.paths.push(PathRedirect::default());
                    }
                    ui.add_space(18.0);
                    widgets::section_label(ui, &pal, "Test");
                    ui.horizontal(|ui| {
                        edit(ui, test, "/Game/Path/Asset or Game/Content/Path/Asset.uasset", 0.5);
                        arrow(ui, &pal);
                        let input = test.trim();
                        let ue = if input.starts_with('/') { input.to_string() } else { to_ue_package_path(input) };
                        let out = r.redirect_path(&ue);
                        ui.label(RichText::new(out).monospace().color(pal.accent));
                    });
                }
                1 => {
                    hint(ui, &pal, "Imports a property under a different name. Leave Class empty to match every class.");
                    let mut remove = None;
                    for (i, rule) in r.properties.iter_mut().enumerate() {
                        rule_row(ui, &pal, &mut rule.enabled, &mut remove, i, |ui| {
                            edit(ui, &mut rule.class, "Class (optional)", 0.3);
                            edit(ui, &mut rule.from, "SourceProperty", 0.5);
                            arrow(ui, &pal);
                            edit(ui, &mut rule.to, "TargetProperty", 1.0);
                        });
                    }
                    if let Some(i) = remove {
                        r.properties.remove(i);
                    }
                    if widgets::secondary_button(ui, &pal, Some(Icon::Plus), "Add property redirect").clicked() {
                        r.properties.push(PropertyRedirect::default());
                    }
                }
                _ => {
                    hint(ui, &pal, "Imports objects of one class as another class, e.g. a game-specific actor as a stock Unreal class.");
                    let mut remove = None;
                    for (i, rule) in r.classes.iter_mut().enumerate() {
                        rule_row(ui, &pal, &mut rule.enabled, &mut remove, i, |ui| {
                            edit(ui, &mut rule.from, "SourceClass", 0.5);
                            arrow(ui, &pal);
                            edit(ui, &mut rule.to, "TargetClass", 1.0);
                        });
                    }
                    if let Some(i) = remove {
                        r.classes.remove(i);
                    }
                    if widgets::secondary_button(ui, &pal, Some(Icon::Plus), "Add class redirect").clicked() {
                        r.classes.push(ClassRedirect::default());
                    }
                }
            });
        });
    }

    // ------------------------------------------------------------------ themes

    fn theme_settings(&mut self, ui: &mut Ui) {
        let pal = self.pal;
        widgets::page_title(ui, &pal, "Themes", "Appearance of Prism.");
        ui.horizontal(|ui| {
            for (kind, name, preview) in [(ThemeKind::OledDark, "OLED Dark", Palette::OLED), (ThemeKind::Light, "Light", Palette::LIGHT)] {
                if theme_card(ui, &pal, &preview, name, self.cfg.theme.kind == kind).clicked() {
                    self.cfg.theme.kind = kind;
                }
                ui.add_space(12.0);
            }
        });
        ui.add_space(18.0);
        ui.set_max_width(ui.available_width().min(820.0));
        let t = &mut self.cfg.theme;
        widgets::card(ui, &pal, |ui| {
            widgets::bool_row(ui, &pal, "Animations", "Fade and slide transitions.", &mut t.animations);
            widgets::bool_row(ui, &pal, "Flashlight", "Soft glow that follows the cursor over cards and buttons.", &mut t.flashlight);
            widgets::setting_row(ui, &pal, "Interface scale", "Size of text and controls.", |ui| {
                ui.add(egui::Slider::new(&mut t.ui_scale, 0.75..=1.5).step_by(0.05).fixed_decimals(2));
            });
        });
    }

    // ------------------------------------------------------------------ discord

    fn discord_settings(&mut self, ui: &mut Ui) {
        use crate::rpc::Status;
        let pal = self.pal;
        widgets::page_title(ui, &pal, "Discord", "Show what you are working on in your Discord status.");
        ui.set_max_width(ui.available_width().min(820.0));
        let (text, color) = match self.presence.status() {
            Status::Disabled => ("Off".to_string(), pal.text_dim),
            Status::Connecting => ("Connecting…".to_string(), pal.text_dim),
            Status::Connected { idle: false } => ("Connected · Active".to_string(), pal.success),
            Status::Connected { idle: true } => ("Connected · Idle".to_string(), pal.success),
            Status::Unavailable(e) => (e, pal.warning),
        };
        let d = &mut self.cfg.discord;
        widgets::card(ui, &pal, |ui| {
            widgets::bool_row(ui, &pal, "Rich Presence", "Show Prism as your Discord activity.", &mut d.enabled);
            widgets::bool_row(ui, &pal, "Show profile", "Include the loaded profile's name.", &mut d.show_profile);
            widgets::setting_row(ui, &pal, "Status", "", |ui| {
                ui.label(RichText::new(text).size(12.5).color(color));
            });
        });
        ui.add_space(12.0);
        hint(
            ui,
            &pal,
            &format!(
                "After {} minutes without input the status switches to Idle with the dark logo, and back to the light logo when you return.",
                crate::rpc::IDLE_AFTER_SECS / 60
            ),
        );
    }
}

// ------------------------------------------------------------------ helpers

fn form_row(ui: &mut Ui, pal: &Palette, label: &str, desc: &str, control: impl FnOnce(&mut Ui)) {
    ui.add_space(6.0);
    // Narrow windows stack the label above the control instead of beside it.
    let stacked = ui.available_width() < 520.0;
    let indent = if stacked { 0.0 } else { LABEL_W + 8.0 };
    if stacked {
        ui.label(RichText::new(label).size(13.0).color(pal.text));
        ui.horizontal(|ui| {
            ui.with_layout(Layout::right_to_left(Align::Center), control);
        });
    } else {
        ui.horizontal(|ui| {
            ui.allocate_ui_with_layout(vec2(LABEL_W, 24.0), Layout::top_down(Align::Min), |ui| {
                ui.set_width(LABEL_W);
                ui.label(RichText::new(label).size(13.0).color(pal.text));
            });
            ui.with_layout(Layout::right_to_left(Align::Center), control);
        });
    }
    if !desc.is_empty() {
        ui.horizontal(|ui| {
            ui.add_space(indent);
            ui.add(egui::Label::new(RichText::new(desc).size(11.0).color(pal.text_dim)).wrap());
        });
    }
    ui.add_space(6.0);
}

fn actor_mode_label(mode: ActorMode) -> &'static str {
    match mode {
        ActorMode::Everything => "Everything",
        ActorMode::NoBlueprints => "Everything except blueprints",
        ActorMode::StaticMeshesOnly => "Static meshes only",
        ActorMode::HlodsOnly => "HLODs only",
        ActorMode::Nothing => "Nothing",
    }
}

/// A list of strings edited as one entry per line.
fn list_edit(ui: &mut Ui, list: &mut Vec<String>, hint: &str) {
    let mut text = list.join("\n");
    let resp = ui.add(egui::TextEdit::multiline(&mut text).hint_text(hint).desired_rows(3).desired_width(f32::INFINITY));
    if resp.changed() {
        *list = text.lines().map(|l| l.trim().to_string()).filter(|l| !l.is_empty()).collect();
    }
}

/// Copies the packaged plugin next to Prism into <project>/Plugins/Refraction.
fn install_plugin(project: &std::path::Path) -> Result<String, String> {
    let exe_dir = std::env::current_exe().map_err(|e| e.to_string())?.parent().map(|p| p.to_path_buf()).unwrap_or_default();
    let source = [exe_dir.join("Refraction"), exe_dir.join("..").join("Refraction")]
        .into_iter()
        .find(|p| p.join("Refraction.uplugin").is_file())
        .ok_or("the packaged plugin was not found next to Prism (build it with build.ps1)")?;
    let dest = project.parent().ok_or("invalid project path")?.join("Plugins").join("Refraction");
    copy_dir(&source, &dest).map_err(|e| e.to_string())?;
    Ok(dest.to_string_lossy().into_owned())
}

fn copy_dir(from: &std::path::Path, to: &std::path::Path) -> std::io::Result<()> {
    std::fs::create_dir_all(to)?;
    for entry in std::fs::read_dir(from)? {
        let entry = entry?;
        let target = to.join(entry.file_name());
        if entry.file_type()?.is_dir() {
            copy_dir(&entry.path(), &target)?;
        } else {
            std::fs::copy(entry.path(), target)?;
        }
    }
    Ok(())
}

fn hint(ui: &mut Ui, pal: &Palette, text: &str) {
    ui.label(RichText::new(text).size(12.0).color(pal.text_dim));
    ui.add_space(10.0);
}

fn arrow(ui: &mut Ui, pal: &Palette) {
    ui.label(RichText::new("→").color(pal.text_dim));
}

/// Text field taking `frac` of the remaining width (1.0 = everything left).
fn edit(ui: &mut Ui, value: &mut String, hint: &str, frac: f32) {
    let w = if frac >= 1.0 { ui.available_width() - 40.0 } else { (ui.available_width() * frac).max(120.0) };
    ui.add(egui::TextEdit::singleline(value).hint_text(hint).font(egui::TextStyle::Monospace).desired_width(w.max(80.0)));
}

fn rule_row(ui: &mut Ui, pal: &Palette, enabled: &mut bool, remove: &mut Option<usize>, i: usize, fields: impl FnOnce(&mut Ui)) {
    ui.horizontal(|ui| {
        widgets::toggle(ui, pal, enabled);
        ui.add_space(4.0);
        ui.scope(|ui| {
            if !*enabled {
                ui.multiply_opacity(0.5);
            }
            fields(ui);
        });
        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
            if widgets::icon_button(ui, pal, Icon::Trash, "Remove").clicked() {
                *remove = Some(i);
            }
        });
    });
    ui.add_space(4.0);
}

/// Clickable theme preview card with a miniature window.
fn theme_card(ui: &mut Ui, pal: &Palette, preview: &Palette, name: &str, selected: bool) -> egui::Response {
    let (rect, resp) = ui.allocate_exact_size(vec2(220.0, 160.0), Sense::click());
    let t = widgets::hover_t(ui, resp.id, resp.hovered());
    let sel = ui.ctx().animate_bool_with_time(resp.id.with("sel"), selected, 0.2);
    let painter = ui.painter();
    let mock = Rect::from_min_size(rect.min, vec2(rect.width(), 122.0));
    painter.rect_filled(mock, CornerRadius::same(8), preview.bg);
    // Sidebar + panels of the miniature.
    painter.rect_filled(Rect::from_min_size(mock.min + vec2(10.0, 10.0), vec2(22.0, mock.height() - 20.0)), CornerRadius::same(4), preview.surface);
    painter.rect_filled(Rect::from_min_size(mock.min + vec2(40.0, 10.0), vec2(mock.width() - 50.0, 30.0)), CornerRadius::same(4), preview.surface);
    painter.rect_filled(Rect::from_min_size(mock.min + vec2(40.0, 48.0), vec2(mock.width() - 50.0, 64.0)), CornerRadius::same(4), preview.surface);
    painter.rect_filled(Rect::from_min_size(mock.min + vec2(50.0, 20.0), vec2(70.0, 6.0)), CornerRadius::same(2), preview.text);
    painter.rect_filled(Rect::from_min_size(mock.min + vec2(50.0, 58.0), vec2(110.0, 5.0)), CornerRadius::same(2), preview.text_dim);
    painter.rect_filled(Rect::from_min_size(mock.min + vec2(50.0, 70.0), vec2(80.0, 5.0)), CornerRadius::same(2), preview.text_dim);
    painter.rect_filled(Rect::from_min_size(mock.min + vec2(50.0, 90.0), vec2(54.0, 14.0)), CornerRadius::same(3), preview.accent);
    let border = lerp_color(lerp_color(pal.border, pal.text_dim, t * 0.5), pal.accent, sel);
    painter.rect_stroke(mock, CornerRadius::same(8), Stroke::new(1.0 + sel, border), StrokeKind::Inside);
    painter.text(pos2(rect.left() + 2.0, rect.bottom() - 18.0), Align2::LEFT_CENTER, name, FontId::proportional(13.0), pal.text);
    if selected {
        let c = pos2(rect.right() - 10.0, rect.bottom() - 18.0);
        painter.circle_filled(c, 8.0, pal.accent);
        widgets::paint_icon(painter, Rect::from_center_size(c, vec2(12.0, 12.0)), Icon::Check, pal.on_accent);
    }
    resp.on_hover_cursor(egui::CursorIcon::PointingHand)
}
