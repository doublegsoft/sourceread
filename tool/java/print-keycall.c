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
/*                                阈值与配置                                  */
/* ========================================================================== */

/* 判定为“重点函数”的最小逻辑语句数 (可按需调整，例如 15 或 20) */
#define KEY_CALL_LLOC_THRESHOLD 15

#define MAX_DISCOVERED_KEYS 1024
#define MAX_VISITED_METHODS 2048

/* ========================================================================== */
/*                              数据结构定义                                   */
/* ========================================================================== */

typedef struct {
  char* class_name;
  char* method_name;
  char* full_name;    /* 类名#方法名 */
  char* code;
  size_t lloc;        /* 逻辑代码行/有效语句数 */
  size_t raw_lines;   /* 物理代码行数 */
} sr_java_method_meta_t;

typedef struct {
  sr_java_method_meta_t* items;
  size_t count;
  size_t capacity;
} sr_method_repo_t;

/* 收集到的重点函数摘要 */
typedef struct {
  const sr_java_method_meta_t* method;
  int first_seen_depth;
  char caller[128];
} sr_key_call_entry_t;

typedef struct {
  sr_key_call_entry_t items[MAX_DISCOVERED_KEYS];
  size_t count;

  /* 访问记录，防死循环 */
  char visited[MAX_VISITED_METHODS][128];
  size_t visited_count;
} sr_mining_context_t;

/* ========================================================================== */
/*                          AST 分析与逻辑行统计                              */
/* ========================================================================== */

static bool
sr_is_inside_interface(TSNode node)
{
  TSNode parent = ts_node_parent(node);
  while (!ts_node_is_null(parent)) {
    const char* type = ts_node_type(parent);
    if (strcmp(type, "interface_declaration") == 0) return true;
    parent = ts_node_parent(parent);
  }
  return false;
}

static char*
sr_get_enclosing_class_name(TSNode method_node, const char* source_code)
{
  TSNode parent = ts_node_parent(method_node);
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
  return NULL;
}

/* 递归统计 AST 真实逻辑语句总数 (LLOC) */
static size_t
sr_count_lloc(TSNode node)
{
  if (ts_node_is_null(node)) return 0;

  size_t count = 0;
  const char* type = ts_node_type(node);

  /* 统计 Java 逻辑执行单元 */
  if (strcmp(type, "expression_statement") == 0 ||
      strcmp(type, "local_variable_declaration") == 0 ||
      strcmp(type, "if_statement") == 0 ||
      strcmp(type, "while_statement") == 0 ||
      strcmp(type, "for_statement") == 0 ||
      strcmp(type, "enhanced_for_statement") == 0 ||
      strcmp(type, "return_statement") == 0 ||
      strcmp(type, "throw_statement") == 0 ||
      strcmp(type, "switch_statement") == 0 ||
      strcmp(type, "switch_expression") == 0 ||
      strcmp(type, "try_statement") == 0 ||
      strcmp(type, "catch_clause") == 0) {
    count = 1;
  }

  uint32_t child_count = ts_node_child_count(node);
  for (uint32_t i = 0; i < child_count; i++) {
    count += sr_count_lloc(ts_node_child(node, i));
  }
  return count;
}

static size_t
sr_count_physical_lines(const char* code)
{
  if (!code) return 0;
  size_t lines = 1;
  for (size_t i = 0; code[i]; i++) {
    if (code[i] == '\n') lines++;
  }
  return lines;
}

/* ========================================================================== */
/*                             噪音过滤逻辑                                   */
/* ========================================================================== */

static bool
sr_is_builtin_or_ignored(const char* mname)
{
  if (!mname) return true;
  const char* ignored[] = {
    "equals", "hashCode", "toString", "getClass", "clone",
    "add", "put", "remove", "size", "isEmpty", "get", "set",
    "println", "print", "format", "builder", "build", "of",
    "orElse", "orElseGet", "orElseThrow", "map", "filter"
  };
  for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
    if (strcmp(mname, ignored[i]) == 0) return true;
  }
  return false;
}

static bool
sr_looks_like_accessor(const char* mname)
{
  if (!mname) return false;
  size_t len = strlen(mname);
  if (len > 3 && (strncmp(mname, "get", 3) == 0 || strncmp(mname, "set", 3) == 0)) {
    return isupper((unsigned char)mname[3]) != 0;
  }
  if (len > 2 && strncmp(mname, "is", 2) == 0) {
    return isupper((unsigned char)mname[2]) != 0;
  }
  return false;
}

/* ========================================================================== */
/*               Phase 1: 扫描并收录具象实现方法 (忽略 interface)               */
/* ========================================================================== */

static void
sr_collect_methods_visitor(TSNode node, const char* nodetype, const char* source_code, sr_method_repo_t* repo)
{
  if (ts_node_is_null(node)) return;

  const char* type = ts_node_type(node);
  if (strcmp(type, nodetype) == 0)
  {
    /* 1. 彻底忽略 interface 里的方法 */
    if (sr_is_inside_interface(node)) return;

    /* 2. 忽略没有方法体的抽象方法 */
    TSNode body_node = ts_node_child_by_field_name(node, "body", 4);
    if (ts_node_is_null(body_node)) return;

    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    if (!ts_node_is_null(name_node))
    {
      char* mname = sr_node_text(name_node, source_code);
      char* cname = sr_get_enclosing_class_name(node, source_code);
      char* code = sr_node_text(node, source_code);

      if (mname && cname && code)
      {
        if (repo->count >= repo->capacity) {
          repo->capacity = (repo->capacity == 0) ? 128 : repo->capacity * 2;
          repo->items = (sr_java_method_meta_t*)realloc(repo->items, repo->capacity * sizeof(sr_java_method_meta_t));
        }

        size_t full_len = strlen(cname) + 1 + strlen(mname) + 1;
        char* full_name = (char*)malloc(full_len);
        snprintf(full_name, full_len, "%s#%s", cname, mname);

        repo->items[repo->count].class_name = cname;
        repo->items[repo->count].method_name = mname;
        repo->items[repo->count].full_name = full_name;
        repo->items[repo->count].code = code;
        repo->items[repo->count].lloc = sr_count_lloc(body_node);
        repo->items[repo->count].raw_lines = sr_count_physical_lines(code);
        repo->count++;
      } else {
        free(mname);
        free(cname);
        free(code);
      }
    }
  }

  uint32_t child_count = ts_node_child_count(node);
  for (uint32_t i = 0; i < child_count; i++) {
    sr_collect_methods_visitor(ts_node_child(node, i), nodetype, source_code, repo);
  }
}

static void
sr_collect_file_handler(TSParser* parser, const char* nodetype, const char* filepath, void* userdata)
{
  sr_method_repo_t* repo = (sr_method_repo_t*)userdata;
  char* source_code = sr_read_file(filepath);
  if (!source_code) return;

  TSTree* tree = ts_parser_parse_string(parser, NULL, source_code, strlen(source_code));
  if (tree) {
    TSNode root = ts_tree_root_node(tree);
    sr_collect_methods_visitor(root, nodetype, source_code, repo);
    ts_tree_delete(tree);
  }
  free(source_code);
}

/* ========================================================================== */
/*             Phase 2: 递归挖掘 Call Graph 中的 Key Calls                    */
/* ========================================================================== */

static const sr_java_method_meta_t*
sr_resolve_callee(const sr_method_repo_t* repo, const char* callee_obj, const char* callee_method)
{
  if (callee_obj) {
    for (size_t i = 0; i < repo->count; i++) {
      if (strcmp(repo->items[i].method_name, callee_method) == 0) {
        char l_obj[64] = {0}, l_cls[64] = {0};
        for (int k = 0; callee_obj[k] && k < 63; k++) l_obj[k] = tolower((unsigned char)callee_obj[k]);
        for (int k = 0; repo->items[i].class_name[k] && k < 63; k++) l_cls[k] = tolower((unsigned char)repo->items[i].class_name[k]);
        if (strstr(l_cls, l_obj) != NULL) {
          return &repo->items[i];
        }
      }
    }
  }

  for (size_t i = 0; i < repo->count; i++) {
    if (strcmp(repo->items[i].method_name, callee_method) == 0) {
      return &repo->items[i];
    }
  }
  return NULL;
}

static bool
sr_is_visited(const sr_mining_context_t* ctx, const char* full_name)
{
  for (size_t i = 0; i < ctx->visited_count; i++) {
    if (strcmp(ctx->visited[i], full_name) == 0) return true;
  }
  return false;
}

static void
sr_record_key_call(sr_mining_context_t* ctx, const sr_java_method_meta_t* method, int depth, const char* caller)
{
  for (size_t i = 0; i < ctx->count; i++) {
    if (strcmp(ctx->items[i].method->full_name, method->full_name) == 0) {
      return; /* 已收录 */
    }
  }
  if (ctx->count < MAX_DISCOVERED_KEYS) {
    ctx->items[ctx->count].method = method;
    ctx->items[ctx->count].first_seen_depth = depth;
    strncpy(ctx->items[ctx->count].caller, caller, 127);
    ctx->count++;
  }
}

static void
sr_mine_calls_recursive(TSParser* parser,
                        const sr_method_repo_t* repo,
                        const sr_java_method_meta_t* current,
                        sr_mining_context_t* ctx,
                        int depth);

/* 提取当前函数体内的所有调用 */
static void
sr_find_invocations_and_drill_down(TSNode node,
                                  const char* source_code,
                                  TSParser* parser,
                                  const sr_method_repo_t* repo,
                                  const sr_java_method_meta_t* current,
                                  sr_mining_context_t* ctx,
                                  int depth)
{
  if (ts_node_is_null(node)) return;

  if (strcmp(ts_node_type(node), "method_invocation") == 0) {
    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    TSNode obj_node = ts_node_child_by_field_name(node, "object", 6);

    if (!ts_node_is_null(name_node)) {
      char* callee_name = sr_node_text(name_node, source_code);
      char* callee_obj = !ts_node_is_null(obj_node) ? sr_node_text(obj_node, source_code) : NULL;

      if (callee_name && !sr_is_builtin_or_ignored(callee_name)) {
        const sr_java_method_meta_t* target = sr_resolve_callee(repo, callee_obj, callee_name);

        /* 排除自己调自己 */
        if (target && strcmp(target->full_name, current->full_name) != 0) {
          
          /* 忽略平凡的 getter / setter (除非它内部包含大量逻辑) */
          bool is_accessor = sr_looks_like_accessor(target->method_name);
          if (!is_accessor || target->lloc >= KEY_CALL_LLOC_THRESHOLD) {
            
            bool is_key = (target->lloc >= KEY_CALL_LLOC_THRESHOLD);

            /* 1. 打印调用链路树 */
            for (int i = 0; i < depth; i++) printf("  │ ");
            if (is_key) {
              printf("  ├── \033[1;33m[🔥 KEY CALL]\033[0m \033[1m%s\033[0m (LLOC: \033[1;32m%zu\033[0m, Lines: %zu)\n",
                     target->full_name, target->lloc, target->raw_lines);
              sr_record_key_call(ctx, target, depth, current->full_name);
            } else {
              printf("  ├── %s (LLOC: %zu)\n", target->full_name, target->lloc);
            }

            /* 2. 深入向下递归遍历 */
            sr_mine_calls_recursive(parser, repo, target, ctx, depth + 1);
          }
        }
      }
      free(callee_name);
      free(callee_obj);
    }
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    sr_find_invocations_and_drill_down(ts_node_child(node, i), source_code, parser, repo, current, ctx, depth);
  }
}

static void
sr_mine_calls_recursive(TSParser* parser,
                        const sr_method_repo_t* repo,
                        const sr_java_method_meta_t* current,
                        sr_mining_context_t* ctx,
                        int depth)
{
  if (sr_is_visited(ctx, current->full_name)) return;

  if (ctx->visited_count < MAX_VISITED_METHODS) {
    strncpy(ctx->visited[ctx->visited_count], current->full_name, 127);
    ctx->visited_count++;
  }

  TSTree* tree = ts_parser_parse_string(parser, NULL, current->code, strlen(current->code));
  if (tree) {
    TSNode root = ts_tree_root_node(tree);
    sr_find_invocations_and_drill_down(root, current->code, parser, repo, current, ctx, depth);
    ts_tree_delete(tree);
  }
}

/* 排序比较函数：按逻辑行数 (LLOC) 降序 */
static int
sr_compare_key_calls(const void* a, const void* b)
{
  const sr_key_call_entry_t* ea = (const sr_key_call_entry_t*)a;
  const sr_key_call_entry_t* eb = (const sr_key_call_entry_t*)b;
  if (eb->method->lloc > ea->method->lloc) return 1;
  if (eb->method->lloc < ea->method->lloc) return -1;
  return 0;
}

/* ========================================================================== */
/*                             主入口与执行报告                               */
/* ========================================================================== */

void
sr_mine_key_calls_from_entrance(const char* proj_path, const char* target_entry_method)
{
  TSParser* parser = ts_parser_new();
  if (!ts_parser_set_language(parser, tree_sitter_java())) {
    fprintf(stderr, "Failed to load Java grammar\n");
    ts_parser_delete(parser);
    return;
  }

  printf("\033[1;36m[Step 1]\033[0m 正在扫描项目并解析所有具体实现方法 (自动跳过 Interface)...\n");
  sr_method_repo_t repo = {0};
  sr_walk_dir(proj_path, ".java", parser, "method_declaration", sr_collect_file_handler, &repo);
  printf("收录到具象方法总数: %zu 个\n\n", repo.count);

  /* 查找指定的入口方法 */
  const sr_java_method_meta_t* root = NULL;
  for (size_t i = 0; i < repo.count; i++) {
    if (strcmp(repo.items[i].full_name, target_entry_method) == 0) {
      root = &repo.items[i];
      break;
    }
  }

  if (!root) {
    fprintf(stderr, "\033[1;31m[Error]\033[0m 入口方法 '%s' 未找到！\n", target_entry_method);
    goto cleanup;
  }

  printf("\033[1;36m[Step 2]\033[0m 开始挖掘调用链 Call Graph (阈值: 逻辑行 LLOC >= %d)...\n", KEY_CALL_LLOC_THRESHOLD);
  printf("========================================================================================\n");
  printf("🎯 入口函数: \033[1;32m%s\033[0m (LLOC: %zu, Lines: %zu)\n", root->full_name, root->lloc, root->raw_lines);
  printf("========================================================================================\n");

  sr_mining_context_t ctx = {0};
  sr_mine_calls_recursive(parser, &repo, root, &ctx, 1);

  /* 对发现的所有 Key Calls 按逻辑代码行排序 */
  qsort(ctx.items, ctx.count, sizeof(sr_key_call_entry_t), sr_compare_key_calls);

  /* 打印汇总排行榜 */
  printf("\n========================================================================================\n");
  printf("\033[1;35m📊 挖掘完成！发现的全部 Key Call 清单 (按逻辑行 LLOC 降序排列, 共 %zu 个):\033[0m\n", ctx.count);
  printf("========================================================================================\n");
  printf("%-4s | %-8s | %-8s | %-6s | %s\n", "序号", "逻辑行", "物理行", "深度", "函数全称 (Class#Method)");
  printf("-----+----------+----------+--------+---------------------------------------------------\n");

  for (size_t i = 0; i < ctx.count; i++) {
    const sr_key_call_entry_t* entry = &ctx.items[i];
    printf("#%-3zu | \033[1;32m%-8zu\033[0m | %-8zu | Level%-2d | \033[1m%s\033[0m\n",
           i + 1,
           entry->method->lloc,
           entry->method->raw_lines,
           entry->first_seen_depth,
           entry->method->full_name);
  }
  printf("========================================================================================\n\n");

cleanup:
  for (size_t i = 0; i < repo.count; i++) {
    free(repo.items[i].class_name);
    free(repo.items[i].method_name);
    free(repo.items[i].full_name);
    free(repo.items[i].code);
  }
  free(repo.items);
  ts_parser_delete(parser);
}

/* ========================================================================== */
/*                                   main                                     */
/* ========================================================================== */

int main(void)
{
  const char* project_dir = "/Users/christian/export/local/works/koron.com/abpms/03.Development/abpms-java";
  
  /* 指定入口函数: "类名#方法名" */
  const char* entrance_method = "BillMainBatchServiceImpl#executeGenBill";

  sr_mine_key_calls_from_entrance(project_dir, entrance_method);
  return 0;
}