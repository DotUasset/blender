/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup shdnodes
 */

#include "node_shader_util.hh"

namespace blender {

namespace nodes::node_shader_view_size_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_output<decl::Vector>("Vector"_ustr)
      .description("Size of the view in pixels (width, height), Z is always 0");
}

static int node_shader_gpu_view_size(GPUMaterial *mat,
                                     bNode *node,
                                     bNodeExecData * /*execdata*/,
                                     GPUNodeStack *in,
                                     GPUNodeStack *out)
{
  /* Do NOT set #GPU_MATFLAG_TRANSPARENT here. That flag routes the material through the sorted,
   * alpha blended forward pass (`ForwardPipeline::transparent_add`), which changes draw order
   * relative to other blended surfaces (sorted per object origin). The render extent is read from the
   * uniform buffer, so this node works with any forward material. */

  return GPU_stack_link(
      mat, node, "node_view_size", in, out, GPU_kernel_globals(), GPU_shading_data());
}

}  // namespace nodes::node_shader_view_size_cc

/* node type definition */
void register_node_type_sh_view_size()
{
  namespace file_ns = nodes::node_shader_view_size_cc;

  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodeViewSize"_ustr, SH_NODE_VIEW_SIZE);
  ntype.ui_name = "View Size";
  ntype.ui_description =
      "Size of the view in pixels (width, height), Z is always 0.\n"
      "Returns (buffer_width, buffer_height, 0.0). Only works in EEVEE with blended materials.";
  ntype.enum_name_legacy = "VIEW_SIZE";
  ntype.nclass = NODE_CLASS_INPUT;
  ntype.declare = file_ns::node_declare;
  ntype.add_ui_poll = object_eevee_shader_nodes_poll;
  ntype.gpu_fn = file_ns::node_shader_gpu_view_size;

  bke::node_register_type(ntype);
}

}  // namespace blender