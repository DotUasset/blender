/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup shdnodes
 */

#include "node_shader_util.hh"
#include "node_util.hh"

#include "BKE_node.hh"
#include "BKE_node_runtime.hh"

#include "DNA_image_types.h"
#include "DNA_text_types.h"

#include "BLI_string.hh"
#include "BLI_vector.hh"

#include "GPU_material.hh"

#include "gpu_node_graph.hh"

#include "NOD_shader_custom_expression.hh"
#include "NOD_socket_items.hh"
#include "NOD_socket_items_name_util.hh"
#include "NOD_socket_items_ops.hh"
#include "NOD_socket_items_ui.hh"

#include "UI_interface_layout.hh"
#include "UI_resources.hh"

#include "BLO_read_write.hh"
#include "NOD_socket_items_blend.hh"

#include <cmath>
#include <cstring>
#include <string>

namespace blender {

namespace nodes::node_shader_custom_expression_cc {

using blender::nodes::CustomExpressionItemsAccessor;

NODE_STORAGE_FUNCS(NodeCustomExpression)

enum CustomExpressionOutputType {
  CUSTOM_EXPRESSION_OUTPUT_FLOAT = 0,
  CUSTOM_EXPRESSION_OUTPUT_FLOAT3 = 1,
  CUSTOM_EXPRESSION_OUTPUT_FLOAT4 = 2,
  CUSTOM_EXPRESSION_OUTPUT_INT = 3,
  CUSTOM_EXPRESSION_OUTPUT_BOOL = 4,
};

static void node_declare(NodeDeclarationBuilder &b)
{
  b.is_function_node();
  b.use_custom_socket_order();
  b.allow_any_socket_order();

  const bNodeTree *ntree = b.tree_or_null();
  const bNode *node = b.node_or_null();
  if (!ntree || !node) {
    return;
  }

  const NodeCustomExpression &storage = node_storage(*node);

  /* Output socket with user-selected type. It is declared first so that it is drawn at the top of
   * the node, above the inputs (the socket order is the declaration order). */
  switch (storage.output_type) {
    case CUSTOM_EXPRESSION_OUTPUT_FLOAT3:
      b.add_output<decl::Vector>("Result"_ustr);
      break;
    case CUSTOM_EXPRESSION_OUTPUT_FLOAT4:
      b.add_output<decl::Color>("Result"_ustr);
      break;
    case CUSTOM_EXPRESSION_OUTPUT_INT:
      b.add_output<decl::Int>("Result"_ustr);
      break;
    case CUSTOM_EXPRESSION_OUTPUT_BOOL:
      b.add_output<decl::Bool>("Result"_ustr);
      break;
    case CUSTOM_EXPRESSION_OUTPUT_FLOAT:
    default:
      b.add_output<decl::Float>("Result"_ustr);
      break;
  }

  /* Add dynamic input sockets based on stored items. */
  for (const int i : IndexRange(storage.inputs_num)) {
    const NodeCustomExpressionInput &item = storage.inputs[i];
    const bool use_range = (item.flag & NODE_CUSTOM_EXPRESSION_INPUT_USE_RANGE) &&
                           item.min_value <= item.max_value;
    const eNodeSocketDatatype socket_type = eNodeSocketDatatype(item.socket_type);
    const UString name(item.name);
    const std::string identifier = CustomExpressionItemsAccessor::socket_identifier_for_item(item);

    switch (socket_type) {
      case SOCK_FLOAT:
      {
        auto &decl = b.add_input<decl::Float>(name, UString(identifier));
        decl.socket_name_ptr(&ntree->id, *CustomExpressionItemsAccessor::item_srna, &item, "name");
        if (use_range) {
          decl.min(item.min_value).max(item.max_value);
        }
        break;
      }
      case SOCK_INT:
      {
        auto &decl = b.add_input<decl::Int>(name, UString(identifier));
        decl.socket_name_ptr(&ntree->id, *CustomExpressionItemsAccessor::item_srna, &item, "name");
        if (use_range) {
          decl.min(int(std::ceil(item.min_value))).max(int(std::floor(item.max_value)));
        }
        break;
      }
      case SOCK_BOOLEAN:
        b.add_input<decl::Bool>(name, UString(identifier))
            .socket_name_ptr(&ntree->id, *CustomExpressionItemsAccessor::item_srna, &item, "name");
        break;
      case SOCK_VECTOR:
      {
        auto &decl = b.add_input<decl::Vector>(name, UString(identifier));
        decl.socket_name_ptr(&ntree->id, *CustomExpressionItemsAccessor::item_srna, &item, "name");
        if (use_range) {
          decl.min(item.min_value).max(item.max_value);
        }
        break;
      }
      case SOCK_RGBA:
        b.add_input<decl::Color>(name, UString(identifier))
            .socket_name_ptr(&ntree->id, *CustomExpressionItemsAccessor::item_srna, &item, "name");
        break;
      case SOCK_IMAGE:
        b.add_input<decl::Image>(name, UString(identifier))
            .socket_name_ptr(&ntree->id, *CustomExpressionItemsAccessor::item_srna, &item, "name");
        break;
      default:
        break;
    }
  }

  /* Add extend socket for adding new inputs. */
  b.add_input<decl::Extend>(""_ustr, "__extend__"_ustr)
      .custom_draw(socket_items::ui::draw_extend_socket_fn<CustomExpressionItemsAccessor>());
}

static void node_buts(ui::Layout &layout, bContext *C, PointerRNA *ptr)
{
  bNodeTree &tree = *reinterpret_cast<bNodeTree *>(ptr->owner_id);
  bNode &node = *ptr->data_as<bNode>();

  layout.prop(ptr, "script", ui::ITEM_R_SPLIT_EMPTY_NAME, "", ICON_NONE);
  layout.prop(ptr, "output_type", ui::ITEM_R_SPLIT_EMPTY_NAME, "", ICON_NONE);
  layout.prop(ptr, "apply", ui::ITEM_R_SPLIT_EMPTY_NAME, "", ICON_FILE_REFRESH);

  if (ui::Layout *panel = layout.panel(C, "custom_expression_inputs", false, IFACE_("Inputs"))) {
    panel->use_property_split_set(true);
    panel->use_property_decorate_set(false);

    socket_items::ui::draw_items_list_with_operators<CustomExpressionItemsAccessor>(
        C, panel, tree, node);
    socket_items::ui::draw_active_item_props<CustomExpressionItemsAccessor>(
        tree, node, [&](PointerRNA *item_ptr) {
          panel->prop(item_ptr, "socket_type", UI_ITEM_NONE, std::nullopt, ICON_NONE);

          const auto *item = item_ptr->data_as<NodeCustomExpressionInput>();
          if (ELEM(item->socket_type, SOCK_FLOAT, SOCK_INT, SOCK_VECTOR)) {
            panel->prop(item_ptr, "use_range", UI_ITEM_NONE, std::nullopt, ICON_NONE);
            if (item->flag & NODE_CUSTOM_EXPRESSION_INPUT_USE_RANGE) {
              panel->prop(item_ptr, "min_value", UI_ITEM_NONE, std::nullopt, ICON_NONE);
              panel->prop(item_ptr, "max_value", UI_ITEM_NONE, std::nullopt, ICON_NONE);
            }
          }
        });
  }
}

static void node_init(bNodeTree * /*ntree*/, bNode *node)
{
  node->id = nullptr;
  node->storage = MEM_new<NodeCustomExpression>(__func__);
}

static void node_free_storage(bNode *node)
{
  socket_items::destruct_array<CustomExpressionItemsAccessor>(*node);
  MEM_delete(static_cast<NodeCustomExpression *>(node->storage));
  node->storage = nullptr;
}

static void node_copy_storage(bNodeTree * /*dst_ntree*/, bNode *dest_node, const bNode *src_node)
{
  const auto *src = static_cast<const NodeCustomExpression *>(src_node->storage);
  auto *dst = MEM_new<NodeCustomExpression>(__func__, dna::shallow_copy(*src));
  dest_node->storage = dst;
  socket_items::copy_array<CustomExpressionItemsAccessor>(*src_node, *dest_node);
}

static bool node_insert_link(bke::NodeInsertLinkParams &params)
{
  return socket_items::try_add_item_via_any_extend_socket<CustomExpressionItemsAccessor>(
      params.ntree, params.node, params.node, params.link);
}

static void node_operators()
{
  socket_items::ops::make_common_operators<CustomExpressionItemsAccessor>();
}

static void node_blend_write(const bNodeTree & /*tree*/, const bNode &node, BlendWriter &writer)
{
  socket_items::blend_write<CustomExpressionItemsAccessor>(&writer, node);
}

static void node_blend_read(bNodeTree & /*tree*/, bNode &node, BlendDataReader &reader)
{
  socket_items::blend_read_data<CustomExpressionItemsAccessor>(&reader, node);
}

/**
 * Prepare the user code to be pasted in the body of the generated function: strip `//` comments
 * and neutralize line continuations. Line breaks are kept so that the line numbers of compilation
 * errors match the line numbers of the Text data-block (see #GPU_material_custom_expression_source).
 */
static std::string flatten_code(const char *code)
{
  std::string result;
  const char *c = code;
  while (*c) {
    if (c[0] == '/' && c[1] == '/') {
      /* Skip the comment but keep the line break. */
      while (*c && *c != '\n') {
        c++;
      }
      continue;
    }
    if (*c == '\r' || *c == '\\') {
      result += ' ';
    }
    else {
      result += *c;
    }
    c++;
  }
  return result;
}

static bool is_identifier_char(const char c)
{
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
         c == '_';
}

static bool code_contains_identifier(const std::string &code, const char *identifier)
{
  const size_t identifier_len = strlen(identifier);
  for (size_t pos = code.find(identifier); pos != std::string::npos;
       pos = code.find(identifier, pos + 1))
  {
    const bool starts_at_boundary = pos == 0 || !is_identifier_char(code[pos - 1]);
    const size_t end = pos + identifier_len;
    const bool ends_at_boundary = end == code.size() || !is_identifier_char(code[end]);
    if (starts_at_boundary && ends_at_boundary) {
      return true;
    }
  }
  return false;
}

/** Concatenate the lines of a Text data-block. */
static std::string text_to_string(const Text &text)
{
  std::string result;
  for (const TextLine *line = text.lines.first(); line; line = line->next) {
    result += line->line;
    result += '\n';
  }
  return result;
}

/** Letter describing a socket type in the signature of the generated function. */
static char signature_letter(const eNodeSocketDatatype type)
{
  switch (type) {
    case SOCK_VECTOR:
      return 'v'; /* float3 */
    case SOCK_RGBA:
      return 'c'; /* float4 */
    case SOCK_IMAGE:
      return 'i'; /* sampler2D */
    case SOCK_INT:
      return 'n'; /* int */
    case SOCK_BOOLEAN:
      return 'b'; /* bool */
    case SOCK_FLOAT:
    default:
      return 'f'; /* float */
  }
}

static char output_signature_letter(const int output_type)
{
  switch (output_type) {
    case CUSTOM_EXPRESSION_OUTPUT_FLOAT3:
      return 'v';
    case CUSTOM_EXPRESSION_OUTPUT_FLOAT4:
      return 'c';
    case CUSTOM_EXPRESSION_OUTPUT_INT:
      return 'n';
    case CUSTOM_EXPRESSION_OUTPUT_BOOL:
      return 'b';
    case CUSTOM_EXPRESSION_OUTPUT_FLOAT:
    default:
      return 'f';
  }
}

/**
 * Get the GPU link of the image of an Image input: the image coming from the linked Image node, or
 * the image stored on the socket if nothing is linked. Returns null if there is no image.
 *
 * A new link is created instead of reusing the one of the Image node: a link is consumed when it
 * is passed to a function, while the output of the Image node can feed several nodes.
 */
static GPUNodeLink *image_input_link(GPUMaterial *mat,
                                     bNode *node,
                                     const GPUNodeStack &in,
                                     const int input_index)
{
  Image *ima = nullptr;
  ImageUser *iuser = nullptr;
  GPUSamplerState sampler_state = GPUSamplerState::default_sampler();
  sampler_state.filtering = GPU_SAMPLER_FILTERING_LINEAR | GPU_SAMPLER_FILTERING_MIPMAP;

  if (in.link) {
    const GPUMaterialTexture *src_texture = in.link->texture;
    if (src_texture && src_texture->ima) {
      ima = src_texture->ima;
      iuser = const_cast<ImageUser *>(&src_texture->iuser);
      sampler_state = src_texture->sampler_state;
    }
  }
  else {
    int index = 0;
    for (bNodeSocket &socket : node->inputs) {
      if (index++ != input_index) {
        continue;
      }
      if (socket.type == SOCK_IMAGE && socket.default_value) {
        ima = socket.default_value_typed<bNodeSocketValueImage>()->value;
      }
      break;
    }
  }

  if (!ima) {
    return nullptr;
  }
  /* Repeat the image outside of the [0..1] range, like the default of the Image Texture node. */
  sampler_state.extend_x = GPU_SAMPLER_EXTEND_MODE_REPEAT;
  sampler_state.extend_yz = GPU_SAMPLER_EXTEND_MODE_REPEAT;
  return GPU_image(mat, ima, iuser, sampler_state);
}

static int node_gpu(GPUMaterial *mat,
                    bNode *node,
                    bNodeExecData * /*execdata*/,
                    GPUNodeStack *in,
                    GPUNodeStack *out)
{
  const auto *storage = static_cast<const NodeCustomExpression *>(node->storage);
  const Text *text = reinterpret_cast<const Text *>(node->id);
  if (storage == nullptr || text == nullptr) {
    return 0;
  }
  if (storage->inputs_num > GPU_CUSTOM_EXPRESSION_MAX_INPUTS) {
    fprintf(stderr, "Custom Expression: too many inputs.\n");
    return 0;
  }
  const std::string source = text_to_string(*text);
  if (source.empty()) {
    return 0;
  }
  const std::string code = flatten_code(source.c_str());
  if (code.find('#') != std::string::npos) {
    fprintf(stderr, "Custom Expression: preprocessor directives are not supported.\n");
    return 0;
  }
  const bool uses_scene_color = code_contains_identifier(code, "SceneColor");
  const bool uses_scene_access = uses_scene_color ||
                                 code_contains_identifier(code, "ScreenUV") ||
                                 code_contains_identifier(code, "ViewSize");

  /* The generated function takes one parameter per input socket (named like the socket) and
   * returns the result in `out_value`. */
  std::string signature(1, output_signature_letter(storage->output_type));
  Vector<std::string> input_names;
  for (const int i : IndexRange(storage->inputs_num)) {
    const NodeCustomExpressionInput &item = storage->inputs[i];
    const eNodeSocketDatatype socket_type = eNodeSocketDatatype(item.socket_type);
    const StringRefNull input_name = item.name ? item.name : "";
    if (input_name == "SceneColor" || input_name == "ScreenUV" || input_name == "ViewSize") {
      fprintf(stderr,
              "Custom Expression: input name \"%s\" is reserved for a scene-access helper.\n",
              input_name.c_str());
      return 0;
    }
    signature += signature_letter(socket_type);
    input_names.append(item.name ? item.name : "input");

    if (socket_type == SOCK_IMAGE) {
      /* Image sockets are skipped by #GPU_stack_link() (no GPU type). Give the input the texture
       * type and a link of its own so that it is passed to the function like any other input. */
      GPUNodeLink *image_link = image_input_link(mat, node, in[i], i);
      if (!image_link) {
        fprintf(stderr,
                "Custom Expression: the Image input \"%s\" has no image.\n",
                item.name ? item.name : "");
        return 0;
      }
      in[i].link = image_link;
      in[i].type = GPU_TEX2D;
    }
  }

  const std::string function_name = GPU_material_custom_expression_add(
      mat, signature.c_str(), code.c_str(), input_names, uses_scene_access);
  if (function_name.empty()) {
    fprintf(stderr, "Custom Expression: could not create the shader function.\n");
    return 0;
  }
  if (uses_scene_color) {
    GPU_material_flag_set(mat, GPU_MATFLAG_TRANSPARENT | GPU_MATFLAG_SCENE_COLOR);
  }
  if (uses_scene_access) {
    return GPU_stack_link(
        mat, node, function_name.c_str(), in, out, GPU_kernel_globals(), GPU_shading_data());
  }
  return GPU_stack_link(mat, node, function_name.c_str(), in, out);
}

}  // namespace nodes::node_shader_custom_expression_cc

void register_node_type_sh_custom_expression()
{
  namespace file_ns = blender::nodes::node_shader_custom_expression_cc;

  static bke::bNodeType ntype;

  sh_node_type_base(&ntype, "ShaderNodeCustomExpression"_ustr, SH_NODE_CUSTOM_EXPRESSION);
  ntype.ui_name = "Custom Expression";
  ntype.ui_description =
      "Evaluate shader code from a text data-block with user-defined inputs. "
      "Each input is available as a variable with its socket name (Float is float, Integer is int, "
      "Boolean is bool, Vector is float3, Color is float4, Image is sampler2D: read it with "
      "texture()); assign the result to `out_value`. "
      "Scene access is available through `float2 ScreenUV()`, `float2 ViewSize()`, and "
      "`float3 SceneColor(float2 uv)`; these return zero in the vertex stage, and SceneColor "
      "requires a Blended material. Press Apply after editing the text. Only supported in EEVEE";
  ntype.enum_name_legacy = "CUSTOM_EXPRESSION";
  ntype.nclass = NODE_CLASS_SCRIPT;
  ntype.declare = file_ns::node_declare;
  ntype.draw_buttons = file_ns::node_buts;
  ntype.initfunc = file_ns::node_init;
  bke::node_type_storage(
      ntype, "NodeCustomExpression", file_ns::node_free_storage, file_ns::node_copy_storage);
  ntype.insert_link = file_ns::node_insert_link;
  ntype.register_operators = file_ns::node_operators;
  ntype.gpu_fn = file_ns::node_gpu;
  ntype.blend_write_storage_content = file_ns::node_blend_write;
  ntype.blend_data_read_storage_content = file_ns::node_blend_read;
  ntype.add_ui_poll = object_eevee_shader_nodes_poll;

  bke::node_register_type(ntype);
}

namespace nodes {

StructRNA **CustomExpressionItemsAccessor::item_srna = &RNA_NodeCustomExpressionInput;

void CustomExpressionItemsAccessor::blend_write_item(BlendWriter *writer,
                                                     const NodeCustomExpressionInput &item)
{
  writer->write_string(item.name);
}

void CustomExpressionItemsAccessor::blend_read_data_item(BlendDataReader *reader,
                                                         NodeCustomExpressionInput &item)
{
  BLO_read_string(reader, &item.name);
}

}  // namespace nodes
}  // namespace blender