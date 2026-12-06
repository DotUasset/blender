/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Custom Depth/Stencil shader for forward pipeline.
 * Outputs linear depth and stencil value for objects with custom depth enabled.
 */
#pragma once

#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_sampling_lib.bsl.hh"
#include "eevee_surf_common.bsl.hh"
#include "eevee_transparency.bsl.hh"
#include "eevee_utility_tx.bsl.hh"

float4 closure_to_rgba_custom_depth_stencil(KernelGlobals &kg, ShadingData &sd, Closure /*cl*/)
{
  float4 out_color;
  out_color.rgb = sd.emission;
  out_color.a = saturate(1.0f - average(sd.transmittance));

  /* Reset for the next closure tree. */
  closure_weights_reset(kg, sd, 0.0f);

  return out_color;
}

namespace eevee {

/* Stencil accumulated by the lower priority groups, see #ForwardPipeline::render. */
struct CustomStencilPrevious {
  [[sampler(CUSTOM_STENCIL_PREV_TEX_SLOT)]] usampler2D custom_stencil_prev_tx;
};

struct CustomDepthStencilFragOut {
  [[frag_color(CUSTOM_DEPTH_STENCIL_FRAG_OUT_DEPTH)]] float depth;
  [[frag_color(CUSTOM_DEPTH_STENCIL_FRAG_OUT_STENCIL)]] uint stencil;
};

[[fragment]]
void surf_custom_depth_stencil([[resource_table]] KernelGlobals &kg,
                               [[resource_table]] PipelineConstants &pipe,
                               [[resource_table]] const Uniform &uni,
                               [[resource_table]] const Sampling &sampling,
                               [[resource_table]] const UtilityTexture & /*util_tx*/,
                               [[resource_table]] const CustomStencilPrevious &stencil_prev,
                               [[resource_table]] const draw::View &views,
                               [[frag_coord]] const float4 frag_co,
                               [[in]] const VertOutCommon &interp,
                               [[in]] [[condition(is_curves)]] const VertOutCurves &curves_interp,
                               [[in]] [[condition(is_pointcloud)]] const VertOutPointcloud &ptcloud_interp,
                               [[in]] [[condition(is_gsplat)]] const VertOutGSplat &gsplat_interp,
                               [[in]] [[condition(use_clip_plane)]] const VertOutClipPlane &clip_interp,
                               [[out]] CustomDepthStencilFragOut &frag_out,
                               [[bary_coord]] [[condition(use_barycentric)]] const float3 bary_co,
                               [[front_facing]] const bool front_face)
{
  const ViewMatrices view = views.get(0);

  float3 barycentric_co = float3(0.0f);
  if (pipe.use_barycentric) [[static_branch]] {
    barycentric_co = bary_co;
  }

  ShadingData sd = init_globals(pipe, uni, interp, view, front_face, frag_co);
  if (pipe.is_mesh) [[static_branch]] {
    init_globals_mesh(interp, sd, barycentric_co);
  }
  else if (pipe.is_curves) [[static_branch]] {
    init_globals_curves(interp, curves_interp, sd, view);
  }
  else if (pipe.is_pointcloud) [[static_branch]] {
    init_globals_pointcloud(ptcloud_interp, sd);
  }

  if (pipe.use_transparency) [[static_branch]] {
    nodetree_surface(kg, sd, 0.0f);

    if (pipe.is_gsplat) [[static_branch]] {
      sd.transmittance = gsplat_amend_transmittance(gsplat_interp, sd.transmittance);
    }

    float noise_offset = sampling.rng_1D_get(SAMPLING_TRANSPARENCY);

    float threshold = hashed_transparency::alpha_threshold(
        uni.pipeline_buf.alpha_hash_scale, noise_offset, sd.P);

    float transparency = average(sd.transmittance);
    if (transparency > threshold) {
      gpu_discard_fragment();
      return;
    }
  }

  if (pipe.use_clip_plane) [[static_branch]] {
    /* Do not use hardware clip planes as they modify the rasterization (some GPUs add vertices).
     * This would in turn create a discrepancy between the pre-pass depth and the G-buffer depth
     * which exhibits missing pixels data. */
    if (clip_interp.clip_distance > 0.0f) {
      gpu_discard_fragment();
      return;
    }
  }

  /* Output the linear distance along the camera's view axis. */
  frag_out.depth = -view.point_world_to_view(sd.P).z;

  /* Output the object's custom stencil value. */
  ObjectInfos ob_infos = kg.object_infos_get(sd);
  uint stencil = ob_infos.custom_stencil & 0xFFu;
  uint write_mask = (ob_infos.custom_stencil >> 8u) & 0xFFu;
  if (write_mask != 0u && write_mask != 0xFFu) {
    /* Stencil write mask: only write the masked bits and keep the other bits written by the lower
     * priority objects drawn below this one. */
    uint previous = texelFetch(stencil_prev.custom_stencil_prev_tx, int2(frag_co.xy), 0).x;
    stencil = (previous & ~write_mask) | (stencil & write_mask);
  }
  frag_out.stencil = stencil;
}

}  // namespace eevee