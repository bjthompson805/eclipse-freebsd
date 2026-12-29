//! The installer's own widgets: eclipse-shell's close button, and the map of
//! the SSD.

use std::cell::{Cell, RefCell};
use std::f64::consts::PI;
use std::rc::Rc;

use adw::prelude::*;
use gtk::{cairo, gdk};

use crate::backend::Segment;

/// eclipse-shell's dim icon colour (its theme.rs ICON_DIM).
const ICON_DIM: (f64, f64, f64) = (0x8f as f64 / 255.0, 0x87 as f64 / 255.0, 0x70 as f64 / 255.0);

fn accent() -> gdk::RGBA {
    adw::StyleManager::default().accent_color_rgba()
}

fn set(cr: &cairo::Context, c: &gdk::RGBA, alpha: f64) {
    cr.set_source_rgba(c.red().into(), c.green().into(), c.blue().into(), f64::from(c.alpha()) * alpha);
}

/// A lighter shade of `c` (eclipse-shell's accent_lit).
fn lighter(c: &gdk::RGBA) -> gdk::RGBA {
    let l = |v: f32| (v * 1.22).min(1.0);
    gdk::RGBA::new(l(c.red()), l(c.green()), l(c.blue()), c.alpha())
}

/// eclipse-shell's X (its app_window.rs close_button): it closes `window`,
/// lit on hover; for a header's right end.
pub fn close_button(window: &adw::ApplicationWindow) -> gtk::DrawingArea {
    let area = gtk::DrawingArea::builder().content_width(26).content_height(26).valign(gtk::Align::Center).build();
    area.set_tooltip_text(Some("Close"));
    let hovered = Rc::new(Cell::new(false));
    area.set_draw_func({
        let hovered = hovered.clone();
        move |_, cr, w, h| {
            let (w, h) = (f64::from(w), f64::from(h));
            let accent = accent();
            if hovered.get() {
                cr.arc(w / 2.0, h / 2.0, w.min(h) / 2.0, 0.0, 2.0 * PI);
                set(cr, &accent, 0.22);
                let _ = cr.fill();
            }
            let arm = w.min(h) * 0.2;
            cr.set_line_width(1.6);
            cr.set_line_cap(cairo::LineCap::Round);
            if hovered.get() {
                set(cr, &lighter(&accent), 1.0);
            } else {
                cr.set_source_rgb(ICON_DIM.0, ICON_DIM.1, ICON_DIM.2);
            }
            cr.move_to(w / 2.0 - arm, h / 2.0 - arm);
            cr.line_to(w / 2.0 + arm, h / 2.0 + arm);
            cr.move_to(w / 2.0 + arm, h / 2.0 - arm);
            cr.line_to(w / 2.0 - arm, h / 2.0 + arm);
            let _ = cr.stroke();
        }
    });
    let motion = gtk::EventControllerMotion::new();
    {
        let (h, a) = (hovered.clone(), area.downgrade());
        motion.connect_enter(move |_, _, _| {
            h.set(true);
            a.upgrade().into_iter().for_each(|a| a.queue_draw());
        });
        let a = area.downgrade();
        motion.connect_leave(move |_| {
            hovered.set(false);
            a.upgrade().into_iter().for_each(|a| a.queue_draw());
        });
    }
    area.add_controller(motion);
    area.set_cursor_from_name(Some("pointer"));
    let click = gtk::GestureClick::new();
    let window = window.downgrade();
    click.connect_released(move |_, _, _, _| window.upgrade().into_iter().for_each(|w| w.close()));
    area.add_controller(click);
    area
}

/// Calls `f` with `w` and every widget in it.
fn each(w: &gtk::Widget, f: &dyn Fn(&gtk::Widget)) {
    f(w);
    let mut child = w.first_child();
    while let Some(c) = child {
        each(&c, f);
        child = c.next_sibling();
    }
}

/// The text fields in `root` without libadwaita's pencil, an ornament that
/// looks like a button. The row shows it again whenever it loses the focus.
pub fn hide_pencils(root: &impl IsA<gtk::Widget>) {
    each(root.upcast_ref(), &|w| {
        if w.has_css_class("edit-icon") {
            w.set_visible(false);
            w.connect_visible_notify(|w| {
                if w.get_visible() {
                    w.set_visible(false);
                }
            });
        }
    });
}

/// Tab goes from a password to the next field, not to its eye button first:
/// that is for the pointer only (the second field catches a mistyped one).
pub fn skip_eye(row: &adw::PasswordEntryRow) {
    each(row.upcast_ref(), &|w| {
        if w.is::<gtk::Button>() {
            w.set_focusable(false);
        }
    });
}

/// What a partition type is, in words.
pub fn kind_name(kind: &str) -> &str {
    match kind {
        "apple-apfs" => "APFS",
        "ms-basic-data" => "FAT",
        "freebsd-zfs" => "FreeBSD ZFS",
        "freebsd-ufs" => "FreeBSD UFS",
        "free" => "Free space",
        k if k.starts_with('!') || k.starts_with("apple-") => "Apple system",
        k => k,
    }
}

/// The SSD drawn to scale: the partitions that stay dimmed, the ones that
/// can be erased in the accent's tint, the chosen one in the accent; free
/// space as gaps. Click an offered one to choose it.
pub struct DiskMap {
    pub area: gtk::DrawingArea,
    segments: Rc<RefCell<Vec<Segment>>>,
    chosen: Rc<RefCell<Option<String>>>,
}

/// The x extent of each segment across `width`, each partition at least a
/// few pixels wide so the small Apple ones show.
fn extents(segments: &[Segment], width: f64) -> Vec<(f64, f64)> {
    const MIN: f64 = 6.0;
    let total: f64 = segments.iter().map(|s| s.sectors as f64).sum::<f64>().max(1.0);
    let raw: Vec<f64> = segments
        .iter()
        .map(|s| {
            let w = s.sectors as f64 / total * width;
            if s.index.is_some() { w.max(MIN) } else { w }
        })
        .collect();
    let scale = width / raw.iter().sum::<f64>().max(1.0);
    let mut x = 0.0;
    raw.iter()
        .map(|w| {
            let e = (x, w * scale);
            x += w * scale;
            e
        })
        .collect()
}

fn segment_at(segments: &[Segment], width: f64, x: f64) -> Option<Segment> {
    extents(segments, width).iter().zip(segments).find(|((sx, w), _)| x >= *sx && x < sx + w).map(|(_, s)| s.clone())
}

fn rounded(cr: &cairo::Context, x: f64, y: f64, w: f64, h: f64, r: f64) {
    let r = r.min(w / 2.0).min(h / 2.0);
    cr.new_sub_path();
    cr.arc(x + w - r, y + r, r, -PI / 2.0, 0.0);
    cr.arc(x + w - r, y + h - r, r, 0.0, PI / 2.0);
    cr.arc(x + r, y + h - r, r, PI / 2.0, PI);
    cr.arc(x + r, y + r, r, PI, 1.5 * PI);
    cr.close_path();
}

impl DiskMap {
    /// `pick` is called with the index of an offered partition clicked.
    pub fn new(pick: impl Fn(&str) + 'static) -> DiskMap {
        let area = gtk::DrawingArea::builder().content_height(44).hexpand(true).has_tooltip(true).build();
        let segments: Rc<RefCell<Vec<Segment>>> = Rc::default();
        let chosen: Rc<RefCell<Option<String>>> = Rc::default();
        area.set_draw_func({
            let (segments, chosen) = (segments.clone(), chosen.clone());
            move |area, cr, w, h| {
                let (w, h) = (f64::from(w), f64::from(h));
                let segs = segments.borrow();
                let accent = accent();
                let fg = area.color();
                rounded(cr, 0.0, 0.0, w, h, 10.0);
                cr.clip();
                for ((x, sw), s) in extents(&segs, w).iter().zip(segs.iter()) {
                    if s.index.is_none() {
                        continue;
                    }
                    let is_chosen = s.index.as_deref() == chosen.borrow().as_deref();
                    if is_chosen {
                        set(cr, &accent, 1.0);
                    } else if s.offered {
                        set(cr, &accent, 0.4);
                    } else {
                        set(cr, &fg, 0.16);
                    }
                    // A hairline between partitions.
                    cr.rectangle(x + 1.0, 0.0, (sw - 2.0).max(1.0), h);
                    let _ = cr.fill();
                    // Its number, where there's room.
                    if *sw > 28.0 {
                        if let Some(i) = &s.index {
                            cr.set_font_size(13.0);
                            if let Ok(ext) = cr.text_extents(i) {
                                set(cr, &fg, if is_chosen || s.offered { 0.95 } else { 0.55 });
                                cr.move_to(x + sw / 2.0 - ext.width() / 2.0 - ext.x_bearing(), h / 2.0 + ext.height() / 2.0);
                                let _ = cr.show_text(i);
                            }
                        }
                    }
                }
            }
        });
        area.connect_query_tooltip({
            let segments = segments.clone();
            move |area, x, _, _, tip| {
                let Some(s) = segment_at(&segments.borrow(), f64::from(area.width()), f64::from(x)) else { return false };
                let what = match &s.index {
                    Some(i) => format!("Partition {i}: {}, {}{}", kind_name(&s.kind), s.size, if s.offered { "" } else { " (kept)" }),
                    None => format!("Free space, {}", s.size),
                };
                tip.set_text(Some(&what));
                true
            }
        });
        let click = gtk::GestureClick::new();
        {
            let (segments, a) = (segments.clone(), area.downgrade());
            click.connect_released(move |_, _, x, _| {
                let Some(area) = a.upgrade() else { return };
                if let Some(s) = segment_at(&segments.borrow(), f64::from(area.width()), x) {
                    if let (true, Some(i)) = (s.offered, &s.index) {
                        pick(i);
                    }
                }
            });
        }
        area.add_controller(click);
        DiskMap { area, segments, chosen }
    }

    pub fn set_segments(&self, segments: Vec<Segment>) {
        *self.segments.borrow_mut() = segments;
        self.area.queue_draw();
    }

    pub fn set_chosen(&self, index: Option<&str>) {
        *self.chosen.borrow_mut() = index.map(str::to_owned);
        self.area.queue_draw();
    }
}

/// A small square of the map's colour for its legend: `alpha` of the accent,
/// or of the text colour when `accent` is false.
pub fn swatch(use_accent: bool, alpha: f64) -> gtk::DrawingArea {
    let a = gtk::DrawingArea::builder().content_width(14).content_height(14).valign(gtk::Align::Center).build();
    a.set_draw_func(move |area, cr, w, h| {
        rounded(cr, 0.0, 0.0, f64::from(w), f64::from(h), 4.0);
        let c = if use_accent { accent() } else { area.color() };
        set(cr, &c, alpha);
        let _ = cr.fill();
    });
    a
}
