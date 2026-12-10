// J813 render-pair configuration records, using the Aurora firmware encoders.
//
// One pair per client, as Aurora gives each owner its own pair (renders of two VM contexts in
// flight on one shared pair restart the firmware). Pair 0's records are emitted under the
// original names; pairs 1.. get a `_p<k>` suffix and the `agx_render_pairs` table names them all.
use crate::g17::fw::{channels, context, m5, queue, variant};
use std::fmt::Write as _;
use std::mem::size_of;
use std::path::Path;

const BASE: u64 = 0xffff_fc22_0800_0000;
const KICK_LOW: u64 = 0x80_0800_0000;
const POOL_LOW: u64 = 0x80_0900_0000;
/// Firmware-VA and low-VA strides between pairs; compute queues sit below BASE and KICK_LOW.
const PAIR_STRIDE: u64 = 0x100_0000;
const PAIR_LOW_STRIDE: u64 = 0x400_0000;
const PAIRS: usize = 4;
const POOL_SLOT: u16 = 129;
const PARAMETER_GENERATION: u64 = 1;
const METRICS: u64 = 0x10_0000_0000;
const PAGE_LIST: u64 = 0x10_0100_0000;
const TVB: u64 = 0x10_0200_0000;
const SCRATCH: u64 = 0x10_0400_0000;
const DISCARD: u64 = 0x10_0500_0000;
const PAGE: usize = 0x4000;
const TVB_BLOCKS: usize = 4;
const GRAPH_SIZE: usize = 0x1c000;
const POINTERS: [usize; 2] = [0x9000, 0x9080];
const ITEMS: [usize; 2] = [0xc000, 0x10000];
const JOB_LIST: usize = 0xa000;
const CONFIG_STRIDE: usize = 0x4000;
const WORK_HEAD: usize = 0x4400;
const CONTEXT: u16 = 5;
const OWNER_PID: u32 = 1;

/// One pair's identities. QIDs share one table with compute (2 and 3), so pairs after the
/// first take 4/5, 6/7, ...; QoS slots 2 and 3 are compute's too. Render pool ids start at
/// 129 (freelist.rs), parameter buffer ids at 0 (buffer.rs BufferIds).
#[derive(Clone, Copy)]
struct Pair {
    k: usize,
    base: u64,
    kick_low: u64,
    pool_low: u64,
    pool_slot: u16,
    pb_slot: u32,
    qids: [u8; 2],
    qos: u8,
}

impl Pair {
    fn new(k: usize) -> Self {
        let n = k as u64;
        Self {
            k,
            base: BASE + n * PAIR_STRIDE,
            kick_low: KICK_LOW + n * PAIR_LOW_STRIDE,
            pool_low: POOL_LOW + n * PAIR_LOW_STRIDE,
            pool_slot: POOL_SLOT + k as u16,
            pb_slot: k as u32,
            qids: if k == 0 { [0, 1] } else { [2 * k as u8 + 2, 2 * k as u8 + 3] },
            qos: if k == 0 { 0 } else { k as u8 + 3 },
        }
    }
    fn graph(&self) -> u64 { self.base }
    fn config(&self) -> u64 { self.base + 0x2_0000 }
    fn sched(&self) -> u64 { self.base + 0x2_8000 }
    fn work(&self) -> u64 { self.base + 0x2_c000 }
    fn kick_high(&self) -> u64 { self.base + 0x4_0000 }
    fn parameter(&self) -> u64 { self.base + 0x8_0000 }
    fn pool_control(&self) -> u64 { self.base + 0xa_0000 }
    fn pool_state(&self) -> u64 { self.base + 0xa_4000 }
    fn metrics_fw(&self) -> u64 { self.base + 0xa_8000 }
    /// The C name of one of this pair's records.
    fn name(&self, what: &str) -> String {
        if self.k == 0 { format!("agx_render_{what}") } else { format!("agx_render_{what}_p{}", self.k) }
    }
}

#[path = "../../../../ref/aurora/linux-b4cd7b3/drivers/gpu/drm/asahi/g17/buffer"]
mod parameter {
    use crate::g17::fw::buffer as fw;
    #[path = "geometry.rs"]
    mod geometry;
    #[path = "layout.rs"]
    mod layout;
    use super::*;
    use geometry::BlockGeometry;

    pub(super) fn records(header: &mut String, p: &Pair) {
        // Size the cold probe for its four resident blocks. No draw or growth
        // is published, so the initial inventory needs only one capacity group.
        let geometry = BlockGeometry::m5(0, (TVB_BLOCKS * 0x80000) as u64).unwrap();
        let layout = layout::Layout::m5(geometry).unwrap();
        let blocks: Vec<_> = (0..TVB_BLOCKS)
            .map(|i| TVB + (i * geometry.stride) as u64)
            .collect();
        let mut graph = vec![0; layout.bytes];
        layout
            .initialize(
                geometry,
                &fw::GraphArgs {
                    fw_va: p.parameter(),
                    page_list_client: PAGE_LIST,
                    metrics: fw::MetricsAddresses {
                        firmware: p.metrics_fw(),
                        client: METRICS,
                    },
                    blocks: &blocks,
                    scratch: SCRATCH,
                    discard: DISCARD,
                    buffer_id: p.pb_slot,
                    generation: PARAMETER_GENERATION,
                },
                &mut graph,
            )
            .unwrap();

        if p.k == 0 {
            for (name, value) in [
                ("PARAMETER_SIZE", layout.bytes),
                ("PAGE_LIST_OFFSET", layout.pages),
                ("PAGE_LIST_SIZE", layout.page_bytes),
                (
                    "SCRATCH_SIZE",
                    (layout.scratch_slots * layout.scratch_stride).next_multiple_of(PAGE),
                ),
                ("TVB_BLOCK_SIZE", geometry.block_bytes),
                ("TVB_STRIDE", geometry.stride),
                ("TVB_BLOCKS", TVB_BLOCKS),
                ("PM_COUNTER", layout.counter),
                ("SCENE_TABLE", layout.scenes),
                ("SCENE_SIZE", size_of::<fw::Scene>()),
                ("SCENES", fw::SCENES),
                ("SCRATCH_SLOTS", layout.scratch_slots),
                ("SCRATCH_STRIDE", layout.scratch_stride),
                ("METRIC_STRIDE", layout.metric_stride),
            ] {
                writeln!(header, "#define AGX_RENDER_{name} {value:#x}").unwrap();
            }
        }
        super::super::dump::words(header, &p.name("parameter"), &graph);
        let row = fw::reload_descriptor([0; 4], PAGE_LIST, (TVB_BLOCKS * geometry.pages()) as u32);
        writeln!(header, "static const uint32_t {}[4] = {{", p.name("pb_row")).unwrap();
        for word in row {
            writeln!(header, "\t{word:#x}u,").unwrap();
        }
        writeln!(header, "}};").unwrap();
    }
}

/// Returns the pool's table row offset.
fn pool_records(header: &mut String, p: &Pair) -> usize {
    use m5::pool;
    pool::select_render_pool(&m5::initdata::J813_26B123);
    // M5Policy::plan's geometry for the J813 (10 cores, priority 1): 11 blocks, the
    // 24 MiB minimum. Eight blocks (20 MiB) ran out mid-frame and restarted the GPU.
    let geometry = pool::PoolGeometry::g17s(11).unwrap();
    let tables = geometry.directory_bytes + geometry.freelist_bytes;
    let blocks: Vec<_> = (0..geometry.blocks)
        .map(|i| p.pool_low + (tables + i * geometry.block_bytes()) as u64)
        .collect();
    let mut pages = vec![0; tables];
    pool::encode_directory(geometry, &blocks, &mut pages[..geometry.directory_bytes]).unwrap();
    pool::encode_freelist(geometry, &blocks, &mut pages[geometry.directory_bytes..]).unwrap();
    let layout = pool::PoolLayout {
        geometry,
        directory: p.pool_low,
        freelist: p.pool_low + geometry.directory_bytes as u64,
        hardware_id: u32::from(p.pool_slot),
    };
    let mut control = vec![0; pool::STATE_BYTES];
    pool::encode_g17s_render_state(layout, p.pool_state(), &mut control).unwrap();
    let uma = pool::initial_uma_descriptor(layout).unwrap();
    let row = usize::from(p.pool_slot) * pool::J813_ROW_WORDS * 8;
    if p.k == 0 {
        writeln!(
            header,
            "#define AGX_RENDER_POOL_SIZE {:#x}",
            tables + geometry.blocks * geometry.block_bytes()
        )
        .unwrap();
        writeln!(header, "#define AGX_RENDER_POOL_ROW {row:#x}").unwrap();
    }
    writeln!(header, "static const uint64_t {}[] = {{", p.name("pool_row")).unwrap();
    for word in &uma[..pool::J813_ROW_WORDS] {
        writeln!(header, "\t{word:#x}ul,").unwrap();
    }
    writeln!(header, "}};").unwrap();
    super::dump::words(header, &p.name("pool"), &pages);
    super::dump::words(header, &p.name("pool_control"), &control);
    row
}

/// One pair's queue records; returns its pool table row offset.
fn pair_records(header: &mut String, p: &Pair) -> usize {
    let pointers = variant::V26B123.pointers;
    let policy = m5::queue::scheduling_policy(1).unwrap();
    let mut graph = vec![0; GRAPH_SIZE];
    if p.k == 0 {
        for (name, value) in [
            ("GRAPH_VA", p.graph()),
            ("CONFIG_VA", p.config()),
            ("SCHED_VA", p.sched()),
            ("WORK_VA", p.work()),
            ("KICK_HIGH_VA", p.kick_high()),
            ("KICK_LOW_VA", p.kick_low),
            ("GRAPH_SIZE", GRAPH_SIZE as u64),
            ("CONFIG_STRIDE", CONFIG_STRIDE as u64),
            ("PARAMETER_VA", p.parameter()),
            ("POOL_CONTROL_VA", p.pool_control()),
            ("POOL_STATE_VA", p.pool_state()),
            ("POOL_LOW_VA", p.pool_low),
            ("METRICS_FW_VA", p.metrics_fw()),
            ("METRICS_VA", METRICS),
            ("PAGE_LIST_VA", PAGE_LIST),
            ("TVB_VA", TVB),
            ("SCRATCH_VA", SCRATCH),
            ("DISCARD_VA", DISCARD),
            ("WORK_HEAD", WORK_HEAD as u64),
            ("QUEUE_STRIDE", size_of::<m5::queue::QueueRecord>() as u64),
            ("PB_GENERATION", PARAMETER_GENERATION),
            ("PRIORITY", u64::from(policy.priority())),
        ] {
            writeln!(header, "#define AGX_RENDER_{name} {value:#x}ul").unwrap();
        }
    }

    let work_head = context::WorkHead {
        next: 0,
        previous: p.work() + WORK_HEAD as u64,
        unk10: 0,
        unk14: 0,
    };
    super::dump::array(header, &p.name("work_head"), super::dump::bytes(&work_head));
    let jobs = queue::JobListHead::new(p.graph() + JOB_LIST as u64);
    graph[JOB_LIST..JOB_LIST + size_of::<queue::JobListHead>()]
        .copy_from_slice(super::dump::bytes(&jobs));

    for (stage, qid) in p.qids.into_iter().enumerate() {
        let record_offset = usize::from(qid) * size_of::<m5::queue::QueueRecord>();
        assert!(record_offset + size_of::<m5::queue::QueueRecord>() <= POINTERS[0]);
        let record = m5::queue::QueueRecord::new(&queue::QueueRecordArgs {
            pointers_va: p.graph() + POINTERS[stage] as u64,
            items_va: p.graph() + ITEMS[stage] as u64,
            job_list_va: p.work() + WORK_HEAD as u64,
            scheduler_va: p.sched(),
            owner_pid: OWNER_PID,
            policy,
        })
        .unwrap();
        graph[record_offset..record_offset + size_of::<m5::queue::QueueRecord>()]
            .copy_from_slice(super::dump::bytes(&record));
        let block = queue::PointerBlock::new(&pointers).unwrap();
        graph[POINTERS[stage]..POINTERS[stage] + size_of::<queue::PointerBlock>()]
            .copy_from_slice(super::dump::bytes(&block));
        let name = if stage == 0 { "ta" } else { "fragment" };
        let prefix = name.to_uppercase();
        let config_offset = stage * CONFIG_STRIDE;
        if p.k == 0 {
            writeln!(header, "#define AGX_RENDER_{prefix}_CURSORS {:#x}", POINTERS[stage]).unwrap();
            writeln!(header, "#define AGX_RENDER_{prefix}_ITEMS {:#x}", ITEMS[stage]).unwrap();
        }

        let config = m5::queue::config(
            &queue::QueueConfigArgs {
                target: if stage == 0 {
                    queue::QueueConfigTarget::Tiling(Some(queue::TilingBinding {
                        pb_va: p.parameter(),
                        pb_token: 0,
                        pb_slot: p.pb_slot,
                        fragment_qid: p.qids[1],
                    }))
                } else {
                    queue::QueueConfigTarget::Fragment
                },
                kick_ring_va: p.kick_low
                    + stage as u64 * crate::g17::fw::kick::KICK_RING_SIZE as u64,
                kick_ring_fw_va: p.kick_high()
                    + stage as u64 * crate::g17::fw::kick::KICK_RING_SIZE as u64,
                qid,
                install: true,
                completion_seed: None,
                context_id: CONTEXT,
                free_list: queue::FreeListBinding {
                    va: p.pool_control(),
                    generation: 1,
                    slot: u32::from(p.pool_slot),
                },
                scheduler_va: p.sched(),
                policy,
                qos_slot: p.qos,
                qos_update: true,
                owner_pid: OWNER_PID,
                context_update: true,
            },
            m5::queue::ConfigProfile {
                soft_fault_enabled: true,
                extended: false,
                parameter_manager: None,
            },
        )
        .unwrap();
        let slot = channels::WorkSlot::new(
            queue::DataMaster::Compute,
            p.graph() + record_offset as u64,
            qid,
            1,
            true,
        )
        .unwrap();
        super::dump::array(header, &p.name(&format!("{name}_config")), super::dump::bytes(&config));
        super::dump::array(header, &p.name(&format!("{name}_slot")), super::dump::bytes(&slot));
        graph[ITEMS[stage]..ITEMS[stage] + 8]
            .copy_from_slice(&(p.config() + config_offset as u64).to_le_bytes());
    }
    super::dump::words(header, &p.name("graph"), &graph);
    parameter::records(header, p);
    pool_records(header, p)
}

pub(super) fn write_header(output: &Path) {
    let mut header =
        String::from("/* Generated by agx_compute --render-install. Do not edit. */\n");
    let pairs: Vec<Pair> = (0..PAIRS).map(Pair::new).collect();
    let mut rows = Vec::new();
    for p in &pairs {
        rows.push(pair_records(&mut header, p));
    }
    // Every pair's identities and records, for the kernel's per-pair install.
    writeln!(header, "#define AGX_RENDER_PAIRS {PAIRS}").unwrap();
    writeln!(header, "#define AGX_RENDER_PAIR_STRIDE {PAIR_STRIDE:#x}ul").unwrap();
    writeln!(header, "#define AGX_RENDER_PAIR_LOW_STRIDE {PAIR_LOW_STRIDE:#x}ul").unwrap();
    writeln!(header, "struct agx_render_pair_install {{\n\
        \tuint8_t qids[2]; uint8_t qos; uint16_t pool_slot; uint32_t pb_slot; uint32_t pool_row;\n\
        \tconst struct agx_queue_word *graph; size_t ngraph;\n\
        \tconst uint8_t *ta_config, *fragment_config, *ta_slot, *fragment_slot, *work_head;\n\
        \tconst struct agx_queue_word *parameter; size_t nparameter;\n\
        \tconst uint32_t *pb_row; const uint64_t *pool_row_words;\n\
        \tconst struct agx_queue_word *pool; size_t npool;\n\
        \tconst struct agx_queue_word *pool_control; size_t npool_control;\n}};").unwrap();
    writeln!(header, "static const struct agx_render_pair_install agx_render_pair_installs[] = {{").unwrap();
    for (p, row) in pairs.iter().zip(rows) {
        let n = |w: &str| p.name(w);
        writeln!(header, "\t{{ {{ {}, {} }}, {}, {}, {}, {row:#x},\n\
            \t  {g}, nitems({g}),\n\
            \t  {}, {}, {}, {}, {},\n\
            \t  {pa}, nitems({pa}),\n\
            \t  {}, {},\n\
            \t  {po}, nitems({po}),\n\
            \t  {pc}, nitems({pc}) }},",
            p.qids[0], p.qids[1], p.qos, p.pool_slot, p.pb_slot,
            n("ta_config"), n("fragment_config"), n("ta_slot"), n("fragment_slot"), n("work_head"),
            n("pb_row"), n("pool_row"),
            g = n("graph"), pa = n("parameter"), po = n("pool"), pc = n("pool_control")).unwrap();
    }
    writeln!(header, "}};").unwrap();
    std::fs::write(output, header).unwrap();
}
