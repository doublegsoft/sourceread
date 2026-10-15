#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>
#include <tree_sitter/api.h>

#include "sourceread-file.h"
#include "sourceread-treesitter.h"

extern const TSLanguage* tree_sitter_java(void);

#define MAX_NAME_LEN 128
#define MAX_FIELDS   512

/* ========================================================================== */
/*                              数据结构定义                                   */
/* ========================================================================== */

typedef struct {
  char** class_names;
  size_t count;
  size_t capacity;
} sr_seen_classes_t;

/* ========================================================================== */
/*                             去重集合辅助操作                                */
/* ========================================================================== */

static void
sr_seen_classes_init(sr_seen_classes_t* set)
{
  set->capacity = 256;
  set->count = 0;
  set->class_names = (char**)malloc(set->capacity * sizeof(char*));
}

static bool
sr_seen_classes_check_and_add(sr_seen_classes_t* set, const char* class_name)
{
  for (size_t i = 0; i < set->count; i++) {
    if (strcmp(set->class_names[i], class_name) == 0) {
      return false; /* 已存在 */
    }
  }
  if (set->count >= set->capacity) {
    set->capacity *= 2;
    set->class_names = (char**)realloc(set->class_names, set->capacity * sizeof(char*));
  }
  set->class_names[set->count++] = strdup(class_name);
  return true;
}

static void
sr_seen_classes_free(sr_seen_classes_t* set)
{
  for (size_t i = 0; i < set->count; i++) {
    free(set->class_names[i]);
  }
  if (set->class_names) free(set->class_names);
  set->class_names = NULL;
  set->count = 0;
  set->capacity = 0;
}

/* ========================================================================== */
/*                          字段提取与 Bean 判定逻辑                           */
/* ========================================================================== */

/* 从 field_declaration 节点中提取变量标识符名 */
static void
sr_extract_field_names(TSNode field_node, const char* source_code, char field_names[MAX_FIELDS][MAX_NAME_LEN], int* field_count)
{
  uint32_t count = ts_node_child_count(field_node);
  for (uint32_t i = 0; i < count; i++) {
    TSNode child = ts_node_child(field_node, i);
    if (strcmp(ts_node_type(child), "variable_declarator") == 0) {
      TSNode name_node = ts_node_child_by_field_name(child, "name", 4);
      if (!ts_node_is_null(name_node) && *field_count < MAX_FIELDS) {
        char* fname = sr_node_text(name_node, source_code);
        if (fname) {
          /* 忽略常量字段 serialVersionUID */
          if (strcmp(fname, "serialVersionUID") != 0) {
            strncpy(field_names[*field_count], fname, MAX_NAME_LEN - 1);
            (*field_count)++;
          }
          free(fname);
        }
      }
    }
  }
}

/* 过滤接口（接口中不是实体 Bean） */
static bool
sr_is_inside_interface(TSNode node)
{
  TSNode parent = ts_node_parent(node);
  while (!ts_node_is_null(parent)) {
    if (strcmp(ts_node_type(parent), "interface_declaration") == 0) {
      return true;
    }
    parent = ts_node_parent(parent);
  }
  return false;
}

/*
** 核心判定：
** 1. 必须有字段定义 (field_count > 0)
** 2. 只有字段定义（类中 0 个方法声明，如 Lombok 标注的类）
** 3. 或者 90% 的字段定义都有对应的 getter 或 setter（允许存在其它方法）
*/
static bool
sr_is_bean_class(TSNode class_node, const char* source_code)
{
  if (sr_is_inside_interface(class_node)) {
    return false;
  }

  TSNode body_node = ts_node_child_by_field_name(class_node, "body", 4);
  if (ts_node_is_null(body_node)) return false;

  char field_names[MAX_FIELDS][MAX_NAME_LEN];
  int field_count = 0;
  bool field_has_accessor[MAX_FIELDS] = {false};

  uint32_t member_count = ts_node_child_count(body_node);
  int total_method_count = 0;

  /* 第一步：收集类中所有属性字段 */
  for (uint32_t i = 0; i < member_count; i++) {
    TSNode member = ts_node_child(body_node, i);
    if (strcmp(ts_node_type(member), "field_declaration") == 0) {
      sr_extract_field_names(member, source_code, field_names, &field_count);
    }
  }

  /* 没有字段定义的类直接排除 */
  if (field_count == 0) {
    return false;
  }

  /* 第二步：扫描类中所有方法，检查 getter/setter 匹配度（允许存在其它方法） */
  for (uint32_t i = 0; i < member_count; i++) {
    TSNode member = ts_node_child(body_node, i);
    const char* mtype = ts_node_type(member);

    if (strcmp(mtype, "method_declaration") == 0) {
      total_method_count++;

      TSNode name_node = ts_node_child_by_field_name(member, "name", 4);
      char* mname = sr_node_text(name_node, source_code);
      if (!mname) continue;

      bool is_get = (strncmp(mname, "get", 3) == 0 && isupper((unsigned char)mname[3])) ||
                    (strncmp(mname, "is", 2) == 0 && isupper((unsigned char)mname[2]));
      bool is_set = (strncmp(mname, "set", 3) == 0 && isupper((unsigned char)mname[3]));

      /* 若为 Getter 或 Setter，尝试关联到对应的字段 */
      if (is_get || is_set) {
        const char* prop_name = is_set ? (mname + 3) : (strncmp(mname, "get", 3) == 0 ? mname + 3 : mname + 2);
        for (int f = 0; f < field_count; f++) {
          if (strcasecmp(field_names[f], prop_name) == 0) {
            field_has_accessor[f] = true;
            break;
          }
        }
      }

      free(mname);
    }
  }

  /* 【条件 1】：只有字段定义（方法数为 0，典型 Lombok 注解实体类） */
  if (total_method_count == 0) {
    return true;
  }

  /* 【条件 2】：90% 的字段定义都有对应的 getter 或 setter */
  int accessor_matched_count = 0;
  for (int f = 0; f < field_count; f++) {
    if (field_has_accessor[f]) {
      accessor_matched_count++;
    }
  }

  double coverage = (double)accessor_matched_count / (double)field_count;
  return (coverage >= 0.90);
}

/* ========================================================================== */
/*                              遍历与输出逻辑                                 */
/* ========================================================================== */

static void
sr_find_beans_visitor(TSNode node, const char* source_code, sr_seen_classes_t* seen_set)
{
  if (ts_node_is_null(node)) return;

  const char* type = ts_node_type(node);
  if (strcmp(type, "class_declaration") == 0) {
    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    if (!ts_node_is_null(name_node)) {
      char* cname = sr_node_text(name_node, source_code);
      if (cname) {
        /* 判定是否满足 Bean 条件 */
        if (sr_is_bean_class(node, source_code)) {
          if (sr_seen_classes_check_and_add(seen_set, cname)) {
            char* raw_class_code = sr_node_text(node, source_code);
            if (raw_class_code) {
              /* 缩进为 2 格式化输出 */
              char* formatted_code = sr_format_code(raw_class_code, 2);

              printf("// ============================================================================\n");
              printf("%s\n", cname);
              printf("%s\n\n", formatted_code ? formatted_code : raw_class_code);

              if (formatted_code) free(formatted_code);
              free(raw_class_code);
            }
          }
        }
        free(cname);
      }
    }
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    sr_find_beans_visitor(ts_node_child(node, i), source_code, seen_set);
  }
}

static void
sr_file_handler_find_beans(TSParser* parser, const char* nodetype, const char* filepath, void* userdata)
{
  (void)nodetype;
  sr_seen_classes_t* seen_set = (sr_seen_classes_t*)userdata;

  char* source = sr_read_file(filepath);
  if (!source) return;

  TSTree* tree = ts_parser_parse_string(parser, NULL, source, strlen(source));
  if (tree) {
    TSNode root = ts_tree_root_node(tree);
    sr_find_beans_visitor(root, source, seen_set);
    ts_tree_delete(tree);
  }
  free(source);
}

/* ========================================================================== */
/*                                核心对外接口                                 */
/* ========================================================================== */

void
sr_find_all_bean_objects(const char* proj_path)
{
  TSParser* parser = ts_parser_new();
  if (!ts_parser_set_language(parser, tree_sitter_java())) {
    fprintf(stderr, "Failed to load Java grammar\n");
    ts_parser_delete(parser);
    return;
  }

  sr_seen_classes_t seen_set;
  sr_seen_classes_init(&seen_set);

  sr_walk_dir(proj_path, ".java", parser, "class_declaration", sr_file_handler_find_beans, &seen_set);

  /* 输出结尾分割线 */
  printf("// ============================================================================\n");

  sr_seen_classes_free(&seen_set);
  ts_parser_delete(parser);
}

/* ========================================================================== */
/*                                   main                                     */
/* ========================================================================== */

int main(void)
{
  const char* project_dir = "/Users/christian/export/local/works/koron.com/abpms/03.Development/abpms-java";

  sr_find_all_bean_objects(project_dir);
  return 0;
}