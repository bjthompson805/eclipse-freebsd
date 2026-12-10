// One M5 compute queue's installation (g17/queue/compute.rs Graph::new and install_m5,
// g17/context.rs Context::new, g17/kick.rs Queue::compute) at fixed addresses, as a C header.
// Every record is built by Aurora's encoders; this file only chooses the addresses and ids.
use crate::g17::fw::{channels, compute as c, context, kick as k, m5, queue as q, variant};
use std::fmt::Write as _;

const BASE: u64 = 0xffff_fc20_0000_0000;
/// uat.kernel_dynamic_range() on M5: the kernel range plus 0x2_0000_0000.
const DYN: u64 = BASE + 0x2_0000_0000;
const SCHED: u64 = DYN;
const WORK: u64 = DYN + 0x4000;
const QGRAPH: u64 = DYN + 0x1_0000;
const KICK_HIGH: u64 = DYN + 0x2_0000;
/// The first canonical lower object (mmu/layout.rs CANONICAL_RANGE).
const KICK_LOW: u64 = 0x80_0000_0000;
const PGSZ: usize = 0x4000;
// The first kick's objects (Graph::new, ComputePool::with_pages).
const POOL_CONTROL: u64 = DYN + 0x4_0000;
const POOL_STATE: u64 = DYN + 0x4_4000;
const PREEMPT: u64 = DYN + 0x4_8000;
const USAGE: u64 = DYN + 0x4_c000;
const SUPPORT: u64 = DYN + 0x5_0000;
const M5_TIMESTAMPS: u64 = DYN + 0x5_4000;
const RECORDS: u64 = DYN + 0x6_0000;
const CACHED_RECORDS: u64 = DYN + 0x8_0000;
const DESC_HIGH: u64 = DYN + 0x10_0000;
const DESC_LOW: u64 = KICK_LOW + 0x2_0000;
const OPERAND_LOW: u64 = KICK_LOW + 0xa_0000;
const POOL_LOW: u64 = KICK_LOW + 0x100_0000;
/// Client-private aliases of preempt, usage and operand state (mmu/layout.rs).
const CLIENT_PREEMPT: u64 = 0x90_0000_0000;
const CLIENT_USAGE: u64 = CLIENT_PREEMPT + 0x4000;
const CLIENT_OPERAND: u64 = CLIENT_PREEMPT + 0x8000;
const DESCRIPTORS: usize = 32;
const RECORD_SLOTS: usize = 32;
const RECORD_STRIDE: usize = 0x1000;
// (NATIVE_WAIT_OFFSET + COMPUTE_CHANNELS * NATIVE_WAIT_STRIDE).next_power_of_two()
const CACHED_RECORD_STRIDE: usize = 0x4000;
const ANNOUNCE: usize = 0x800;
const STAMP: usize = 0x300;
// m5_store_job (Aurora Mesa): the CDM stream and the USC window base.
const CDM_VA: u64 = 0x10_0010_0000;
const CDM_LEN: u64 = 0x30;
const USC_BASE: u64 = 0x100_0000_0000;
/// The context's first work-state word (context/identity.rs WorkStates::new).
const WORK_WORD: u32 = 0x40;
/// Kicks the driver publishes in turn.
const KICKS: u32 = 4;
/// ids::OBJECTS' first object id, the context's scheduler generation.
const SCHEDULER_GENERATION: u64 = 1;
// queue/compute.rs
const GRAPH_SIZE: usize = 0x8000;
const POINTERS: usize = 0x100;
const JOBS: usize = 0x200;
const CURSORS: usize = GRAPH_SIZE;
const ITEMS: usize = 0x4000;
const CONFIG_AREA: usize = 0x6800;
// Identities: the first compute QID after the initial render pair, the first application
// context (mmu.rs EXECUTION_CONTEXT_MASK), the first free QoS ID (context.rs QosIds), and
// UAPI priority 1 (medium).
const QID: u8 = 2;
const CONTEXT: u16 = 5;
const QOS: u8 = 2;
const OWNER_PID: u32 = 1;
const UAPI_PRIORITY: u32 = 1;

pub(super) fn bytes<T>(v: &T) -> &[u8] {
    unsafe { std::slice::from_raw_parts((v as *const T).cast::<u8>(), std::mem::size_of::<T>()) }
}

pub(super) fn array(o: &mut String, name: &str, b: &[u8]) {
    writeln!(o, "static const uint8_t {name}[{:#x}] = {{", b.len()).unwrap();
    for c in b.chunks(16) {
        let s: Vec<String> = c.iter().map(|x| format!("{x:#04x}")).collect();
        writeln!(o, "\t{},", s.join(", ")).unwrap();
    }
    writeln!(o, "}};").unwrap();
}

/// Nonzero 32-bit words of a sparse object, as (offset, value).
pub(super) fn words(o: &mut String, name: &str, b: &[u8]) {
    writeln!(o, "static const struct agx_queue_word {name}[] = {{").unwrap();
    for (i, w) in b.chunks(4).enumerate() {
        let v = u32::from_le_bytes(w.try_into().unwrap());
        if v != 0 { writeln!(o, "\t{{ {:#x}, {v:#010x} }},", i * 4).unwrap(); }
    }
    writeln!(o, "}};").unwrap();
}

pub(crate) fn run() {
    let out = std::env::args().nth(1).expect("usage: agx_compute <header>");
    let second = match std::env::args().nth(2).as_deref() {
        None => false,
        Some("--second-queue") => true,
        Some("--render-pair") => {
            let capture = std::env::args().nth(3).expect("--render-pair <capture>");
            super::render_pair::write_header(std::path::Path::new(&out), &capture);
            return;
        }
        Some("--render-install") => {
            super::render_install::write_header(std::path::Path::new(&out));
            return;
        }
        _ => panic!("usage: agx_compute <header> [--second-queue|--render-install]"),
    };
    let offset = if second { 0x400_0000 } else { 0 };
    let qid = QID + u8::from(second);
    let qos = QOS + u8::from(second);
    let sched = SCHED + offset;
    let work = WORK + offset;
    let qgraph = QGRAPH + offset;
    let kick_high = KICK_HIGH + offset;
    let kick_low = KICK_LOW + offset;
    let pool_control = POOL_CONTROL + offset;
    let pool_state = POOL_STATE + offset;
    let preempt = PREEMPT + offset;
    let usage = USAGE + offset;
    let support = SUPPORT + offset;
    let m5_timestamps = M5_TIMESTAMPS + offset;
    let records = RECORDS + offset;
    let cached_records = CACHED_RECORDS + offset;
    let desc_high = DESC_HIGH + offset;
    let desc_low = DESC_LOW + offset;
    let operand_low = OPERAND_LOW + offset;
    let pool_low = POOL_LOW + offset;
    let client_preempt = CLIENT_PREEMPT + offset;
    let client_usage = CLIENT_USAGE + offset;
    let client_operand = CLIENT_OPERAND + offset;
    let policy = m5::queue::scheduling_policy(UAPI_PRIORITY).unwrap();
    let pointers = variant::V26B123.pointers;

    // Context::new: the scheduler page and the work-state head.
    let mut sched_bytes = vec![0u8; PGSZ];
    unsafe { (*(sched_bytes.as_mut_ptr() as *mut context::Scheduler)).init() };
    let work_head_va = work + (PGSZ + 0x400) as u64;
    let head = context::WorkHead { next: 0, previous: work_head_va, unk10: 0, unk14: 0 };

    // Graph::new: the queue record, pointer blocks and job-list head.
    let mut graph = vec![0u8; GRAPH_SIZE + PGSZ];
    let block = q::PointerBlock::new(&pointers).unwrap();
    graph[POINTERS..POINTERS + 0x80].copy_from_slice(bytes(&block));
    graph[CURSORS..CURSORS + 0x80].copy_from_slice(bytes(&block));
    let jobs = q::JobListHead::new(qgraph + JOBS as u64);
    graph[JOBS..JOBS + 16].copy_from_slice(bytes(&jobs));
    let record = m5::queue::QueueRecord::new(&q::QueueRecordArgs {
        pointers_va: qgraph + CURSORS as u64,
        items_va: qgraph + ITEMS as u64,
        job_list_va: work_head_va,
        scheduler_va: sched,
        owner_pid: OWNER_PID,
        policy,
    }).unwrap();
    graph[..0x80].copy_from_slice(bytes(&record));

    // install_m5: the installation's configuration, its item and its work slot.
    let config = q::QueueConfig::new(&q::QueueConfigArgs {
        target: q::QueueConfigTarget::Compute, kick_ring_va: kick_low,
        kick_ring_fw_va: kick_high, qid: qid, install: true,
        completion_seed: None, context_id: CONTEXT,
        free_list: q::FreeListBinding { va: 0, generation: u64::MAX, slot: u32::MAX },
        scheduler_va: sched, policy, qos_slot: qos,
        qos_update: true, owner_pid: OWNER_PID, context_update: false,
    }).unwrap();
    let start = 0u32;
    let producer = (start + 1) % q::ITEM_RING_ENTRIES;
    let slot = channels::WorkSlot::new(q::DataMaster::Compute, qgraph, qid,
        producer.try_into().unwrap(), true).unwrap();
    let channel = channels::work_ring_index(policy.priority(), q::DataMaster::Compute).unwrap();
    let board = &m5::initdata::J813_26B123;

    // The pool (freelist.rs Pages::m5, ComputePool::with_pages), J813 forms.
    m5::pool::select_render_pool(board);
    let geometry = m5::pool::PoolGeometry::g17s(8).map_err(|_| ()).unwrap();
    let tables = geometry.directory_bytes + geometry.freelist_bytes;
    let pool_size = tables + geometry.blocks * geometry.block_bytes();
    let blocks: Vec<u64> = (0..geometry.blocks)
        .map(|i| pool_low + (tables + i * geometry.block_bytes()) as u64).collect();
    let mut pool_tables = vec![0u8; tables];
    m5::pool::encode_directory(geometry, &blocks, &mut pool_tables[..geometry.directory_bytes]).map_err(|_| ()).unwrap();
    m5::pool::encode_freelist(geometry, &blocks, &mut pool_tables[geometry.directory_bytes..]).map_err(|_| ()).unwrap();
    let pool_slot = u16::from(qid) + 1;
    let layout = m5::pool::PoolLayout { geometry, directory: pool_low,
        freelist: pool_low + geometry.directory_bytes as u64, hardware_id: u32::from(pool_slot) };
    let mut pool_control_bytes = vec![0u8; PGSZ];
    m5::pool::encode_g17s_compute_state(layout, pool_state, &mut pool_control_bytes[..m5::pool::STATE_BYTES]).map_err(|_| ()).unwrap();
    let uma = m5::pool::initial_uma_descriptor(layout).map_err(|_| ()).unwrap();

    if second {
        let mut header = String::from("/* Generated by agx_compute --second-queue. Do not edit. */\n");
        writeln!(header, "#define AGX_Q_SECOND_OFFSET {offset:#x}ul").unwrap();
        writeln!(header, "#define AGX_Q_SECOND_ID {qid}").unwrap();
        writeln!(header, "#define AGX_Q_SECOND_QOS {qos}").unwrap();
        writeln!(header, "#define AGX_Q_SECOND_POOL_ROW {:#x}",
            usize::from(pool_slot) * m5::pool::J813_ROW_WORDS * 8).unwrap();
        array(&mut header, "agx_q2_work_head", bytes(&head));
        words(&mut header, "agx_q2_graph", &graph);
        array(&mut header, "agx_q2_install_config", bytes(&config));
        array(&mut header, "agx_q2_install_slot", bytes(&slot));
        writeln!(header, "static const uint64_t agx_q2_pool_row[] = {{").unwrap();
        for word in &uma[..m5::pool::J813_ROW_WORDS] {
            writeln!(header, "\t{word:#x}ul,").unwrap();
        }
        writeln!(header, "}};").unwrap();
        words(&mut header, "agx_q2_pool_tables", &pool_tables);
        words(&mut header, "agx_q2_pool_control", &pool_control_bytes);
        std::fs::write(out, header).unwrap();
        return;
    }

    // publish_with_native_waits, M5 and J813: kick `ordinal` of the queue, each published
    // after the previous one retired. Kick n has timestamp n + 1, record slot n % 32, its
    // own work-state word (identity.rs allocates 0x40, 0x41, ..) and three items.
    let operand = &c::OperandState::ONE_BY_TEN;
    let (identity, metadata) = m5::compute::completion_forms(board);
    let stamp_va = support + STAMP as u64;
    let mut ts = k::KickTimestamp::FIRST;
    let mut parent = k::KickTimestamp::ZERO;
    let mut kicks = String::new();
    let mut table = String::new();
    for ordinal in 0..KICKS {
        let first = ordinal == 0;
        let slot = ordinal as usize % RECORD_SLOTS;
        let word = WORK_WORD + ordinal;
        let counter_va = work + (PGSZ + (word as usize & 63) * 4) as u64;
        let node = context::WorkNode::new(counter_va, word).unwrap();
        let node_va = work + (word as u64 & 63) * 0x100;
        let desc_off = (ts.slot() % DESCRIPTORS * c::COMPUTE_DESCRIPTOR_SIZE) as u64;
        let (desc_high, desc_low) = (desc_high + desc_off, desc_low + desc_off);
        let parent_class = m5::compute::parent_dependency(board, true);
        let tuple = m5::compute::kick_tuple(board, parent_class);
        let timestamp_va = m5_timestamps + (slot * 16) as u64;
        let dargs = m5::compute::DescriptorArgs {
            registers: m5::compute::RegisterArgs {
                matrix_ops: false, scratch: m5::compute::ScratchRequest::NONE,
                intersection: m5::compute::IntersectionTables::NONE, auxiliary_allocation: 0,
                preempt_va: client_preempt, cdm_va: CDM_VA, operand_va: client_operand,
                usage_va: client_usage, free_list_slot: u32::from(pool_slot),
                context_id: CONTEXT, work_state: word,
                object_ids: 0x0000_0001_0000_0001, resource_policy: 0xf5_0040_0020,
                preempt_state_offset: tuple.preempt_state_offset,
                operand_region_bytes: operand.bank_bytes(), operand_aux_offset: operand.tail_offset(),
                operand_bytes: operand.size,
                resource_control: if board.j813_forms() { 0x0104_054b } else { 0x54b },
                dispatch_control: m5::compute::dispatch_control(board, tuple.dispatch_base),
                auxiliary_control: tuple.auxiliary_control,
            },
            common26_tail: board.graph.is_common26(),
            descriptor_va: desc_low,
            submit_sequence: if board.completion_inputs() { u64::from(ordinal) } else { 0 },
            work_state_va: node_va,
            cdm_end_va: CDM_VA + CDM_LEN - 4, stamp_va: [stamp_va, stamp_va + 8],
            stamp_value: crate::g17::fw::stamp_value(ts.get() as u32), qid: u32::from(qid),
            kick_timestamp: ts.get(),
            completion_ordinal: m5::compute::completion_ordinal(board, ordinal),
            status_va: [support + 0x310, support + 0x318], timestamp_va: [timestamp_va, timestamp_va + 8],
            shared_control_va: pool_control, event_metadata: metadata,
            usage_fw_va: usage, completion_identity: identity,
        };
        let mut descriptor = vec![0u8; m5::compute::DESCRIPTOR_PREFIX_BYTES];
        unsafe { (*(descriptor.as_mut_ptr() as *mut m5::compute::Descriptor)).write_zeroed(&dargs).unwrap() };
        let types = [parent_class];
        let kargs = k::KickArgs {
            qid: qid, timestamp: ts, parent, ancestor: None, barriers: &[],
            dependency_types: Some(&types[..]), descriptor_va: desc_high, queue_va: qgraph,
            qos: k::KickQos { slot: qos, class: c::COMPUTE_QOS_CLASS },
            mcache: c::ComputeDescriptor::mcache_table(desc_low, 0).unwrap(),
            event_mask: m5::compute::kick_event_mask(board, u32::from(CONTEXT)).unwrap(),
            register_arrays: m5::compute::bindings(desc_low, m5::compute::ScratchRequest::NONE, false).unwrap(),
            scs_enabled: false, compute_matrix: false, priority: policy.priority(),
        };
        let entry = k::KickEntry::new(&kargs).unwrap();
        // queue_config: a seed on the first kick; QoS and context updates only while the
        // identity differs from the last published one (unchanged after the first).
        let config = q::QueueConfig::new(&q::QueueConfigArgs {
            target: q::QueueConfigTarget::Compute, kick_ring_va: kick_low,
            kick_ring_fw_va: kick_high, qid: qid, install: false,
            completion_seed: first.then_some(0), context_id: CONTEXT,
            free_list: q::FreeListBinding { va: pool_control, generation: SCHEDULER_GENERATION,
                slot: u32::from(pool_slot) },
            scheduler_va: sched, policy, qos_slot: qos,
            qos_update: first, owner_pid: OWNER_PID, context_update: first,
        }).unwrap();
        let announce = q::KickAnnounce::new(qid, q::DataMaster::Compute, ts, policy.priority()).unwrap();
        // Items after the installation: configuration, descriptor (J813), announcement.
        let items_start = producer + 3 * ordinal;
        let items_end = (items_start + 3) % q::ITEM_RING_ENTRIES;
        let work_slot = channels::WorkSlot::new(q::DataMaster::Compute, qgraph, qid,
            items_end.try_into().unwrap(), false).unwrap();
        let n = ordinal;
        words(&mut kicks, &format!("agx_q_kick{n}_desc"), &descriptor);
        array(&mut kicks, &format!("agx_q_kick{n}_entry"), bytes(&entry));
        array(&mut kicks, &format!("agx_q_kick{n}_config"), bytes(&config));
        array(&mut kicks, &format!("agx_q_kick{n}_announce"), bytes(&announce));
        array(&mut kicks, &format!("agx_q_kick{n}_slot"), bytes(&work_slot));
        array(&mut kicks, &format!("agx_q_kick{n}_node"), bytes(&node));
        writeln!(table, "\t{{ {desc_high:#x}ul, {:#x}, agx_q_kick{n}_desc, nitems(agx_q_kick{n}_desc),\n\t  \
            {:#x}, agx_q_kick{n}_entry, {:#x}, agx_q_kick{n}_config, {:#x}, agx_q_kick{n}_announce,\n\t  \
            agx_q_kick{n}_slot, {:#x}, agx_q_kick{n}_node, {:#x}, {:#x}, {items_start}, {items_end} }},",
            desc_off, ts.entry_offset(), slot * CACHED_RECORD_STRIDE, slot * RECORD_STRIDE + ANNOUNCE,
            node_va - work, counter_va - work, dargs.stamp_value).unwrap();
        parent = ts;
        ts = ts.next();
    }
    let mut o = String::new();
    writeln!(o, "/* Generated by m1n1-env/tools/agx_graph (agx_compute) from Aurora's drm/asahi").unwrap();
    writeln!(o, " * g17/fw encoders: one M5 compute queue's installation (J813_26B123). Do not edit. */").unwrap();
    writeln!(o).unwrap();
    writeln!(o, "struct agx_queue_word {{ uint32_t off; uint32_t val; }};").unwrap();
    writeln!(o).unwrap();
    for (n, v) in [("SCHED", sched), ("WORK", work), ("QGRAPH", qgraph), ("KICK_HIGH", kick_high),
        ("KICK_LOW", kick_low), ("WORK_HEAD", work_head_va)] {
        writeln!(o, "#define\tAGX_Q_{n}_VA\t{v:#x}ul").unwrap();
    }
    for (n, v) in [("WORK_SIZE", 2 * PGSZ), ("QGRAPH_SIZE", GRAPH_SIZE + PGSZ),
        ("KICK_SIZE", crate::g17::fw::kick::KICK_RING_SIZE), ("CURSORS", CURSORS), ("ITEMS", ITEMS),
        ("CONFIG", CONFIG_AREA), ("PRODUCER", CURSORS + pointers.producer),
        ("ITEM_ENTRIES", q::ITEM_RING_ENTRIES as usize),
        ("WORK_RING", board.graph.work_ring_offsets[channel]),
        ("WORK_STATE", crate::g17::fw::initdata::work_state_offset(channel)),
        ("WORK_RING_SLOTS", channels::WORK_RING_SLOTS as usize)] {
        writeln!(o, "#define\tAGX_Q_{n}\t{v:#x}").unwrap();
    }
    for (n, v) in [("QID", u64::from(qid)), ("CONTEXT", u64::from(CONTEXT)),
        ("PRIORITY", u64::from(policy.priority())), ("INSTALL_END", u64::from(producer))] {
        writeln!(o, "#define\tAGX_Q_{n}\t{v}").unwrap();
    }
    for (n, v) in [("POOL_CONTROL", pool_control), ("POOL_STATE", pool_state), ("PREEMPT", preempt),
        ("USAGE", usage), ("SUPPORT", support), ("M5_TIMESTAMPS", m5_timestamps),
        ("RECORDS", records), ("CACHED_RECORDS", cached_records), ("DESC_HIGH", desc_high),
        ("DESC_LOW", desc_low), ("OPERAND_LOW", operand_low), ("POOL_LOW", pool_low),
        ("CLIENT_PREEMPT", client_preempt), ("CLIENT_USAGE", client_usage),
        ("CLIENT_OPERAND", client_operand), ("STAMP", stamp_va)] {
        writeln!(o, "#define\tAGX_Q_{n}_VA\t{v:#x}ul").unwrap();
    }
    for (n, v) in [("POOL_SIZE", pool_size), ("POOL_TABLES", tables), ("OPERAND_SIZE", operand.size),
        ("DESC_RING_SIZE", DESCRIPTORS * c::COMPUTE_DESCRIPTOR_SIZE),
        ("RECORDS_SIZE", RECORD_SLOTS * RECORD_STRIDE),
        ("CACHED_RECORDS_SIZE", RECORD_SLOTS * CACHED_RECORD_STRIDE),
        ("TIMESTAMPS_SIZE", PGSZ),
        ("POOL_ROW", usize::from(pool_slot) * m5::pool::J813_ROW_WORDS * 8),
        ("POOL_COMPLETED", m5::pool::completed_offset()), ("NODE_COMPLETED", 0xc)] {
        writeln!(o, "#define\tAGX_Q_{n}\t{v:#x}").unwrap();
    }
    for (n, v) in [("BOARD_CLUSTERS", u64::from(board.clusters)),
        ("BOARD_J813", u64::from(board.j813_forms())),
        ("BOARD_COMPLETION_INPUTS", u64::from(board.completion_inputs())),
        ("BOARD_G17D", u64::from(board.g17d_forms())),
        ("BOARD_COMMON26", u64::from(board.graph.is_common26())),
        ("OPERAND_BANK", u64::from(c::OperandState::ONE_BY_TEN.bank_bytes())),
        ("OPERAND_TAIL", u64::from(c::OperandState::ONE_BY_TEN.tail_offset())),
        ("POLICY", u64::from(policy.policy())),
        ("KICKS", u64::from(KICKS)), ("QOS", u64::from(qos)), ("QOS_CLASS", u64::from(policy.qos_class())),
        ("QOS_SHARE", u64::from(policy.qos_share()))] {
        writeln!(o, "#define\tAGX_Q_{n}\t{v:#x}").unwrap();
    }
    writeln!(o).unwrap();
    words(&mut o, "agx_q_sched", &sched_bytes);
    array(&mut o, "agx_q_work_head", bytes(&head));
    words(&mut o, "agx_q_graph", &graph);
    array(&mut o, "agx_q_install_config", bytes(&config));
    array(&mut o, "agx_q_install_slot", bytes(&slot));
    writeln!(o, "static const uint64_t agx_q_pool_row[{}] = {{", m5::pool::J813_ROW_WORDS).unwrap();
    for w in &uma[..m5::pool::J813_ROW_WORDS] { writeln!(o, "\t{w:#x}ul,").unwrap(); }
    writeln!(o, "}};").unwrap();
    words(&mut o, "agx_q_pool_tables", &pool_tables);
    words(&mut o, "agx_q_pool_control", &pool_control_bytes);
    o.push_str(&kicks);
    writeln!(o, "\n/* Kick n: descriptor (high VA, ring offset), kick entry offset, cached-record and\n \
        * record offsets, work slot, node and counter offsets in the work pages, the stamp that\n \
        * retires it, and its item range. */").unwrap();
    writeln!(o, "struct agx_q_kick {{\n\tuint64_t desc_va; uint32_t desc_off;\n\t\
        const struct agx_queue_word *desc; size_t ndesc;\n\tuint32_t entry_off; const uint8_t *entry;\n\t\
        uint32_t config_off; const uint8_t *config;\n\tuint32_t announce_off; const uint8_t *announce;\n\t\
        const uint8_t *slot;\n\tuint32_t node_off; const uint8_t *node; uint32_t counter_off;\n\t\
        uint32_t stamp; uint32_t items_start, items_end;\n}};").unwrap();
    writeln!(o, "static const struct agx_q_kick agx_q_kicks[] = {{\n{table}}};").unwrap();
    std::fs::write(&out, o).unwrap();
}
