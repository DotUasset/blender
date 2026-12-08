/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "gpu_shader_material_interface.bsl.hh"

/**
 * Post Process Input node: samples post process input 0 at the given screen coordinates.
 * EEVEE only (Post Process Volume materials). Evaluates to black in any other context.
 */

/* Used when the Vector input is linked. The UV is expected in the [0..1] range. */
[[node]]
void node_post_process_input(float3 vec,
                             KernelGlobals &kg,
                             ShadingData &sd,
                             float4 &out_color)
{
#ifdef GPU_VERTEX_SHADER
  out_color = float4(0.0f);
#else
  out_color = node_post_process_input_impl(kg, sd, vec.xy, false);
#endif
}

/* Used when the Vector input is not linked: defaults to the screen space UV. */
[[node]]
void node_post_process_input_screen_uv(float3 vec,
                                       KernelGlobals &kg,
                                       ShadingData &sd,
                                       float4 &out_color)
{
#ifdef GPU_VERTEX_SHADER
  out_color = float4(0.0f);
#else
  out_color = node_post_process_input_impl(kg, sd, float2(0.0f), true);
#endif
}
