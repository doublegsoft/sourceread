#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>
#include <tree_sitter/api.h>

#include "sourceread-file.h"
#include "sourceread-treesitter.h"

extern const TSLanguage* tree_sitter_java(void);

#define MAX_NAME_LEN 256

/* 已收集输出的签名集合（防止重复收集） */
typedef struct {
  char** signatures; /* 格式: "ClassName#method_name" */
  size_t count;
  size_t capacity;
} sr_seen_set_t;

static bool
sr_seen_set_check_and_add(sr_seen_set_t* set, const char* signature)
{
  for (size_t i = 0; i < set->count; i++) {
    if (strcmp(set->signatures[i], signature) == 0) {
      return false;
    }
  }
  if (set->count >= set->capacity) {
    set->capacity = set->capacity == 0 ? 512 : set->capacity * 2;
    set->signatures = (char**)realloc(set->signatures, set->capacity * sizeof(char*));
  }
  set->signatures[set->count++] = strdup(signature);
  return true;
}

static void
sr_seen_set_free(sr_seen_set_t* set)
{
  for (size_t i = 0; i < set->count; i++) {
    free(set->signatures[i]);
  }
  if (set->signatures) free(set->signatures);
  set->signatures = NULL;
  set->count = 0;
  set->capacity = 0;
}

/* ========================================================================== */
/*                             AST 辅助解析工具                               */
/* ========================================================================== */

/* 判断节点名称是否以特定后缀结尾（大小写不敏感判断） */
static bool
sr_str_ends_with(const char* str, const char* suffix)
{
  if (!str || !suffix) return false;
  size_t len_str = strlen(str);
  size_t len_suf = strlen(suffix);
  if (len_suf > len_str) return false;
  return strcasecmp(str + len_str - len_suf, suffix) == 0;
}

/* 获取直接包裹当前方法的 class 或 interface 声明节点 */
static TSNode
sr_get_enclosing_type_decl(TSNode node)
{
  TSNode parent = ts_node_parent(node);
  while (!ts_node_is_null(parent)) {
    const char* type = ts_node_type(parent);
    if (strcmp(type, "interface_declaration") == 0 ||
        strcmp(type, "class_declaration") == 0 ||
        strcmp(type, "record_declaration") == 0) {
      return parent;
    }
    parent = ts_node_parent(parent);
  }
  return parent;
}

/* 检查类型节点是否带有 @Mapper 注解 */
static bool
sr_has_mapper_annotation(TSNode type_node, const char* source_code)
{
  TSNode modifiers = ts_node_child_by_field_name(type_node, "modifiers", 9);
  if (ts_node_is_null(modifiers)) {
    /* 某些语法树版本 modifiers 可能是普通子节点 */
    uint32_t count = ts_node_child_count(type_node);
    for (uint32_t i = 0; i < count; i++) {
      TSNode child = ts_node_child(type_node, i);
      if (strcmp(ts_node_type(child), "modifiers") == 0) {
        modifiers = child;
        break;
      }
    }
  }

  if (!ts_node_is_null(modifiers)) {
    uint32_t mod_count = ts_node_child_count(modifiers);
    for (uint32_t i = 0; i < mod_count; i++) {
      TSNode mod = ts_node_child(modifiers, i);
      const char* mtype = ts_node_type(mod);
      if (strcmp(mtype, "marker_annotation") == 0 || strcmp(mtype, "annotation") == 0) {
        TSNode anno_name_node = ts_node_child_by_field_name(mod, "name", 4);
        if (!ts_node_is_null(anno_name_node)) {
          char* anno_name = sr_node_text(anno_name_node, source_code);
          if (anno_name) {
            bool is_mapper = (strstr(anno_name, "Mapper") != NULL);
            free(anno_name);
            if (is_mapper) return true;
          }
        }
      }
    }
  }
  return false;
}

/* 判断当前类/接口是否为 Mapper */
static bool
sr_is_mapper_type(TSNode type_node, const char* source_code, char** out_type_name)
{
  if (ts_node_is_null(type_node)) return false;

  TSNode name_node = ts_node_child_by_field_name(type_node, "name", 4);
  if (ts_node_is_null(name_node)) return false;

  char* type_name = sr_node_text(name_node, source_code);
  if (!type_name) return false;

  bool is_mapper = false;

  /* 条件1: 类名/接口名以 "Mapper" 结尾 (例如 UserMapper) */
  if (sr_str_ends_with(type_name, "Mapper")) {
    is_mapper = true;
  }
  /* 条件2: 带有 @Mapper 注解 */
  else if (sr_has_mapper_annotation(type_node, source_code)) {
    is_mapper = true;
  }

  if (is_mapper && out_type_name) {
    *out_type_name = type_name;
  } else {
    free(type_name);
  }

  return is_mapper;
}

/* ========================================================================== */
/*                             AST 遍历与收集                                 */
/* ========================================================================== */

static void
sr_collect_mapper_methods_visitor(TSNode node, const char* source_code, sr_seen_set_t* seen_set)
{
  if (ts_node_is_null(node)) return;

  const char* type = ts_node_type(node);

  /* 适配 method_declaration (类方法与接口缺省方法) 和 interface_method_declaration (部分旧版本 grammar 中的接口抽象方法) */
  if (strcmp(type, "method_declaration") == 0 || strcmp(type, "interface_method_declaration") == 0) {
    TSNode type_node = sr_get_enclosing_type_decl(node);
    char* class_name = NULL;

    /* 确认其属于 Mapper */
    if (sr_is_mapper_type(type_node, source_code, &class_name)) {
      TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
      if (!ts_node_is_null(name_node)) {
        char* mname = sr_node_text(name_node, source_code);

        char signature[512];
        snprintf(signature, sizeof(signature), "%s#%s", class_name, mname);

        /* 去重打印 */
        if (sr_seen_set_check_and_add(seen_set, signature)) {
          char* raw_code = sr_node_text(node, source_code);
          if (raw_code) {
            /* 格式化代码，统一缩进为 2 */
            char* formatted_code = sr_format_code(raw_code, 2);

            printf("// ============================================================================\n");
            printf("// Mapper Method: %s\n", signature);
            printf("%s\n\n", formatted_code ? formatted_code : raw_code);

            if (formatted_code) free(formatted_code);
            free(raw_code);
          }
        }
        free(mname);
      }
      free(class_name);
    }
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    sr_collect_mapper_methods_visitor(ts_node_child(node, i), source_code, seen_set);
  }
}

static void
sr_file_handler(TSParser* parser, const char* nodetype, const char* filepath, void* userdata)
{
  (void)nodetype;
  sr_seen_set_t* seen_set = (sr_seen_set_t*)userdata;

  /* 快速路径剪枝：如果不包含 Mapper 关键字且路径也没有 Mapper，某些情况可加速，但此处走 AST 保证稳妥 */
  char* source = sr_read_file(filepath);
  if (!source) return;

  TSTree* tree = ts_parser_parse_string(parser, NULL, source, strlen(source));
  if (tree) {
    TSNode root = ts_tree_root_node(tree);
    sr_collect_mapper_methods_visitor(root, source, seen_set);
    ts_tree_delete(tree);
  }
  free(source);
}

/* ========================================================================== */
/*                                核心入口函数                                 */
/* ========================================================================== */

void
sr_find_all_mapper_methods(const char* proj_path)
{
  TSParser* parser = ts_parser_new();
  if (!ts_parser_set_language(parser, tree_sitter_java())) {
    fprintf(stderr, "Failed to load Java grammar\n");
    ts_parser_delete(parser);
    return;
  }

  sr_seen_set_t seen_set = { .signatures = NULL, .count = 0, .capacity = 0 };

  /* 遍历 Java 文件并提取 */
  sr_walk_dir(proj_path, ".java", parser, "method_declaration", sr_file_handler, &seen_set);

  printf("// ============================================================================\n");
  printf("// Total unique mapper methods found: %zu\n", seen_set.count);

  sr_seen_set_free(&seen_set);
  ts_parser_delete(parser);
}

/* ========================================================================== */
/*                                   main                                     */
/* ========================================================================== */

int main(void)
{
  const char* project_dir = "/Users/christian/export/local/works/koron.com/abpms/03.Development/abpms-java";

  sr_find_all_mapper_methods(project_dir);
  return 0;
}