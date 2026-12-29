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
    for row in [&ui.full_name, &ui.login, &ui.hostname, &ui.home, &ui.date] {
        let pencil = find(row.upcast_ref(), "edit-icon").expect("libadwaita's pencil");
        assert!(!pencil.get_visible(), "{} shows its pencil", row.title());
    }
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
    pick("Asia/Tokyo");
    ui.clock.set_enable_expansion(true);
    let shown = (ui.date.text().to_string(), ui.time.text().to_string());
    assert_eq!(shown, backend::now_in("Asia/Tokyo"));
    assert!(ui.clock_problem().is_none() && !ui.clock_changed());
    pick("America/Denver");
    assert_eq!(shown, (ui.date.text().to_string(), ui.time.text().to_string()));
    ui.clock.set_enable_expansion(false);
    ui.clock.set_enable_expansion(true);
    assert_eq!((ui.date.text().to_string(), ui.time.text().to_string()), backend::now_in("America/Denver"));
    ui.time.set_text("03:04");
    assert!(ui.clock_changed());

    tab_order();
}
