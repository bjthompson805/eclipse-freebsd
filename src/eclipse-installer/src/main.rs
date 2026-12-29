//! Eclipse FreeBSD's graphical installer, run in the live system
//! (tools/installer) as its recovery user. It asks for everything first,
//! then installs through bsdinstall's own steps with those answers
//! (`bsdinstall eclipseinstall`), as the text installer does with its own
//! dialogs: one install, two ways of asking. The steps run as root through
//! sudo, which the recovery user has without a password.

mod backend;
mod clock;
mod ui;
mod widgets;

use adw::prelude::*;

const APP_ID: &str = "io.github.bjthompson805.EclipseInstaller";

fn main() -> gtk::glib::ExitCode {
    let app = adw::Application::builder().application_id(APP_ID).build();
    app.connect_activate(ui::build);
    app.run()
}
