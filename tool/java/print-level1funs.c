#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>
#include <tree_sitter/api.h>

#include "sourceread-file.h"
#include "sourceread-treesitter.h"

extern const TSLanguage* tree_sitter_java(void);

#define MAX_NAME_LEN    128
#define INITIAL_CAPACITY 1024

/* ========================================================================== */
/*                              数据结构定义                                   */
/* ========================================================================== */

/* 方法定义信息 */
typedef struct {
  char class_name[MAX_NAME_LEN];
  char method_name[MAX_NAME_LEN];
} sr_method_def_t;

/* 全局方法定义注册表 */
typedef struct {
  sr_method_def_t* items;
  size_t count;
  size_t capacity;
} sr_method_registry_t;

/* 从 nodepfuns.txt 解析出来的 no-dep 函数列表 */
typedef struct {
  sr_method_def_t* items;
  size_t count;
  size_t capacity;
} sr_nodep_set_t;

/* 去重输出集合 */
typedef struct {
  char** signatures;
  size_t count;
  size_t capacity;
} sr_seen_set_t;

/* 单一方法依赖检查上下文 */
typedef struct {
  const sr_method_registry_t* project_reg;
  const sr_nodep_set_t* nodep_set;
  const char* current_class;
  const char* current_method;

  bool has_nodep_call;      /* 是否至少调用了 1 个 no-dep 函数 */
  bool has_other_proj_call; /* 是否调用了项目内非 no-dep 的函数 (淘汰标志) */
} sr_level1_check_ctx_t;

typedef struct {
  const sr_method_registry_t* project_reg;
  const sr_nodep_set_t* nodep_set;
  sr_seen_set_t* seen_set;
} sr_scan_ctx_t;

/* ========================================================================== */
/*                             集合与注册表操作                                */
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

/* 检查被调用的方法是否在项目内被定义过（排除自身递归） */
static bool
sr_project_contains_method(const sr_method_registry_t* reg, const char* mname, const char* curr_cname, const char* curr_mname)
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

/* 检查方法是否属于 nodep 集合 */
static bool
sr_is_in_nodep_set(const sr_nodep_set_t* set, const char* mname)
{
  for (size_t i = 0; i < set->count; i++) {
    if (strcmp(set->items[i].method_name, mname) == 0) {
      return true;
    }
  }
  return false;
}

/* 检查具体类和方法名是否属于 nodep 集合 */
static bool
sr_is_exact_in_nodep_set(const sr_nodep_set_t* set, const char* cname, const char* mname)
{
  for (size_t i = 0; i < set->count; i++) {
    if (strcmp(set->items[i].method_name, mname) == 0 &&
        strcmp(set->items[i].class_name, cname) == 0) {
      return true;
    }
  }
  return false;
}

/* ========================================================================== */
/*                       解析 nodepfuns.txt 文件                               */
/* ========================================================================== */

static void
sr_load_nodepfuns_file(const char* filepath, sr_nodep_set_t* set)
{
  set->capacity = 512;
  set->count = 0;
  set->items = (sr_method_def_t*)malloc(set->capacity * sizeof(sr_method_def_t));

  FILE* fp = fopen(filepath, "r");
  if (!fp) {
    fprintf(stderr, "[Error] Failed to open nodep file: %s\n", filepath);
    return;
  }

  char line[512];
  while (fgets(line, sizeof(line), fp)) {
    // 去除换行符
    char* pos = strchr(line, '\r');
    if (pos) *pos = '\0';
    pos = strchr(line, '\n');
    if (pos) *pos = '\0';

    // 检查是否形如 "ClassName#method_name"
    char* hash = strchr(line, '#');
    if (hash && hash != line) {
      // 保证整行没有多余空格且不含修饰符
      if (strchr(line, ' ') == NULL && strchr(line, '(') == NULL && strchr(line, '/') == NULL) {
        *hash = '\0';
        char* cname = line;
        char* mname = hash + 1;

        if (set->count >= set->capacity) {
          set->capacity *= 2;
          set->items = (sr_method_def_t*)realloc(set->items, set->capacity * sizeof(sr_method_def_t));
        }

        strncpy(set->items[set->count].class_name, cname, MAX_NAME_LEN - 1);
        strncpy(set->items[set->count].method_name, mname, MAX_NAME_LEN - 1);
        set->count++;
      }
    }
  }

  fclose(fp);
  printf(">>> [Init] Loaded %zu no-dep functions from %s\n", set->count, filepath);
}

static void
sr_nodep_set_free(sr_nodep_set_t* set)
{
  if (set->items) free(set->items);
  set->items = NULL;
  set->count = 0;
  set->capacity = 0;
}

/* ========================================================================== */
/*                             去重集合辅助操作                                */
/* ========================================================================== */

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

/* 获取所属类名 */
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

/* 过滤接口 */
static bool
sr_is_inside_interface(TSNode node)
{
  TSNode parent = ts_node_parent(node);
  while (!ts_node_is_null(parent)) {
    if (strcmp(ts_node_type(parent), "interface_declaration") == 0) return true;
    parent = ts_node_parent(parent);
  }
  return false;
}

/* 过滤 Getter/Setter/单行 return/单行赋值/空方法 */
static bool
sr_is_trivial_or_accessor(TSNode body_node, const char* method_name)
{
  if (ts_node_is_null(body_node)) return true;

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
    if (stmt_count < 8) stmts[stmt_count++] = child;
    else stmt_count++;
  }

  if (stmt_count == 0) return true;

  if (stmt_count == 1) {
    const char* stype = ts_node_type(stmts[0]);
    if (strcmp(stype, "return_statement") == 0) return true;
    if (strcmp(stype, "expression_statement") == 0) {
      uint32_t expr_children = ts_node_child_count(stmts[0]);
      for (uint32_t j = 0; j < expr_children; j++) {
        TSNode expr_child = ts_node_child(stmts[0], j);
        if (strcmp(ts_node_type(expr_child), "assignment_expression") == 0) return true;
      }
    }
  }

  if (method_name) {
    bool is_get = (strncmp(method_name, "get", 3) == 0 && isupper((unsigned char)method_name[3]));
    bool is_set = (strncmp(method_name, "set", 3) == 0 && isupper((unsigned char)method_name[3]));
    bool is_is  = (strncmp(method_name, "is", 2) == 0 && isupper((unsigned char)method_name[2]));

    if ((is_get || is_set || is_is) && stmt_count <= 2) return true;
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
/*      Pass 2: 严格检测：只依赖 no-dep funs，未依赖其它任何项目函数             */
/* ========================================================================== */

static void
sr_detect_level1_calls_visitor(TSNode node, const char* source_code, sr_level1_check_ctx_t* ctx)
{
  if (ctx->has_other_proj_call || ts_node_is_null(node)) return;

  const char* type = ts_node_type(node);
  if (strcmp(type, "method_invocation") == 0) {
    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    if (!ts_node_is_null(name_node)) {
      char* invoked_mname = sr_node_text(name_node, source_code);
      if (invoked_mname) {
        /* 如果在项目内定义过（排除自身递归） */
        if (sr_project_contains_method(ctx->project_reg, invoked_mname, ctx->current_class, ctx->current_method)) {
          /* 核心检查：该项目内调用是否在 nodepfuns 列表内？ */
          if (sr_is_in_nodep_set(ctx->nodep_set, invoked_mname)) {
            ctx->has_nodep_call = true; /* 命中合法 no-dep 依赖 */
          } else {
            /* 依赖了其它非 no-dep 的项目内部函数，直接淘汰 */
            ctx->has_other_proj_call = true;
          }
        }
        free(invoked_mname);
      }
    }
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    if (ctx->has_other_proj_call) break;
    sr_detect_level1_calls_visitor(ts_node_child(node, i), source_code, ctx);
  }
}

static void
sr_find_level1_methods_visitor(TSNode node, const char* source_code, sr_scan_ctx_t* scan_ctx)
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

        /* 1. 若自身就是 Level-0 (no-dep fun)，跳过 */
        if (sr_is_exact_in_nodep_set(scan_ctx->nodep_set, cname, mname)) {
          free(mname);
          free(cname);
          return;
        }

        /* 2. 过滤无意义的样板代码 */
        if (sr_is_trivial_or_accessor(body, mname)) {
          free(mname);
          free(cname);
          return;
        }

        /* 3. 依赖闭包判定 */
        sr_level1_check_ctx_t ctx = {
          .project_reg = scan_ctx->project_reg,
          .nodep_set = scan_ctx->nodep_set,
          .current_class = cname,
          .current_method = mname,
          .has_nodep_call = false,
          .has_other_proj_call = false
        };

        sr_detect_level1_calls_visitor(body, source_code, &ctx);

        /* 条件：确实调用了 no-dep funs，且绝对没有调用任何其它项目函数 */
        if (ctx.has_nodep_call && !ctx.has_other_proj_call) {
          char signature[256];
          snprintf(signature, sizeof(signature), "%s#%s", cname, mname);

          /* 去重并以缩进 2 输出 */
          if (sr_seen_set_check_and_add(scan_ctx->seen_set, signature)) {
            char* raw_code = sr_node_text(node, source_code);
            if (raw_code) {
              char* formatted_code = sr_format_code(raw_code, 2);
              printf("%s\n%s\n\n", signature, formatted_code ? formatted_code : raw_code);
              if (formatted_code) free(formatted_code);
              free(raw_code);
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
    sr_find_level1_methods_visitor(ts_node_child(node, i), source_code, scan_ctx);
  }
}

static void
sr_file_handler_check(TSParser* parser, const char* nodetype, const char* filepath, void* userdata)
{
  (void)nodetype;
  sr_scan_ctx_t* scan_ctx = (sr_scan_ctx_t*)userdata;

  char* source = sr_read_file(filepath);
  if (!source) return;

  TSTree* tree = ts_parser_parse_string(parser, NULL, source, strlen(source));
  if (tree) {
    TSNode root = ts_tree_root_node(tree);
    sr_find_level1_methods_visitor(root, source, scan_ctx);
    ts_tree_delete(tree);
  }
  free(source);
}

/* ========================================================================== */
/*                                核心入口函数                                 */
/* ========================================================================== */

void
sr_find_functions_only_dep_on_nodepfuns(const char* proj_path, const char* nodep_filepath)
{
  TSParser* parser = ts_parser_new();
  if (!ts_parser_set_language(parser, tree_sitter_java())) {
    fprintf(stderr, "Failed to load Java grammar\n");
    ts_parser_delete(parser);
    return;
  }

  /* 0. 加载 nodepfuns.txt */
  sr_nodep_set_t nodep_set;
  sr_load_nodepfuns_file(nodep_filepath, &nodep_set);

  /* 1. 扫描项目收集全部方法定义 */
  sr_method_registry_t project_reg;
  sr_registry_init(&project_reg);
  sr_walk_dir(proj_path, ".java", parser, "method_declaration", sr_file_handler_collect, &project_reg);

  /* 2. 扫描并找出严格仅依赖 nodepfuns 的函数 */
  sr_seen_set_t seen_set = { .signatures = NULL, .count = 0, .capacity = 0 };
  sr_scan_ctx_t scan_ctx = {
    .project_reg = &project_reg,
    .nodep_set = &nodep_set,
    .seen_set = &seen_set
  };

  sr_walk_dir(proj_path, ".java", parser, "method_declaration", sr_file_handler_check, &scan_ctx);

  /* 清理资源 */
  sr_seen_set_free(&seen_set);
  sr_registry_free(&project_reg);
  sr_nodep_set_free(&nodep_set);
  ts_parser_delete(parser);
}

/* ========================================================================== */
/*                                   main                                     */
/* ========================================================================== */

int main(void)
{
  const char* project_dir = "/Users/christian/export/local/works/koron.com/abpms/03.Development/abpms-java";
  const char* nodep_filepath = "nodepfuns.txt";

  sr_find_functions_only_dep_on_nodepfuns(project_dir, nodep_filepath);
  return 0;
}