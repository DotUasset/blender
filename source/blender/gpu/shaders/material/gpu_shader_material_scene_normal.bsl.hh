/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "gpu_shader_material_interface.bsl.hh"

/**
 * Scene Normal node: samples the world-space normal of the opaque geometry behind
 * a transparent surface by reconstructing from the previous layer HiZ depth.
 * EEVEE only (forward / blended materials). Evaluates to (0, 0, 0) in any other context.
 * Normals are reconstructed from depth (flat, derived), not from a stored G-buffer normal.
 */

/* Used when the Vector input is linked. The UV is expected in the [0..1] range. */
[[node]]
void node_scene_normal(float3 vec, KernelGlobals &kg, ShadingData &sd, float3 &out_normal)
{
#ifdef GPU_VERTEX_SHADER
  out_normal = float3(0.0f, 0.0f, 0.0f);
#else
  out_normal = node_scene_normal_impl(kg, sd, vec.xy, false);
#endif
}

/* Used when the Vector input is not linked: defaults to the screen space UV. */
[[node]]
void node_scene_normal_screen_uv(float3 vec, KernelGlobals &kg, ShadingData &sd, float3 &out_normal)
{
#ifdef GPU_VERTEX_SHADER
  out_normal = float3(0.0f, 0.0f, 0.0f);
#else
  out_normal = node_scene_normal_impl(kg, sd, float2(0.0f), true);
#endif
}