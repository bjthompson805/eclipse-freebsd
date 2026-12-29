//! The form's fields that follow others, typed as a person does. They need
//! a display (no window is shown) and GTK's one thread, so there is one
//! test, run by hand: cargo test -- --ignored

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
}
