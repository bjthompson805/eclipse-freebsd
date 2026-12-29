//! The installer's window: a page for each thing it asks, in order, then a
//! summary, the install and its end. Nothing is changed until the summary's
//! Install, confirmed.

use std::cell::{Cell, RefCell};
use std::rc::Rc;

use adw::prelude::*;
use gtk::{gio, glib};

use crate::backend::{self, Answers, Event, Network, Partition, User};
use crate::widgets::{self, DiskMap};

/// The asking pages, in order; then "install" and "finish".
const PAGES: &[&str] = &["welcome", "disk", "accounts", "system", "security", "network", "apps", "summary"];

/// The sidebar's steps: page, title, icon.
const STEPS: &[(&str, &str, &str)] = &[
    ("disk", "Partition", "drive-harddisk-symbolic"),
    ("accounts", "Accounts", "system-users-symbolic"),
    ("system", "Computer", "computer-symbolic"),
    ("security", "Security", "security-high-symbolic"),
    ("network", "Wi-Fi", "network-wireless-symbolic"),
    ("apps", "Apps", "view-app-grid-symbolic"),
    ("summary", "Summary", "view-list-symbolic"),
    ("install", "Install", "folder-download-symbolic"),
];

type Parts = Rc<RefCell<Vec<(Partition, gtk::CheckButton)>>>;

/// The login shells adduser offers, and the packages' (installed with it).
const SHELLS: &[(&str, &str)] = &[
    ("sh", "sh, FreeBSD's"),
    ("csh", "csh"),
    ("tcsh", "tcsh"),
    ("bash", "bash (a package, from the network)"),
    ("zsh", "zsh (a package, from the network)"),
    ("fish", "fish (a package, from the network)"),
];

/// adduser's password questions, as one choice.
const PASSWORD_TYPES: &[(&str, &str)] = &[
    ("yes", "Choose a password"),
    ("none", "An empty password"),
    ("random", "A random password, shown at the end"),
    ("no", "No password logins"),
];

/// bsdinstall's services checklist: name, its text, its default.
const SERVICES: &[(&str, &str, bool)] = &[
    ("sshd", "Secure shell daemon", true),
    ("ntpd", "Synchronize system and network time", false),
    ("ntpd_sync_on_start", "Sync time on ntpd startup, even if offset is high", false),
    ("local_unbound", "Local caching validating resolver", false),
    ("powerd", "Adjust CPU frequency dynamically if supported", false),
    ("moused", "PS/2 mouse pointer on console", false),
    ("dumpdev", "Enable kernel crash dumps to /var/crash", true),
];

/// bsdinstall's hardening checklist: name and its text; all off by default.
const HARDENING: &[(&str, &str)] = &[
    ("hide_uids", "Hide processes running as other users"),
    ("hide_gids", "Hide processes running as other groups"),
    ("hide_jail", "Hide processes running in jails"),
    ("read_msgbuf", "Disable reading kernel message buffer for unprivileged users"),
    ("proc_debug", "Disable process debugging facilities for unprivileged users"),
    ("random_pid", "Randomize the PID of newly created processes"),
    ("clear_tmp", "Clean the /tmp filesystem on system startup"),
    ("disable_syslogd", "Disable opening Syslogd network socket (disables remote logging)"),
    ("secure_console", "Enable console password prompt"),
    ("disable_ddtrace", "Disallow DTrace destructive-mode"),
];

/// A combo row of `items`' texts, searchable when long.
fn combo(title: &str, items: &[&str], selected: usize) -> adw::ComboRow {
    let model = gtk::StringList::new(items);
    let row = adw::ComboRow::builder().title(title).model(&model).build();
    if items.len() > 12 {
        row.set_enable_search(true);
        row.set_expression(Some(gtk::PropertyExpression::new(gtk::StringObject::static_type(), None::<&gtk::Expression>, "string")));
    }
    row.set_selected(selected as u32);
    row
}

struct Ui {
    window: adw::ApplicationWindow,
    stack: gtk::Stack,
    toasts: adw::ToastOverlay,
    back: gtk::Button,
    next: gtk::Button,

    sidebar: gtk::ListBox,
    /// The sidebar's rows, by page, with their icon.
    sidebar_rows: Vec<(&'static str, gtk::ListBoxRow, gtk::Image)>,

    map: DiskMap,
    parts_list: gtk::ListBox,
    parts: Parts,
    zfs: gtk::CheckButton,
    pool: adw::EntryRow,
    /// The partition the pool name was suggested for.
    pool_for: RefCell<Option<String>>,

    avatar: adw::Avatar,
    add_user: adw::SwitchRow,
    full_name: adw::EntryRow,
    login: adw::EntryRow,
    /// The user name was typed, not made from the full name.
    login_typed: Cell<bool>,
    password_type: adw::ComboRow,
    password: adw::PasswordEntryRow,
    password2: adw::PasswordEntryRow,
    shell_choice: adw::ComboRow,
    /// adduser's other questions, each at its default.
    more: adw::ExpanderRow,
    uid: adw::EntryRow,
    login_group: adw::EntryRow,
    groups: adw::EntryRow,
    class: adw::EntryRow,
    home: adw::EntryRow,
    /// The home was typed, not made from the user name.
    home_typed: Cell<bool>,
    /// Set while the installer itself fills in a field (fill).
    filling: Cell<bool>,
    home_perm: adw::EntryRow,
    zfs_home: adw::SwitchRow,
    encrypt: adw::SwitchRow,
    lock: adw::SwitchRow,
    same_root: adw::SwitchRow,
    root_pw: adw::PasswordEntryRow,
    root_pw2: adw::PasswordEntryRow,

    hostname: adw::EntryRow,
    keymap: adw::ComboRow,
    keymaps: Vec<(String, String)>,
    zone: adw::ComboRow,
    zones: Vec<String>,
    /// Setting the clock by hand: its switch shows the date and time.
    clock: adw::ExpanderRow,
    date: adw::EntryRow,
    time: adw::EntryRow,
    /// The date and time the switch filled in.
    clock_shown: RefCell<(String, String)>,
    services: Vec<(&'static str, adw::SwitchRow)>,
    hardening: Vec<(&'static str, adw::SwitchRow)>,

    nets_list: gtk::ListBox,
    nets: RefCell<Vec<(Option<Network>, gtk::CheckButton)>>,

    shell: adw::SwitchRow,
    /// Below eclipse-shell's box, so it reads as about eclipse-shell only.
    shell_note: gtk::Label,
    partitions: adw::SwitchRow,

    summary_list: gtk::ListBox,

    step: gtk::Label,
    bar: gtk::ProgressBar,
    /// The install's steps as it announced them: name, text, and a stack of
    /// its state ("pending", "running", "done", "failed").
    plan_list: gtk::ListBox,
    plan: RefCell<Vec<(String, String, gtk::Stack)>>,
    log: gtk::TextBuffer,
    log_view: gtk::TextView,

    finish: adw::StatusPage,
    finish_details: gtk::Expander,
    restart: gtk::Button,
    again: gtk::Button,
    /// A root shell in the new system, before the restart.
    new_shell: gtk::Button,
    /// What the install said to show at its end.
    notes: RefCell<Vec<String>>,
}

/// A list of rows in the style of a preferences group.
fn boxed_list() -> gtk::ListBox {
    let l = gtk::ListBox::builder().selection_mode(gtk::SelectionMode::None).build();
    l.add_css_class("boxed-list");
    l
}

fn group(title: &str, description: &str) -> adw::PreferencesGroup {
    adw::PreferencesGroup::builder().title(title).description(description).build()
}

/// A row with a radio button in front, in `group_with`'s group.
fn radio_row(title: &str, subtitle: &str, group_with: Option<&gtk::CheckButton>) -> (adw::ActionRow, gtk::CheckButton) {
    let check = gtk::CheckButton::new();
    check.set_group(group_with);
    let row = adw::ActionRow::builder().title(title).subtitle(subtitle).activatable_widget(&check).build();
    row.add_prefix(&check);
    (row, check)
}

fn placeholder(text: &str) -> gtk::Label {
    let l = gtk::Label::builder().label(text).wrap(true).margin_top(18).margin_bottom(18).margin_start(18).margin_end(18).build();
    l.add_css_class("dim-label");
    l
}

#[cfg(test)]
#[path = "ui_tests.rs"]
mod tests;

/// A user name from a full name: its first word, lowercase, letters and
/// digits.
fn login_from(full_name: &str) -> String {
    let first = full_name.split_whitespace().next().unwrap_or_default();
    let s: String = first.chars().filter(|c| c.is_ascii_alphanumeric()).collect::<String>().to_ascii_lowercase();
    s.trim_start_matches(|c: char| c.is_ascii_digit()).to_owned()
}

fn login_problem(login: &str) -> Option<&'static str> {
    if login.is_empty() {
        return Some("Choose a user name.");
    }
    if !login.starts_with(|c: char| c.is_ascii_lowercase() || c == '_') {
        return Some("A user name starts with a lowercase letter.");
    }
    if !login.chars().all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || c == '_' || c == '-') {
        return Some("A user name has lowercase letters, digits, _ and - only.");
    }
    if login.len() > 32 {
        return Some("A user name has 32 characters at most.");
    }
    None
}

fn hostname_problem(name: &str) -> Option<&'static str> {
    if name.is_empty() || name.starts_with('-') || !name.chars().all(|c| c.is_ascii_alphanumeric() || c == '.' || c == '-') {
        return Some("The computer's name has letters, digits, . and - only.");
    }
    None
}

impl Ui {
    fn new(app: &adw::Application) -> Rc<Ui> {
        let zones = backend::time_zones();
        let model = gtk::StringList::new(&zones.iter().map(String::as_str).collect::<Vec<_>>());
        let zone = adw::ComboRow::builder().title("Time zone").model(&model).enable_search(true).build();
        zone.set_expression(Some(gtk::PropertyExpression::new(gtk::StringObject::static_type(), None::<&gtk::Expression>, "string")));
        if let Some(i) = zones.iter().position(|z| z == "UTC") {
            zone.set_selected(i as u32);
        }
        let keymaps = backend::keymaps();
        let names: Vec<&str> = keymaps.iter().map(|(_, n)| n.as_str()).collect();
        let us = keymaps.iter().position(|(f, _)| f == "us.kbd").unwrap_or(0);
        let keymap = combo("Keyboard layout", &names, us);
        keymap.set_subtitle("The console's; the desktop has its own");
        let switch = |title: &str, on: bool| adw::SwitchRow::builder().title(title).active(on).build();
        let (_, zfs) = radio_row("", "", None);
        // Clicking an offered partition on the map chooses it.
        let parts: Parts = Rc::default();
        let map = DiskMap::new({
            let parts = parts.clone();
            move |index| {
                if let Some((_, check)) = parts.borrow().iter().find(|(p, _)| p.index == index) {
                    check.set_active(true);
                }
            }
        });
        let sidebar = gtk::ListBox::builder().selection_mode(gtk::SelectionMode::Single).width_request(190).build();
        sidebar.add_css_class("navigation-sidebar");
        let sidebar_rows = STEPS
            .iter()
            .map(|(page, title, icon)| {
                let image = gtk::Image::from_icon_name(icon);
                let label = gtk::Label::builder().label(*title).xalign(0.0).build();
                let b = gtk::Box::builder().spacing(12).margin_top(6).margin_bottom(6).margin_start(6).build();
                b.append(&image);
                b.append(&label);
                let row = gtk::ListBoxRow::builder().child(&b).build();
                sidebar.append(&row);
                (*page, row, image)
            })
            .collect();
        let ui = Rc::new(Ui {
            window: adw::ApplicationWindow::builder().application(app).title("Install Eclipse FreeBSD").default_width(900).default_height(720).build(),
            stack: gtk::Stack::builder().transition_type(gtk::StackTransitionType::SlideLeftRight).vexpand(true).build(),
            toasts: adw::ToastOverlay::new(),
            back: gtk::Button::with_label("Back"),
            next: gtk::Button::with_label("Next"),
            sidebar,
            sidebar_rows,
            map,
            parts_list: boxed_list(),
            parts,
            zfs,
            pool: adw::EntryRow::builder().title("Pool name").build(),
            pool_for: RefCell::new(None),
            avatar: adw::Avatar::builder().size(80).show_initials(true).halign(gtk::Align::Center).margin_bottom(6).build(),
            add_user: adw::SwitchRow::builder().title("Add a user").subtitle("The account you log in with day to day; it may become root with su").active(true).build(),
            full_name: adw::EntryRow::builder().title("Full name").build(),
            login: adw::EntryRow::builder().title("User name").build(),
            login_typed: Cell::new(false),
            password_type: combo("Password", &PASSWORD_TYPES.iter().map(|(_, t)| *t).collect::<Vec<_>>(), 0),
            password: adw::PasswordEntryRow::builder().title("Password").build(),
            password2: adw::PasswordEntryRow::builder().title("Password again").build(),
            shell_choice: combo("Shell", &SHELLS.iter().map(|(_, t)| *t).collect::<Vec<_>>(), 0),
            more: adw::ExpanderRow::builder().title("More options").subtitle("adduser's other questions, each at its default").build(),
            uid: adw::EntryRow::builder().title("User ID (empty: the next free one)").build(),
            login_group: adw::EntryRow::builder().title("Login group (empty: one of its own)").build(),
            groups: adw::EntryRow::builder().title("Other groups (wheel: su and sudo; video: the screen)").text("wheel video operator").build(),
            class: adw::EntryRow::builder().title("Login class").text("default").build(),
            home: adw::EntryRow::builder().title("Home folder").build(),
            home_typed: Cell::new(false),
            filling: Cell::new(false),
            home_perm: adw::EntryRow::builder().title("Home folder permissions (empty: the default)").build(),
            zfs_home: adw::SwitchRow::builder().title("A ZFS dataset for the home folder").active(true).build(),
            encrypt: adw::SwitchRow::builder()
                .title("Encrypt the home folder")
                .subtitle("Its password is the passphrase. After each start, root unlocks it (zfs mount -l) before you log in.")
                .active(false)
                .build(),
            lock: switch("Lock the account after creation", false),
            same_root: adw::SwitchRow::builder().title("Use this password for root too").active(true).build(),
            root_pw: adw::PasswordEntryRow::builder().title("Root's password").build(),
            root_pw2: adw::PasswordEntryRow::builder().title("Root's password again").build(),
            hostname: adw::EntryRow::builder().title("Computer name").text("eclipse").build(),
            keymap,
            keymaps,
            zone,
            zones,
            clock: adw::ExpanderRow::builder().title("Set the date and time").subtitle("In the time zone above").show_enable_switch(true).enable_expansion(false).build(),
            // Filled in when the switch is turned on (show_clock).
            date: adw::EntryRow::builder().title("Date (YYYY-MM-DD)").build(),
            time: adw::EntryRow::builder().title("Time (HH:MM)").build(),
            clock_shown: RefCell::default(),
            services: SERVICES.iter().map(|(n, t, on)| (*n, switch(t, *on))).collect(),
            hardening: HARDENING.iter().map(|(n, t)| (*n, switch(t, false))).collect(),
            nets_list: boxed_list(),
            nets: RefCell::new(Vec::new()),
            shell: adw::SwitchRow::builder()
                .title("eclipse-shell")
                .subtitle("Eclipse FreeBSD's desktop. The installer gets it ready in your home folder (~/eclipse-shell); after your first login, run install-eclipse-shell to set it up.")
                .build(),
            shell_note: gtk::Label::builder()
                .wrap(true)
                .xalign(0.0)
                .margin_top(8)
                .margin_start(12)
                .margin_end(12)
                .css_classes(["dim-label", "caption"])
                .build(),
            partitions: adw::SwitchRow::builder()
                .title("Eclipse Partitions")
                .subtitle("This live system's partition manager (eclipse-partitions), with the packages it needs (GTK, libadwaita, polkit).")
                .build(),
            summary_list: boxed_list(),
            step: gtk::Label::builder().label("Starting").css_classes(["title-2"]).wrap(true).build(),
            bar: gtk::ProgressBar::new(),
            plan_list: boxed_list(),
            plan: RefCell::new(Vec::new()),
            log: gtk::TextBuffer::new(None),
            log_view: gtk::TextView::builder().editable(false).monospace(true).cursor_visible(false).wrap_mode(gtk::WrapMode::WordChar).build(),
            finish: adw::StatusPage::new(),
            finish_details: gtk::Expander::new(Some("Details")),
            restart: gtk::Button::with_label("Restart"),
            again: gtk::Button::with_label("Back to the start"),
            new_shell: gtk::Button::with_label("Terminal in the new system"),
            notes: RefCell::new(Vec::new()),
        });
        ui.log_view.set_buffer(Some(&ui.log));
        for row in [&ui.password, &ui.password2, &ui.root_pw, &ui.root_pw2] {
            widgets::skip_eye(row);
        }
        ui.build_pages();
        widgets::hide_pencils(&ui.stack);
        ui
    }

    fn add_page(&self, name: &str, child: &impl IsA<gtk::Widget>) {
        self.stack.add_named(child, Some(name));
    }

    fn build_pages(self: &Rc<Self>) {
        // Welcome.
        let welcome = adw::StatusPage::builder()
            .icon_name("eclipse-shell")
            .title("Install Eclipse FreeBSD")
            .description(
                "Eclipse FreeBSD goes into one partition of this Mac's SSD, next to macOS, which stays as it is.\n\n\
                 Make the partition in macOS first (Disk Utility: any name, APFS or MS-DOS). The installer asks everything \
                 before it changes anything, and erases only the partition you choose.",
            )
            .build();
        self.add_page("welcome", &welcome);

        // The partition: the SSD's map, then the ones that can be erased.
        let page = adw::PreferencesPage::new();
        let g = group("This Mac's SSD", "");
        g.add(&self.map.area);
        let legend = gtk::Box::builder().spacing(18).margin_top(10).build();
        for (accent, alpha, text) in [(false, 0.16, "Kept: macOS and the rest"), (true, 0.4, "Can be erased"), (true, 1.0, "Chosen")] {
            let item = gtk::Box::builder().spacing(6).build();
            item.append(&widgets::swatch(accent, alpha));
            let l = gtk::Label::new(Some(text));
            l.add_css_class("caption");
            item.append(&l);
            legend.append(&item);
        }
        g.add(&legend);
        page.add(&g);
        let g = group("Partition", "The partitions that can be erased safely: made for FreeBSD, or an earlier FreeBSD install. macOS's own partitions are never offered.");
        let refresh = gtk::Button::from_icon_name("view-refresh-symbolic");
        refresh.set_tooltip_text(Some("Look again"));
        refresh.add_css_class("flat");
        refresh.set_valign(gtk::Align::Center);
        g.set_header_suffix(Some(&refresh));
        self.parts_list.set_placeholder(Some(&placeholder("Looking at the SSD...")));
        g.add(&self.parts_list);
        page.add(&g);
        let g = group("File system", "macOS apps can run on either one, through Darling. The optional Apple desktop (macOS's own desktop, in a window) works only on ZFS.");
        let fs_list = boxed_list();
        let zfs_row = adw::ActionRow::builder().title("ZFS").subtitle("Recommended: snapshots, boot environments, compression").activatable_widget(&self.zfs).build();
        zfs_row.add_prefix(&self.zfs);
        let (ufs_row, ufs) = radio_row("UFS", "FreeBSD's classic file system: simpler, less memory. No Apple desktop", Some(&self.zfs));
        self.zfs.set_active(true);
        fs_list.append(&zfs_row);
        fs_list.append(&ufs_row);
        g.add(&fs_list);
        page.add(&g);
        let g = group("", "Each install has a pool name of its own: the boot menu and the loader find pools by name.");
        g.add(&self.pool);
        page.add(&g);
        {
            let ui = self.clone();
            refresh.connect_clicked(move |_| ui.load_partitions());
            let pool_group = g.clone();
            ufs.connect_toggled(move |b| pool_group.set_visible(!b.is_active()));
        }
        self.add_page("disk", &page);

        // The accounts.
        let page = adw::PreferencesPage::new();
        let g = group("", "");
        g.add(&self.avatar);
        page.add(&g);
        let g = group("You", "");
        g.add(&self.add_user);
        g.add(&self.full_name);
        g.add(&self.login);
        g.add(&self.password_type);
        g.add(&self.password);
        g.add(&self.password2);
        g.add(&self.shell_choice);
        for r in [&self.uid, &self.login_group, &self.groups, &self.class, &self.home, &self.home_perm] {
            self.more.add_row(r);
        }
        for r in [&self.zfs_home, &self.encrypt, &self.lock] {
            self.more.add_row(r);
        }
        g.add(&self.more);
        page.add(&g);
        let g = group("Root", "The system's administrator account.");
        g.add(&self.same_root);
        g.add(&self.root_pw);
        g.add(&self.root_pw2);
        page.add(&g);
        self.add_page("accounts", &page);
        {
            let ui = self.clone();
            // The user name follows the full name until it is typed.
            self.full_name.connect_changed(move |e| {
                ui.avatar.set_text(Some(&e.text()));
                if !ui.login_typed.get() {
                    ui.fill(&ui.login, &login_from(&e.text()));
                    ui.fill_home();
                }
            });
            // (While fill sets a field, its changes are not typed: GTK
            // empties the text first, and says so.)
            let ui = self.clone();
            self.login.connect_changed(move |e| {
                if ui.filling.get() {
                    return;
                }
                // Typed: not what the full name makes.
                if e.text() != login_from(&ui.full_name.text()) {
                    ui.login_typed.set(true);
                }
                ui.fill_home();
            });
            let ui = self.clone();
            self.home.connect_changed(move |e| {
                if !ui.filling.get() && e.text() != format!("/home/{}", ui.login.text()) {
                    ui.home_typed.set(true);
                }
            });
            for row in [&self.password_type, &self.shell_choice] {
                let ui = self.clone();
                row.connect_selected_notify(move |_| ui.accounts_visibility());
            }
            for row in [&self.zfs_home, &self.encrypt] {
                let ui = self.clone();
                row.connect_active_notify(move |_| ui.accounts_visibility());
            }
            let ui = self.clone();
            self.zfs.connect_toggled(move |_| ui.accounts_visibility());
            let ui = self.clone();
            self.add_user.connect_active_notify(move |_| ui.accounts_visibility());
            let ui = self.clone();
            self.same_root.connect_active_notify(move |_| ui.accounts_visibility());
        }
        self.accounts_visibility();

        // The system.
        let page = adw::PreferencesPage::new();
        let g = group("This computer", "");
        g.add(&self.hostname);
        g.add(&self.keymap);
        g.add(&self.zone);
        self.clock.add_row(&self.date);
        self.clock.add_row(&self.time);
        let ui = self.clone();
        self.clock.connect_enable_expansion_notify(move |c| {
            if c.enables_expansion() {
                ui.show_clock();
            }
        });
        g.add(&self.clock);
        page.add(&g);
        let g = group("Services", "Started at each boot.");
        for (_, row) in &self.services {
            g.add(row);
        }
        page.add(&g);
        self.add_page("system", &page);

        // Security hardening, as bsdinstall offers it: all off by default.
        let page = adw::PreferencesPage::new();
        let g = group("Security hardening", "Each makes the system stricter; FreeBSD leaves them all off.");
        for (_, row) in &self.hardening {
            g.add(row);
        }
        page.add(&g);
        self.add_page("security", &page);

        // Wi-Fi.
        let page = adw::PreferencesPage::new();
        let g = group(
            "Wi-Fi",
            "The network the new system joins when it starts: one this live system has joined. To add one, join it from the panel's Wi-Fi menu, then look again.",
        );
        let refresh = gtk::Button::from_icon_name("view-refresh-symbolic");
        refresh.set_tooltip_text(Some("Look again"));
        refresh.add_css_class("flat");
        refresh.set_valign(gtk::Align::Center);
        g.set_header_suffix(Some(&refresh));
        g.add(&self.nets_list);
        page.add(&g);
        {
            let ui = self.clone();
            refresh.connect_clicked(move |_| ui.load_networks());
        }
        self.add_page("network", &page);

        // The apps: each opt-in, none part of a FreeBSD install.
        let page = adw::PreferencesPage::new();
        let g = group("Apps", "Not part of a FreeBSD install: yours to add. Each needs a network.");
        // Each app in its own box; eclipse-shell's note goes below its box
        // (a group puts a widget that isn't a row after its list).
        g.add(&self.shell);
        g.add(&self.shell_note);
        page.add(&g);
        let g = adw::PreferencesGroup::new();
        g.add(&self.partitions);
        page.add(&g);
        self.add_page("apps", &page);

        // The summary.
        let page = adw::PreferencesPage::new();
        let g = group("Ready to install", "Install erases the partition below; nothing else on the SSD changes.");
        g.add(&self.summary_list);
        page.add(&g);
        self.add_page("summary", &page);

        // The install.
        let b = gtk::Box::builder().orientation(gtk::Orientation::Vertical).spacing(18).margin_top(36).margin_bottom(24).margin_start(36).margin_end(36).build();
        b.append(&self.step);
        b.append(&self.bar);
        b.append(&self.plan_list);
        let scroll = gtk::ScrolledWindow::builder().child(&self.log_view).vexpand(true).min_content_height(200).build();
        let details = gtk::Expander::builder().label("Details").child(&scroll).build();
        b.append(&details);
        let s = gtk::ScrolledWindow::builder().child(&b).hscrollbar_policy(gtk::PolicyType::Never).build();
        self.add_page("install", &s);

        // The end.
        let buttons = gtk::Box::builder().spacing(12).halign(gtk::Align::Center).build();
        self.restart.add_css_class("suggested-action");
        self.restart.add_css_class("pill");
        self.again.add_css_class("pill");
        self.new_shell.add_css_class("pill");
        self.new_shell.set_tooltip_text(Some("A root shell in the new system, for final changes, as the text installer offers"));
        buttons.append(&self.again);
        buttons.append(&self.new_shell);
        buttons.append(&self.restart);
        let fb = gtk::Box::builder().orientation(gtk::Orientation::Vertical).spacing(18).build();
        fb.append(&buttons);
        fb.append(&self.finish_details);
        self.finish.set_child(Some(&fb));
        self.add_page("finish", &self.finish);
        {
            self.restart.connect_clicked(|_| backend::restart());
            self.new_shell.connect_clicked(|_| backend::shell_in_new_system());
            let ui = self.clone();
            self.again.connect_clicked(move |_| {
                ui.parts.borrow_mut().clear();
                ui.go("welcome");
            });
        }
    }

    /// The user's chosen password type ("yes", "none", "random", "no").
    fn password_type(&self) -> &'static str {
        PASSWORD_TYPES.get(self.password_type.selected() as usize).map(|(t, _)| *t).unwrap_or("yes")
    }

    /// Fills in a field that follows another one.
    fn fill(&self, row: &adw::EntryRow, text: &str) {
        self.filling.set(true);
        row.set_text(text);
        self.filling.set(false);
    }

    /// The home follows the user name until it is typed.
    fn fill_home(&self) {
        if !self.home_typed.get() {
            self.fill(&self.home, &format!("/home/{}", self.login.text()));
        }
    }

    fn accounts_visibility(&self) {
        let user = self.add_user.is_active();
        let chosen = user && self.password_type() == "yes";
        for w in [self.full_name.upcast_ref::<gtk::Widget>(), self.login.upcast_ref(), self.password_type.upcast_ref(), self.shell_choice.upcast_ref(), self.more.upcast_ref()] {
            w.set_visible(user);
        }
        self.password.set_visible(chosen);
        self.password2.set_visible(chosen);
        // A dataset of its own, and its encryption, are ZFS's.
        let zfs = self.zfs.is_active();
        self.zfs_home.set_visible(zfs);
        self.encrypt.set_visible(zfs);
        self.encrypt.set_sensitive(self.zfs_home.is_active() && self.password_type() == "yes");
        if !self.encrypt.is_sensitive() {
            self.encrypt.set_active(false);
        }
        // Root's password is the user's only when the user has one.
        self.same_root.set_visible(chosen);
        let own_root = !chosen || !self.same_root.is_active();
        self.root_pw.set_visible(own_root);
        self.root_pw2.set_visible(own_root);
    }

    fn toast(&self, text: &str) {
        self.toasts.add_toast(adw::Toast::builder().title(text).timeout(5).build());
    }

    fn current(&self) -> String {
        self.stack.visible_child_name().map(|s| s.to_string()).unwrap_or_default()
    }

    /// Shows page `name`, getting it ready first.
    fn go(self: &Rc<Self>, name: &str) {
        match name {
            "disk" if self.parts.borrow().is_empty() => self.load_partitions(),
            "network" => self.load_networks(),
            "apps" => self.desktop_state(),
            "summary" => self.fill_summary(),
            _ => {}
        }
        self.stack.set_visible_child_name(name);
        let asking = PAGES.iter().position(|p| *p == name);
        self.update_sidebar(name);
        self.back.set_visible(asking.is_some_and(|i| i > 0));
        self.next.set_visible(asking.is_some());
        self.next.set_label(match name {
            "welcome" => "Start",
            "summary" => "Install",
            _ => "Next",
        });
        if name == "summary" {
            self.next.remove_css_class("suggested-action");
            self.next.add_css_class("destructive-action");
        } else {
            self.next.remove_css_class("destructive-action");
            self.next.add_css_class("suggested-action");
        }
    }

    /// Where page `name` is in the steps: PAGES' index, the install and its
    /// end after them.
    fn order(name: &str) -> usize {
        PAGES.iter().position(|p| *p == name).unwrap_or(PAGES.len())
    }

    /// The sidebar for page `name`: its step chosen, the earlier ones ticked;
    /// earlier steps open again on a click, until the install starts.
    fn update_sidebar(&self, name: &str) {
        let here = Self::order(name);
        let installing = here >= PAGES.len();
        for (page, row, image) in &self.sidebar_rows {
            let at = Self::order(page);
            let done = at < here || (installing && *page != "install") || (name == "finish" && *page == "install");
            let icon = STEPS.iter().find(|(p, _, _)| p == page).map(|(_, _, i)| *i).unwrap_or_default();
            image.set_icon_name(Some(if done { "object-select-symbolic" } else { icon }));
            row.set_sensitive(!installing && at <= here);
            row.set_selectable(*page != "install" || installing);
        }
        let current = if name == "finish" { "install" } else { name };
        match self.sidebar_rows.iter().find(|(p, _, _)| *p == current) {
            Some((_, row, _)) => self.sidebar.select_row(Some(row)),
            None => self.sidebar.unselect_all(),
        }
    }

    fn load_partitions(self: &Rc<Self>) {
        let ui = self.clone();
        glib::spawn_future_local(async move {
            if let Ok(Ok(segments)) = gio::spawn_blocking(backend::layout).await {
                ui.map.set_segments(segments);
            }
        });
        self.map.set_chosen(None);
        self.parts_list.remove_all();
        self.parts.borrow_mut().clear();
        self.parts_list.set_placeholder(Some(&placeholder("Looking at the SSD...")));
        let ui = self.clone();
        glib::spawn_future_local(async move {
            let found = gio::spawn_blocking(backend::partitions).await.unwrap_or_else(|_| Err("The partitions could not be read.".into()));
            match found {
                Ok(parts) if parts.is_empty() => ui.parts_list.set_placeholder(Some(&placeholder(
                    "There is no partition that can be erased safely.\n\nIn macOS, make one in Disk Utility (any name, APFS or MS-DOS), then start the installer again. The installer never erases macOS's own partitions.",
                ))),
                Ok(parts) => {
                    let mut rows = Vec::new();
                    let mut first: Option<gtk::CheckButton> = None;
                    for p in parts {
                        let (row, check) = radio_row(&format!("Partition {}", p.index), &p.description, first.as_ref());
                        first.get_or_insert_with(|| check.clone());
                        let u = ui.clone();
                        let index = p.index.clone();
                        check.connect_toggled(move |c| {
                            if c.is_active() {
                                u.map.set_chosen(Some(&index));
                                u.suggest_pool();
                            }
                        });
                        ui.parts_list.append(&row);
                        rows.push((p, check));
                    }
                    if rows.len() == 1 {
                        rows[0].1.set_active(true);
                    }
                    *ui.parts.borrow_mut() = rows;
                }
                Err(e) => ui.parts_list.set_placeholder(Some(&placeholder(&format!("The SSD's partitions could not be read:\n\n{e}")))),
            }
        });
    }

    fn chosen_partition(&self) -> Option<Partition> {
        self.parts.borrow().iter().find(|(_, c)| c.is_active()).map(|(p, _)| p.clone())
    }

    fn load_networks(self: &Rc<Self>) {
        let was = self.chosen_network().map(|n| n.ssid);
        self.nets_list.remove_all();
        let (none_row, none) = radio_row("None", "Set it up later, from the desktop's Wi-Fi menu", None);
        none.set_active(true);
        self.nets_list.append(&none_row);
        *self.nets.borrow_mut() = vec![(None, none.clone())];
        let ui = self.clone();
        glib::spawn_future_local(async move {
            let nets = gio::spawn_blocking(backend::networks).await.unwrap_or_default();
            for n in nets {
                let (row, check) = radio_row(&n.ssid, "Joined from this live system", Some(&none));
                if was.as_deref() == Some(n.ssid.as_str()) {
                    check.set_active(true);
                }
                ui.nets_list.append(&row);
                ui.nets.borrow_mut().push((Some(n), check));
            }
            // One known network: the one to take.
            let nets = ui.nets.borrow();
            if was.is_none() && nets.len() == 2 {
                nets[1].1.set_active(true);
            }
        });
    }

    fn chosen_network(&self) -> Option<Network> {
        self.nets.borrow().iter().find(|(_, c)| c.is_active()).and_then(|(n, _)| n.clone())
    }

    fn desktop_state(&self) {
        let user = self.add_user.is_active();
        let online = backend::online();
        let ok = user && online;
        self.shell.set_sensitive(ok);
        if !ok {
            self.shell.set_active(false);
        }
        self.shell_note.set_label(if !user {
            "eclipse-shell is set up for a user: add one on the accounts page to have it."
        } else if !online {
            "Getting eclipse-shell needs a network: join Wi-Fi from the panel, then come back to this page."
        } else {
            "It also installs git (for its updates) and sudo (its setup's root steps; you use it with your password)."
        });
        // The partition manager's packages come from the network too.
        self.partitions.set_sensitive(online);
        if !online {
            self.partitions.set_active(false);
        }
    }

    fn answers(&self) -> Option<Answers> {
        let partition = self.chosen_partition()?;
        let text = |e: &adw::EntryRow| e.text().trim().to_owned();
        let zfs = self.zfs.is_active();
        let user = self.add_user.is_active().then(|| User {
            login: text(&self.login),
            full_name: text(&self.full_name),
            password_type: self.password_type().to_owned(),
            password: self.password.text().to_string(),
            shell: SHELLS.get(self.shell_choice.selected() as usize).map(|(s, _)| *s).unwrap_or("sh").to_owned(),
            uid: text(&self.uid),
            login_group: text(&self.login_group),
            groups: text(&self.groups),
            class: text(&self.class),
            home: text(&self.home),
            home_perm: text(&self.home_perm),
            zfs_home: zfs && self.zfs_home.is_active(),
            encrypt: zfs && self.encrypt.is_active(),
            lock: self.lock.is_active(),
        });
        let root_password = match &user {
            Some(u) if u.password_type == "yes" && self.same_root.is_active() => Some(u.password.clone()),
            _ => Some(self.root_pw.text().to_string()),
        };
        let zone = self.zone_name();
        // date(1)'s ccyymmddHHMM, from the date and time typed.
        let date = self.clock_changed().then(|| format!("{}{}", text(&self.date).replace('-', ""), text(&self.time).replace(':', "")));
        let on = |rows: &[(&'static str, adw::SwitchRow)]| rows.iter().filter(|(_, r)| r.is_active()).map(|(n, _)| (*n).to_owned()).collect();
        Some(Answers {
            zfs,
            partition,
            pool: self.pool.text().to_string(),
            user,
            root_password,
            hostname: text(&self.hostname),
            keymap: self.keymaps.get(self.keymap.selected() as usize).map(|(f, _)| f.clone()).unwrap_or_default(),
            time_zone: zone,
            date,
            services: on(&self.services),
            hardening: on(&self.hardening),
            wifi: self.chosen_network(),
            eclipse_shell: self.shell.is_active(),
            apps: if self.partitions.is_active() { vec!["eclipse-partitions".into()] } else { Vec::new() },
        })
    }

    fn fill_summary(&self) {
        self.summary_list.remove_all();
        let Some(a) = self.answers() else { return };
        let row = |title: &str, value: &str| {
            let r = adw::ActionRow::builder().title(title).subtitle(value).build();
            r.add_css_class("property");
            self.summary_list.append(&r);
        };
        row("Erases", &format!("Partition {}: {}", a.partition.index, a.partition.description));
        row("File system", &if a.zfs { format!("ZFS, pool {}", a.pool) } else { "UFS".into() });
        match &a.user {
            Some(u) => {
                let name = if u.full_name.is_empty() { "no full name" } else { &u.full_name };
                let pw = PASSWORD_TYPES.iter().find(|(t, _)| *t == u.password_type).map(|(_, d)| *d).unwrap_or_default();
                row("User", &format!("{} ({name}), shell {}; {}", u.login, u.shell, pw.to_lowercase()));
                let mut more = vec![
                    format!("groups {}", if u.groups.is_empty() { "none" } else { &u.groups }),
                    format!("home {}", u.home),
                ];
                if !u.uid.is_empty() {
                    more.push(format!("uid {}", u.uid));
                }
                if !u.login_group.is_empty() {
                    more.push(format!("login group {}", u.login_group));
                }
                if u.class != "default" {
                    more.push(format!("class {}", u.class));
                }
                if !u.home_perm.is_empty() {
                    more.push(format!("mode {}", u.home_perm));
                }
                if u.zfs_home {
                    more.push(if u.encrypt { "an encrypted ZFS dataset".into() } else { "a ZFS dataset".into() });
                }
                if u.lock {
                    more.push("locked".into());
                }
                row("User's details", &more.join(", "));
            }
            None => row("User", "None: root only"),
        }
        row("Computer name", &a.hostname);
        let km = self.keymaps.iter().find(|(f, _)| *f == a.keymap).map(|(_, n)| n.as_str()).unwrap_or(&a.keymap);
        row("Keyboard layout", km);
        row("Time zone", &a.time_zone);
        if a.date.is_some() {
            row("Clock", &format!("Set to {} {}", self.date.text().trim(), self.time.text().trim()));
        } else if self.clock.enables_expansion() {
            row("Clock", "Left as it is (the time shown was not changed)");
        }
        let named = |names: &[String], all: &[(&str, &str)]| {
            if names.is_empty() {
                return "None".to_owned();
            }
            names.iter().map(|n| all.iter().find(|(k, _)| k == n).map(|(_, t)| *t).unwrap_or(n.as_str())).collect::<Vec<_>>().join("; ")
        };
        let svc: Vec<(&str, &str)> = SERVICES.iter().map(|(n, t, _)| (*n, *t)).collect();
        row("Services", &named(&a.services, &svc));
        row("Security hardening", &named(&a.hardening, HARDENING));
        row("Wi-Fi", a.wifi.as_ref().map(|n| n.ssid.as_str()).unwrap_or("None"));
        row("Firmware", "From the transfer partition, as the live system has it");
        let mut apps = Vec::new();
        if a.eclipse_shell {
            apps.push("eclipse-shell, ready to set up in ~/eclipse-shell");
        }
        if !a.apps.is_empty() {
            apps.push("Eclipse Partitions");
        }
        row("Apps", &if apps.is_empty() { "None".into() } else { apps.join("; ") });
    }

    /// Whether the page shown may be left forward; says why not.
    async fn check(self: &Rc<Self>) -> bool {
        let problem: Option<String> = match self.current().as_str() {
            "disk" => match self.chosen_partition() {
                None => Some("Choose the partition to install into.".into()),
                Some(p) if self.zfs.is_active() => {
                    let name = self.pool.text().to_string();
                    let idx = p.index.clone();
                    gio::spawn_blocking(move || backend::pool_problem(&idx, &name)).await.ok().flatten()
                }
                Some(_) => None,
            },
            "accounts" => self.accounts_problem().map(str::to_owned),
            "system" => hostname_problem(self.hostname.text().trim()).map(str::to_owned).or_else(|| self.clock_problem().map(str::to_owned)),
            _ => None,
        };
        match problem {
            Some(p) => {
                self.toast(&p);
                false
            }
            None => true,
        }
    }

    fn accounts_problem(&self) -> Option<&'static str> {
        if self.add_user.is_active() {
            if let Some(p) = login_problem(self.login.text().trim()) {
                return Some(p);
            }
            if self.full_name.text().contains(':') {
                return Some("The full name cannot have a colon.");
            }
            let chosen = self.password_type() == "yes";
            if chosen && self.password.text().is_empty() {
                return Some("Choose a password.");
            }
            if chosen && self.password.text() != self.password2.text() {
                return Some("The two passwords differ.");
            }
            if self.zfs.is_active() && self.encrypt.is_active() && self.password.text().chars().count() < 8 {
                return Some("An encrypted home folder's password (its passphrase) has 8 characters at least.");
            }
            let shell = SHELLS.get(self.shell_choice.selected() as usize).map(|(s, _)| *s).unwrap_or("sh");
            if matches!(shell, "bash" | "zsh" | "fish") && !backend::online() {
                return Some("That shell is a package, from the network: join Wi-Fi from the panel first, or choose sh, csh or tcsh.");
            }
            if !self.uid.text().trim().chars().all(|c| c.is_ascii_digit()) {
                return Some("The user ID is a number.");
            }
            if !self.home_perm.text().trim().chars().all(|c| ('0'..='7').contains(&c)) {
                return Some("The home folder permissions are an octal mode, as 755.");
            }
            for e in [&self.login_group, &self.class, &self.home] {
                if e.text().contains(':') {
                    return Some("Colons cannot be in a group, login class or home folder.");
                }
            }
            if !self.home.text().trim().starts_with('/') {
                return Some("The home folder is a full path, as /home/you.");
            }
            if self.home.text().trim().ends_with('/') || self.home.text().trim() == "/home" {
                return Some("The home folder needs a name of its own, as /home/you.");
            }
            if self.zfs.is_active() && self.encrypt.is_active() && self.home.text().trim() != format!("/home/{}", self.login.text().trim()) {
                return Some("An encrypted home folder is /home/<user name>.");
            }
            if chosen && self.same_root.is_active() {
                return None;
            }
        }
        if self.root_pw.text().is_empty() {
            return Some("Choose root's password.");
        }
        if self.root_pw.text() != self.root_pw2.text() {
            return Some("Root's two passwords differ.");
        }
        None
    }

    /// The time zone chosen.
    fn zone_name(&self) -> String {
        self.zones.get(self.zone.selected() as usize).cloned().unwrap_or_else(|| "UTC".into())
    }

    /// The date and time now in the chosen time zone, as bsdinstall shows
    /// them; only when the switch is turned on, so what is typed stays.
    fn show_clock(&self) {
        let (date, time) = backend::now_in(&self.zone_name());
        self.date.set_text(&date);
        self.time.set_text(&time);
        self.clock_shown.replace((date, time));
    }

    /// Whether the clock is to be set: the switch is on and the date or the
    /// time was changed. Left as shown they are the clock's own, already
    /// right, and setting them would only turn it back.
    fn clock_changed(&self) -> bool {
        let shown = self.clock_shown.borrow();
        self.clock.enables_expansion() && (self.date.text().trim() != shown.0 || self.time.text().trim() != shown.1)
    }

    /// Whether the date and time typed are ones date(1) takes.
    fn clock_problem(&self) -> Option<&'static str> {
        if !self.clock.enables_expansion() {
            return None;
        }
        let d = self.date.text();
        let t = self.time.text();
        let digits = |s: &str, n: usize| s.len() == n && s.chars().all(|c| c.is_ascii_digit());
        let dp: Vec<&str> = d.trim().split('-').collect();
        let tp: Vec<&str> = t.trim().split(':').collect();
        let ok = dp.len() == 3 && digits(dp[0], 4) && digits(dp[1], 2) && digits(dp[2], 2) && tp.len() == 2 && digits(tp[0], 2) && digits(tp[1], 2);
        let n = |s: &str| s.parse::<u32>().unwrap_or(99);
        if !ok || !(1..=12).contains(&n(dp[1])) || !(1..=31).contains(&n(dp[2])) || n(tp[0]) > 23 || n(tp[1]) > 59 {
            return Some("Write the date as 2026-12-25 and the time as 14:30.");
        }
        None
    }

    async fn forward(self: &Rc<Self>) {
        let here = self.current();
        let Some(i) = PAGES.iter().position(|p| *p == here) else { return };
        self.next.set_sensitive(false);
        let ok = self.check().await;
        self.next.set_sensitive(true);
        if !ok {
            return;
        }
        if here == "summary" {
            self.confirm();
            return;
        }
        self.go(PAGES[i + 1]);
    }

    fn backward(self: &Rc<Self>) {
        let here = self.current();
        if let Some(i) = PAGES.iter().position(|p| *p == here).filter(|i| *i > 0) {
            self.go(PAGES[i - 1]);
        }
    }

    /// Suggests a pool name for the partition chosen, unless one was typed.
    fn suggest_pool(self: &Rc<Self>) {
        let Some(p) = self.chosen_partition() else { return };
        if self.pool_for.borrow().as_deref() == Some(p.index.as_str()) {
            return;
        }
        *self.pool_for.borrow_mut() = Some(p.index.clone());
        let ui = self.clone();
        glib::spawn_future_local(async move {
            let idx = p.index.clone();
            if let Ok(name) = gio::spawn_blocking(move || backend::pool_suggested(&idx)).await {
                ui.pool.set_text(&name);
            }
        });
    }

    fn confirm(self: &Rc<Self>) {
        let Some(a) = self.answers() else { return };
        let d = adw::AlertDialog::new(
            Some(&format!("Erase partition {}?", a.partition.index)),
            Some(&format!("{}\n\nEverything on it will be lost. No other partition, macOS among them, is changed.", a.partition.description)),
        );
        d.add_responses(&[("cancel", "Cancel"), ("erase", "Erase and Install")]);
        d.set_response_appearance("erase", adw::ResponseAppearance::Destructive);
        d.set_default_response(Some("cancel"));
        d.set_close_response("cancel");
        let ui = self.clone();
        d.connect_response(None, move |_, r| {
            if r == "erase" {
                ui.start(a.clone());
            }
        });
        d.present(Some(&self.window));
    }

    /// The window closed while asking: the answers go with it.
    fn confirm_quit(self: &Rc<Self>) {
        let d = adw::AlertDialog::new(
            Some("Quit the installer?"),
            Some("Your answers so far will be lost. Nothing has been changed on this Mac."),
        );
        d.add_responses(&[("cancel", "Keep Going"), ("quit", "Quit")]);
        d.set_response_appearance("quit", adw::ResponseAppearance::Destructive);
        d.set_default_response(Some("cancel"));
        d.set_close_response("cancel");
        let window = self.window.clone();
        d.connect_response(None, move |_, r| {
            if r == "quit" {
                // Past close-request, which would ask again.
                window.destroy();
            }
        });
        d.present(Some(&self.window));
    }

    fn start(self: &Rc<Self>, a: Answers) {
        self.log.set_text("");
        self.bar.set_fraction(0.0);
        self.step.set_label("Starting");
        self.plan_list.remove_all();
        self.plan.borrow_mut().clear();
        self.notes.borrow_mut().clear();
        self.go("install");
        let (tx, rx) = async_channel::unbounded();
        std::thread::spawn(move || backend::install(a, tx));
        let ui = self.clone();
        glib::spawn_future_local(async move {
            while let Ok(e) = rx.recv().await {
                match e {
                    Event::Plan(name, text) => ui.add_plan_row(&name, &text),
                    Event::Step(name) => {
                        let text = ui.mark_step(&name);
                        ui.step.set_label(&text);
                        ui.append_log(&format!("== {text}"));
                    }
                    Event::Progress(f) => ui.bar.set_fraction(f),
                    Event::Note(text) => ui.notes.borrow_mut().push(text),
                    Event::Log(line) => ui.append_log(&line),
                    Event::Done => {
                        ui.finished(None);
                        break;
                    }
                    Event::Failed(why) => {
                        ui.finished(Some(why));
                        break;
                    }
                }
            }
        });
    }

    /// A row for a step the install will take, waiting.
    fn add_plan_row(&self, name: &str, text: &str) {
        let state = gtk::Stack::builder().hhomogeneous(true).vhomogeneous(true).build();
        let pending = gtk::Image::from_icon_name("content-loading-symbolic");
        pending.add_css_class("dim-label");
        state.add_named(&pending, Some("pending"));
        state.add_named(&adw::Spinner::new(), Some("running"));
        let done = gtk::Image::from_icon_name("object-select-symbolic");
        done.add_css_class("success");
        state.add_named(&done, Some("done"));
        let failed = gtk::Image::from_icon_name("dialog-error-symbolic");
        failed.add_css_class("error");
        state.add_named(&failed, Some("failed"));
        state.set_visible_child_name("pending");
        let row = adw::ActionRow::builder().title(text).build();
        row.add_prefix(&state);
        self.plan_list.append(&row);
        self.plan.borrow_mut().push((name.to_owned(), text.to_owned(), state));
    }

    /// Step `name` runs: those before it are done. Its text.
    fn mark_step(&self, name: &str) -> String {
        let plan = self.plan.borrow();
        let Some(at) = plan.iter().position(|(n, _, _)| n == name) else { return name.to_owned() };
        for (i, (_, _, state)) in plan.iter().enumerate() {
            state.set_visible_child_name(match i.cmp(&at) {
                std::cmp::Ordering::Less => "done",
                std::cmp::Ordering::Equal => "running",
                std::cmp::Ordering::Greater => "pending",
            });
        }
        plan[at].1.clone()
    }

    /// The install ended: every step done, or the running one failed.
    fn end_plan(&self, ok: bool) {
        for (_, _, state) in self.plan.borrow().iter() {
            if ok {
                state.set_visible_child_name("done");
            } else if state.visible_child_name().as_deref() == Some("running") {
                state.set_visible_child_name("failed");
            }
        }
    }

    fn append_log(&self, line: &str) {
        let mut end = self.log.end_iter();
        self.log.insert(&mut end, &format!("{line}\n"));
        let mark = self.log.create_mark(None, &self.log.end_iter(), false);
        self.log_view.scroll_mark_onscreen(&mark);
        self.log.delete_mark(&mark);
    }

    fn finished(self: &Rc<Self>, failure: Option<String>) {
        self.end_plan(failure.is_none());
        // The log moves to the end page.
        let scroll = gtk::ScrolledWindow::builder().min_content_height(220).build();
        let view = gtk::TextView::builder().buffer(&self.log).editable(false).monospace(true).wrap_mode(gtk::WrapMode::WordChar).build();
        scroll.set_child(Some(&view));
        self.finish_details.set_child(Some(&scroll));
        match failure {
            None => {
                self.finish.set_icon_name(Some("eclipse-shell"));
                self.finish.set_title("Eclipse FreeBSD is installed");
                let mut text = String::from("Restart, and choose the new install in the boot menu.\n\nIf you chose eclipse-shell, log in and run install-eclipse-shell to set up the desktop.");
                for n in self.notes.borrow().iter() {
                    text.push_str("\n\n");
                    text.push_str(n);
                }
                self.finish.set_description(Some(&text));
                self.again.set_visible(false);
                self.new_shell.set_visible(true);
                self.restart.set_visible(true);
            }
            Some(why) => {
                self.finish.set_icon_name(Some("dialog-error-symbolic"));
                self.finish.set_title("The install did not finish");
                self.finish.set_description(Some(&format!("{why}\n\nThe details below say more. macOS's partitions were not touched.")));
                self.finish_details.set_expanded(true);
                self.again.set_visible(true);
                self.new_shell.set_visible(false);
                self.restart.set_visible(false);
            }
        }
        self.go("finish");
    }
}

pub fn build(app: &adw::Application) {
    let ui = Ui::new(app);
    // eclipse-shell's X, in place of the window's own buttons.
    let header = adw::HeaderBar::builder().show_start_title_buttons(false).show_end_title_buttons(false).build();
    ui.next.add_css_class("suggested-action");
    header.pack_start(&ui.back);
    header.pack_end(&widgets::close_button(&ui.window));
    header.pack_end(&ui.next);
    ui.toasts.set_child(Some(&ui.stack));
    // The steps down the left, the page beside them.
    let body = gtk::Box::new(gtk::Orientation::Horizontal, 0);
    let side = gtk::ScrolledWindow::builder().child(&ui.sidebar).hscrollbar_policy(gtk::PolicyType::Never).build();
    body.append(&side);
    body.append(&gtk::Separator::new(gtk::Orientation::Vertical));
    ui.toasts.set_hexpand(true);
    body.append(&ui.toasts);
    let view = adw::ToolbarView::new();
    view.add_top_bar(&header);
    view.set_content(Some(&body));
    ui.window.set_content(Some(&view));
    {
        // A step clicked: back to it.
        let u = ui.clone();
        ui.sidebar.connect_row_activated(move |_, row| {
            let Some(page) = u.sidebar_rows.iter().find(|(_, r, _)| r == row).map(|(p, _, _)| *p) else { return };
            if Ui::order(page) < Ui::order(&u.current()) && PAGES.contains(&page) {
                u.go(page);
            } else {
                // Not a step to go to: keep the current one chosen.
                u.update_sidebar(&u.current());
            }
        });
        let u = ui.clone();
        ui.next.connect_clicked(move |_| {
            let u = u.clone();
            glib::spawn_future_local(async move { u.forward().await });
        });
        let u = ui.clone();
        ui.back.connect_clicked(move |_| u.backward());
        // Not while installing: the install would go on unseen. While
        // asking, only once the answers' loss is confirmed.
        let u = ui.clone();
        ui.window.connect_close_request(move |_| {
            let here = u.current();
            if here == "install" {
                u.toast("The install is under way; the window closes when it is done.");
                glib::Propagation::Stop
            } else if PAGES.contains(&here.as_str()) {
                u.confirm_quit();
                glib::Propagation::Stop
            } else {
                glib::Propagation::Proceed
            }
        });
    }
    ui.go("welcome");
    ui.window.present();
}
