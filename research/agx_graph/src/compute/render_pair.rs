// One M5 render pair from a captured drm_asahi_cmd_render (tools/agx_graph/capture.c output),
// through Aurora's encoders: command.rs's RenderPass mapping, render_resources.rs's plan,
// m5_render_submission.rs's controls and inputs (copied below, as that file needs the whole
// command module) and memory.rs write_m5_commands. The kernel-owned addresses are fixed test
// values; the header carries them and the expected storage for tools/agx_fw_test.
use crate::g17::fw::{
    compute::{IntersectionTables as G17pTables, ScratchRequest as G17pScratch},
    kick::KickTimestamp,
    m5::{self, render as cmd, render_assembly, render_registers as regs},
    render::{Deflake, RegisterPrograms, RenderArgs, RenderPass, RenderResources, RenderStage,
        UscProgram, ZlsSurface},
    render_rt::RayQueryStage,
    ObjectIds,
};
use crate::g17::render_resources::{M5Policy, Programs, StageScratch};
use kernel::prelude::*;
use std::collections::HashMap;
use std::fmt::Write as _;

const USC_BASE: u64 = 0x150_0000_0000;
const CONTEXT: u16 = 5;
const ORDINAL: u64 = 0;
const DESC_LOW: u64 = 0x80_0a00_0000;
const USAGE: u64 = 0xffff_fc22_0802_0000;

fn resources() -> RenderResources {
    RenderResources {
        context_id: CONTEXT,
        context_generation: 1,
        pb_slot: 0,
        free_list_slot: 129,
        free_list_control_va: 0xffff_fc22_080a_0000,
        kick_record_va: 0xffff_fc22_0802_c400,
        pb_va: 0xffff_fc22_0808_0000,
        scene_va: 0xffff_fc22_0808_4000,
        scene_end_va: 0xffff_fc22_0808_4400,
        pm_scratch: 0x400_0000,
        pm_metric: 0x10_0000_0000,
        tilemap_va: 0x10_0600_0000,
        layermeta_va: 0x10_0600_1000,
        heapmeta_va: 0x10_0600_1000,
        tpc_va: 0x10_0610_0000,
        tpc_size: 0x800,
        gtp_va: [0; 8],
        deflake_va: 0x10_0620_0000,
        ta_status_va: 0x10_0630_0000,
        mesh_storage: 0,
        fragment_status_va: 0x10_0630_0040,
        fragment_status_fw_va: 0,
        aux_fb_va: 0x10_0640_0000,
        timestamp_va: 0x10_0650_0000,
        timestamp_window: [0; 4],
        ta_ids: ObjectIds { predecessor: 0x10, current: 0x11 },
        fragment_ids: ObjectIds { predecessor: 0x10, current: 0x12 },
        unk_2104: 0,
        unk_210c: 0,
    }
}

fn stage(qid: u8, stamp: u64) -> RenderStage {
    RenderStage { qid, descriptor_va: DESC_LOW, state_word: 0x41, stamp_va: stamp,
        aux_stamp_va: stamp + 0x4000 }
}

/// m5_render_submission.rs controls, verbatim but for the board argument.
fn controls(pass: &RenderPass) -> regs::M5RenderControls {
    let stage = |resource_flags| regs::M5RenderStageControls {
        scs: StageScratch::NONE,
        resource_flags, resource_control: 0x200000001, ptc_max: 96, work_key: 0,
    };
    regs::M5RenderControls {
        board: &m5::initdata::J813_26B123,
        fragment_event_control: regs::fragment_event_control(true, 1),
        ta: stage(0x4054b), fragment: stage(0x104054b),
        ta_tile_control: 0x10c08860, ta_dispatch_control: 0x700,
        fragment_raster_control: 0x200000ff0200, fragment_tile_flags: 0x200003717f,
        store_pipeline_2_bind: pass.eot_rsrc_spec << 32,
        store_pipeline_2: pass.usc_base + u64::from(pass.eot_offset & !7),
        partial_store_pipeline_2_bind: pass.partial_eot_rsrc_spec << 32,
        partial_store_pipeline_2: pass.usc_base + u64::from(pass.partial_eot_offset & !7),
        partial_tile_flags: 0x200000,
        aux_fb_flags: 0x10c000 | u64::from(pass.few_primitives)
            | (u64::from(pass.depth_bias_is_int) << 18),
        aux_fb_control: 0x100000,
    }
}

/// m5_render_submission.rs inputs, verbatim.
fn inputs(args: &RenderArgs<'_>, usage: [u64; 2]) -> cmd::M5RenderCommandInputs {
    let r = args.resources;
    let mut fields = cmd::M5RenderCommandInputs::default();
    let token = m5::render_tail::context_token(u32::from(r.context_id),
        u64::from(r.context_generation)).unwrap();
    fields.ta.context_token = token;
    fields.fragment.context_token = token;
    fields.ta.resolved_tail_value = usage[0];
    fields.fragment.resolved_tail_value = Some(usage[1]);
    fields.scheduler_record = r.kick_record_va;
    fields.ta.shader_write_class = cmd::shader_write_class(args.pass.shader_writes_memory);
    fields.ta.sequence = args.ordinal * 2 + 1;
    fields.fragment.sequence = args.ordinal * 2;
    fields.fragment.pass = 1;
    fields.ta.predecessor_id = r.ta_ids.predecessor;
    fields.fragment.predecessor_id = r.fragment_ids.predecessor;
    fields.fragment.fragment_word_n = 1;
    fields.fragment.fragment_flag_c = 1;
    fields.fragment.binding_pairs[22][1] = 0x04040404;
    fields.fragment.empty_tile_flags = [0; 4];
    fields.ta.timestamp_va = r.timestamp_va;
    fields.ta.diagnostic_ta_timestamp_upper = r.timestamp_va + 8;
    fields.fragment.timestamp_va = [r.timestamp_va + 16, r.timestamp_va + 24];
    let stamp = (args.ordinal as u32).wrapping_add(1).wrapping_shl(8);
    fields.ta.linked_3d = cmd::M5TaLinked3d {
        queue_index: u32::from(args.fragment.qid), stamp, ..Default::default()
    };
    let completion = |stage: &RenderStage, key| cmd::M5StageCompletion {
        stamp_addresses: [stage.stamp_va, stage.aux_stamp_va], stamp,
        queue_index: u32::from(stage.qid), ordinal: args.ordinal as u32,
        key, ..Default::default()
    };
    fields.ta.completion = completion(&args.ta, u64::from(r.ta_ids.current));
    fields.fragment.completion = completion(&args.fragment, u64::from(r.fragment_ids.current));
    fields.ta.pb_slot = r.pb_slot;
    fields.ta.pb_state = r.pb_va;
    fields.fragment.pm_state = r.pb_va;
    fields.ta.pm_scene = r.scene_va;
    fields.fragment.pm_scene = r.scene_va;
    fields.ta.scene_end_va = r.scene_end_va;
    fields.fragment.scene_end_va = r.scene_end_va;
    fields.ta.uma_state = r.free_list_control_va;
    fields.fragment.uma_state = r.free_list_control_va;
    fields.ta.tail_flag = 1;
    fields.fragment.tail_flag = 1;
    fields
}

fn parse(path: &str) -> (HashMap<String, u64>, Vec<u8>) {
    let text = std::fs::read_to_string(path).unwrap();
    let mut keys = HashMap::new();
    let mut programs = Vec::new();
    for line in text.lines() {
        let words: Vec<&str> = line.split_whitespace().collect();
        let num = |w: &str| if let Some(h) = w.strip_prefix("0x") {
            u64::from_str_radix(h, 16).unwrap() } else { w.parse::<u64>().unwrap() };
        match words.as_slice() {
            ["program", rest @ ..] => {
                let v: Vec<u64> = rest.iter().map(|w| num(w)).collect();
                let mut e = kernel::uapi::drm_asahi_render_program_v2::default();
                (e.legacy.stage, e.legacy.primary_bytes, e.legacy.secondary_bytes) =
                    (v[0] as u32, v[1] as u32, v[2] as u32);
                (e.legacy.linked_bytes, e.legacy.minimum_primary_bytes) = (v[3] as u32, v[4] as u32);
                (e.legacy.auxiliary_count, e.legacy.threadgroup_bytes) = (v[5] as u32, v[6] as u32);
                (e.legacy.imageblock_bytes, e.legacy.multisample_bytes) = (v[7] as u32, v[8] as u32);
                e.legacy.flags = v[9] as u32;
                (e.threads, e.usage_flags, e.scs_layout) = (v[10] as u32, v[11] as u32, v[12]);
                e.auxiliary_allocation = v[13] as u32;
                (e.intersection_pool, e.intersection_pool_bytes) = (v[14], v[15]);
                (e.intersection_first, e.intersection_count) = (v[16] as u32, v[17] as u32);
                (e.intersection_default_program, e.intersection_default_control) = (v[18], v[19]);
                programs.extend_from_slice(super::dump::bytes(&e));
            }
            [key, value] if !key.starts_with("command") => {
                keys.insert(key.to_string(), num(value));
            }
            _ => {}
        }
    }
    (keys, programs)
}

/// Variants of the captured pass: (name, keys overridden). Each must be one Aurora admits.
const VARIANTS: &[(&str, &[(&str, u64)])] = &[
    ("captured", &[]),
    ("depth", &[("zls_ctrl", (1 << 15) | (1 << 19)), ("depth.base", 0x5c_0000_0000),
        ("depth.stride", 0x100), ("isp_zls_pixels", 0x3f003f)]),
    ("depth-stencil", &[("zls_ctrl", (1 << 15) | (1 << 19) | (1 << 14) | (1 << 18)),
        ("depth.base", 0x5c_0000_0000), ("depth.stride", 0x100),
        ("stencil.base", 0x5c_0010_0000), ("stencil.stride", 0x40), ("isp_zls_pixels", 0x3f003f),
        ("isp_bgobjvals", 0x3ff)]),
    ("depth-clear", &[("zls_ctrl", 1 << 19), ("depth.base", 0x5c_0000_0000),
        ("depth.stride", 0x100), ("isp_zls_pixels", 0x3f003f), ("isp_bgobjdepth", 0)]),
    ("msaa4", &[("samples", 4), ("utile_width_px", 16), ("utile_height_px", 16),
        ("sample_size_B", 16), ("ppp_multisamplectl", 0x8899aabb)]),
    ("msaa2-depth", &[("samples", 2), ("utile_width_px", 32), ("utile_height_px", 16),
        ("zls_ctrl", (1 << 15) | (1 << 19)), ("depth.base", 0x5c_0000_0000),
        ("depth.stride", 0x200), ("isp_zls_pixels", 0x3f003f)]),
    ("layered", &[("layers", 4)]),
    ("hd-skip-empty", &[("width_px", 1920), ("height_px", 1080), ("utile_width_px", 32),
        ("utile_height_px", 16), ("flags", 0x10)]),
    ("dbias-int", &[("flags", 0x12 | (1 << 18))]),
];

pub(super) fn write_header(output: &std::path::Path, capture: &str) {
    let (captured, program_bytes) = parse(capture);
    m5::render::shader_write_class(false);
    let programs = Programs::parse_v2(&program_bytes).expect("render programs");
    let mut masks = KVec::new();
    masks.push(0x3ff, GFP_KERNEL).unwrap();
    let id = crate::regs::G17Id { num_clusters: 1, num_cores: 10, core_masks: masks };
    let policy = M5Policy::new(&id).expect("policy");
    let priority = m5::queue::scheduling_policy(1).unwrap().priority();
    let plan = policy.plan(&programs, priority).expect("plan");
    let stages = plan.stages.unwrap();

    let mut h = String::from("/* Generated by agx_compute --render-pair. Do not edit. */\n");
    writeln!(h, "#define RP_DESC_LOW {DESC_LOW:#x}ull\n#define RP_USAGE {USAGE:#x}ull").unwrap();
    writeln!(h, "struct rp_case {{ const char *name; struct agx_render_pass pass;\n\
        \tuint64_t flags[2]; uint32_t ptc[2]; uint8_t mesh_class; uint64_t rce[2][4];\n\
        \tuint16_t counts[5]; const struct agx_queue_word *words; unsigned nwords; }};").unwrap();
    let mut entries = String::new();
    for (index, (name, overrides)) in VARIANTS.iter().enumerate() {
        let mut k = captured.clone();
        for (key, value) in overrides.iter() { k.insert(key.to_string(), *value); }
        let g = |name: &str| *k.get(name).unwrap_or_else(|| panic!("capture lacks {name}"));
        let flags = g("flags") as u32;
        let surface = |p: &str| ZlsSurface { va: g(&format!("{p}.base")),
            compression_va: g(&format!("{p}.comp_base")), stride: g(&format!("{p}.stride")),
            compression_stride: g(&format!("{p}.comp_stride")) };
        let spec = |lo: &str, hi: &str| g(lo) | (g(hi) << 32);
        let pass = RenderPass {
            width: g("width_px") as u32, height: g("height_px") as u32, layers: g("layers") as u16,
            utile_width: g("utile_width_px") as u8, utile_height: g("utile_height_px") as u8,
            samples_log2: (g("samples") as u32).trailing_zeros() as u8,
            sample_size: g("sample_size_B") as u8,
            process_empty_tiles: flags & (1 << 1) != 0,
            msaa_control: g("ppp_multisamplectl"), ppp_control: g("ppp_ctrl"),
            vdm_va: g("vdm_ctrl_stream_base"), scissor_va: g("isp_scissor_base"),
            depth_bias_va: g("isp_dbias_base"), depth_bias_is_int: flags & (1 << 18) != 0,
            few_primitives: false, mesh_output: flags & (1 << 26) != 0,
            fragment_barriers: flags & (1 << 20) != 0, stage_prefixes: flags & (1 << 23) != 0,
            whole_attachments: flags & (1 << 24) != 0, shader_writes_memory: flags & (1 << 21) != 0,
            occlusion_query_va: g("isp_oclqry_base"), sampler_heap_va: g("sampler_heap"),
            sampler_count: g("sampler_count") as u32, zls_control: g("zls_ctrl"),
            depth_dimensions: g("isp_zls_pixels"), depth: surface("depth"), stencil: surface("stencil"),
            depth_clear: g("isp_bgobjdepth") as u32, stencil_clear: g("isp_bgobjvals") as u32,
            merge_upper_x: g("isp_merge_upper_x") as u32, merge_upper_y: g("isp_merge_upper_y") as u32,
            usc_base: USC_BASE,
            bg: UscProgram { offset: g("bg.usc") as u32, rsrc_spec: spec("bg.rsrc_spec", "bg_rsrc_spec_hi") },
            partial_bg: UscProgram { offset: g("partial_bg.usc") as u32,
                rsrc_spec: spec("partial_bg.rsrc_spec", "bg_partial_rsrc_spec_hi") },
            eot_offset: g("eot.usc") as u32, eot_rsrc_spec: spec("eot.rsrc_spec", "bg_eot_rsrc_spec_hi"),
            partial_eot_offset: g("partial_eot.usc") as u32,
            partial_eot_rsrc_spec: spec("partial_eot.rsrc_spec", "bg_eot_partial_rsrc_spec_hi"),
            rsrc_spec_hi: flags & (1 << 4) != 0,
        };
        let r = resources();
        let none = RayQueryStage { intersection: G17pTables::NONE,
            scratch: G17pScratch::new(0).unwrap() };
        let args = RenderArgs {
            pass: &pass, ray_query: [none; 2], resources: &r, ordinal: ORDINAL, pair_idle: true,
            ta: stage(0, 0xffff_fc20_0000_3000), fragment: stage(1, 0xffff_fc20_0000_3004),
            programs: RegisterPrograms::V25G83, ta_mode_1: false, deflake: Deflake::ONE_CLUSTER,
        };
        let mut c = controls(&pass);
        c.ta.scs = stages[0].scs;
        c.fragment.scs = stages[1].scs;
        c.ta.resource_flags = stages[0].resource_flags;
        c.ta.ptc_max = stages[0].ptc_max;
        c.fragment.resource_flags = stages[1].resource_flags;
        c.fragment.ptc_max = stages[1].ptc_max;
        let mut i = inputs(&args, [USAGE, USAGE + 0x40]);
        i.ta.shifted_usage_hint = cmd::mesh_class_usage_hint(programs.mesh_class());
        regs::apply_pass(&args, &c, &mut i).unwrap_or_else(|e| panic!("{name}: apply_pass {e:?}"));
        let extra = regs::TaExtra { gtp1: 0, gtp2: 0, gtp4: 0, gtp5: 0, gtp6: 0, gtp7: 0,
            segment_control: 1, segment_index: 0, min_free_tvb_pages: 0x30, scs_bracket: 0,
            matrix_bracket: 0, j813: false };
        // SAFETY: Workspace is Zeroable (integer storage only).
        let workspace = unsafe {
            let layout = std::alloc::Layout::new::<regs::Workspace>();
            &mut *(std::alloc::alloc_zeroed(layout) as *mut regs::Workspace)
        };
        let mut storage = vec![0u8; render_assembly::COMMAND_STORAGE_BYTES];
        let encoded = render_assembly::encode_into(&mut storage, DESC_LOW, &args, &c, extra,
            regs::FragmentDispatch { words: [0; 2] }, &i, workspace)
            .unwrap_or_else(|e| panic!("{name}: encode {e:?}"));
        render_assembly::bind_work_slot(&mut storage, 0).unwrap();
        render_assembly::link_completions(&mut storage,
            [KickTimestamp::FIRST, KickTimestamp::FIRST], 1, false).unwrap();
        super::dump::words(&mut h, &format!("rp_words_{index}"), &storage);

        let p = &pass;
        let z = |s: &ZlsSurface| format!("{{ {:#x}ull, {:#x}ull, {:#x}ull, {:#x}ull }}",
            s.va, s.compression_va, s.stride, s.compression_stride);
        write!(entries, "\t{{ \"{name}\", {{ .width = {}, .height = {}, .layers = {}, \
            .utile_width = {}, .utile_height = {}, .samples_log2 = {}, .sample_size = {}, \
            .process_empty_tiles = {}, .msaa_control = {:#x}ull, .ppp_control = {:#x}ull, \
            .vdm_va = {:#x}ull, .scissor_va = {:#x}ull, .depth_bias_va = {:#x}ull, \
            .depth_bias_is_int = {}, .shader_writes_memory = {}, .occlusion_query_va = {:#x}ull, \
            .zls_control = {:#x}ull, .depth_dimensions = {:#x}ull, .depth = {}, .stencil = {}, \
            .depth_clear = {:#x}, .stencil_clear = {:#x}, .merge_upper_x = {:#x}, \
            .merge_upper_y = {:#x}, .usc_base = {:#x}ull, .bg_offset = {:#x}, \
            .bg_rsrc_spec = {:#x}ull, .partial_bg_offset = {:#x}, .partial_bg_rsrc_spec = {:#x}ull, \
            .eot_offset = {:#x}, .eot_rsrc_spec = {:#x}ull, .partial_eot_offset = {:#x}, \
            .partial_eot_rsrc_spec = {:#x}ull, .rsrc_spec_hi = {} }},\n\t  ",
            p.width, p.height, p.layers, p.utile_width, p.utile_height, p.samples_log2,
            p.sample_size, p.process_empty_tiles, p.msaa_control, p.ppp_control, p.vdm_va,
            p.scissor_va, p.depth_bias_va, p.depth_bias_is_int, p.shader_writes_memory,
            p.occlusion_query_va, p.zls_control, p.depth_dimensions, z(&p.depth), z(&p.stencil),
            p.depth_clear, p.stencil_clear, p.merge_upper_x, p.merge_upper_y, p.usc_base,
            p.bg.offset, p.bg.rsrc_spec, p.partial_bg.offset, p.partial_bg.rsrc_spec,
            p.eot_offset, p.eot_rsrc_spec, p.partial_eot_offset, p.partial_eot_rsrc_spec,
            p.rsrc_spec_hi).unwrap();
        let rce: Vec<String> = encoded.rce.iter().map(|words| {
            let w: Vec<String> = words.iter().map(|b| format!("{:#x}ull",
                b.map_or(0, |b| unsafe { core::mem::transmute::<_, u64>(b) }))).collect();
            format!("{{ {} }}", w.join(", "))
        }).collect();
        writeln!(entries, "{{ {:#x}ull, {:#x}ull }}, {{ {:#x}, {:#x} }}, {}, {{ {} }},\n\t  \
            {{ {} }}, rp_words_{index}, sizeof(rp_words_{index}) / sizeof(rp_words_{index}[0]) }},",
            stages[0].resource_flags, stages[1].resource_flags, stages[0].ptc_max,
            stages[1].ptc_max, programs.mesh_class(), rce.join(", "),
            encoded.register_counts.map(|c| c.to_string()).join(", ")).unwrap();
    }
    writeln!(h, "static const struct rp_case rp_cases[] = {{\n{entries}}};").unwrap();
    plan_cases(&mut h, &policy, &program_bytes);
    std::fs::write(output, h).unwrap();
}

/// render_resources.rs M5Policy::plan on the captured programs and on synthetic ones, with
/// the stage plans it returns, for agx_m5_render_plan.
fn plan_cases(h: &mut String, policy: &M5Policy, captured: &[u8]) {
    use kernel::uapi::{DRM_ASAHI_RENDER_PROGRAM_MESH, DRM_ASAHI_RENDER_PROGRAM_OBJECT,
        DRM_ASAHI_RENDER_PROGRAM_TASK};
    type Legacy = kernel::uapi::drm_asahi_render_program;
    type P = kernel::uapi::drm_asahi_render_program_v2;
    let plain = |legacy| P { legacy, ..Default::default() };
    let v = |primary, secondary, linked, minimum| plain(Legacy { stage: 0, primary_bytes: primary,
        secondary_bytes: secondary, linked_bytes: linked, minimum_primary_bytes: minimum,
        ..Default::default() });
    let f = |primary, secondary, aux, tg, ib, ms| plain(Legacy { stage: 1, primary_bytes: primary,
        secondary_bytes: secondary, auxiliary_count: aux, threadgroup_bytes: tg,
        imageblock_bytes: ib, multisample_bytes: ms, ..Default::default() });
    let mut cases: Vec<(u8, Vec<P>)> = Vec::new();
    let stride = core::mem::size_of::<kernel::uapi::drm_asahi_render_program_v2>();
    let mut capture = Vec::new();
    for chunk in captured.chunks(stride) {
        // SAFETY: chunks are complete records of plain integers.
        assert_eq!(chunk.len(), stride);
        capture.push(unsafe { core::ptr::read_unaligned(chunk.as_ptr().cast::<P>()) });
    }
    for priority in [0u8, 1, 3] { cases.push((priority, capture.clone())); }
    cases.push((1, vec![v(0x800, 0x40, 0x100, 0)]));
    cases.push((1, vec![v(0x20, 0, 0, 0x4000), f(0x10, 0x8, 4, 0, 0x2000, 0)]));
    cases.push((1, vec![f(0x9000, 0x1000, 0x200, 0x8000, 0x12000, 0x4000)]));
    cases.push((0, vec![v(0x3000, 0x300, 0x40, 0), f(0x200, 0x40, 1, 0x1000, 0x400, 0x800),
        f(0x4000, 0, 0, 0, 0x30000, 0)]));
    cases.push((2, vec![f(0, 0, 0, 0, 0, 0)]));
    let mesh = |usage_flags, threads, threadgroup_bytes| P {
        legacy: Legacy { primary_bytes: 0x800, secondary_bytes: 0x40,
            threadgroup_bytes, ..Default::default() },
        usage_flags, threads, ..Default::default()
    };
    cases.push((0, vec![mesh(DRM_ASAHI_RENDER_PROGRAM_MESH, 32, 0)]));
    cases.push((1, vec![mesh(DRM_ASAHI_RENDER_PROGRAM_MESH, 128, 24 * 1024),
        f(0x10, 0x8, 4, 0, 0x2000, 0)]));
    cases.push((3, vec![mesh(DRM_ASAHI_RENDER_PROGRAM_OBJECT | DRM_ASAHI_RENDER_PROGRAM_TASK,
        256, 114688), mesh(DRM_ASAHI_RENDER_PROGRAM_MESH, 64, 4097)]));
    cases.push((1, vec![mesh(DRM_ASAHI_RENDER_PROGRAM_MESH, 3073, 0)]));
    cases.push((1, vec![mesh(DRM_ASAHI_RENDER_PROGRAM_MESH, 32, 114689)]));
    writeln!(h, "struct rp_plan_case {{ uint8_t priority; unsigned n; struct agx_render_program p[4];\n\
        \tuint64_t flags[2]; uint32_t ptc[2]; bool valid; }};").unwrap();
    writeln!(h, "static const struct rp_plan_case rp_plan_cases[] = {{").unwrap();
    for (priority, programs) in &cases {
        // SAFETY: the C-layout record has no padding and every field is initialized.
        let bytes = unsafe { core::slice::from_raw_parts(programs.as_ptr().cast::<u8>(),
            programs.len() * stride) };
        let programs_v = Programs::parse_v2(bytes).expect("programs");
        let plan = policy.plan(&programs_v, *priority);
        write!(h, "\t{{ {priority}, {}, {{", programs.len()).unwrap();
        for program in programs {
            let e = program.legacy;
            write!(h, " {{ {}, {:#x}, {:#x}, {:#x}, {:#x}, {:#x}, {:#x}, {:#x}, {:#x}, {} }},", e.stage,
                e.primary_bytes, e.secondary_bytes, e.linked_bytes, e.minimum_primary_bytes,
                e.auxiliary_count, e.threadgroup_bytes, e.imageblock_bytes,
                e.multisample_bytes, program.threads).unwrap();
        }
        if let Ok(plan) = plan {
            let st = plan.stages.unwrap();
            writeln!(h, " }}, {{ {:#x}ull, {:#x}ull }}, {{ {:#x}, {:#x} }}, true }},",
                st[0].resource_flags, st[1].resource_flags, st[0].ptc_max, st[1].ptc_max).unwrap();
        } else {
            writeln!(h, " }}, {{ 0 }}, {{ 0 }}, false }},").unwrap();
        }
    }
    writeln!(h, "}};").unwrap();
}
