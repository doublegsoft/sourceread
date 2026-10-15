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

/* 去重集合 */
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
/*                             AST 辅助识别工具                               */
/* ========================================================================== */

static bool
sr_str_ends_with(const char* str, const char* suffix)
{
  if (!str || !suffix) return false;
  size_t len_str = strlen(str);
  size_t len_suf = strlen(suffix);
  if (len_suf > len_str) return false;
  return strcasecmp(str + len_str - len_suf, suffix) == 0;
}

/* 获取当前节点的父级类声明 (仅匹配 class_declaration) */
static TSNode
sr_get_enclosing_class_decl(TSNode node)
{
  TSNode parent = ts_node_parent(node);
  while (!ts_node_is_null(parent)) {
    const char* type = ts_node_type(parent);
    /* 仅匹配真正的类实现，排除 interface_declaration */
    if (strcmp(type, "class_declaration") == 0 ||
        strcmp(type, "record_declaration") == 0) {
      return parent;
    }
    parent = ts_node_parent(parent);
  }
  return parent;
}

/* 检查是否带有 @Service 注解 */
static bool
sr_has_service_annotation(TSNode class_node, const char* source_code)
{
  TSNode modifiers = ts_node_child_by_field_name(class_node, "modifiers", 9);
  if (ts_node_is_null(modifiers)) {
    uint32_t count = ts_node_child_count(class_node);
    for (uint32_t i = 0; i < count; i++) {
      TSNode child = ts_node_child(class_node, i);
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
            /* 匹配 @Service 或 @org.springframework.stereotype.Service */
            bool is_service = (strcmp(anno_name, "Service") == 0 ||
                               sr_str_ends_with(anno_name, ".Service"));
            free(anno_name);
            if (is_service) return true;
          }
        }
      }
    }
  }
  return false;
}

/* 判定当前类是否为 Service Implementation */
static bool
sr_is_service_impl_class(TSNode class_node, const char* source_code, char** out_class_name)
{
  if (ts_node_is_null(class_node)) return false;

  TSNode name_node = ts_node_child_by_field_name(class_node, "name", 4);
  if (ts_node_is_null(name_node)) return false;

  char* class_name = sr_node_text(name_node, source_code);
  if (!class_name) return false;

  bool is_impl = false;

  /* 条件1: 类名以 ServiceImpl 结尾 (标准分层规范) */
  if (sr_str_ends_with(class_name, "ServiceImpl")) {
    is_impl = true;
  }
  /* 条件2: 包含 @Service 注解，且不是抽象类 */
  else if (sr_has_service_annotation(class_node, source_code)) {
    is_impl = true;
  }

  if (is_impl && out_class_name) {
    *out_class_name = class_name;
  } else {
    free(class_name);
  }

  return is_impl;
}

/* 过滤 getter / setter 等单行逻辑，只看核心业务方法 */
static bool
sr_is_trivial_accessor(TSNode body_node, const char* method_name)
{
  if (ts_node_is_null(body_node)) return true;

  /* 如果是经典 getter / setter 命名 */
  if (method_name) {
    bool is_get = (strncmp(method_name, "get", 3) == 0 && isupper((unsigned char)method_name[3]));
    bool is_set = (strncmp(method_name, "set", 3) == 0 && isupper((unsigned char)method_name[3]));
    bool is_is  = (strncmp(method_name, "is", 2) == 0 && isupper((unsigned char)method_name[2]));

    if (is_get || is_set || is_is) {
      uint32_t count = ts_node_child_count(body_node);
      size_t stmts = 0;
      for (uint32_t i = 0; i < count; i++) {
        const char* type = ts_node_type(ts_node_child(body_node, i));
        if (strcmp(type, "{") != 0 && strcmp(type, "}") != 0 &&
            strcmp(type, ";") != 0 && strcmp(type, "comment") != 0) {
          stmts++;
        }
      }
      if (stmts <= 1) return true;
    }
  }
  return false;
}

/* ========================================================================== */
/*                              AST 访问与处理                                */
/* ========================================================================== */

static void
sr_collect_service_impl_methods_visitor(TSNode node, const char* source_code, sr_seen_set_t* seen_set)
{
  if (ts_node_is_null(node)) return;

  const char* type = ts_node_type(node);

  /* 仅处理具有具体实现的方法 (排除构造函数 constructor_declaration 和无实现抽象方法) */
  if (strcmp(type, "method_declaration") == 0) {
    TSNode body = ts_node_child_by_field_name(node, "body", 4);

    /* 必须有方法体 (实现类的方法肯定有 body) */
    if (!ts_node_is_null(body)) {
      TSNode class_node = sr_get_enclosing_class_decl(node);
      char* class_name = NULL;

      if (sr_is_service_impl_class(class_node, source_code, &class_name)) {
        TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
        if (!ts_node_is_null(name_node)) {
          char* mname = sr_node_text(name_node, source_code);

          /* 过滤常规 getter / setter */
          if (!sr_is_trivial_accessor(body, mname)) {
            char signature[512];
            snprintf(signature, sizeof(signature), "%s#%s", class_name, mname);

            /* 去重输出 */
            if (sr_seen_set_check_and_add(seen_set, signature)) {
              char* raw_code = sr_node_text(node, source_code);
              if (raw_code) {
                char* formatted_code = sr_format_code(raw_code, 2);

                printf("// ============================================================================\n");
                printf("// Service Impl Method: %s\n", signature);
                printf("%s\n\n", formatted_code ? formatted_code : raw_code);

                if (formatted_code) free(formatted_code);
                free(raw_code);
              }
            }
          }
          free(mname);
        }
        free(class_name);
      }
    }
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    sr_collect_service_impl_methods_visitor(ts_node_child(node, i), source_code, seen_set);
  }
}

static void
sr_file_handler(TSParser* parser, const char* nodetype, const char* filepath, void* userdata)
{
  (void)nodetype;
  sr_seen_set_t* seen_set = (sr_seen_set_t*)userdata;

  char* source = sr_read_file(filepath);
  if (!source) return;

  TSTree* tree = ts_parser_parse_string(parser, NULL, source, strlen(source));
  if (tree) {
    TSNode root = ts_tree_root_node(tree);
    sr_collect_service_impl_methods_visitor(root, source, seen_set);
    ts_tree_delete(tree);
  }
  free(source);
}

/* ========================================================================== */
/*                                核心入口函数                                 */
/* ========================================================================== */

void
sr_find_all_service_impl_methods(const char* proj_path)
{
  TSParser* parser = ts_parser_new();
  if (!ts_parser_set_language(parser, tree_sitter_java())) {
    fprintf(stderr, "Failed to load Java grammar\n");
    ts_parser_delete(parser);
    return;
  }

  sr_seen_set_t seen_set = { .signatures = NULL, .count = 0, .capacity = 0 };

  /* 遍历 Java 文件并提取 Service 实现方法 */
  sr_walk_dir(proj_path, ".java", parser, "method_declaration", sr_file_handler, &seen_set);

  printf("// ============================================================================\n");
  printf("// Total unique service implementation methods found: %zu\n", seen_set.count);

  sr_seen_set_free(&seen_set);
  ts_parser_delete(parser);
}

/* ========================================================================== */
/*                                   main                                     */
/* ========================================================================== */

int main(void)
{
  const char* project_dir = "/Users/christian/export/local/works/koron.com/abpms/03.Development/abpms-java";

  sr_find_all_service_impl_methods(project_dir);
  return 0;
}