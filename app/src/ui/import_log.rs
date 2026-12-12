//! Import log: what went wrong with each asset of an export, live while it runs.

use egui::{Align, Color32, Layout, RichText, ScrollArea};

use crate::app::PrismApp;
use crate::jobs::{JobHandle, JobState, group_issues, open_in_file_manager};

pub struct LogView {
    pub job: JobHandle,
    pub filter: String,
    pub failures_only: bool,
}

impl LogView {
    pub fn new(job: JobHandle) -> Self {
        Self { job, filter: String::new(), failures_only: false }
    }
}

impl PrismApp {
    pub fn import_log_window(&mut self, ctx: &egui::Context) {
        let Some(view) = self.log_view.as_mut() else { return };
        let pal = self.pal;
        let mut open = true;
        let job = view.job.clone();
        let j = job.lock().unwrap();

        egui::Window::new(format!("Import log · {}", j.name))
            .id(egui::Id::unique("import_log_window"))
            .open(&mut open)
            .default_size([780.0, 540.0])
            .min_width(420.0)
            .collapsible(false)
            .show(ctx, |ui| {
                let (warned, failed) = j.issue_assets();
                ui.horizontal(|ui| {
                    let state = match &j.state {
                        JobState::Running => format!("Running · {}/{}", j.done, j.total),
                        JobState::Done => format!("Done · {} imported", j.done),
                        JobState::Failed(_) => format!("Finished · {} imported", j.done),
                    };
                    ui.label(RichText::new(state).size(12.5).color(pal.text));
                    ui.label(RichText::new(format!("{failed} failed")).size(12.5).color(if failed > 0 { pal.danger } else { pal.text_dim }));
                    ui.label(RichText::new(format!("{warned} with warnings ({} warnings)", j.issues.len())).size(12.5).color(if warned > 0 { pal.warning } else { pal.text_dim }));
                });
                ui.add_space(4.0);
                ui.horizontal(|ui| {
                    ui.add(egui::TextEdit::singleline(&mut view.filter).hint_text("Filter by asset or message").desired_width(260.0));
                    ui.checkbox(&mut view.failures_only, "Failures only");
                    ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                        if let Some(path) = &j.log_file {
                            if ui.button("Open log folder").clicked() {
                                if let Some(dir) = path.parent() {
                                    open_in_file_manager(dir);
                                }
                            }
                        }
                        if ui.button("Copy log").clicked() {
                            ui.ctx().copy_text(j.log_text());
                        }
                    });
                });
                ui.separator();

                let needle = view.filter.to_lowercase();
                let keep = |asset: &str, msg: &str| needle.is_empty() || asset.to_lowercase().contains(&needle) || msg.to_lowercase().contains(&needle);

                ScrollArea::vertical().auto_shrink([false, false]).show(ui, |ui| {
                    let mut shown = 0usize;
                    if !j.failed.is_empty() {
                        section(ui, "Failed", pal.danger);
                        for (asset, err) in &j.failed {
                            if !keep(asset, err) {
                                continue;
                            }
                            shown += 1;
                            entry(ui, &pal, asset, &[err.as_str()], pal.danger, true);
                        }
                    }
                    if !view.failures_only && !j.issues.is_empty() {
                        let failed_assets: std::collections::HashSet<&str> = j.failed.iter().map(|(a, _)| a.as_str()).collect();
                        let groups = group_issues(&j.issues);
                        section(ui, "Warnings", pal.warning);
                        for (asset, messages) in groups {
                            let messages: Vec<&str> = messages.into_iter().filter(|m| keep(asset, m)).collect();
                            if messages.is_empty() {
                                continue;
                            }
                            shown += 1;
                            let color = if failed_assets.contains(asset) { pal.danger } else { pal.warning };
                            entry(ui, &pal, asset, &messages, color, false);
                        }
                    }
                    if shown == 0 {
                        ui.add_space(20.0);
                        ui.vertical_centered(|ui| {
                            let text = if j.failed.is_empty() && j.issues.is_empty() {
                                if j.state == JobState::Running { "No problems so far" } else { "Every asset imported without problems" }
                            } else {
                                "Nothing matches the filter"
                            };
                            ui.label(RichText::new(text).color(pal.text_dim));
                        });
                    }
                });
            });
        drop(j);
        if !open {
            self.log_view = None;
        }
    }
}

fn section(ui: &mut egui::Ui, title: &str, color: Color32) {
    ui.add_space(6.0);
    ui.label(RichText::new(title).size(12.0).strong().color(color));
}

/// One asset with its messages; collapsed when it has several.
fn entry(ui: &mut egui::Ui, pal: &crate::theme::Palette, asset: &str, messages: &[&str], color: Color32, open: bool) {
    let name = if asset.is_empty() { "(whole import)" } else { asset };
    let header = RichText::new(format!("{name}  ({})", messages.len())).size(12.0).color(pal.text);
    egui::CollapsingHeader::new(header)
        .id_salt(("import_log_entry", asset))
        .default_open(open || messages.len() == 1)
        .show(ui, |ui| {
            for m in messages {
                ui.horizontal_wrapped(|ui| {
                    ui.label(RichText::new("•").color(color));
                    ui.add(egui::Label::new(RichText::new(*m).size(11.5).color(pal.text_dim)).wrap());
                });
            }
            if ui.add(egui::Button::new(RichText::new("Copy").size(11.0)).frame(false)).clicked() {
                ui.ctx().copy_text(format!("{name}\n{}", messages.join("\n")));
            }
        });
}
