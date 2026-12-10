// Host harness for the compute path: compiles Aurora's g17/fw encoders (unmodified) with a
// small kernel-crate shim (../kshim), and dumps the records one M5 compute kick publishes.
#![allow(dead_code, unused_imports, unused_macros)]

mod stubs;
use stubs::{file, float, fwid, hw, regs, util};

#[path = "../../../../ref/aurora/linux-b4cd7b3/drivers/gpu/drm/asahi/g17"]
mod g17 {
    #[path = "fw/mod.rs"]
    pub(crate) mod fw;
    #[path = "render_resources.rs"]
    pub(crate) mod render_resources;
    pub(crate) use crate::stubs::Config;
}

mod dump;
mod render_install;
mod render_pair;

fn main() {
    dump::run();
}
