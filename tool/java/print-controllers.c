#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>
#include <tree_sitter/api.h>

#include "sourceread-file.h"
#include "sourceread-treesitter.h"

extern const TSLanguage* tree_sitter_java(void);

/* ========================================================================== */
/*                              数据结构定义                                   */
/* ========================================================================== */

typedef struct {
  char* method_name;        /* 方法名，如 generate */
  char* full_signature;     /* 完整标识，如 ScenarioBillController#generate */
} sr_controller_method_t;

typedef struct {
  char* class_name;         /* Controller 类名 */
  char* file_path;          /* 对应的文件路径 */
  sr_controller_method_t* methods;
  size_t method_count;
  size_t method_capacity;
} sr_controller_info_t;

typedef struct {
  sr_controller_info_t* items;
  size_t count;
  size_t capacity;
} sr_controller_list_t;

/* ========================================================================== */
/*                              AST 辅助判别函数                              */
/* ========================================================================== */

/* 判断当前类是否为 Controller */
static bool
sr_is_controller_class(TSNode class_node, const char* class_name, const char* source_code)
{
  /* 规则 1: 类名以 "Controller" 结尾 */
  if (class_name) {
    size_t len = strlen(class_name);
    if (len >= 10 && strcmp(class_name + len - 10, "Controller") == 0) {
      return true;
    }
  }

  /* 规则 2: 类上标注了 @Controller 或 @RestController */
  TSNode modifiers = ts_node_child_by_field_name(class_node, "modifiers", 9);
  if (!ts_node_is_null(modifiers)) {
    uint32_t count = ts_node_child_count(modifiers);
    for (uint32_t i = 0; i < count; i++) {
      TSNode child = ts_node_child(modifiers, i);
      const char* type = ts_node_type(child);
      if (strcmp(type, "marker_annotation") == 0 || strcmp(type, "annotation") == 0) {
        TSNode ann_name_node = ts_node_child_by_field_name(child, "name", 4);
        if (!ts_node_is_null(ann_name_node)) {
          char* ann_name = sr_node_text(ann_name_node, source_code);
          if (ann_name) {
            bool matched = (strcmp(ann_name, "RestController") == 0 || 
                            strcmp(ann_name, "Controller") == 0);
            free(ann_name);
            if (matched) return true;
          }
        }
      }
    }
  }

  return false;
}

/* ========================================================================== */
/*                             AST 遍历与信息提取                             */
/* ========================================================================== */

static void
sr_scan_controller_class(TSNode class_node, const char* filepath, const char* source_code, sr_controller_list_t* list)
{
  TSNode name_node = ts_node_child_by_field_name(class_node, "name", 4);
  if (ts_node_is_null(name_node)) return;

  char* class_name = sr_node_text(name_node, source_code);
  if (!sr_is_controller_class(class_node, class_name, source_code)) {
    free(class_name);
    return;
  }

  /* 记录 Controller */
  if (list->count >= list->capacity) {
    list->capacity = (list->capacity == 0) ? 16 : list->capacity * 2;
    list->items = (sr_controller_info_t*)realloc(list->items, list->capacity * sizeof(sr_controller_info_t));
  }

  sr_controller_info_t* ctrl = &list->items[list->count++];
  ctrl->class_name = class_name;
  ctrl->file_path = strdup(filepath);
  ctrl->methods = NULL;
  ctrl->method_count = 0;
  ctrl->method_capacity = 0;

  /* 提取该 Controller 内所有方法 */
  TSNode body_node = ts_node_child_by_field_name(class_node, "body", 4);
  if (!ts_node_is_null(body_node)) {
    uint32_t child_count = ts_node_child_count(body_node);
    for (uint32_t i = 0; i < child_count; i++) {
      TSNode member = ts_node_child(body_node, i);
      if (strcmp(ts_node_type(member), "method_declaration") == 0) {
        TSNode m_name_node = ts_node_child_by_field_name(member, "name", 4);
        if (!ts_node_is_null(m_name_node)) {
          char* method_name = sr_node_text(m_name_node, source_code);

          if (ctrl->method_count >= ctrl->method_capacity) {
            ctrl->method_capacity = (ctrl->method_capacity == 0) ? 8 : ctrl->method_capacity * 2;
            ctrl->methods = (sr_controller_method_t*)realloc(ctrl->methods, ctrl->method_capacity * sizeof(sr_controller_method_t));
          }

          size_t full_len = strlen(ctrl->class_name) + 1 + strlen(method_name) + 1;
          char* full_sig = (char*)malloc(full_len);
          snprintf(full_sig, full_len, "%s#%s", ctrl->class_name, method_name);

          ctrl->methods[ctrl->method_count].method_name = method_name;
          ctrl->methods[ctrl->method_count].full_signature = full_sig;
          ctrl->method_count++;
        }
      }
    }
  }
}

static void
sr_find_classes_visitor(TSNode node, const char* filepath, const char* source_code, sr_controller_list_t* list)
{
  if (ts_node_is_null(node)) return;

  const char* type = ts_node_type(node);
  if (strcmp(type, "class_declaration") == 0) {
    sr_scan_controller_class(node, filepath, source_code, list);
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    sr_find_classes_visitor(ts_node_child(node, i), filepath, source_code, list);
  }
}

static void
sr_controller_file_handler(TSParser* parser, const char* nodetype, const char* filepath, void* userdata)
{
  (void)nodetype;
  sr_controller_list_t* list = (sr_controller_list_t*)userdata;
  char* source_code = sr_read_file(filepath);
  if (!source_code) return;

  TSTree* tree = ts_parser_parse_string(parser, NULL, source_code, strlen(source_code));
  if (tree) {
    TSNode root = ts_tree_root_node(tree);
    sr_find_classes_visitor(root, filepath, source_code, list);
    ts_tree_delete(tree);
  }
  free(source_code);
}

/* ========================================================================== */
/*                              打印输出与调度                                */
/* ========================================================================== */

void
sr_print_all_controllers_and_methods(const char* proj_path)
{
  TSParser* parser = ts_parser_new();
  if (!ts_parser_set_language(parser, tree_sitter_java())) {
    fprintf(stderr, "Failed to load Java grammar\n");
    ts_parser_delete(parser);
    return;
  }

  sr_controller_list_t list = {0};

  /* 扫描工程中的全部 .java 文件 */
  sr_walk_dir(proj_path, ".java", parser, "class_declaration", sr_controller_file_handler, &list);

  printf("\n================================================================================\n");
  printf("  Scan Result: Total Controllers: %zu\n", list.count);
  printf("================================================================================\n\n");

  size_t total_methods = 0;
  for (size_t i = 0; i < list.count; i++) {
    sr_controller_info_t* ctrl = &list.items[i];
    total_methods += ctrl->method_count;

    printf("[%zu] %s (Methods: %zu)\n", i + 1, ctrl->class_name, ctrl->method_count);
    printf("    File: %s\n", ctrl->file_path);
    for (size_t j = 0; j < ctrl->method_count; j++) {
      printf("    ├── %s\n", ctrl->methods[j].full_signature);
    }
    printf("\n");
  }

  printf("--------------------------------------------------------------------------------\n");
  printf("  Summary: Found %zu Controllers, %zu Methods in total.\n", list.count, total_methods);
  printf("--------------------------------------------------------------------------------\n\n");

  /* 释放内存 */
  for (size_t i = 0; i < list.count; i++) {
    sr_controller_info_t* ctrl = &list.items[i];
    for (size_t j = 0; j < ctrl->method_count; j++) {
      free(ctrl->methods[j].method_name);
      free(ctrl->methods[j].full_signature);
    }
    free(ctrl->methods);
    free(ctrl->class_name);
    free(ctrl->file_path);
  }
  free(list.items);
  ts_parser_delete(parser);
}

/* ========================================================================== */
/*                                   main                                     */
/* ========================================================================== */

int main(void)
{
  const char* project_dir = "/Users/christian/export/local/works/koron.com/abpms/03.Development/abpms-java";

  sr_print_all_controllers_and_methods(project_dir);

  return 0;
}