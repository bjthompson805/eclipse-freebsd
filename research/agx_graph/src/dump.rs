// build_m5 (drm/asahi g17/initdata/m5.rs) for the J813 on 26B123, on host buffers.
// Writes <out>/<name>.bin per object and <out>/manifest.txt:
//   object <name> <gpu va> <size> <prot> <cpu map>
//   alias <object> <lower va> <prot>
//   window <slot> <device va> <size> <instance physical...>
use crate::g17::fw::m5::initdata as m;
use std::fmt::Write as _;

const BASE: u64 = 0xffff_fc20_0000_0000;
const PRIVATE: u64 = BASE + 0x2_0000;
const REGION_C: u64 = BASE + 0x1a_0000;
const ROOTS: u64 = BASE + 0x1a_8000;
const REGION_A: u64 = BASE + 0x1b_8000;
const FWCTL: u64 = BASE + 0x1c_0000;
const QOS: u64 = BASE + 0x1c_8000;
const COMMON26_AON: u64 = BASE + 0xc07b_8000;
const KICK_SHARED: u64 = BASE + 0x1d_8000;
const BUNDLE: u64 = BASE + 0xc078_8000;
const COMMON26_COMPLETION_HIGH: u64 = BASE + 0xc07e_8000;
const COMMON26_COMPLETION_LOW: u64 = 0x72_0184_8000;
const COMPLETION_STRIDE: u64 = 0x2_8000;
const PB: u64 = BASE + 0x15e_0000;
const UMA: u64 = BASE + 0x15e_8000;
const FW_LOG: [u64; 2] = [BASE + 0xc089_8000, BASE + 0xc088_8000];
const FW_LOG_SIZE: usize = 0x8000;
const PGSZ: usize = 0x4000;
const PGMSK: u64 = 0x3fff;

struct Obj {
    name: &'static str,
    va: u64,
    bytes: Vec<u8>,
    prot: &'static str,
    cpu: &'static str,
}

fn obj(name: &'static str, va: u64, size: usize, prot: &'static str, cpu: &'static str) -> Obj {
    Obj { name, va, bytes: vec![0; size], prot, cpu }
}

pub(crate) fn run() {
    let out = std::env::args().nth(1).expect("usage: agx_graph <outdir> [enabled cores]");
    let enabled: u32 = std::env::args().nth(2).map_or(10, |s| s.parse().unwrap());
    std::fs::create_dir_all(&out).unwrap();
    let board = &m::J813_26B123;
    let graph = board.graph;
    assert!(graph.is_common26());
    let private = graph.private;
    let shared = graph.shared;

    // Kernel objects, in build_m5's order (WC = write-combined, WB = write-back CPU maps).
    let mut objs = vec![
        obj("cluster", PRIVATE, private.total, "FW_SHARED_RW", "WC"),
        obj("region_c", REGION_C, PGSZ, "FW_SHARED_RO", "WC"),
        obj("roots", ROOTS, 0xc000, "FW_SHARED_RO", "WC"),
        obj("region_a", REGION_A, PGSZ, "FW_SHARED_RO", "WC"),
        obj("fwctl", FWCTL, PGSZ, "FW_SHARED_RW", "WC"),
        obj("qos", QOS, m::G17P_QOS_RESOURCE_SIZE, "FW_SHARED_RW", "WC"),
        obj("kick_shared", KICK_SHARED, m::M5_KICK_SHARED_SIZE, "GPU_FW_SHARED_RW", "WC"),
        obj("fw_log0", FW_LOG[0], FW_LOG_SIZE, "FW_PRIV_RW", "WB"),
        obj("fw_log1", FW_LOG[1], FW_LOG_SIZE, "FW_PRIV_RW", "WB"),
        obj("aon", COMMON26_AON, m::M5_AON_PTD_SIZE, "FW_PRIV_RW", "WB"),
        obj("bundle", BUNDLE, shared.total, "FW_PRIV_RW", "WB"),
        obj("pb", PB, PGSZ, "FW_SHARED_RW", "WC"),
        obj("page_pool", UMA, PGSZ, "FW_SHARED_RW", "WC"),
    ];
    let idx = |objs: &Vec<Obj>, n: &str| objs.iter().position(|o| o.name == n).unwrap();
    let mut manifest = String::new();
    let views = graph.profile.region_view_low_addrs();
    writeln!(manifest, "alias pb {:#x} GPU_SHARED_RW", views[0]).unwrap();
    writeln!(manifest, "alias page_pool {:#x} GPU_SHARED_RW", views[1]).unwrap();

    let mut completions =
        [m::G17PKsmCompletionAliases { low: 0, high: 0 }; m::M5_25G76_COMPLETION_QUEUE_COUNT];
    for (index, pair) in completions.iter_mut().enumerate() {
        pair.low = COMMON26_COMPLETION_LOW + index as u64 * COMPLETION_STRIDE;
        pair.high = COMMON26_COMPLETION_HIGH + index as u64 * COMPLETION_STRIDE;
        let name: &'static str = Box::leak(format!("completion{}", index).into_boxed_str());
        objs.push(obj(name, pair.high, m::M5_25G76_COMPLETION_BACKING_SIZE, "FW_SHARED_RW",
            if index == 0 { "WB" } else { "WC" }));
        writeln!(manifest, "alias {} {:#x} GPU_SHARED_RW", name, pair.low).unwrap();
    }

    let i = idx(&objs, "aon");
    m::encode_common26_aon_ptd(board, &mut objs[i].bytes[..m::M5_AON_PTD_SIZE]).unwrap();
    let i = idx(&objs, "region_c");
    m::encode_common26_board_region_c(&mut objs[i].bytes[..m::REGION_C_SIZE]).unwrap();
    let i = idx(&objs, "cluster");
    m::encode_common26_private_cluster(graph.profile, PRIVATE, FWCTL,
        &mut objs[i].bytes[..private.total]).unwrap();

    let windows = board.register_windows();
    let windows = &windows[..board.register_window_count()];
    for (index, window) in windows.iter().enumerate() {
        let spec = board.register_window_spec(index).unwrap();
        let stride = (u64::from(window.size) + PGMSK) & !PGMSK;
        for (instance, physical) in spec.instances.iter().copied().enumerate() {
            let offset = physical & PGMSK;
            let address = window.device_va - offset + instance as u64 * stride;
            let size = (offset + u64::from(window.size) + PGMSK) & !PGMSK;
            writeln!(manifest, "window {} {:#x} {:#x} {:#x}", window.slot, address, size,
                physical & !PGMSK).unwrap();
        }
    }

    let addresses = m::SharedAddresses {
        region_a: REGION_A, region_c: REGION_C,
        hw_data_bundle: BUNDLE, hw_data_bundle_alloc: shared.total,
    };
    let region_views = m::PrimaryRegionViews {
        sentinel_high: BASE + 0xc07e_0000, alias_high: [PB, UMA],
    };
    let b = idx(&objs, "bundle");
    m::encode_m5_hw_data(board, completions, QOS, windows,
        &mut objs[b].bytes[..m::M5_HW_DATA_SIZE]).unwrap();
    m::set_m5_kick_shared(board, &mut objs[b].bytes[..m::M5_HW_DATA_SIZE], KICK_SHARED).unwrap();
    m::set_m5_enabled_cores(board, &mut objs[b].bytes[..m::M5_HW_DATA_SIZE], enabled).unwrap();
    let bindings = m::M5PolicyBindings {
        state: PRIVATE + private.policy_state as u64, aon_ptd: COMMON26_AON, boot_timestamp: 0,
    };
    m::encode_common26_bundle_policy(board, bindings, &mut objs[b].bytes).unwrap();
    assert!(board.controller_defaults.is_none() && board.idle_standby_us.is_none());

    for (index, role) in [m::InstanceRole::Primary, m::InstanceRole::Secondary].into_iter().enumerate() {
        let instance = m::InstanceAddresses {
            root: ROOTS + index as u64 * 0x8000,
            main_config: BUNDLE + shared.main_config[index] as u64,
            status_a: PRIVATE + private.roles[index].status_a as u64,
            status_b: if index == 0 { PRIVATE + private.status_b as u64 } else { 0 },
            secondary_extras: if index == 0 { [0; 2] } else {
                [PRIVATE + private.status_config as u64, PRIVATE + private.secondary_extra_1 as u64]
            },
        };
        let profile = graph.profile;
        let channels = m::derive_channel_table_for_profile(profile, role,
            PRIVATE + graph.state_grids[index] as u64, instance.status_a, instance.main_config,
            BUNDLE);
        let offset = shared.main_config[index];
        m::encode_main_config_for_profile(profile, role, &addresses, &instance, &channels,
            if index == 0 { Some(&region_views) } else { None },
            &mut objs[b].bytes[offset..offset + m::MAIN_CONFIG_SIZE]).unwrap();
        let r = idx(&objs, "roots");
        let offset = index * 0x8000;
        m::encode_root_for_profile(profile, role, &addresses, &instance,
            &mut objs[r].bytes[offset..offset + m::M5_ROOT_SIZE]).unwrap();
        writeln!(manifest, "root {} {:#x}", index, instance.root).unwrap();
        writeln!(manifest, "state_grid {} {:#x}", index, graph.state_grids[index]).unwrap();
        writeln!(manifest, "status_a {} {:#x}", index, private.roles[index].status_a).unwrap();
    }

    writeln!(manifest, "control_ring {:#x}", shared.control_ring[0]).unwrap();
    writeln!(manifest, "power_tally {:#x}", graph.power_assert_tally).unwrap();
    let mut head = String::new();
    for o in &objs {
        writeln!(head, "object {} {:#x} {:#x} {} {}", o.name, o.va, o.bytes.len(), o.prot, o.cpu)
            .unwrap();
        std::fs::write(format!("{}/{}.bin", out, o.name), &o.bytes).unwrap();
    }
    std::fs::write(format!("{}/manifest.txt", out), head + &manifest).unwrap();
    eprintln!("graph: private {:#x}+{:#x}, shared {:#x}+{:#x}", PRIVATE, private.total, BUNDLE,
        shared.total);
}
