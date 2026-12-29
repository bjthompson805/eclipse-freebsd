//! What the installer asks of the system: bsdinstall's steps (targetpart's
//! partitions and pool names, eclipseinstall's install), the time zones, the
//! Wi-Fi networks the live system has joined, and the restart. Root's
//! through sudo -n: the live system's recovery user may run anything as root
//! without a password.

use std::collections::BTreeSet;
use std::io::{BufRead, BufReader, Write};
use std::process::{Command, Stdio};

use crate::clock::Moment;

const BSDINSTALL: &str = "/usr/sbin/bsdinstall";
/// eclipse-shell's repository, cloned for the new user when picked.
pub const SHELL_REPO: &str = "https://github.com/bjthompson805/eclipse-shell";
/// The networks eclipse-shell has joined: a file per network, named by the
/// SSID in hex, with its key (eclipse-shell-priv's wifi.rs).
const WIFI_KEYS: &str = "/var/db/eclipse-shell/wifi";
/// The password files, root's alone, for the install's while.
const WORK: &str = "/tmp/eclipse-installer";
const ZONES: &str = "/usr/share/zoneinfo";

/// The environment bsdinstall's steps have in the live system, as the text
/// installer (tools/installer/eclipse-text-installer) gives it.
const BSDINSTALL_ENV: &[(&str, &str)] = &[
    ("PATH", "/sbin:/bin:/usr/sbin:/usr/bin:/usr/local/sbin:/usr/local/bin"),
    ("BSDINSTALL_DISTDIR", "/usr/freebsd-dist"),
    ("ECLIPSE_TRANSFER", "/media/transfer"),
    ("NETCONFIG_DONE", "yes"),
    ("BSDINSTALL_SKIP_FIRMWARE", "yes"),
    ("OSNAME", "Eclipse FreeBSD"),
];

/// `sudo -n env <bsdinstall's environment> <extra> args...`.
fn root(extra: &[(String, String)], args: &[&str]) -> Command {
    let mut c = Command::new("sudo");
    c.args(["-n", "env"]);
    for (k, v) in BSDINSTALL_ENV {
        c.arg(format!("{k}={v}"));
    }
    for (k, v) in extra {
        c.arg(format!("{k}={v}"));
    }
    c.args(args);
    c
}

/// A root command's output; its stderr (or how it ended) when it fails.
fn run_root(args: &[&str]) -> Result<String, String> {
    let out = root(&[], args).output().map_err(|e| format!("sudo: {e}"))?;
    if out.status.success() {
        return Ok(String::from_utf8_lossy(&out.stdout).into_owned());
    }
    let err = String::from_utf8_lossy(&out.stderr).trim().to_owned();
    Err(if err.is_empty() { format!("{} failed ({})", args.join(" "), out.status) } else { err })
}

/// A root command with `input` on its stdin.
fn run_root_input(args: &[&str], input: &[u8]) -> Result<(), String> {
    let mut child = root(&[], args)
        .stdin(Stdio::piped())
        .stdout(Stdio::null())
        .stderr(Stdio::piped())
        .spawn()
        .map_err(|e| format!("sudo: {e}"))?;
    child.stdin.take().expect("piped").write_all(input).map_err(|e| e.to_string())?;
    let out = child.wait_with_output().map_err(|e| e.to_string())?;
    if out.status.success() { Ok(()) } else { Err(String::from_utf8_lossy(&out.stderr).trim().to_owned()) }
}

/// A partition targetpart offers: safe to erase (its rules, not ours).
#[derive(Clone, Debug)]
pub struct Partition {
    pub index: String,
    pub description: String,
}

/// targetpart's partitions, "index|description" a line.
pub fn partitions() -> Result<Vec<Partition>, String> {
    let out = run_root(&[BSDINSTALL, "targetpart", "list"])?;
    Ok(out
        .lines()
        .filter_map(|l| l.split_once('|'))
        .map(|(i, d)| Partition { index: i.to_owned(), description: d.to_owned() })
        .collect())
}

/// A stretch of the SSD, in order: a partition, or free space (no index).
#[derive(Clone, Debug)]
pub struct Segment {
    pub sectors: u64,
    pub index: Option<String>,
    /// gpart's type ("free" for free space).
    pub kind: String,
    pub size: String,
    /// One targetpart offers.
    pub offered: bool,
}

/// The whole SSD, as targetpart sees it ("start|sectors|index|type|size|offered").
pub fn layout() -> Result<Vec<Segment>, String> {
    let out = run_root(&[BSDINSTALL, "targetpart", "layout"])?;
    Ok(out
        .lines()
        .filter_map(|l| {
            let f: Vec<&str> = l.split('|').collect();
            (f.len() == 6).then(|| Segment {
                sectors: f[1].parse().unwrap_or(0),
                index: (!f[2].is_empty()).then(|| f[2].to_owned()),
                kind: f[3].to_owned(),
                size: f[4].to_owned(),
                offered: f[5] == "1",
            })
        })
        .collect())
}

/// The pool name targetpart suggests for partition `index`.
pub fn pool_suggested(index: &str) -> String {
    run_root(&[BSDINSTALL, "targetpart", "pool", index]).map(|s| s.trim().to_owned()).unwrap_or_else(|_| "zroot".into())
}

/// Why targetpart would not take `name` as the pool of partition `index`.
pub fn pool_problem(index: &str, name: &str) -> Option<String> {
    run_root(&[BSDINSTALL, "targetpart", "pool", index, name]).err()
}

/// The date and time now in ZONE (date(1)'s: it reads the same zone files the
/// install does).
pub fn now_in(zone: &str) -> Option<Moment> {
    let out = Command::new("/bin/date").env("TZ", zone).arg("+%Y-%m-%d %H:%M").output().ok()?;
    Moment::parse(&String::from_utf8_lossy(&out.stdout))
}

/// The countries of zone1970.tab whose clocks have AM and PM (Unicode CLDR's
/// hour cycles, as ICU 76's udatpg_getDefaultHourCycle gives them).
const TWELVE_HOUR: &str = "AE AL AR AS AU BB BD BM BO BT CA CL CO CR CU CY DO DZ EC EG EH FJ FM GR GT GU GY \
    HK HN IN IQ JM JO KI KP KR LB LR LY MH MO MX MY NA NI NZ PA PE PG PH PK PR PS PW PY QA SA SB SD SG SS SV \
    SY TC TD TN TO TW US UY VE VU WS";

/// Whether people in ZONE use AM and PM: by the first country zone1970.tab
/// has for it. Not in UTC.
pub fn twelve_hour(zone: &str) -> bool {
    std::fs::read_to_string(format!("{ZONES}/zone1970.tab"))
        .unwrap_or_default()
        .lines()
        .filter(|l| !l.starts_with('#'))
        .find(|l| l.split('\t').nth(2) == Some(zone))
        .and_then(|l| l.get(..2))
        .is_some_and(|country| TWELVE_HOUR.split_whitespace().any(|c| c == country))
}

/// The time zones: zone1970.tab's (one per region of the world since 1970),
/// and UTC.
pub fn time_zones() -> Vec<String> {
    let mut zones: BTreeSet<String> = std::fs::read_to_string(format!("{ZONES}/zone1970.tab"))
        .unwrap_or_default()
        .lines()
        .filter(|l| !l.starts_with('#'))
        .filter_map(|l| l.split('\t').nth(2))
        .map(str::to_owned)
        .collect();
    zones.insert("UTC".into());
    zones.into_iter().collect()
}

/// The console keymaps, as (file, name): INDEX.keymaps' English names, by name.
pub fn keymaps() -> Vec<(String, String)> {
    let mut maps: Vec<(String, String)> = std::fs::read_to_string("/usr/share/vt/keymaps/INDEX.keymaps")
        .unwrap_or_default()
        .lines()
        .filter_map(|l| {
            let mut f = l.splitn(3, ':');
            let (file, lang, name) = (f.next()?, f.next()?, f.next()?);
            (file.ends_with(".kbd") && lang == "en").then(|| (file.to_owned(), name.to_owned()))
        })
        .collect();
    maps.sort_by(|a, b| a.1.cmp(&b.1));
    maps.dedup_by(|a, b| a.0 == b.0);
    maps
}

/// A Wi-Fi network the live system has joined (through eclipse-shell).
#[derive(Clone, Debug)]
pub struct Network {
    pub ssid: String,
    pub key_file: String,
}

fn unhex(s: &str) -> Option<Vec<u8>> {
    if s.len() % 2 != 0 {
        return None;
    }
    (0..s.len()).step_by(2).map(|i| u8::from_str_radix(s.get(i..i + 2)?, 16).ok()).collect()
}

/// The networks eclipse-shell keeps keys for, by name.
pub fn networks() -> Vec<Network> {
    let Ok(out) = run_root(&["ls", WIFI_KEYS]) else { return Vec::new() };
    let mut nets: Vec<Network> = out
        .split_whitespace()
        .filter_map(|name| {
            let ssid = String::from_utf8(unhex(name)?).ok()?;
            Some(Network { ssid, key_file: format!("{WIFI_KEYS}/{name}") })
        })
        .collect();
    nets.sort_by(|a, b| a.ssid.cmp(&b.ssid));
    nets
}

/// Whether the live system has a network: a default route.
pub fn online() -> bool {
    Command::new("route").args(["-n", "get", "default"]).stdout(Stdio::null()).stderr(Stdio::null()).status().is_ok_and(|s| s.success())
}

/// Unmounts the new system (the install leaves it mounted) and restarts.
pub fn restart() {
    let _ = run_root(&[BSDINSTALL, "umount"]);
    let _ = run_root(&["shutdown", "-r", "now"]);
}

/// A terminal with a root shell in the new system, as the text installer
/// offers at its end ("Manual Configuration").
pub fn shell_in_new_system() {
    let _ = Command::new("foot")
        .args(["-T", "The new system (root)", "sudo", "-n", "chroot", "/mnt", "/bin/sh", "-l"])
        .stdin(Stdio::null())
        .spawn();
}

/// The user to add, as adduser asks for it.
#[derive(Clone, Debug)]
pub struct User {
    pub login: String,
    pub full_name: String,
    /// adduser's password-based authentication: "yes" (`password`), "none"
    /// (empty), "random", or "no" (no password logins).
    pub password_type: String,
    pub password: String,
    pub shell: String,
    pub uid: String,
    pub login_group: String,
    pub groups: String,
    pub class: String,
    pub home: String,
    pub home_perm: String,
    pub zfs_home: bool,
    pub encrypt: bool,
    pub lock: bool,
}

/// Everything the install needs, as asked.
#[derive(Clone, Debug)]
pub struct Answers {
    pub zfs: bool,
    pub partition: Partition,
    pub pool: String,
    pub user: Option<User>,
    /// None: no password logins for root.
    pub root_password: Option<String>,
    pub hostname: String,
    /// A file of /usr/share/vt/keymaps.
    pub keymap: String,
    pub time_zone: String,
    /// The clock to set, as date(1) takes it; None: as it is.
    pub date: Option<String>,
    /// The services checklist's names.
    pub services: Vec<String>,
    /// The hardening checklist's names.
    pub hardening: Vec<String>,
    pub wifi: Option<Network>,
    pub eclipse_shell: bool,
    /// The live system's apps to copy into the new one (eclipseinstall's
    /// ECLIPSE_APPS).
    pub apps: Vec<String>,
}

/// What the install says as it goes.
pub enum Event {
    /// A step the install will take (name, text), all before the first.
    Plan(String, String),
    /// A step starts (its name).
    Step(String),
    /// How far the step is, 0 to 1.
    Progress(f64),
    Log(String),
    /// To show at the end (a random password, an encrypted home).
    Note(String),
    Done,
    Failed(String),
}

/// Writes a password into a file of root's, mode 600, for pw -h 0.
fn password_file(name: &str, password: &str) -> Result<String, String> {
    let path = format!("{WORK}/{name}");
    run_root_input(&["sh", "-c", "umask 077 && cat > \"$1\"", "sh", &path], format!("{password}\n").as_bytes())?;
    Ok(path)
}

/// Installs, telling `tx` how it goes; blocks until the end, so run it in a
/// thread of its own.
pub fn install(a: Answers, tx: async_channel::Sender<Event>) {
    let end = match run_install(&a, &tx) {
        Ok(()) => Event::Done,
        Err(e) => Event::Failed(e),
    };
    let _ = run_root(&["rm", "-rf", WORK]);
    let _ = tx.send_blocking(end);
}

fn run_install(a: &Answers, tx: &async_channel::Sender<Event>) -> Result<(), String> {
    let send = |e: Event| {
        let _ = tx.send_blocking(e);
    };
    run_root(&["install", "-d", "-m", "700", WORK])?;
    let yes = |b: bool| if b { "YES" } else { "NO" }.to_owned();
    let mut env: Vec<(String, String)> = vec![
        ("ECLIPSE_FS".into(), if a.zfs { "zfs" } else { "ufs" }.into()),
        ("TARGETPART_PART".into(), a.partition.index.clone()),
        ("ECLIPSE_HOSTNAME".into(), a.hostname.clone()),
        ("ECLIPSE_KEYMAP".into(), a.keymap.clone()),
        ("ECLIPSE_TIMEZONE".into(), a.time_zone.clone()),
        ("ECLIPSE_SERVICES".into(), a.services.join(" ")),
        ("ECLIPSE_HARDENING".into(), a.hardening.join(" ")),
        // For the end page's shell in the new system; restart() unmounts.
        ("ECLIPSE_KEEP_MOUNTED".into(), "YES".into()),
    ];
    if let Some(d) = &a.date {
        env.push(("ECLIPSE_DATE".into(), d.clone()));
    }
    if a.zfs {
        env.push(("TARGETPART_POOL".into(), a.pool.clone()));
    }
    if let Some(pw) = &a.root_password {
        env.push(("ECLIPSE_ROOT_PASSWORD_FILE".into(), password_file("root", pw)?));
    }
    if let Some(u) = &a.user {
        for (k, v) in [
            ("ECLIPSE_USER", &u.login),
            ("ECLIPSE_USER_NAME", &u.full_name),
            ("ECLIPSE_USER_PASSWORD", &u.password_type),
            ("ECLIPSE_USER_SHELL", &u.shell),
            ("ECLIPSE_USER_UID", &u.uid),
            ("ECLIPSE_USER_GROUP", &u.login_group),
            ("ECLIPSE_USER_GROUPS", &u.groups),
            ("ECLIPSE_USER_CLASS", &u.class),
            ("ECLIPSE_USER_HOME", &u.home),
            ("ECLIPSE_USER_HOMEPERM", &u.home_perm),
        ] {
            env.push((k.into(), v.clone()));
        }
        env.push(("ECLIPSE_USER_ZFS_HOME".into(), yes(u.zfs_home)));
        env.push(("ECLIPSE_USER_ENCRYPT".into(), yes(u.encrypt)));
        env.push(("ECLIPSE_USER_LOCK".into(), yes(u.lock)));
        if u.password_type == "yes" {
            env.push(("ECLIPSE_USER_PASSWORD_FILE".into(), password_file("user", &u.password)?));
        }
    }
    if let Some(n) = &a.wifi {
        env.push(("ECLIPSE_WIFI_SSID".into(), n.ssid.clone()));
        env.push(("ECLIPSE_WIFI_KEY_FILE".into(), n.key_file.clone()));
    }
    if a.eclipse_shell {
        env.push(("ECLIPSE_SHELL_REPO".into(), SHELL_REPO.into()));
    }
    if !a.apps.is_empty() {
        env.push(("ECLIPSE_APPS".into(), a.apps.join(" ")));
    }

    let mut child = root(&env, &[BSDINSTALL, "eclipseinstall"])
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .map_err(|e| format!("sudo: {e}"))?;
    // stderr in a thread of its own: the log, and the last lines for an error.
    let stderr = child.stderr.take().expect("piped");
    let errors = std::sync::Arc::new(std::sync::Mutex::new(Vec::<String>::new()));
    let err_thread = {
        let errors = errors.clone();
        let tx = tx.clone();
        std::thread::spawn(move || {
            for line in BufReader::new(stderr).lines().map_while(Result::ok) {
                let _ = tx.send_blocking(Event::Log(line.clone()));
                let mut e = errors.lock().unwrap();
                e.push(line);
                if e.len() > 12 {
                    e.remove(0);
                }
            }
        })
    };
    let mut done = false;
    for line in BufReader::new(child.stdout.take().expect("piped")).lines().map_while(Result::ok) {
        let mut words = line.splitn(3, ' ');
        match words.next() {
            Some("@plan") => {
                let name = words.next().unwrap_or_default().to_owned();
                send(Event::Plan(name, words.next().unwrap_or_default().to_owned()));
            }
            Some("@step") => {
                send(Event::Step(words.next().unwrap_or_default().to_owned()));
                send(Event::Progress(0.0));
            }
            Some("@progress") => {
                let n: f64 = words.next().and_then(|w| w.parse().ok()).unwrap_or(0.0);
                let t: f64 = words.next().and_then(|w| w.parse().ok()).unwrap_or(0.0);
                if t > 0.0 {
                    send(Event::Progress((n / t).min(1.0)));
                }
            }
            Some("@note") => {
                let rest: Vec<&str> = words.collect();
                send(Event::Note(rest.join(" ")));
            }
            Some("@done") => done = true,
            _ => send(Event::Log(line)),
        }
    }
    let status = child.wait().map_err(|e| e.to_string())?;
    let _ = err_thread.join();
    if status.success() && done {
        Ok(())
    } else {
        let last = errors.lock().unwrap().join("\n");
        Err(if last.is_empty() { format!("The install stopped ({status}).") } else { last })
    }
}
