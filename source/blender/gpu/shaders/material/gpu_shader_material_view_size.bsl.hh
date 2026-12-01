/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "gpu_shader_material_interface.bsl.hh"

/**
 * View Size node: outputs the pixel dimensions of the current view (width, height, 0.0).
 * EEVEE only (forward / blended materials). Evaluates to (0, 0, 0) in any other context.
 */

[[node]]
void node_view_size(KernelGlobals &kg, ShadingData &sd, float3 &out_vec)
{
#ifdef GPU_VERTEX_SHADER
  out_vec = float3(0.0f, 0.0f, 0.0f);
#else
  out_vec = node_view_size_impl(kg, sd);
#endif
}