//! The date and the time, picked: a calendar behind the date, and an hour
//! and a minute, with AM and PM where people use them.

use std::cell::Cell;
use std::rc::Rc;

use adw::prelude::*;
use gtk::{accessible, glib};

/// A date and a time of day, to the minute.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Moment {
    pub year: i32,
    pub month: i32,
    pub day: i32,
    pub hour: i32,
    pub minute: i32,
}

impl Moment {
    /// date(1)'s `+%Y-%m-%d %H:%M`.
    pub fn parse(s: &str) -> Option<Moment> {
        let mut n = s.trim().split(['-', ' ', ':']).map(|p| p.parse::<i32>().ok());
        let m = Moment { year: n.next()??, month: n.next()??, day: n.next()??, hour: n.next()??, minute: n.next()?? };
        n.next().is_none().then_some(m)
    }

    /// What date(1) sets the clock from: ccyymmddHHMM.
    pub fn date1(&self) -> String {
        format!("{:04}{:02}{:02}{:02}{:02}", self.year, self.month, self.day, self.hour, self.minute)
    }

    fn at(&self, zone: &glib::TimeZone) -> Option<glib::DateTime> {
        glib::DateTime::new(zone, self.year, self.month, self.day, self.hour, self.minute, 0.0).ok()
    }

    /// Whether `zone` has this time: an hour is skipped when summer time
    /// starts, and date(1) refuses it.
    pub fn exists_in(&self, zone: &str) -> bool {
        self.at(&glib::TimeZone::new(Some(zone)))
            .is_some_and(|d| (d.day_of_month(), d.hour(), d.minute()) == (self.day, self.hour, self.minute))
    }

    /// In words: "Tuesday, December 29, 2026".
    pub fn date_words(&self) -> String {
        self.at(&glib::TimeZone::utc()).and_then(|d| d.format("%A, %B %-e, %Y").ok()).map(Into::into).unwrap_or_default()
    }

    /// "2:05 PM", or "14:05".
    pub fn time_words(&self, twelve: bool) -> String {
        if twelve {
            let (hour, pm) = to_twelve(self.hour);
            format!("{hour}:{:02} {}", self.minute, if pm { "PM" } else { "AM" })
        } else {
            format!("{:02}:{:02}", self.hour, self.minute)
        }
    }
}

/// 0 to 23 as 12, 1 to 11, and whether it is PM.
fn to_twelve(hour: i32) -> (i32, bool) {
    (if hour % 12 == 0 { 12 } else { hour % 12 }, hour >= 12)
}

fn from_twelve(hour: i32, pm: bool) -> i32 {
    hour % 12 + if pm { 12 } else { 0 }
}

pub struct ClockPicker {
    pub date_row: adw::ActionRow,
    pub time_row: adw::ActionRow,
    calendar: gtk::Calendar,
    date_label: gtk::Label,
    popover: gtk::Popover,
    pub hour: gtk::SpinButton,
    pub minute: gtk::SpinButton,
    /// AM and PM; hidden with a 24-hour clock.
    pub half: adw::ToggleGroup,
    twelve: Rc<Cell<bool>>,
    /// The date there was, to tell a day picked from a month turned.
    last: Cell<(i32, i32, i32)>,
}

fn spin(name: &str, max: f64) -> gtk::SpinButton {
    let s = gtk::SpinButton::with_range(0.0, max, 1.0);
    s.set_wrap(true);
    s.set_numeric(true);
    s.set_width_chars(2);
    s.set_max_width_chars(2);
    s.set_valign(gtk::Align::Center);
    s.update_property(&[accessible::Property::Label(name)]);
    s
}

impl ClockPicker {
    pub fn new() -> Rc<ClockPicker> {
        let calendar = gtk::Calendar::new();
        let popover = gtk::Popover::builder().child(&calendar).build();
        let date_label = gtk::Label::new(None);
        let button = gtk::MenuButton::builder().child(&date_label).always_show_arrow(true).popover(&popover).valign(gtk::Align::Center).build();
        let date_row = adw::ActionRow::builder().title("Date").activatable_widget(&button).build();
        date_row.add_suffix(&button);

        let twelve = Rc::new(Cell::new(false));
        let hour = spin("Hour", 23.0);
        let minute = spin("Minute", 59.0);
        hour.connect_output({
            let twelve = twelve.clone();
            move |s| {
                let v = s.adjustment().value() as i32;
                show(s, &if twelve.get() { v.to_string() } else { format!("{v:02}") })
            }
        });
        minute.connect_output(|s| show(s, &format!("{:02}", s.adjustment().value() as i32)));
        let half = adw::ToggleGroup::builder().valign(gtk::Align::Center).margin_start(6).build();
        for name in ["AM", "PM"] {
            half.add(adw::Toggle::builder().name(name).label(name).build());
        }
        let time_row = adw::ActionRow::builder().title("Time").build();
        let b = gtk::Box::builder().spacing(6).build();
        b.append(&hour);
        b.append(&gtk::Label::new(Some(":")));
        b.append(&minute);
        b.append(&half);
        time_row.add_suffix(&b);

        let p = Rc::new(ClockPicker { date_row, time_row, calendar, date_label, popover, hour, minute, half, twelve, last: Cell::default() });
        p.set_twelve(false);
        // GtkCalendar says day-selected only when the day's number changes.
        let weak = Rc::downgrade(&p);
        let changed = move || {
            let Some(p) = weak.upgrade() else { return };
            p.date_label.set_label(&p.moment().date_words());
            // Once the year, month and day have all changed.
            glib::idle_add_local_once(move || p.date_picked());
        };
        p.calendar.connect_day_selected({
            let changed = changed.clone();
            move |_| changed()
        });
        p.calendar.connect_month_notify({
            let changed = changed.clone();
            move |_| changed()
        });
        p.calendar.connect_year_notify(move |_| changed());
        p
    }

    /// Closes the calendar when a day of the month shown was picked. Another
    /// month: still looking.
    fn date_picked(&self) {
        let m = self.moment();
        let (year, month, day) = self.last.replace((m.year, m.month, m.day));
        if (year, month) == (m.year, m.month) && day != m.day {
            self.popover.popdown();
        }
    }

    pub fn moment(&self) -> Moment {
        // What is typed counts before the field loses the focus.
        self.hour.update();
        self.minute.update();
        let d = self.calendar.date();
        let hour = self.hour.value_as_int();
        Moment {
            year: d.year(),
            month: d.month(),
            day: d.day_of_month(),
            hour: if self.twelve.get() { from_twelve(hour, self.half.active_name().as_deref() == Some("PM")) } else { hour },
            minute: self.minute.value_as_int(),
        }
    }

    pub fn set_moment(&self, m: Moment) {
        if let Some(d) = m.at(&glib::TimeZone::local()) {
            self.last.set((m.year, m.month, m.day));
            self.calendar.select_day(&d);
        }
        self.date_label.set_label(&m.date_words());
        self.set_hour(m.hour);
        self.minute.set_value(m.minute.into());
    }

    fn set_hour(&self, hour: i32) {
        let (h, pm) = if self.twelve.get() { to_twelve(hour) } else { (hour, false) };
        self.half.set_active_name(Some(if pm { "PM" } else { "AM" }));
        self.hour.set_value(h.into());
        self.hour.update();
    }

    /// AM and PM, or a 24-hour clock; the time stays the same.
    pub fn set_twelve(&self, twelve: bool) {
        let hour = self.moment().hour;
        self.twelve.set(twelve);
        self.half.set_visible(twelve);
        self.hour.set_range(if twelve { 1.0 } else { 0.0 }, if twelve { 12.0 } else { 23.0 });
        self.set_hour(hour);
    }

    pub fn twelve(&self) -> bool {
        self.twelve.get()
    }
}

fn show(s: &gtk::SpinButton, text: &str) -> glib::Propagation {
    if s.text() != text {
        s.set_text(text);
    }
    glib::Propagation::Stop
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn hours() {
        assert_eq!([0, 1, 11, 12, 13, 23].map(to_twelve), [(12, false), (1, false), (11, false), (12, true), (1, true), (11, true)]);
        for h in 0..24 {
            let (t, pm) = to_twelve(h);
            assert_eq!(from_twelve(t, pm), h);
        }
    }

    #[test]
    fn moments() {
        let m = Moment::parse("2026-12-29 00:05\n").unwrap();
        assert_eq!(m, Moment { year: 2026, month: 12, day: 29, hour: 0, minute: 5 });
        assert_eq!((m.date1().as_str(), m.date_words().as_str()), ("202612290005", "Tuesday, December 29, 2026"));
        assert_eq!((m.time_words(true), m.time_words(false)), ("12:05 AM".into(), "00:05".into()));
        assert!(Moment::parse("").is_none() && Moment::parse("2026-12-29").is_none());
        // Summer time starts in Denver on March 14, 2027, at 2:00.
        let gap = Moment { year: 2027, month: 3, day: 14, hour: 2, minute: 30 };
        assert!(!gap.exists_in("America/Denver") && gap.exists_in("America/Phoenix"));
        assert!(m.exists_in("America/Denver"));
    }
}
