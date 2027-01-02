/*
 * Copyright 2026 the m5-metal authors
 * SPDX-License-Identifier: MIT
 *
 * agx_metal_compile: one Metal function (an AIR module) to M5 machine code.
 * air_to_nir (src/compiler/air), the argument-table binding
 * (agx_metal_lower_bindings), Honeykrisp's M5 lowering for the stage, and
 * agx_compile_shader_nir for the M5's GPU (G17G).
 *
 * Vertex and fragment functions compile as Honeykrisp's M5 main parts: the
 * vertex attributes from a prolog, the colour outputs to an epilog, so
 * neither depends on the pipeline's vertex descriptor or attachment formats.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agx_compile.h"
#include "agx_debug.h"
#include "agx_metal.h"
#include "agx_nir.h"
#include "nir_builder.h"
#include "aurora/lib/agx_chip.h"
#include "aurora/lib/agx_linker.h"
#include "aurora/lib/agx_tilebuffer.h"
#include "aurora/lib/agx_uvs.h"
#include "compiler/air/nir_air.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "util/bitset.h"
#include "util/ralloc.h"

#define CHIP AGX_CHIP_G17G /* the M5's GPU */

/* hk_shader.c glsl_type_size: I/O counted in vec4 slots */
static unsigned
io_type_size(const struct glsl_type *type, bool bindless)
{
   return glsl_count_attribute_slots(type, false);
}

static enum agx_metal_status
fail(void *memctx, const char **why, const char *step, const char *detail)
{
   *why = ralloc_asprintf(memctx, "%s: %s", step, detail ? detail : "?");
   return AGX_METAL_FAIL;
}

struct agx_tilebuffer_layout
agx_metal_tilebuffer_layout(const enum pipe_format *formats, unsigned samples)
{
   /* the colour targets: up to the last one given */
   unsigned nr_targets = 0;
   for (unsigned rt = 0; rt < AGX_MAX_RENDER_TARGETS; ++rt) {
      if (formats[rt] != PIPE_FORMAT_NONE)
         nr_targets = rt + 1;
   }
   return agx_build_tilebuffer_layout_resident(formats, nr_targets, samples, false,
                                               AGX_MAX_RENDER_TARGETS * 16, 65536, 2048, 0);
}

/*
 * A fragment shader's [[sample_mask]] output: Metal writes the samples that
 * are in it and that the primitive covers.  The epilog stores to all samples
 * of the mask it is handed, covered or not, so the coverage goes into the
 * mask here.  ANGLE's shaders (WebGL) all write a mask of all ones, and every
 * edge of an antialiased canvas came out as a staircase.  Such a mask changes
 * nothing, so its store goes, and the shader needs no coverage update.
 */
static bool
agx_metal_cover_sample_mask(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const unsigned all_samples = *(const unsigned *)data;

   if (intr->intrinsic != nir_intrinsic_store_output ||
       nir_intrinsic_io_semantics(intr).location != FRAG_RESULT_SAMPLE_MASK)
      return false;
   if (nir_src_is_const(intr->src[0]) &&
       (nir_src_as_uint(intr->src[0]) & all_samples) == all_samples) {
      nir_instr_remove(&intr->instr);
      b->shader->info.outputs_written &= ~BITFIELD64_BIT(FRAG_RESULT_SAMPLE_MASK);
      return true;
   }
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *mask = intr->src[0].ssa;
   nir_def *covered = nir_load_sample_mask_in(b);
   nir_src_rewrite(&intr->src[0],
                   nir_iand(b, mask, nir_u2uN(b, covered, mask->bit_size)));
   BITSET_SET(b->shader->info.system_values_read, SYSTEM_VALUE_SAMPLE_MASK_IN);
   return true;
}

static enum agx_metal_status
compile_nir(void *memctx, void *ctx, nir_shader *nir, struct air_shader_info *infop,
            const struct agx_metal_compile_options *opts, struct agx_metal_shader *out,
            const char **why);

enum agx_metal_status
agx_metal_compile(void *memctx, const void *bitcode, size_t size,
                  const struct agx_metal_compile_options *opts,
                  struct agx_metal_shader *out, const char **why)
{
   void *ctx = ralloc_context(memctx);
   const char *err = NULL;
   memset(out, 0, sizeof(*out));
   out->stage = MESA_SHADER_NONE;

   struct air_constant_value *fc;
   unsigned num_fc = air_module_function_constants(ctx, bitcode, size, &fc);
   struct air_to_nir_options options = { .constants = fc, .num_constants = num_fc };
   struct air_shader_info info;
   nir_shader *nir = air_to_nir(ctx, bitcode, size, NULL, &options, &agx_nir_options,
                                &info, &err);
   if (!nir)
      return fail(memctx, why, "air_to_nir", err);
   return compile_nir(memctx, ctx, nir, &info, opts, out, why);
}

/*
 * A fragment shader that does nothing: no inputs, no outputs.  Metal lets
 * a render pipeline have no fragment function (it rasterizes for depth and
 * stencil, and writes no colour); the render API takes this one in its
 * place.  RenderBox's path_edges pipelines are such ones (the icon
 * renderer's and the menu bar's paths).
 */
enum agx_metal_status
agx_metal_compile_empty_fragment(void *memctx, const struct agx_metal_compile_options *opts,
                                 struct agx_metal_shader *out, const char **why)
{
   void *ctx = ralloc_context(memctx);
   struct air_shader_info info;

   memset(out, 0, sizeof(*out));
   memset(&info, 0, sizeof(info));
   info.stage = MESA_SHADER_FRAGMENT;
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &agx_nir_options,
                                                  "empty fragment");
   ralloc_steal(ctx, b.shader);
   return compile_nir(memctx, ctx, b.shader, &info, opts, out, why);
}

/*
 * The rest of agx_metal_compile, from NIR: ctx (memctx's) is freed here,
 * nir and info's resources are its.
 */
static enum agx_metal_status
compile_nir(void *memctx, void *ctx, nir_shader *nir, struct air_shader_info *infop,
            const struct agx_metal_compile_options *opts, struct agx_metal_shader *out,
            const char **why)
{
   const char *err = NULL;
   const unsigned samples = opts->samples ? opts->samples : 1;
   struct air_shader_info info = *infop;

   out->stage = MESA_SHADER_NONE;
   const mesa_shader_stage stage = nir->info.stage;
   const bool graphics = stage == MESA_SHADER_VERTEX || stage == MESA_SHADER_FRAGMENT;
   out->stage = stage;
   if (!graphics && stage != MESA_SHADER_COMPUTE) {
      *why = "stage not handled";
      ralloc_free(ctx);
      return AGX_METAL_SKIP;
   }

   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   if (graphics)
      NIR_PASS(_, nir, nir_lower_system_values);
   /* Metal's [[position]] is the pixel centre, as Vulkan's FragCoord
    * (hk_lower_nir) */
   if (stage == MESA_SHADER_FRAGMENT)
      NIR_PASS(_, nir, nir_lower_wpos_center);
   /* [[point_coord]]: air_to_nir's load_point_coord, which the backend has
    * no instruction for, becomes the VARYING_SLOT_PNTC input, as
    * hk_shader.c does with nir_lower_sysvals_to_varyings; the draw binds
    * that slot to the hardware's point-coordinate coefficient source
    * (metal_draw.c).  Not perspective: the rasterizer makes the sprite UV in
    * screen space, and a perspective PNTC binding needs RHW written.
    * WindowServer's CoreAnimation pipelines (A2Xghc) use it. */
   if (stage == MESA_SHADER_FRAGMENT) {
      static const struct nir_lower_sysvals_to_varyings_options pntc = {
         .point_coord = true,
      };
      if (nir_lower_sysvals_to_varyings(nir, &pntc)) {
         nir_foreach_shader_in_variable(var, nir)
            if (var->data.location == VARYING_SLOT_PNTC)
               var->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
      }
   }
   /* Texture lowering as Honeykrisp does for M5 (hk_shader.c): the early
    * pass before the bindings, the descriptor-generation pass after. */
   NIR_PASS(_, nir, agx_nir_lower_g17p_texture_early,
            agx_chip_sampler_generation(CHIP) == AGX_SAMPLER_GENERATION_GEN4,
            true /* M5 keeps the LOD bias in the sampler */);
   /* argument buffers: their numbers and command buffers are read through
    * the set, bound whole at its own index; a texture, sampler or buffer
    * inside one needs table slots of its own, not written yet */
   for (unsigned i = 0; i < info.num_resources; i++) {
      if (info.resources[i].argbuf_set != ~0u && !info.resources[i].argbuf_whole) {
         *why = "a texture, sampler or buffer in an argument buffer: not bound yet";
         ralloc_free(ctx);
         return AGX_METAL_SKIP;
      }
   }
   if (!agx_metal_lower_bindings(nir, &info, &err)) {
      ralloc_free(ctx);
      return fail(memctx, why, "bindings", err);
   }
   /* the shader's own samplers, for the runtime to bind at their slots */
   for (unsigned i = 0; i < info.num_resources; i++) {
      const struct air_resource *r = &info.resources[i];
      if (r->kind != AIR_RESOURCE_SAMPLER || !r->inline_sampler)
         continue;
      if (out->nr_inline_samplers == AGX_METAL_MAX_INLINE_SAMPLERS ||
          r->index >= AGX_METAL_MAX_SAMPLERS) {
         *why = "a constexpr sampler past the sampler slots";
         ralloc_free(ctx);
         return AGX_METAL_SKIP;
      }
      out->inline_samplers[out->nr_inline_samplers].index = r->index;
      out->inline_samplers[out->nr_inline_samplers].state = r->sampler_state;
      out->nr_inline_samplers++;
   }
   /* load_constant now reads through the table's constant slot; only
    * air_to_nir makes constant data, so this is all of it (handed out below,
    * once the compile has succeeded) */
   const unsigned constant_data_size = nir->constant_data_size;
   const void *constant_data =
      constant_data_size ? ralloc_memdup(ctx, nir->constant_data, constant_data_size)
                         : NULL;
   nir_validate_shader(nir, "after agx_metal_lower_bindings");
   /* stage I/O to intrinsics, as hk_lower_nir: an indexed input or output
    * becomes a select chain (constant coefficients on M5), then slots */
   if (graphics) {
      NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
               nir_var_shader_in | nir_var_shader_out, UINT32_MAX);
      NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
               io_type_size,
               nir_lower_io_lower_64bit_to_32 |
                  nir_lower_io_use_interpolated_input_intrinsics);
   }
   NIR_PASS(_, nir, agx_nir_lower_texture_with_buffer_metadata,
            agx_chip_descriptor_generation(CHIP), false, 0, false);
   NIR_PASS(_, nir, agx_nir_lower_multisampled_image_store);
   agx_preprocess_nir_m5(nir);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   if (stage == MESA_SHADER_FRAGMENT && nir->info.fs.uses_sample_shading &&
       samples > 1) {
      /* hk unrolls these once per sample count (hk_compile_nir) */
      *why = ralloc_asprintf(memctx, "sample shading at %u samples: not written yet",
                             samples);
      ralloc_free(ctx);
      return AGX_METAL_SKIP;
   }
   /* Per-sample execution at one sample is per pixel, and the sample
    * positions (the pixel centre without sample shading) decode from 4 or 8
    * nibbles, as hk_compile_fs_sample_variant for M5 */
   if (stage == MESA_SHADER_FRAGMENT) {
      unsigned all_samples = BITFIELD_MASK(samples);
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, agx_metal_cover_sample_mask,
               nir_metadata_control_flow, &all_samples);
      if (samples == 1)
         NIR_PASS(_, nir, agx_nir_lower_g17p_1x_sample_shading);
      if (samples > 4)
         NIR_PASS(_, nir, agx_nir_lower_sample_intrinsics_wide, false);
      else
         NIR_PASS(_, nir, agx_nir_lower_sample_intrinsics, false);
   }

   /* Vertex fetch through a prolog (hk's default, hk_compile_shader_impl):
    * the main part reads each attribute from the registers the prolog
    * fills, so it does not depend on the vertex descriptor's formats. */
   unsigned nr_vbos = 0;
   if (stage == MESA_SHADER_VERTEX) {
      /* hk_compile_shader_impl: attribs_read before the prolog lowering */
      out->attribs_read = nir->info.inputs_read >> VERT_ATTRIB_GENERIC0;
      NIR_PASS(_, nir, nir_recompute_io_bases, nir_var_shader_in);
      NIR_PASS(_, nir, nir_opt_constant_folding);
      NIR_PASS(_, nir, agx_nir_gather_vs_inputs, out->attrib_components_read);
      NIR_PASS(_, nir, agx_nir_lower_vs_input_to_prolog);
      nr_vbos = DIV_ROUND_UP(BITSET_LAST_BIT(out->attrib_components_read), 4);
   }

   /* M5 samples and fetches through the heaps, as hk_compile_nir does */
   NIR_PASS(_, nir, agx_metal_widen_16bit_tex);
   out->indexed = agx_nir_lower_g17g_indexed_reads(nir);

   if (stage == MESA_SHADER_FRAGMENT) {
      /* hk_compile_nir's fragment lowering, without sample shading: colour
       * outputs to the epilog, the deferred M5 coverage update,
       * interpolation with the layer as a varying */
      NIR_PASS(_, nir, agx_nir_lower_discard_zs_emit);
      NIR_PASS(_, nir, agx_nir_lower_fs_output_to_epilog_for_device, CHIP,
               &out->epilog);
      /* [[color(n)]] as an input: air_to_nir's load_output with
       * fb_fetch_output.  The stores went to the epilog above, so what is
       * left for agx_nir_lower_tilebuffer are the reads, which it turns into
       * tile loads at the pipeline's layout, with the conversions the epilog
       * uses for its own (blend) reads.  The gallium driver does the same
       * for GL's framebuffer fetch (agx_state.c, uses_fbfetch_output). */
      if (nir->info.fs.uses_fbfetch_output) {
         if (!opts->colour_formats) {
            *why = "framebuffer fetch: compiled with the pipeline's colour formats";
            ralloc_free(ctx);
            return AGX_METAL_SKIP;
         }
         struct agx_tilebuffer_layout tib =
            agx_metal_tilebuffer_layout(opts->colour_formats, samples);
         if (agx_tilebuffer_spills(&tib)) {
            *why = "framebuffer fetch from spilled render targets: not handled yet";
            ralloc_free(ctx);
            return AGX_METAL_SKIP;
         }
         struct agx_fs_epilog_key policy;
         memset(&policy, 0, sizeof(policy));
         policy.nr_samples = samples;
         agx_fs_epilog_apply_device_policy(CHIP, &policy);
         bool translucent = false;
         NIR_PASS(_, nir, agx_metal_sink_fb_fetch);
         NIR_PASS(_, nir, agx_nir_lower_tilebuffer_with_conversions, &tib, NULL, NULL,
                  NULL, &translucent, false, policy.lower_srgb, policy.lower_r11g11b10,
                  policy.ms_whole_sample, policy.g17p_tile_formats,
                  policy.native_epilog);
         out->reads_colour = true;
         memcpy(out->colour_formats, opts->colour_formats, sizeof(out->colour_formats));
      }
      NIR_PASS(_, nir, agx_nir_lower_sample_mask_deferred_m5, agx_chip_g17_m5(CHIP));
      NIR_PASS(_, nir, agx_nir_apply_api_mask_to_force_early, CHIP);
      /* M5 has no encoding for reading the sample count (SR samples_log2):
       * hk specializes the shader for it, and Metal fixes it in the
       * pipeline (rasterSampleCount) */
      NIR_PASS(_, nir, agx_nir_specialize_sample_count, samples);
      NIR_PASS(_, nir, agx_nir_lower_fs_active_samples_to_register);
      NIR_PASS(_, nir, agx_nir_lower_interpolation, true,
               agx_chip_clipped_barycentrics(CHIP));
   } else if (stage == MESA_SHADER_VERTEX) {
      /* hk_lower_hw_vs for M5. No default point size: Metal's point
       * primitives need the shader's [[point_size]] (our reading of the
       * Metal spec; hk writes one for Vulkan) */
      NIR_PASS(_, nir, nir_lower_point_size, 1.0f, 511.95f);
      NIR_PASS(_, nir, agx_nir_preserve_position_order);
      NIR_PASS(_, nir, nir_lower_io_to_scalar, nir_var_shader_out, NULL, NULL);
      NIR_PASS(_, nir, agx_nir_lower_cull_distance_vs);
      NIR_PASS(_, nir, agx_nir_lower_default_layer);
      NIR_PASS(_, nir, agx_nir_lower_uvs, &out->uvs, true, false, -1);
   }
   if (!agx_metal_lower_draw_sysvals(nir, nr_vbos, &err)) {
      ralloc_free(ctx);
      return fail(memctx, why, "draw values", err);
   }
   const unsigned table = agx_metal_table_uniform(stage, nr_vbos);
   NIR_PASS(_, nir, agx_metal_lower_table_uniform, table);
   /* M5 image stores by PBE record index (hk_shader.c:5375-5379) */
   NIR_PASS(_, nir, agx_metal_lower_pbe_records);
   if (info.has_threadgroup_arg) {
      if (info.threadgroup_bases_ubo > AGX_METAL_MAX_BUFFERS) {
         *why = "no buffer slot left for the threadgroup arguments' bases";
         ralloc_free(ctx);
         return AGX_METAL_SKIP;
      }
      out->nr_threadgroup_args = MAX2(info.num_threadgroup_args, 1);
      out->threadgroup_arg_base = info.threadgroup_arg_base;
      out->threadgroup_bases_slot = info.threadgroup_bases_ubo;
   }
   out->table_uniform = table;
   out->nr_vbos = nr_vbos;
   out->samples = samples;

   /* hk's M5 key; the graphics stages without their constant programs
    * (hk_g17p_compile_vs_cprog / _fs_cprog) for now */
   struct agx_shader_key key = {
      .dev = { .chip = CHIP, .encoding = agx_chip_isa_encoding(CHIP) },
      .reserved_preamble = table + 4,
      .g17p_texture_uniform_base = AGX_METAL_TEXTURE_HEAP_UNIFORM,
      .no_stop = stage == MESA_SHADER_FRAGMENT,
      .no_preamble = graphics || opts->no_cprog,
      .has_scratch = true,
      .promote_constants = true,
      .promote_textures = true,
      .fs.nr_samples = stage == MESA_SHADER_FRAGMENT ? samples : 0,
      /* M5 kernels run their preamble as a native constant program
       * (hk_compile_nir's m5_compute_cprog) */
      .agx3_native_cprog = stage == MESA_SHADER_COMPUTE && !opts->no_cprog,
   };
   bool compiled = false;
   if (key.agx3_native_cprog) {
      /* hk: a constant program can need a form the AGX3 packer does not
       * encode; compile the kernel without one then */
      nir_shader *attempt = nir_shader_clone(ctx, nir);
      compiled = out->cprog = agx_compile_shader_nir(attempt, &key, &out->part);
      if (!compiled) {
         memset(&out->part, 0, sizeof(out->part));
         key.agx3_native_cprog = false;
         key.no_preamble = true;
      }
   }
   if (!compiled)
      compiled = agx_compile_shader_nir(nir, &key, &out->part);
   if (compiled && constant_data_size) {
      out->constant_data = malloc(constant_data_size);
      if (!out->constant_data) {
         free(out->part.binary);
         memset(&out->part, 0, sizeof(out->part));
         ralloc_free(ctx);
         return fail(memctx, why, "constant data", "out of memory");
      }
      memcpy(out->constant_data, constant_data, constant_data_size);
      out->constant_data_size = constant_data_size;
   }
   ralloc_free(ctx);
   if (!compiled)
      return fail(memctx, why, "agx", agx_last_compile_refusal());
   return AGX_METAL_OK;
}
