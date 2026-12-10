// Crate items outside g17/fw that the encoders name. Only render and other SoCs' code uses
// them; none feeds the M5 compute records.
pub(crate) mod hw {
    pub(crate) mod t8140 {
        // The constants of hw/t8140.rs `resources` that g17/fw/buffer.rs reads.
        pub(crate) mod resources {
            pub(crate) const UAT_PAGE: u64 = 0x4000;
            pub(crate) const USER_BASE: u64 = 0x10_0000_0000;
            pub(crate) const USER_END: u64 = USER_BASE + (1 << 32);
            pub(crate) const METRICS_SIZE: u64 = 0x8000;
            pub(crate) const TVB_PAGE: u64 = 0x8000;
            pub(crate) const TVB_BLOCK_SIZE: usize = 0x2_0000;
            pub(crate) const TVB_BLOCK_STRIDE: u64 = 0x2_8000;
            pub(crate) const TVB_BLOCK_SLOTS: usize = 0xd1a;
            pub(crate) const TVB_PAGES_PER_BLOCK: usize = 4;
            pub(crate) const TVB_PAGE_LIST_SIZE: usize = TVB_BLOCK_SLOTS * TVB_PAGES_PER_BLOCK * 4;
            pub(crate) const TVB_MAX_BLOCKS: usize = TVB_BLOCK_SLOTS - 1;
            pub(crate) const TVB_INITIAL_PAGES: [u32; 32] = [
                0x11, 0x16, 0x1b, 0x20, 0x25, 0x2a, 0x4a, 0x4f, 0x54, 0x59, 0x5e, 0x63, 0x68, 0x6d, 0x72,
                0x77, 0x7c, 0x81, 0x86, 0x8b, 0x90, 0x95, 0x9a, 0x9f, 0xa4, 0xa9, 0xae, 0xb3, 0xb8, 0xbd,
                0xc2, 0xc7,
            ];
        }
    }
    pub(crate) mod t6040 { pub(crate) struct C { pub(crate) firmware: crate::g17::fw::variant::Firmware } }
}
pub(crate) mod float {
    pub(crate) struct F32(u32);
    impl From<u32> for F32 { fn from(v: u32) -> F32 { F32((v as f32).to_bits()) } }
    impl F32 { pub(crate) fn to_bits(&self) -> u32 { self.0 } }
}
pub(crate) mod fwid {
    pub(crate) struct FirmwareBuild {
        pub(crate) name: &'static str,
        pub(crate) text_size: u64,
        pub(crate) data_size: u64,
        pub(crate) entropy: &'static [[u32; 2]],
        pub(crate) boot_filled: &'static [(u32, u32)],
        pub(crate) text_sha256: [u8; 32],
    }
}
// The parts of util.rs, file.rs and regs.rs that g17/render_resources.rs names.
pub(crate) mod util {
    use kernel::prelude::*;
    /// # Safety
    /// As util.rs: every bit pattern is a valid value.
    pub(crate) unsafe trait AnyBitPattern: Default + Sized + Copy + 'static {}
    pub(crate) struct Reader<'a> {
        buffer: &'a [u8],
        offset: usize,
    }
    impl<'a> Reader<'a> {
        pub(crate) fn new(buffer: &'a [u8]) -> Self { Reader { buffer, offset: 0 } }
        pub(crate) fn read_up_to<T: AnyBitPattern>(&mut self, declared_size: usize) -> Result<T> {
            let mut obj: T = Default::default();
            let size = core::mem::size_of::<T>().min(declared_size);
            let end = self.offset.checked_add(declared_size).ok_or(EINVAL)?;
            let src = self.buffer.get(self.offset..end).ok_or(EINVAL)?;
            // SAFETY: as util.rs Reader::read_up_to.
            let dst = unsafe {
                core::slice::from_raw_parts_mut(core::ptr::from_mut(&mut obj).cast::<u8>(), size)
            };
            dst.copy_from_slice(&src[..size]);
            self.offset = end;
            Ok(obj)
        }
        pub(crate) fn read<T: Default + AnyBitPattern>(&mut self) -> Result<T> {
            self.read_up_to(core::mem::size_of::<T>())
        }
    }
}
pub(crate) mod file {
    pub(crate) const DRM_ASAHI_RENDER_PROGRAM_TASK: u32 = kernel::uapi::DRM_ASAHI_RENDER_PROGRAM_TASK;
}
pub(crate) mod regs {
    pub(crate) struct G17Id {
        pub(crate) num_clusters: u32,
        pub(crate) num_cores: u32,
        pub(crate) core_masks: kernel::prelude::KVec<u32>,
    }
}
pub(crate) struct Config;
