// Host harness: runs Aurora's M5 InitData encoders (drm/asahi g17/fw/m5, unmodified) for the
// J813 26B123 board as initdata/m5.rs build_m5 does, and dumps each object's bytes and the
// register windows. The FreeBSD apple_agx driver's graph is checked against (or built from) this.
#![allow(dead_code, unused_imports)]

#[path = "."]
mod g17 {
    #[path = "."]
    pub(crate) mod fw {
        pub(crate) mod kick {
            // g17/fw/kick.rs: the two items initdata.rs uses.
            pub(crate) const KICK_SLOTS: usize = 256;
            #[derive(Copy, Clone)]
            pub(crate) struct KickTimestamp(u64);
            impl KickTimestamp {
                pub(crate) const FIRST: Self = Self(1);
                pub(crate) const fn get(self) -> u64 { self.0 }
            }
        }
        #[path = "../../../ref/aurora/linux-b4cd7b3/drivers/gpu/drm/asahi/g17/fw/m5"]
        pub(crate) mod m5 {
            #[path = "initdata.rs"]
            pub(crate) mod initdata;
            #[path = "power.rs"]
            pub(crate) mod power;
            #[path = "target.rs"]
            pub(crate) mod target;
        }
    }
}

mod dump;

fn main() {
    dump::run();
}
