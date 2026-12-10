#include <errno.h>
/* Check apple_agx_render.c against Aurora's Rust on one captured render (render_pair.h). */
#include <stdio.h>
#include <string.h>

#include "apple_agx_render.h"

struct agx_queue_word { uint32_t off, value; };
#include "render_pair.h"

static unsigned
check_case(const struct rp_case *rc)
{
	static uint8_t storage[AGX_M5_RENDER_STORAGE_BYTES], want[sizeof(storage)];
	const struct agx_board board = { .clusters = 1, .j813_forms = true,
	    .completion_inputs = true, .common26 = true };
	/* render_pair.rs resources() */
	const struct agx_render_resources r = {
		.context_id = 5, .context_generation = 1, .pb_slot = 0,
		.free_list_slot = 129, .free_list_control_va = 0xfffffc22080a0000ull,
		.kick_record_va = 0xfffffc220802c400ull, .pb_va = 0xfffffc2208080000ull,
		.scene_va = 0xfffffc2208084000ull, .scene_end_va = 0xfffffc2208084400ull,
		.pm_scratch = 0x4000000, .pm_metric = 0x1000000000ull,
		.tilemap_va = 0x1006000000ull, .layermeta_va = 0x1006001000ull,
		.heapmeta_va = 0x1006001000ull, .tpc_va = 0x1006100000ull,
		.tpc_size = 0x800, .deflake_va = 0x1006200000ull,
		.ta_status_va = 0x1006300000ull, .fragment_status_va = 0x1006300040ull,
		.aux_fb_va = 0x1006400000ull, .timestamp_va = 0x1006500000ull,
		.ta_ids = { 0x10, 0x11 }, .fragment_ids = { 0x10, 0x12 },
	};
	struct agx_render_args a = {
		.board = &board, .pass = &rc->pass, .resources = &r, .ordinal = 0,
		.ta = { 0, RP_DESC_LOW, 0x41, 0xfffffc2000003000ull, 0xfffffc2000007000ull },
		.fragment = { 1, RP_DESC_LOW, 0x41, 0xfffffc2000003004ull, 0xfffffc2000007004ull },
		.has_stages = true, .mesh_class = rc->mesh_class,
		.usage = { RP_USAGE, RP_USAGE + 0x40 },
	};
	const uint64_t kicks[2] = { 1, 1 };
	struct agx_m5_render_encoded e;
	unsigned i, bad = 0;
	int error;

	for (i = 0; i < 2; i++) {
		a.stages[i].resource_flags = rc->flags[i];
		a.stages[i].ptc_max = rc->ptc[i];
	}
	memset(storage, 0, sizeof(storage));
	memset(want, 0, sizeof(want));
	if ((error = agx_m5_render_encode(storage, RP_DESC_LOW, &a, &e)) != 0 ||
	    (error = agx_m5_render_bind_work_slot(storage, 0)) != 0) {
		printf("render %s: encode failed: %d\n", rc->name, error);
		return (1);
	}
	agx_m5_render_link_completions(storage, kicks, 1, false);
	for (i = 0; i < rc->nwords; i++)
		memcpy(want + rc->words[i].off, &rc->words[i].value, 4);
	for (i = 0; i < sizeof(storage); i += 4) {
		uint32_t got, exp;

		memcpy(&got, storage + i, 4);
		memcpy(&exp, want + i, 4);
		if (got != exp && bad++ < 20)
			printf("render %s: %s +%#06x: C %#010x Rust %#010x\n", rc->name,
			    i < 0x4000 ? "ta" : "3d", i & 0x3fff, got, exp);
	}
	if (memcmp(e.rce, rc->rce, sizeof(rc->rce)) != 0) {
		bad++;
		printf("render %s: register-array bindings differ\n", rc->name);
	}
	for (i = 0; i < 5; i++)
		if (e.register_counts[i] != rc->counts[i]) {
			bad++;
			printf("render %s: count %u: C %u Rust %u\n", rc->name, i,
			    e.register_counts[i], rc->counts[i]);
		}
	return (bad);
}

int
main(void)
{
	unsigned i, bad = 0;
	int error;

	for (i = 0; i < sizeof(rp_cases) / sizeof(rp_cases[0]); i++)
		bad += check_case(&rp_cases[i]);
	printf("render: %u pass variants\n", i);
	for (i = 0; i < sizeof(rp_plan_cases) / sizeof(rp_plan_cases[0]); i++) {
		const struct rp_plan_case *pc = &rp_plan_cases[i];
		const uint32_t masks[1] = { 0x3ff };
		struct agx_stage_plan st[2] = { 0 };

		error = agx_m5_render_plan(masks, 1, 10, pc->priority, pc->p, pc->n, st);
		if (pc->valid ? (error != 0 || st[0].resource_flags != pc->flags[0] ||
		    st[1].resource_flags != pc->flags[1] || st[0].ptc_max != pc->ptc[0] ||
		    st[1].ptc_max != pc->ptc[1]) : error != EINVAL) {
			bad++;
			printf("render: plan %u: error %d, C %#llx/%#x %#llx/%#x, Rust "
			    "%#llx/%#x %#llx/%#x\n", i, error,
			    (unsigned long long)st[0].resource_flags, st[0].ptc_max,
			    (unsigned long long)st[1].resource_flags, st[1].ptc_max,
			    (unsigned long long)pc->flags[0], pc->ptc[0],
			    (unsigned long long)pc->flags[1], pc->ptc[1]);
		}
	}
	printf("render: %u resource plans\n", i);
	printf("render pair %s: %u differences\n", bad ? "FAIL" : "PASS", bad);
	return (bad != 0);
}
