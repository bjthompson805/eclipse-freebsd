//! The form's fields that follow others, typed as a person does. They need
//! a display (Tab's way through them shows a window for a moment) and GTK's
//! one thread, so there is one test, run by hand: cargo test -- --ignored

use super::*;

/// Types `text` at the end of `row`, a letter at a time.
fn type_in(row: &adw::EntryRow, text: &str) {
    for c in text.chars() {
        let mut end = row.text().chars().count() as i32;
        row.insert_text(&c.to_string(), &mut end);
    }
}

fn form() -> Rc<Ui> {
    let app = adw::Application::builder().application_id("io.github.bjthompson805.EclipseInstallerTest").build();
    Ui::new(&app)
}

/// Lets GTK lay the window out.
fn settle() {
    for _ in 0..40 {
        while glib::MainContext::default().iteration(false) {}
        std::thread::sleep(std::time::Duration::from_millis(10));
    }
}

fn find(w: &gtk::Widget, class: &str) -> Option<gtk::Widget> {
    if w.has_css_class(class) {
        return Some(w.clone());
    }
    let mut child = w.first_child();
    while let Some(c) = child {
        if let Some(f) = find(&c, class) {
            return Some(f);
        }
        child = c.next_sibling();
    }
    None
}

/// One Tab from each text field to the next, and no pencils.
fn tab_order() {
    let ui = form();
    ui.window.set_content(Some(&ui.stack));
    ui.same_root.set_active(false);
    ui.stack.set_visible_child_name("accounts");
    ui.window.present();
    settle();
    let at = |row: &adw::PasswordEntryRow| {
        let f = gtk::prelude::GtkWindowExt::focus(&ui.window).expect("something has the focus");
        assert!(f.is::<gtk::Text>() && f.is_ancestor(row), "{} has the focus, not {}", f.type_().name(), row.title());
    };
    for (first, second) in [(&ui.password, &ui.password2), (&ui.root_pw, &ui.root_pw2)] {
        first.grab_focus();
        at(first);
        ui.window.child_focus(gtk::DirectionType::TabForward);
        at(second);
        ui.window.child_focus(gtk::DirectionType::TabBackward);
        at(first);
    }
    for row in [&ui.full_name, &ui.login, &ui.hostname, &ui.home] {
        let pencil = find(row.upcast_ref(), "edit-icon").expect("libadwaita's pencil");
        assert!(!pencil.get_visible(), "{} shows its pencil", row.title());
    }

    // The calendar closes with a day picked, not as the months are turned.
    ui.stack.set_visible_child_name("system");
    ui.clock.set_enable_expansion(true);
    ui.clock.set_expanded(true);
    settle();
    let button = ui.picker.date_row.activatable_widget().and_downcast::<gtk::MenuButton>().unwrap();
    let popover = button.popover().unwrap();
    let calendar = popover.child().and_downcast::<gtk::Calendar>().unwrap();
    ui.picker.set_moment(Moment { year: 2026, month: 12, day: 29, hour: 9, minute: 0 });
    let day = |month, day| glib::DateTime::from_local(2026, month, day, 0, 0, 0.0).unwrap();
    button.popup();
    settle();
    // (31 to 30: the day's number changes with the month.)
    for (m, d) in [(11, 29), (10, 31), (11, 30)] {
        calendar.select_day(&day(m, d));
        settle();
        assert!(popover.is_visible(), "closed at {m}-{d}");
    }
    let label = button.child().and_downcast::<gtk::Label>().unwrap();
    assert_eq!(label.text(), "Monday, November 30, 2026");
    calendar.select_day(&day(11, 3));
    settle();
    assert!(!popover.is_visible());
    assert_eq!(ui.picker.moment().date1(), "202611030900");
    ui.window.destroy();
}

#[test]
#[ignore = "needs a display"]
fn fields_follow() {
    adw::init().expect("a display");

    // The full name, then the user name typed by hand over the made one.
    let ui = form();
    type_in(&ui.full_name, "Ada Lovelace");
    assert_eq!(ui.login.text(), "ada");
    assert_eq!(ui.home.text(), "/home/ada");
    ui.login.delete_text(0, -1);
    type_in(&ui.login, "countess");
    assert_eq!(ui.home.text(), "/home/countess");
    // The full name no longer changes a typed user name.
    type_in(&ui.full_name, " King");
    assert_eq!(ui.login.text(), "countess");
    // Nor the user name a typed home.
    ui.home.delete_text(0, -1);
    type_in(&ui.home, "/home/work");
    type_in(&ui.login, "2");
    assert_eq!(ui.home.text(), "/home/work");

    // Only the user name.
    let ui = form();
    type_in(&ui.login, "ada");
    assert_eq!(ui.home.text(), "/home/ada");

    // The clock: the zone's time when the switch goes on, unchanged after.
    let ui = form();
    let pick = |z: &str| ui.zone.set_selected(ui.zones.iter().position(|x| x == z).unwrap() as u32);
    pick("Europe/Berlin");
    ui.clock.set_enable_expansion(true);
    let shown = ui.picker.moment();
    assert_eq!(Some(shown), backend::now_in("Europe/Berlin"));
    assert!(!ui.picker.twelve() && !ui.picker.half.get_visible());
    assert!(ui.clock_problem().is_none() && !ui.clock_changed());
    // AM and PM where they are used; the time picked stays.
    pick("America/Denver");
    assert!(ui.picker.twelve() && ui.picker.half.get_visible());
    assert_eq!(shown, ui.picker.moment());
    ui.clock.set_enable_expansion(false);
    ui.clock.set_enable_expansion(true);
    assert_eq!(Some(ui.picker.moment()), backend::now_in("America/Denver"));
    // Every hour, by the hour and AM or PM, and back in the other zone.
    let now = ui.picker.moment();
    for hour in 0..24 {
        ui.picker.set_moment(Moment { hour, ..now });
        assert_eq!(ui.picker.moment().hour, hour);
        pick("Europe/Berlin");
        assert_eq!((ui.picker.moment().hour, ui.picker.hour.text().to_string()), (hour, format!("{hour:02}")));
        pick("America/Denver");
        assert_eq!(ui.picker.moment().hour, hour);
    }
    // Typed, and not yet left.
    ui.picker.set_moment(Moment { year: 2027, month: 1, day: 31, hour: 0, minute: 0 });
    ui.picker.hour.set_text("3");
    ui.picker.minute.set_text("4");
    ui.picker.half.set_active_name(Some("PM"));
    assert_eq!(ui.picker.moment().date1(), "202701311504");
    assert!(ui.clock_changed() && ui.clock_problem().is_none());
    // A time summer time skips.
    ui.picker.set_moment(Moment { year: 2027, month: 3, day: 14, hour: 2, minute: 30 });
    assert!(ui.clock_problem().is_some());

    // The regions' clocks.
    for (zone, twelve) in [("America/New_York", true), ("Australia/Sydney", true), ("Asia/Kolkata", true), ("Europe/London", false), ("Asia/Tokyo", false), ("UTC", false)] {
        assert_eq!(backend::twelve_hour(zone), twelve, "{zone}");
    }

    tab_order();
}
