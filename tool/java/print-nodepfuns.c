#include <stdio.h>
#include <stdlib.h>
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

#define MAX_NAME_LEN    128
#define INITIAL_CAPACITY 1024

/* 记录项目内定义的一个方法 */
typedef struct {
  char class_name[MAX_NAME_LEN];
  char method_name[MAX_NAME_LEN];
} sr_method_def_t;

/* 全局方法定义注册表 (Pass 1) */
typedef struct {
  sr_method_def_t* items;
  size_t count;
  size_t capacity;
} sr_method_registry_t;

/* 已输出的方法集合（用于保证不重复输出） */
typedef struct {
  char** signatures; /* 格式: "ClassName#method_name" */
  size_t count;
  size_t capacity;
} sr_seen_set_t;

/* Pass 2 检查单一方法调用的上下文 */
typedef struct {
  const sr_method_registry_t* registry;
  const char* current_class;
  const char* current_method;
  bool has_internal_dep; /* 是否依赖了项目内的其它方法 */
} sr_dep_check_ctx_t;

typedef struct {
  const sr_method_registry_t* registry;
  sr_seen_set_t* seen_set;
} sr_check_pass_ctx_t;

/* ========================================================================== */
/*                             去重与注册表辅助操作                            */
/* ========================================================================== */

static void
sr_registry_init(sr_method_registry_t* reg)
{
  reg->capacity = INITIAL_CAPACITY;
  reg->count = 0;
  reg->items = (sr_method_def_t*)malloc(reg->capacity * sizeof(sr_method_def_t));
}

static void
sr_registry_free(sr_method_registry_t* reg)
{
  if (reg->items) free(reg->items);
  reg->items = NULL;
  reg->count = 0;
  reg->capacity = 0;
}

static void
sr_registry_add(sr_method_registry_t* reg, const char* cname, const char* mname)
{
  if (reg->count >= reg->capacity) {
    reg->capacity *= 2;
    reg->items = (sr_method_def_t*)realloc(reg->items, reg->capacity * sizeof(sr_method_def_t));
  }
  sr_method_def_t* def = &reg->items[reg->count++];
  strncpy(def->class_name, cname ? cname : "AnonymousClass", MAX_NAME_LEN - 1);
  strncpy(def->method_name, mname, MAX_NAME_LEN - 1);
}

/* 检查被调用的方法是否在项目内被定义（忽略自身递归） */
static bool
sr_registry_contains_method(const sr_method_registry_t* reg, const char* mname, const char* curr_cname, const char* curr_mname)
{
  for (size_t i = 0; i < reg->count; i++) {
    if (strcmp(reg->items[i].method_name, curr_mname) == 0 &&
        strcmp(reg->items[i].class_name, curr_cname) == 0) {
      continue;
    }
    if (strcmp(reg->items[i].method_name, mname) == 0) {
      return true;
    }
  }
  return false;
}

/* 检查并添加已输出签名，返回 true 表示首次添加（不重复），false 表示已存在（重复） */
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

/* 获取当前语法节点所属的类名 */
static char*
sr_get_enclosing_class_name(TSNode node, const char* source_code)
{
  TSNode parent = ts_node_parent(node);
  while (!ts_node_is_null(parent)) {
    const char* type = ts_node_type(parent);
    if (strcmp(type, "class_declaration") == 0 ||
        strcmp(type, "enum_declaration") == 0 ||
        strcmp(type, "record_declaration") == 0) {
      TSNode class_name_node = ts_node_child_by_field_name(parent, "name", 4);
      if (!ts_node_is_null(class_name_node)) {
        return sr_node_text(class_name_node, source_code);
      }
      return strdup("AnonymousClass");
    }
    parent = ts_node_parent(parent);
  }
  return strdup("Global");
}

/* 过滤接口（忽略抽象方法） */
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

/* ========================================================================== */
/*                 Getter / Setter 与单行简单方法过滤逻辑                       */
/* ========================================================================== */

static bool
sr_is_trivial_or_accessor(TSNode body_node, const char* method_name)
{
  if (ts_node_is_null(body_node)) return true;

  /* 1. 统计有效语句数量（剔除大括号、分号和注释） */
  uint32_t total_children = ts_node_child_count(body_node);
  TSNode stmts[8];
  size_t stmt_count = 0;

  for (uint32_t i = 0; i < total_children; i++) {
    TSNode child = ts_node_child(body_node, i);
    const char* ctype = ts_node_type(child);
    if (strcmp(ctype, "{") == 0 || strcmp(ctype, "}") == 0 ||
        strcmp(ctype, ";") == 0 || strcmp(ctype, "comment") == 0) {
      continue;
    }
    if (stmt_count < 8) {
      stmts[stmt_count++] = child;
    } else {
      stmt_count++;
    }
  }

  /* 空方法体 -> 过滤 */
  if (stmt_count == 0) return true;

  /* 2. 检查是否只有一行 return 或一行赋值 */
  if (stmt_count == 1) {
    const char* stype = ts_node_type(stmts[0]);

    /* 规则：只有一行 return 语句 */
    if (strcmp(stype, "return_statement") == 0) {
      return true;
    }

    /* 规则：只有一行赋值语句 (形如 expression_statement -> assignment_expression) */
    if (strcmp(stype, "expression_statement") == 0) {
      uint32_t expr_children = ts_node_child_count(stmts[0]);
      for (uint32_t j = 0; j < expr_children; j++) {
        TSNode expr_child = ts_node_child(stmts[0], j);
        if (strcmp(ts_node_type(expr_child), "assignment_expression") == 0) {
          return true;
        }
      }
    }
  }

  /* 3. 典型 Getter / Setter / Is 命名过滤 */
  if (method_name) {
    bool is_get = (strncmp(method_name, "get", 3) == 0 && isupper((unsigned char)method_name[3]));
    bool is_set = (strncmp(method_name, "set", 3) == 0 && isupper((unsigned char)method_name[3]));
    bool is_is  = (strncmp(method_name, "is", 2) == 0 && isupper((unsigned char)method_name[2]));

    /* 如果是 getter/setter 结构且逻辑语句不超过 2 条，认定为样板代码过滤 */
    if ((is_get || is_set || is_is) && stmt_count <= 2) {
      return true;
    }
  }

  return false;
}

/* ========================================================================== */
/*               Pass 1: 收集项目中所有的非抽象方法定义                          */
/* ========================================================================== */

static void
sr_collect_definitions_visitor(TSNode node, const char* source_code, sr_method_registry_t* reg)
{
  if (ts_node_is_null(node)) return;

  const char* type = ts_node_type(node);
  if (strcmp(type, "method_declaration") == 0) {
    if (!sr_is_inside_interface(node)) {
      TSNode body = ts_node_child_by_field_name(node, "body", 4);
      if (!ts_node_is_null(body)) {
        TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
        if (!ts_node_is_null(name_node)) {
          char* mname = sr_node_text(name_node, source_code);
          char* cname = sr_get_enclosing_class_name(node, source_code);

          sr_registry_add(reg, cname, mname);

          free(mname);
          free(cname);
        }
      }
    }
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    sr_collect_definitions_visitor(ts_node_child(node, i), source_code, reg);
  }
}

static void
sr_file_handler_collect(TSParser* parser, const char* nodetype, const char* filepath, void* userdata)
{
  (void)nodetype;
  sr_method_registry_t* reg = (sr_method_registry_t*)userdata;

  char* source = sr_read_file(filepath);
  if (!source) return;

  TSTree* tree = ts_parser_parse_string(parser, NULL, source, strlen(source));
  if (tree) {
    TSNode root = ts_tree_root_node(tree);
    sr_collect_definitions_visitor(root, source, reg);
    ts_tree_delete(tree);
  }
  free(source);
}

/* ========================================================================== */
/*       Pass 2: 依赖检测 + 过滤 Getter/Setter + 格式化输出 (缩进=2)          */
/* ========================================================================== */

static void
sr_detect_call_dependency_visitor(TSNode node, const char* source_code, sr_dep_check_ctx_t* ctx)
{
  if (ctx->has_internal_dep || ts_node_is_null(node)) return;

  const char* type = ts_node_type(node);
  if (strcmp(type, "method_invocation") == 0) {
    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    if (!ts_node_is_null(name_node)) {
      char* invoked_mname = sr_node_text(name_node, source_code);
      if (invoked_mname) {
        if (sr_registry_contains_method(ctx->registry, invoked_mname, ctx->current_class, ctx->current_method)) {
          ctx->has_internal_dep = true;
        }
        free(invoked_mname);
      }
    }
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    if (ctx->has_internal_dep) break;
    sr_detect_call_dependency_visitor(ts_node_child(node, i), source_code, ctx);
  }
}

static void
sr_find_no_dep_methods_visitor(TSNode node, const char* source_code, sr_check_pass_ctx_t* pass_ctx)
{
  if (ts_node_is_null(node)) return;

  const char* type = ts_node_type(node);
  if (strcmp(type, "method_declaration") == 0) {
    if (!sr_is_inside_interface(node)) {
      TSNode body = ts_node_child_by_field_name(node, "body", 4);
      if (!ts_node_is_null(body)) {
        TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
        char* mname = sr_node_text(name_node, source_code);
        char* cname = sr_get_enclosing_class_name(node, source_code);

        /* 【核心过滤】：剔除 setter/getter 以及单行 return 或赋值的方法 */
        if (sr_is_trivial_or_accessor(body, mname)) {
          free(mname);
          free(cname);
          return;
        }

        sr_dep_check_ctx_t ctx = {
          .registry = pass_ctx->registry,
          .current_class = cname,
          .current_method = mname,
          .has_internal_dep = false
        };

        /* 检查当前方法体内调用的所有函数 */
        sr_detect_call_dependency_visitor(body, source_code, &ctx);

        /* 认定为有实际逻辑的 No Dependent Function */
        if (!ctx.has_internal_dep) {
          char signature[256];
          snprintf(signature, sizeof(signature), "%s#%s", cname, mname);

          /* 唯一性判定：未输出过的签名才予以打印 */
          if (sr_seen_set_check_and_add(pass_ctx->seen_set, signature)) {
            char* raw_method_code = sr_node_text(node, source_code);
            if (raw_method_code) {
              /* 缩进设置为 2 */
              char* formatted_code = sr_format_code(raw_method_code, 2);

              /* 【增强输出】：增加函数之间的清晰分隔线 */
              printf("// ============================================================================\n");
              printf("%s\n", signature);
              printf("%s\n\n", formatted_code ? formatted_code : raw_method_code);

              if (formatted_code) free(formatted_code);
              free(raw_method_code);
            }
          }
        }

        free(mname);
        free(cname);
      }
    }
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    sr_find_no_dep_methods_visitor(ts_node_child(node, i), source_code, pass_ctx);
  }
}

static void
sr_file_handler_check(TSParser* parser, const char* nodetype, const char* filepath, void* userdata)
{
  (void)nodetype;
  sr_check_pass_ctx_t* pass_ctx = (sr_check_pass_ctx_t*)userdata;

  char* source = sr_read_file(filepath);
  if (!source) return;

  TSTree* tree = ts_parser_parse_string(parser, NULL, source, strlen(source));
  if (tree) {
    TSNode root = ts_tree_root_node(tree);
    sr_find_no_dep_methods_visitor(root, source, pass_ctx);
    ts_tree_delete(tree);
  }
  free(source);
}

/* ========================================================================== */
/*                                核心入口函数                                 */
/* ========================================================================== */

void
sr_find_all_no_dependent_functions(const char* proj_path)
{
  TSParser* parser = ts_parser_new();
  if (!ts_parser_set_language(parser, tree_sitter_java())) {
    fprintf(stderr, "Failed to load Java grammar\n");
    ts_parser_delete(parser);
    return;
  }

  /* 阶段 1: 扫描并注册全项目所有方法名 */
  sr_method_registry_t reg;
  sr_registry_init(&reg);
  sr_walk_dir(proj_path, ".java", parser, "method_declaration", sr_file_handler_collect, &reg);

  /* 阶段 2: 依赖检测、去重、过滤样板代码并在 2 格缩进格式化后输出 */
  sr_seen_set_t seen_set = { .signatures = NULL, .count = 0, .capacity = 0 };
  sr_check_pass_ctx_t pass_ctx = {
    .registry = &reg,
    .seen_set = &seen_set
  };

  sr_walk_dir(proj_path, ".java", parser, "method_declaration", sr_file_handler_check, &pass_ctx);

  /* 输出结尾分割线 */
  printf("// ============================================================================\n");

  /* 清理堆内存资源 */
  sr_seen_set_free(&seen_set);
  sr_registry_free(&reg);
  ts_parser_delete(parser);
}

/* ========================================================================== */
/*                                   main                                     */
/* ========================================================================== */

int main(void)
{
  const char* project_dir = "/Users/christian/export/local/works/koron.com/abpms/03.Development/abpms-java";

  sr_find_all_no_dependent_functions(project_dir);
  return 0;
}