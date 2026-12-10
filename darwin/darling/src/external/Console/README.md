# Console

A log viewer for Darling. It lists messages from the Apple System Log (ASL)
and syslog, including messages written with `os_log`, by polling `asl_search`
every two seconds and showing the standard ASL keys plus the `os_log`
subsystem and category. The first load reads only the newest 20,000 messages
(`asl_match` backwards from the newest), so the window fills at once even with
a store of hundreds of thousands of messages; the older ones are read in the
background, 20,000 at a time, until 160,000 are held.

It needs `syslogd` running (it serves the ASL store).

## Building

Console is built as part of Darling: this repository is a submodule at
`src/external/Console` and is installed as
`/Applications/Utilities/Console.app` in the Darling prefix.

## Measuring the first load

`tests/first-load-timing.py` starts Console on a display of its own (Xvfb or
headless sway) and reports the time until the window and the messages are on
the screen, and the CPU used. Fill the ASL store first to see the effect.

## License

GPL-3.0-or-later, the same as Darling. See `LICENSE`.
