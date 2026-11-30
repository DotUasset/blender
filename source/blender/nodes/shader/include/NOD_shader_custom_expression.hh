/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "DNA_node_types.h"

#include "NOD_socket_items.hh"
#include "NOD_socket_items_name_util.hh"

namespace blender::nodes {

struct CustomExpressionItemsAccessor : public blender::nodes::socket_items::SocketItemsAccessorDefaults {
  using ItemT = NodeCustomExpressionInput;
  static StructRNA **item_srna;
  static constexpr StringRefNull node_idname = "ShaderNodeCustomExpression";
  static constexpr bool has_type = true;
  static constexpr bool has_name = true;
  static constexpr bool has_name_validation = true;
  static constexpr bool has_custom_initial_name = true;
  static constexpr char unique_name_separator = '_';
  struct operator_idnames {
    static constexpr StringRefNull add_item = "NODE_OT_custom_expression_input_add";
    static constexpr StringRefNull remove_item = "NODE_OT_custom_expression_input_remove";
    static constexpr StringRefNull move_item = "NODE_OT_custom_expression_input_move";
  };
  struct ui_idnames {
    static constexpr StringRefNull list = "DATA_UL_custom_expression_inputs";
  };
  struct rna_names {
    static constexpr StringRefNull items = "input_items";
    static constexpr StringRefNull active_index = "active_input_index";
  };

  static blender::nodes::socket_items::SocketItemsRef<NodeCustomExpressionInput> get_items_from_node(
      bNode &node)
  {
    auto *storage = static_cast<NodeCustomExpression *>(node.storage);
    return {&storage->inputs, &storage->inputs_num, &storage->active_input_index};
  }

  static void copy_item(const NodeCustomExpressionInput &src, NodeCustomExpressionInput &dst)
  {
    dst.type = src.socket_type;
    dst.socket_type = src.socket_type;
    dst.socket_id = src.socket_id;
    dst.flag = src.flag;
    dst.min_value = src.min_value;
    dst.max_value = src.max_value;
    dst.name = BLI_strdup_null(src.name);
  }

  static void destruct_item(NodeCustomExpressionInput *item)
  {
    MEM_SAFE_DELETE(item->name);
  }

  static eNodeSocketDatatype get_socket_type(const NodeCustomExpressionInput &item)
  {
    return eNodeSocketDatatype(item.socket_type);
  }

  static char **get_name(NodeCustomExpressionInput &item)
  {
    return &item.name;
  }

  static bool supports_socket_type(const eNodeSocketDatatype socket_type, const int /*ntree_type*/)
  {
    return ELEM(socket_type, SOCK_FLOAT, SOCK_INT, SOCK_BOOLEAN, SOCK_VECTOR, SOCK_RGBA, SOCK_IMAGE);
  }

  static void init_with_socket_type_and_name(bNode &node,
                                             NodeCustomExpressionInput &item,
                                             const eNodeSocketDatatype socket_type,
                                             const char *name)
  {
    auto *storage = static_cast<NodeCustomExpression *>(node.storage);
    item.type = socket_type;
    item.socket_type = socket_type;
    item.socket_id = storage->next_socket_id++;
    blender::nodes::socket_items::set_item_name_and_make_unique<CustomExpressionItemsAccessor>(node, item, name);
  }

  static std::string custom_initial_name(const bNode &node, StringRef src_name)
  {
    return blender::nodes::socket_items::variable_name_find_short<CustomExpressionItemsAccessor>(node, src_name);
  }

  static std::string validate_name(const StringRef name)
  {
    return blender::nodes::socket_items::variable_name_validate(name);
  }

  static std::string socket_identifier_for_item(const NodeCustomExpressionInput &item)
  {
    return "input_" + std::to_string(item.socket_id);
  }

  static void blend_write_item(BlendWriter *writer, const ItemT &item);
  static void blend_read_data_item(BlendDataReader *reader, ItemT &item);
};

}  // namespace blender::nodes