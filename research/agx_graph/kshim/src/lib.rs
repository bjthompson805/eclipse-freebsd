// The parts of the Linux kernel crate the drm/asahi g17/fw encoders use, for host builds.
#[macro_export]
macro_rules! static_assert {
    ($e:expr $(,)?) => { const _: () = assert!($e); };
    ($e:expr, $m:expr $(,)?) => { const _: () = assert!($e, $m); };
}
pub mod error {
    #[derive(Copy, Clone, Debug, PartialEq, Eq)]
    pub struct Error(pub i32);
    impl From<core::num::TryFromIntError> for Error {
        fn from(_: core::num::TryFromIntError) -> Self { code::EINVAL }
    }
    pub type Result<T = (), E = Error> = core::result::Result<T, E>;
    pub mod code {
        use super::Error;
        pub const EIO: Error = Error(-5);
        pub const E2BIG: Error = Error(-7);
        pub const EINVAL: Error = Error(-22);
        pub const EOVERFLOW: Error = Error(-75);
    }
}
pub mod alloc {
    /// Allocation flags; the host ignores them.
    #[derive(Copy, Clone)]
    pub struct Flags;
    pub const GFP_KERNEL: Flags = Flags;
    /// The kernel's fallible vector, over a host Vec.
    #[derive(Clone, Debug, Default)]
    pub struct KVec<T>(Vec<T>);
    impl<T> KVec<T> {
        pub fn new() -> Self { KVec(Vec::new()) }
        pub fn with_capacity(n: usize, _: Flags) -> super::error::Result<Self> {
            Ok(KVec(Vec::with_capacity(n)))
        }
        pub fn push(&mut self, value: T, _: Flags) -> super::error::Result {
            self.0.push(value);
            Ok(())
        }
    }
    impl<T> core::ops::Deref for KVec<T> {
        type Target = [T];
        fn deref(&self) -> &[T] { &self.0 }
    }
    impl<'a, T> IntoIterator for &'a KVec<T> {
        type Item = &'a T;
        type IntoIter = core::slice::Iter<'a, T>;
        fn into_iter(self) -> Self::IntoIter { self.0.iter() }
    }
}
/// The drm/asahi UAPI records that g17/render_resources.rs reads (asahi_drm.h).
#[allow(non_camel_case_types)]
pub mod uapi {
    pub const DRM_ASAHI_RENDER_PROGRAM_SCS: u32 = 1 << 0;
    pub const DRM_ASAHI_RENDER_PROGRAM_MESH: u32 = 1 << 1;
    pub const DRM_ASAHI_RENDER_PROGRAM_OBJECT: u32 = 1 << 2;
    pub const DRM_ASAHI_RENDER_PROGRAM_TASK: u32 = 1 << 3;
    #[repr(C)]
    #[derive(Copy, Clone, Debug, Default)]
    pub struct drm_asahi_render_program {
        pub stage: u32,
        pub primary_bytes: u32,
        pub secondary_bytes: u32,
        pub linked_bytes: u32,
        pub minimum_primary_bytes: u32,
        pub auxiliary_count: u32,
        pub threadgroup_bytes: u32,
        pub imageblock_bytes: u32,
        pub multisample_bytes: u32,
        pub flags: u32,
    }
    #[repr(C)]
    #[derive(Copy, Clone, Debug, Default)]
    pub struct drm_asahi_render_program_v2 {
        pub legacy: drm_asahi_render_program,
        pub threads: u32,
        pub usage_flags: u32,
        pub scs_layout: u64,
        pub auxiliary_allocation: u32,
        pub reserved: u32,
        pub intersection_pool: u64,
        pub intersection_pool_bytes: u64,
        pub intersection_first: u32,
        pub intersection_count: u32,
        pub intersection_default_program: u64,
        pub intersection_default_control: u64,
    }
    #[repr(C)]
    #[derive(Copy, Clone, Debug, Default)]
    pub struct drm_asahi_compute_program {
        pub primary_bytes: u32,
        pub secondary_bytes: u32,
        pub linked_bytes: u32,
        pub minimum_primary_bytes: u32,
        pub threadgroup_bytes: u32,
        pub threads: u32,
        pub flags: u32,
    }
}
pub mod prelude {
    pub use super::alloc::{KVec, GFP_KERNEL};
    pub use super::error::{code::*, Error, Result};
    pub use super::Zeroable;
    pub use crate::static_assert;
    pub use agx_kshim_macros::kunit_tests;
}
pub mod macros {
    pub use agx_kshim_macros::kunit_tests;
}
/// # Safety
/// All-zero bytes must be a valid value.
pub unsafe trait Zeroable {}
