/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup shdnodes
 */

#include "node_shader_util.hh"

namespace blender {

namespace nodes::node_shader_scene_normal_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Vector>("Vector"_ustr)
      .description("Normalized (0-1) coordinates to sample from. Defaults to screen space UVs")
      .hide_value();
  b.add_output<decl::Vector>("Normal"_ustr)
      .description("World-space normal of the opaque geometry behind the surface. "
                   "Reconstructed from depth (flat, derived), not from a stored G-buffer normal");
}

static int node_shader_gpu_scene_normal(GPUMaterial *mat,
                                        bNode *node,
                                        bNodeExecData * /*execdata*/,
                                        GPUNodeStack *in,
                                        GPUNodeStack *out)
{
  /* EEVEE binds the previous layer HiZ only for materials flagged as transparent
   * (forward pipeline), so the transparent flag is still needed. The dedicated flag lets EEVEE
   * give these materials a depth that includes the blended surfaces drawn behind them. */
  GPU_material_flag_set(mat, GPU_MATFLAG_TRANSPARENT | GPU_MATFLAG_SCENE_DEPTH);

  const char *function_name = in[0].link ? "node_scene_normal" : "node_scene_normal_screen_uv";
  return GPU_stack_link(
      mat, node, function_name, in, out, GPU_kernel_globals(), GPU_shading_data());
}

}  // namespace nodes::node_shader_scene_normal_cc

/* node type definition */
void register_node_type_sh_scene_normal()
{
  namespace file_ns = nodes::node_shader_scene_normal_cc;

  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodeSceneNormal"_ustr, SH_NODE_SCENE_NORMAL);
  ntype.ui_name = "Scene Normal";
  ntype.ui_description =
      "Sample the world-space normal of the opaque geometry rendered behind the surface, for "
      "refraction and distortion effects.\nNote: only supported in EEVEE, with Blended materials. "
      "Normals are reconstructed from depth (flat, derived), not from a stored G-buffer normal.";
  ntype.enum_name_legacy = "SCENE_NORMAL";
  ntype.nclass = NODE_CLASS_INPUT;
  ntype.declare = file_ns::node_declare;
  ntype.add_ui_poll = object_eevee_shader_nodes_poll;
  ntype.gpu_fn = file_ns::node_shader_gpu_scene_normal;

  bke::node_register_type(ntype);
}

}  // namespace blender