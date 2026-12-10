/*
 * Reassemble one render submission that agxdrm logged ("agxdrm: render cap
 * S.I ...") from a serial log and print its render command and render
 * program records as "key value" lines for agx_compute --render-pair.
 * Layouts come from the UAPI header that Aurora Mesa and agxdrm share.
 *
 * usage: capture <serial log> [sequence]
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "asahi_drm.h"

#define MAX_COMMANDS 16

struct command {
	unsigned type, size;
	uint8_t bytes[0x10000];
};

static struct command commands[MAX_COMMANDS];

#define FIELD(c, f) printf("%s %#llx\n", #f, (unsigned long long)(c)->f)

static void
print_render(const struct drm_asahi_cmd_render *c)
{
	FIELD(c, flags);
	FIELD(c, isp_zls_pixels);
	FIELD(c, vdm_ctrl_stream_base);
	FIELD(c, isp_scissor_base);
	FIELD(c, isp_dbias_base);
	FIELD(c, isp_oclqry_base);
	FIELD(c, depth.base);
	FIELD(c, depth.comp_base);
	FIELD(c, depth.stride);
	FIELD(c, depth.comp_stride);
	FIELD(c, stencil.base);
	FIELD(c, stencil.comp_base);
	FIELD(c, stencil.stride);
	FIELD(c, stencil.comp_stride);
	FIELD(c, zls_ctrl);
	FIELD(c, ppp_multisamplectl);
	FIELD(c, sampler_heap);
	FIELD(c, ppp_ctrl);
	FIELD(c, width_px);
	FIELD(c, height_px);
	FIELD(c, layers);
	FIELD(c, sampler_count);
	FIELD(c, utile_width_px);
	FIELD(c, utile_height_px);
	FIELD(c, samples);
	FIELD(c, sample_size_B);
	FIELD(c, isp_merge_upper_x);
	FIELD(c, isp_merge_upper_y);
	FIELD(c, bg.usc);
	FIELD(c, bg.rsrc_spec);
	FIELD(c, eot.usc);
	FIELD(c, eot.rsrc_spec);
	FIELD(c, partial_bg.usc);
	FIELD(c, partial_bg.rsrc_spec);
	FIELD(c, partial_eot.usc);
	FIELD(c, partial_eot.rsrc_spec);
	FIELD(c, isp_bgobjdepth);
	FIELD(c, isp_bgobjvals);
	FIELD(c, bg_eot_rsrc_spec_hi);
	FIELD(c, bg_eot_partial_rsrc_spec_hi);
	FIELD(c, bg_rsrc_spec_hi);
	FIELD(c, bg_partial_rsrc_spec_hi);
}

static void
print_programs(const uint8_t *b, unsigned size)
{
	const unsigned stride = sizeof(struct drm_asahi_render_program_v2);
	unsigned i;

	printf("programs %u\n", size / stride);
	for (i = 0; i + stride <= size; i += stride) {
		struct drm_asahi_render_program_v2 p;

		memcpy(&p, b + i, stride);
		printf("program %u %u %u %u %u %u %u %u %u %#x %u %#x %#llx %u "
		    "%#llx %#llx %u %u %#llx %#llx\n", p.legacy.stage,
		    p.legacy.primary_bytes, p.legacy.secondary_bytes,
		    p.legacy.linked_bytes, p.legacy.minimum_primary_bytes,
		    p.legacy.auxiliary_count, p.legacy.threadgroup_bytes,
		    p.legacy.imageblock_bytes, p.legacy.multisample_bytes,
		    p.legacy.flags, p.threads, p.usage_flags,
		    (unsigned long long)p.scs_layout, p.auxiliary_allocation,
		    (unsigned long long)p.intersection_pool,
		    (unsigned long long)p.intersection_pool_bytes,
		    p.intersection_first, p.intersection_count,
		    (unsigned long long)p.intersection_default_program,
		    (unsigned long long)p.intersection_default_control);
	}
}

int
main(int argc, char **argv)
{
	char line[1024];
	unsigned want, n = 0, i;
	FILE *f;

	if (argc < 2 || (f = fopen(argv[1], "r")) == NULL) {
		fprintf(stderr, "usage: capture <serial log> [sequence]\n");
		return (1);
	}
	want = argc > 2 ? strtoul(argv[2], NULL, 0) : 0;
	while (fgets(line, sizeof(line), f) != NULL) {
		const char *p = strstr(line, "agxdrm: render cap ");
		unsigned seq, index, type, size, off, vdm, cdm;
		uint32_t w[8];
		int k;

		if (p == NULL)
			continue;
		p += strlen("agxdrm: render cap ");
		if (sscanf(p, "%u.%u type %u size %u vdm %u cdm %u", &seq,
		    &index, &type, &size, &vdm, &cdm) == 6) {
			if (seq != want || index >= MAX_COMMANDS)
				continue;
			commands[index].type = type;
			commands[index].size = size;
			if (index + 1 > n)
				n = index + 1;
			printf("command %u type %u size %u vdm_barrier %u "
			    "cdm_barrier %u\n", index, type, size, vdm, cdm);
			continue;
		}
		k = sscanf(p, "%u.%u +%x: %x %x %x %x %x %x %x %x", &seq,
		    &index, &off, &w[0], &w[1], &w[2], &w[3], &w[4], &w[5],
		    &w[6], &w[7]);
		if (k < 4 || seq != want || index >= MAX_COMMANDS ||
		    off + 32 > sizeof(commands[index].bytes))
			continue;
		memcpy(commands[index].bytes + off, w, (k - 3) * 4);
	}
	fclose(f);
	for (i = 0; i < n; i++) {
		struct command *c = &commands[i];

		if (c->type == DRM_ASAHI_CMD_RENDER) {
			struct drm_asahi_cmd_render r;

			memset(&r, 0, sizeof(r));
			memcpy(&r, c->bytes, c->size < sizeof(r) ? c->size : sizeof(r));
			print_render(&r);
		} else if (c->type == DRM_ASAHI_SET_RENDER_RESOURCES_V2)
			print_programs(c->bytes, c->size);
	}
	return (n == 0);
}
