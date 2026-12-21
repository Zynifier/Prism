//! Home page: loaded profile, running exports, and recent profiles.

use egui::{Align, Id, Layout, Margin, RichText, ScrollArea, Ui};

use crate::app::{Page, PrismApp, relative_time};
use crate::index::human_size;
use crate::jobs::{JobState, open_in_file_manager};
use crate::ui::widgets::{self, Icon};

enum HomeAction {
    None,
    Load(u64),
    Edit(u64),
    NewProfile,
    Unload,
    Browse,
    ClearJobs,
    ShowLog(crate::jobs::JobHandle),
}

impl PrismApp {
    pub fn home_page(&mut self, ui: &mut Ui) {
        let pal = self.pal;
        let mut action = HomeAction::None;

        ScrollArea::vertical().id_salt("home_scroll").auto_shrink([false, false]).show(ui, |ui| {
            egui::Frame::new().inner_margin(Margin::symmetric(28, 24)).show(ui, |ui| {
                ui.set_max_width(ui.available_width().min(1100.0));
                widgets::page_title(ui, &pal, "Home", "Parse and export Unreal Engine game assets.");

                if let Some(err) = &self.bridge_error {
                    widgets::card(ui, &pal, |ui| {
                        ui.set_width(ui.available_width());
                        ui.label(RichText::new("CUE4Parse bridge not found").size(14.0).strong().color(pal.danger));
                        ui.label(RichText::new(err).size(12.0).color(pal.text_dim));
                    });
                    ui.add_space(12.0);
                }

                // ------------------------------------------------ loaded profile
                widgets::card(ui, &pal, |ui| {
                    ui.set_width(ui.available_width());
                    widgets::section_label(ui, &pal, "Loaded profile");
                    if let Some(l) = &self.loading {
                        ui.label(RichText::new(&l.name).size(18.0).strong().color(pal.text));
                        ui.label(RichText::new(format!("{}…", l.stage)).size(12.5).color(pal.text_dim));
                        ui.add_space(8.0);
                        widgets::progress_bar(ui, &pal, Id::unique("load_progress"), None);
                    } else if let Some(g) = &self.game {
                        ui.horizontal(|ui| {
                            ui.vertical(|ui| {
                                ui.label(RichText::new(&g.name).size(18.0).strong().color(pal.text));
                                let project = g.summary["projectName"].as_str().unwrap_or("");
                                ui.label(RichText::new(format!("{project}  ·  {}", g.version)).size(12.5).color(pal.text_dim));
                            });
                            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                if widgets::secondary_button(ui, &pal, Some(Icon::Close), "Unload").clicked() {
                                    action = HomeAction::Unload;
                                }
                                if widgets::primary_button(ui, &pal, "Browse files", None).clicked() {
                                    action = HomeAction::Browse;
                                }
                            });
                        });
                        ui.add_space(10.0);
                        ui.horizontal(|ui| {
                            let stat = |ui: &mut Ui, label: &str, value: String| {
                                ui.vertical(|ui| {
                                    ui.label(RichText::new(value).size(16.0).strong().color(pal.text));
                                    ui.label(RichText::new(label).size(11.0).color(pal.text_dim));
                                });
                                ui.add_space(26.0);
                            };
                            stat(ui, "Files", format!("{}", g.index.files.len()));
                            stat(ui, "Containers", format!("{}", g.summary["mountedVfs"].as_u64().unwrap_or(0)));
                            stat(ui, "Size", human_size(g.index.total_size));
                            stat(ui, "Load time", format!("{:.1}s", g.seconds));
                            match (g.summary["editorMappings"]["source"].as_str(), g.summary["editorMappings"]["error"].as_str()) {
                                (Some(source), _) => stat(ui, "Editor mappings", source.to_string()),
                                (None, Some(e)) => {
                                    ui.vertical(|ui| {
                                        ui.label(RichText::new("Failed").size(16.0).strong().color(pal.warning)).on_hover_text(e);
                                        ui.label(RichText::new("Editor mappings").size(11.0).color(pal.text_dim));
                                    });
                                    ui.add_space(26.0);
                                }
                                _ => {}
                            }
                            if let Some(on) = g.summary["plugins"]["on"].as_array().filter(|a| !a.is_empty()) {
                                let names: Vec<&str> = on.iter().filter_map(|p| p["name"].as_str()).collect();
                                ui.vertical(|ui| {
                                    ui.label(RichText::new(format!("{}", names.len())).size(16.0).strong().color(pal.text))
                                        .on_hover_text(names.join("\n"));
                                    ui.label(RichText::new("Game plugins").size(11.0).color(pal.text_dim));
                                });
                                ui.add_space(26.0);
                            }
                            let missing = g.summary["requiredKeys"].as_array().map(|a| a.len()).unwrap_or(0);
                            if missing > 0 {
                                ui.vertical(|ui| {
                                    ui.label(RichText::new(format!("{missing}")).size(16.0).strong().color(pal.warning));
                                    ui.label(RichText::new("Locked containers").size(11.0).color(pal.text_dim));
                                });
                            }
                        });
                    } else {
                        ui.label(RichText::new("No profile loaded").size(16.0).color(pal.text));
                        ui.label(RichText::new("Load a profile below, or create one in Settings.").size(12.5).color(pal.text_dim));
                        let last = self.cfg.active_profile.and_then(|id| self.cfg.profile(id)).map(|p| (p.id, p.name.clone()));
                        if let Some((id, name)) = last {
                            ui.add_space(10.0);
                            if widgets::primary_button(ui, &pal, &format!("Load {name}"), None).clicked() {
                                action = HomeAction::Load(id);
                            }
                        }
                    }
                });
                ui.add_space(14.0);

                ui.columns(2, |cols| {
                    // ------------------------------------------------ exports
                    widgets::card(&mut cols[0], &pal, |ui| {
                        ui.set_width(ui.available_width());
                        ui.set_min_height(280.0);
                        ui.horizontal(|ui| {
                            widgets::section_label(ui, &pal, "Exports");
                            ui.with_layout(Layout::right_to_left(Align::Min), |ui| {
                                let any_done = self.jobs.iter().any(|j| j.lock().unwrap().state != JobState::Running);
                                ui.add_enabled_ui(any_done, |ui| {
                                    if ui.add(egui::Button::new(RichText::new("Clear finished").size(11.5)).frame(false)).clicked() {
                                        action = HomeAction::ClearJobs;
                                    }
                                });
                            });
                        });
                        if self.jobs.is_empty() {
                            ui.add_space(30.0);
                            ui.vertical_centered(|ui| {
                                ui.label(RichText::new("No exports yet").color(pal.text_dim));
                                ui.label(RichText::new("Use \"Export to UE\" in the file browser.").size(11.5).color(pal.text_dim));
                            });
                        }
                        ScrollArea::vertical().id_salt("jobs_scroll").max_height(260.0).auto_shrink([false, true]).show(ui, |ui| {
                            for (i, job) in self.jobs.iter().enumerate().rev() {
                                let j = job.lock().unwrap();
                                ui.add_space(4.0);
                                ui.horizontal(|ui| {
                                    ui.label(RichText::new(&j.name).size(13.0).color(pal.text));
                                    ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                        match &j.state {
                                            JobState::Running => {
                                                ui.label(RichText::new(format!("{}/{}", j.done, j.total)).size(11.5).color(pal.text_dim));
                                            }
                                            JobState::Done => {
                                                if !j.remote && widgets::icon_button(ui, &pal, Icon::FolderOpen, "Open folder").clicked() {
                                                    open_in_file_manager(&j.out_dir);
                                                }
                                                widgets::badge(ui, &pal, "Done", pal.success);
                                            }
                                            JobState::Failed(e) => {
                                                if !j.remote && widgets::icon_button(ui, &pal, Icon::FolderOpen, "Open folder").clicked() {
                                                    open_in_file_manager(&j.out_dir);
                                                }
                                                widgets::badge(ui, &pal, "Failed", pal.danger);
                                                ui.label(RichText::new("ⓘ").color(pal.text_dim)).on_hover_text(failure_text(e, &j.failed));
                                            }
                                        }
                                    });
                                });
                                let p = if j.state == JobState::Running { j.progress() } else { 1.0 };
                                widgets::progress_bar(ui, &pal, Id::unique(("job", i)), Some(p));
                                let detail = match &j.state {
                                    JobState::Running => j.current.clone(),
                                    _ => {
                                        let secs = j.finished.map(|f| (f - j.started).as_secs_f32()).unwrap_or(0.0);
                                        if j.remote {
                                            format!("{} assets imported in {secs:.1}s  ·  {}", j.done, j.profile)
                                        } else {
                                            format!("{} files written in {secs:.1}s  ·  {}", j.files_written, j.profile)
                                        }
                                    }
                                };
                                ui.add(egui::Label::new(RichText::new(detail).size(11.0).color(pal.text_dim)).truncate());
                                let (warned, failed) = j.issue_assets();
                                let finished_clean = j.state != JobState::Running && warned == 0 && failed == 0;
                                if warned > 0 || failed > 0 || finished_clean {
                                    ui.horizontal(|ui| {
                                        if failed > 0 {
                                            ui.label(RichText::new(format!("✖ {failed} failed")).size(11.0).color(pal.danger));
                                        }
                                        if warned > 0 {
                                            ui.label(RichText::new(format!("⚠ {warned} with warnings")).size(11.0).color(pal.warning));
                                        }
                                        if finished_clean {
                                            ui.label(RichText::new("✔ No problems").size(11.0).color(pal.success));
                                        }
                                        if ui.add(egui::Button::new(RichText::new("View log").size(11.0).color(pal.accent)).frame(false)).clicked() {
                                            action = HomeAction::ShowLog(job.clone());
                                        }
                                    });
                                }
                                ui.add_space(6.0);
                            }
                        });
                    });

                    // ------------------------------------------------ profiles
                    widgets::card(&mut cols[1], &pal, |ui| {
                        ui.set_width(ui.available_width());
                        ui.set_min_height(280.0);
                        ui.horizontal(|ui| {
                            widgets::section_label(ui, &pal, "Profiles");
                            ui.with_layout(Layout::right_to_left(Align::Min), |ui| {
                                if widgets::icon_button(ui, &pal, Icon::Plus, "New profile").clicked() {
                                    action = HomeAction::NewProfile;
                                }
                            });
                        });
                        if self.cfg.profiles.is_empty() {
                            ui.add_space(30.0);
                            ui.vertical_centered(|ui| {
                                ui.label(RichText::new("No profiles").color(pal.text_dim));
                                if widgets::primary_button(ui, &pal, "Create profile", None).clicked() {
                                    action = HomeAction::NewProfile;
                                }
                            });
                        }
                        let loaded = self.game.as_ref().map(|g| g.profile_id);
                        let loading = self.loading.as_ref().map(|l| l.profile_id);
                        ScrollArea::vertical().id_salt("profiles_scroll").max_height(260.0).auto_shrink([false, true]).show(ui, |ui| {
                            for p in self.cfg.recent_profiles() {
                                let row = ui.horizontal(|ui| {
                                    paint_initial(ui, &pal, &p.name);
                                    ui.vertical(|ui| {
                                        ui.label(RichText::new(&p.name).size(13.0).color(pal.text));
                                        let dir = if p.game_dir.is_empty() { "No game directory".to_string() } else { p.game_dir.clone() };
                                        ui.add(egui::Label::new(RichText::new(format!("{}  ·  {dir}", relative_time(p.last_opened))).size(11.0).color(pal.text_dim)).truncate());
                                    });
                                });
                                let _ = row;
                                ui.horizontal(|ui| {
                                    ui.add_space(38.0);
                                    if Some(p.id) == loaded {
                                        widgets::badge(ui, &pal, "Loaded", pal.success);
                                    } else if Some(p.id) == loading {
                                        widgets::badge(ui, &pal, "Loading", pal.warning);
                                    } else if widgets::secondary_button(ui, &pal, None, "Load").clicked() {
                                        action = HomeAction::Load(p.id);
                                    }
                                    if widgets::secondary_button(ui, &pal, None, "Edit").clicked() {
                                        action = HomeAction::Edit(p.id);
                                    }
                                });
                                ui.add_space(8.0);
                            }
                        });
                    });
                });
            });
        });

        match action {
            HomeAction::None => {}
            HomeAction::Load(id) => self.load_profile(id),
            HomeAction::Edit(id) => {
                self.settings.open_profile(id);
                self.go(Page::Settings);
            }
            HomeAction::NewProfile => {
                let id = self.cfg.new_profile();
                self.settings.open_profile(id);
                self.go(Page::Settings);
            }
            HomeAction::Unload => self.unload(),
            HomeAction::Browse => self.go(Page::Browser),
            HomeAction::ClearJobs => {
                self.jobs.retain(|j| j.lock().unwrap().state == JobState::Running);
                if self.log_view.as_ref().is_some_and(|v| !self.jobs.iter().any(|j| std::sync::Arc::ptr_eq(j, &v.job))) {
                    self.log_view = None;
                }
            }
            HomeAction::ShowLog(job) => self.log_view = Some(crate::ui::import_log::LogView::new(job)),
        }
    }
}

fn failure_text(e: &str, failed: &[(String, String)]) -> String {
    let mut s = e.to_string();
    for (p, err) in failed.iter().take(8) {
        s.push_str(&format!("\n{p}: {err}"));
    }
    s
}

/// Rounded square with the profile's initial.
fn paint_initial(ui: &mut Ui, pal: &crate::theme::Palette, name: &str) {
    let (rect, _) = ui.allocate_exact_size(egui::vec2(30.0, 30.0), egui::Sense::hover());
    ui.painter().rect_filled(rect, egui::CornerRadius::same(6), pal.surface_active);
    let initial = name.chars().next().map(|c| c.to_uppercase().to_string()).unwrap_or_default();
    ui.painter().text(rect.center(), egui::Align2::CENTER_CENTER, initial, egui::FontId::proportional(14.0), pal.text);
}
