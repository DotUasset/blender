/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup shdnodes
 */

#include "node_shader_util.hh"

namespace blender {

namespace nodes::node_shader_custom_depth_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Vector>("Vector"_ustr)
      .description("Normalized (0-1) coordinates to sample from. Defaults to screen space UVs")
      .hide_value();
  b.add_output<decl::Float>("Depth"_ustr)
      .description("Linear view-axis distance of the opaque geometry rendered with Custom Depth. "
                   "Returns 0.0 where nothing was rendered. Only objects with the 'Custom Depth' "
                   "object property enabled are drawn into this pass. This pass has its own depth "
                   "buffer, so unflagged geometry does NOT occlude flagged objects. Compare against "
                   "Scene Depth yourself if you need occlusion.");
}

static int node_shader_gpu_custom_depth(GPUMaterial *mat,
                                        bNode *node,
                                        bNodeExecData * /*execdata*/,
                                        GPUNodeStack *in,
                                        GPUNodeStack *out)
{
  /* EEVEE binds the custom depth/stencil textures only for materials flagged as transparent
   * (forward pipeline), so the transparent flag is still needed. The dedicated flag lets EEVEE
   * give these materials access to the custom depth texture. */
  GPU_material_flag_set(mat, GPU_MATFLAG_TRANSPARENT | GPU_MATFLAG_CUSTOM_DEPTH_STENCIL);

  const char *function_name = in[0].link ? "node_custom_depth" : "node_custom_depth_screen_uv";
  return GPU_stack_link(
      mat, node, function_name, in, out, GPU_kernel_globals(), GPU_shading_data());
}

}  // namespace nodes::node_shader_custom_depth_cc

/* node type definition */
void register_node_type_sh_custom_depth()
{
  namespace file_ns = nodes::node_shader_custom_depth_cc;

  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodeCustomDepth"_ustr, SH_NODE_CUSTOM_DEPTH);
  ntype.ui_name = "Custom Depth";
  ntype.ui_description =
      "Sample the linear view-axis distance of opaque geometry rendered with Custom Depth, "
      "for masking and outline effects. Only objects with the 'Custom Depth' object property "
      "enabled are drawn into this pass. This pass has its own depth buffer, so unflagged "
      "geometry does NOT occlude flagged objects. Compare against Scene Depth yourself if you "
      "need occlusion.\nNote: only supported in EEVEE, with Blended materials";
  ntype.enum_name_legacy = "CUSTOM_DEPTH";
  ntype.nclass = NODE_CLASS_INPUT;
  ntype.declare = file_ns::node_declare;
  ntype.add_ui_poll = object_eevee_shader_nodes_poll;
  ntype.gpu_fn = file_ns::node_shader_gpu_custom_depth;

  bke::node_register_type(ntype);
}

}  // namespace blender