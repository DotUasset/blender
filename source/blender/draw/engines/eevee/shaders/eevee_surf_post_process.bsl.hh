/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Fullscreen evaluation of Scene Post Process and Post Process Volume materials.
 * Outputs surface emission and blend weight directly, without lighting or attached depth access.
 */
#pragma once

#include "eevee_attributes_world_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_pipeline.bsl.hh"
#include "eevee_surf_common.bsl.hh"

float4 closure_to_rgba_post_process(KernelGlobals &kg, ShadingData &sd, Closure /*cl*/)
{
  float4 out_color;
  out_color.rgb = sd.emission;
  out_color.a = saturate(1.0f - average(sd.transmittance));

  /* Reset for the next closure tree. */
  closure_weights_reset(kg, sd, 0.0f);

  return out_color;
}

namespace eevee {

struct SurfPostProcess {
  [[push_constant]] float post_process_weight;
};

struct SurfPostProcessFragOut {
  [[frag_color(0)]] float4 color;
};

[[fragment]]
void surf_post_process([[resource_table]] KernelGlobals &kg,
                       [[resource_table]] PipelineConstants &pipe,
                       [[resource_table]] const SurfPostProcess &srt,
                       [[resource_table]] const Uniform &uni,
                       [[resource_table]] const draw::View &views,
                       [[frag_coord]] const float4 frag_co,
                       [[in]] const VertOutCommon &interp,
                       [[out]] SurfPostProcessFragOut &frag_out,
                       [[front_facing]] const bool front_face)
{
  const ViewMatrices view = views.get(0);

  ShadingData sd = init_globals(pipe, uni, interp, view, front_face, frag_co);
  sd.N = view.normal_view_to_world(view.view_incident_vector(interp.P));
  sd.Ng = sd.N;
  sd.P = -sd.N;
  attrib_load(WorldPoint{sd.P});

  nodetree_surface(kg, sd, 0.0f);

  /* GPU_BLEND_ALPHA_RGB preserves destination alpha and gives
   * lerp(previous.rgb, emission, weight). */
  frag_out.color.rgb = sd.emission;
  frag_out.color.a = srt.post_process_weight;
}

}  // namespace eevee
