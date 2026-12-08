/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup shdnodes
 */

#include "node_shader_util.hh"

namespace blender {

namespace nodes::node_shader_post_process_input_cc {

static void node_declare(NodeDeclarationBuilder &b)
{
  b.add_input<decl::Vector>("Vector"_ustr)
      .description("Normalized (0-1) coordinates to sample from. Defaults to screen space UVs")
      .hide_value();
  b.add_output<decl::Color>("Color"_ustr)
      .description("Color of the scene post process input 0 at the given coordinates");
}

static int node_shader_gpu_post_process_input(GPUMaterial *mat,
                                              bNode *node,
                                              bNodeExecData * /*execdata*/,
                                              GPUNodeStack *in,
                                              GPUNodeStack *out)
{
  GPU_material_flag_set(mat, GPU_MATFLAG_POST_PROCESS_INPUT);

  const char *function_name = in[0].link ? "node_post_process_input" :
                                           "node_post_process_input_screen_uv";
  return GPU_stack_link(
      mat, node, function_name, in, out, GPU_kernel_globals(), GPU_shading_data());
}

}  // namespace nodes::node_shader_post_process_input_cc

/* node type definition */
void register_node_type_sh_post_process_input()
{
  namespace file_ns = nodes::node_shader_post_process_input_cc;

  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodePostProcessInput"_ustr, SH_NODE_POST_PROCESS_INPUT);
  ntype.ui_name = "Post Process Input";
  ntype.ui_description =
      "Sample post process input 0 at the given coordinates.\nOnly supported in EEVEE, used by "
      "the Scene Post Process Material and Post Process Volume materials";
  ntype.enum_name_legacy = "POST_PROCESS_INPUT";
  ntype.nclass = NODE_CLASS_INPUT;
  ntype.declare = file_ns::node_declare;
  ntype.add_ui_poll = object_eevee_shader_nodes_poll;
  ntype.gpu_fn = file_ns::node_shader_gpu_post_process_input;

  bke::node_register_type(ntype);
}

}  // namespace blender
