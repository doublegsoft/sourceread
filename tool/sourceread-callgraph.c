/*
**                                                         __
**    _________  __  _______________  ________  ____ _____/ /
**   / ___/ __ \/ / / / ___/ ___/ _ \/ ___/ _ \/ __ `/ __  / 
**  (__  ) /_/ / /_/ / /  / /__/  __/ /  /  __/ /_/ / /_/ /  
** /____/\____/\__,_/_/   \___/\___/_/   \___/\__,_/\__,_/       
**
** Licensed under the Apache License, Version 2.0
*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>

#include <argparse.h>
#include <tree_sitter/api.h>

#include "sourceread.h"

extern const TSLanguage* tree_sitter_java(void);
extern const TSLanguage* tree_sitter_c(void);

typedef enum {
  SR_LANG_JAVA = 0,
  SR_LANG_C = 1
} sr_lang_t;

#define MAX_EDGES 4096
#define MAX_VISITED 1024

typedef struct {
  char from[128];
  char to[128];
} sr_call_edge_t;

typedef struct {
  sr_call_edge_t edges[MAX_EDGES];
  size_t edge_count;

  char visited[MAX_VISITED][128];
  size_t visited_count;

  const char* index_path;
  const char* data_path;
  sr_lang_t lang;
  TSParser* parser;
  int max_depth;
} sr_index_graph_ctx_t;

/* ========================================================================== */
/*                              辅助函数                                      */
/* ========================================================================== */

static char*
sr_copy_node_text(TSNode node, const char* source_code)
{
  if (ts_node_is_null(node) || !source_code) return NULL;
  uint32_t start = ts_node_start_byte(node);
  uint32_t end = ts_node_end_byte(node);
  if (end < start) return NULL;

  uint32_t len = end - start;
  char* str = (char*)malloc(len + 1);
  if (!str) return NULL;
  memcpy(str, source_code + start, len);
  str[len] = '\0';
  return str;
}

static bool
sr_is_visited(const sr_index_graph_ctx_t* ctx, const char* name)
{
  for (size_t i = 0; i < ctx->visited_count; i++) {
    if (strcmp(ctx->visited[i], name) == 0) return true;
  }
  return false;
}

static void
sr_add_edge(sr_index_graph_ctx_t* ctx, const char* from, const char* to)
{
  for (size_t i = 0; i < ctx->edge_count; i++) {
    if (strcmp(ctx->edges[i].from, from) == 0 && strcmp(ctx->edges[i].to, to) == 0) {
      return;
    }
  }
  if (ctx->edge_count < MAX_EDGES) {
    strncpy(ctx->edges[ctx->edge_count].from, from, 127);
    ctx->edges[ctx->edge_count].from[127] = '\0';
    strncpy(ctx->edges[ctx->edge_count].to, to, 127);
    ctx->edges[ctx->edge_count].to[127] = '\0';
    ctx->edge_count++;
  }
}

/* 从语法树或切片源码中提取宿主类名 */
static char*
sr_extract_class_name(TSNode node, const char* source_code)
{
  TSNode curr = node;
  while (!ts_node_is_null(curr)) {
    const char* type = ts_node_type(curr);
    if (strcmp(type, "class_declaration") == 0 ||
        strcmp(type, "interface_declaration") == 0 ||
        strcmp(type, "record_declaration") == 0 ||
        strcmp(type, "enum_declaration") == 0) {
      TSNode name_node = ts_node_child_by_field_name(curr, "name", 4);
      if (!ts_node_is_null(name_node)) {
        return sr_copy_node_text(name_node, source_code);
      }
    }
    curr = ts_node_parent(curr);
  }
  return NULL;
}

/* ========================================================================== */
/*                       JavaBean 属性访问方法识别与过滤                       */
/* ========================================================================== */

static bool
sr_is_service_component(const char* name)
{
  if (!name) return false;
  char lower[128] = {0};
  for (int i = 0; name[i] && i < 127; i++) {
    lower[i] = (char)tolower((unsigned char)name[i]);
  }
  return (strstr(lower, "service") != NULL ||
          strstr(lower, "mapper") != NULL ||
          strstr(lower, "dao") != NULL ||
          strstr(lower, "repository") != NULL ||
          strstr(lower, "manager") != NULL ||
          strstr(lower, "client") != NULL ||
          strstr(lower, "remote") != NULL ||
          strstr(lower, "controller") != NULL);
}

static bool
sr_looks_like_accessor(const char* method_name)
{
  if (!method_name) return false;
  size_t len = strlen(method_name);
  if (len > 3 && (strncmp(method_name, "get", 3) == 0 || strncmp(method_name, "set", 3) == 0)) {
    return isupper((unsigned char)method_name[3]) != 0;
  }
  if (len > 2 && strncmp(method_name, "is", 2) == 0) {
    return isupper((unsigned char)method_name[2]) != 0;
  }
  return false;
}

static bool
sr_is_bean_accessor(const char* target_key, const char* callee_obj, const char* callee_method)
{
  if (!sr_looks_like_accessor(callee_method)) {
    return false;
  }

  if (callee_obj && sr_is_service_component(callee_obj)) {
    return false;
  }

  if (target_key) {
    const char* sep = strchr(target_key, '#');
    if (!sep) sep = strchr(target_key, '.');
    if (sep) {
      char class_name[128] = {0};
      size_t cls_len = sep - target_key;
      if (cls_len < sizeof(class_name)) {
        strncpy(class_name, target_key, cls_len);
        if (sr_is_service_component(class_name)) {
          return false;
        }
      }
    }
  }

  return true;
}

/* ========================================================================== */
/*           索引解析：确保带出类名 (ClassName#methodName)                      */
/* ========================================================================== */

static char*
sr_try_search(sr_index_graph_ctx_t* ctx, const char* query_key, char* out_key, size_t key_buf_size)
{
  char* code = NULL;
  if (sr_search_source(ctx->index_path, ctx->data_path, query_key, &code) == SR_SUCCESS) {
    snprintf(out_key, key_buf_size, "%s", query_key);
    return code;
  }
  return NULL;
}

static char*
sr_index_resolve_code(sr_index_graph_ctx_t* ctx,
                      const char* current_key,
                      const char* callee_obj, 
                      const char* callee_name, 
                      char* out_matched_key, 
                      size_t key_buf_size)
{
  char* code = NULL;

  /* ---------------------- C 语言逻辑 ---------------------- */
  if (ctx->lang == SR_LANG_C) {
    return sr_try_search(ctx, callee_name, out_matched_key, key_buf_size);
  }

  /* --------------------- Java 语言逻辑 --------------------- */
  char candidate[256];

  /* 策略 1: 本类内部方法调用 (例: this.validate() -> ClassName#validate) */
  if (callee_obj == NULL || strcmp(callee_obj, "this") == 0) {
    const char* hash_pos = strchr(current_key, '#');
    if (hash_pos != NULL) {
      size_t class_len = hash_pos - current_key;
      char current_class[128] = {0};
      if (class_len < sizeof(current_class)) {
        strncpy(current_class, current_key, class_len);
        snprintf(candidate, sizeof(candidate), "%s#%s", current_class, callee_name);
        code = sr_try_search(ctx, candidate, out_matched_key, key_buf_size);
        if (code) return code;
      }
    }
  }

  /* 策略 2: 对象变量名推导 (例: userService.find -> UserService#find) */
  if (callee_obj && strlen(callee_obj) > 0 && strcmp(callee_obj, "this") != 0) {
    char guessed_class[128];
    strncpy(guessed_class, callee_obj, sizeof(guessed_class) - 1);
    guessed_class[sizeof(guessed_class) - 1] = '\0';
    guessed_class[0] = (char)toupper((unsigned char)guessed_class[0]);

    snprintf(candidate, sizeof(candidate), "%s#%s", guessed_class, callee_name);
    code = sr_try_search(ctx, candidate, out_matched_key, key_buf_size);
    if (code) return code;
  }

  /* 策略 3: 纯方法名兜底命中 */
  code = sr_try_search(ctx, callee_name, out_matched_key, key_buf_size);
  if (code) {
    /* 如果命中的 key 中没有类名（即不含 '#'），通过解析源码 AST 自动补全宿主类名 */
    if (strchr(out_matched_key, '#') == NULL) {
      TSTree* temp_tree = ts_parser_parse_string(ctx->parser, NULL, code, strlen(code));
      if (temp_tree) {
        TSNode root = ts_tree_root_node(temp_tree);
        char* enclosing_class = sr_extract_class_name(root, code);
        if (enclosing_class) {
          snprintf(out_matched_key, key_buf_size, "%s#%s", enclosing_class, callee_name);
          free(enclosing_class);
        }
        ts_tree_delete(temp_tree);
      }
    }
    return code;
  }

  return NULL;
}

/* ========================================================================== */
/*                递归 AST 遍历与调用追踪 (仅解析切片源码)                     */
/* ========================================================================== */

static void sr_trace_from_index(sr_index_graph_ctx_t* ctx, const char* current_key, const char* code_snippet, int depth);

static void
sr_scan_invocations_in_snippet(TSNode node, 
                              const char* snippet, 
                              sr_index_graph_ctx_t* ctx, 
                              const char* current_key, 
                              int depth)
{
  if (ts_node_is_null(node)) return;

  const char* type = ts_node_type(node);
  char* callee_name = NULL;
  char* callee_obj = NULL;

  /* 1. Java 方法调用节点 */
  if (ctx->lang == SR_LANG_JAVA && strcmp(type, "method_invocation") == 0) {
    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    TSNode obj_node = ts_node_child_by_field_name(node, "object", 6);
    if (!ts_node_is_null(name_node)) {
      callee_name = sr_copy_node_text(name_node, snippet);
      if (!ts_node_is_null(obj_node)) {
        callee_obj = sr_copy_node_text(obj_node, snippet);
      }
    }
  }
  /* 2. C 语言函数调用节点 */
  else if (ctx->lang == SR_LANG_C && strcmp(type, "call_expression") == 0) {
    TSNode fn_node = ts_node_child_by_field_name(node, "function", 8);
    if (!ts_node_is_null(fn_node) && strcmp(ts_node_type(fn_node), "identifier") == 0) {
      callee_name = sr_copy_node_text(fn_node, snippet);
    }
  }

  if (callee_name) {
    char target_key[128] = {0};
    char* callee_code = sr_index_resolve_code(ctx, current_key, callee_obj, callee_name, target_key, sizeof(target_key));

    if (callee_code) {
      bool is_bean_prop = false;
      if (ctx->lang == SR_LANG_JAVA) {
        is_bean_prop = sr_is_bean_accessor(target_key, callee_obj, callee_name);
      }

      /* 过滤 getter/setter，并在 target_key 拥有完整类名时建立边 */
      if (!is_bean_prop && strcmp(current_key, target_key) != 0) {
        sr_add_edge(ctx, current_key, target_key);
        sr_trace_from_index(ctx, target_key, callee_code, depth + 1);
      }
      free(callee_code);
    }

    free(callee_name);
    free(callee_obj);
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    sr_scan_invocations_in_snippet(ts_node_child(node, i), snippet, ctx, current_key, depth);
  }
}

static void
sr_trace_from_index(sr_index_graph_ctx_t* ctx, const char* current_key, const char* code_snippet, int depth)
{
  if (depth >= ctx->max_depth) return;
  if (sr_is_visited(ctx, current_key)) return;

  if (ctx->visited_count < MAX_VISITED) {
    strncpy(ctx->visited[ctx->visited_count], current_key, 127);
    ctx->visited[ctx->visited_count][127] = '\0';
    ctx->visited_count++;
  }

  TSTree* tree = ts_parser_parse_string(ctx->parser, NULL, code_snippet, strlen(code_snippet));
  if (tree) {
    TSNode root = ts_tree_root_node(tree);
    sr_scan_invocations_in_snippet(root, code_snippet, ctx, current_key, depth);
    ts_tree_delete(tree);
  }
}

/* ========================================================================== */
/*                                   main                                     */
/* ========================================================================== */

static const char* const usages[] = 
{
  "sourceread-callgraph [options]",
  NULL,
};

int main(int argc, char *argv[])
{
  char* index_file = NULL;
  char* data_file = NULL;
  char* method = NULL;
  char* lang_str = "java";
  char* output_file = NULL;
  int max_depth = 10;

  struct argparse_option options[] = {
    OPT_HELP(),
    OPT_STRING('i', "index", &index_file, "Path to .sri index file", NULL, 0, 0),
    OPT_STRING('d', "data", &data_file, "Path to .srd/.dat data file", NULL, 0, 0),
    OPT_STRING('m', "method", &method, "Entrance function/method name (e.g. OrderController#create)", NULL, 0, 0),
    OPT_STRING('l', "lang", &lang_str, "Language: 'java' or 'c' (default: java)", NULL, 0, 0),
    OPT_INTEGER('D', "depth", &max_depth, "Max call depth (default: 10)", NULL, 0, 0),
    OPT_STRING('o', "output", &output_file, "Output .dot file (default: stdout)", NULL, 0, 0),
    OPT_END(),
  };

  struct argparse argparse;
  argparse_init(&argparse, options, usages, 0);
  argparse_describe(&argparse, "\nHigh-performance Call Graph tracer based on pre-built binary indexes.", NULL);

  argc = argparse_parse(&argparse, argc, (const char**) argv);

  if (index_file == NULL || data_file == NULL || method == NULL) {
    fprintf(stderr, "[Error] Missing required arguments: index (-i), data (-d), and entrance method (-m).\n\n");
    argparse_usage(&argparse);
    return 1;
  }

  sr_lang_t lang = (strcmp(lang_str, "c") == 0 || strcmp(lang_str, "C") == 0) ? SR_LANG_C : SR_LANG_JAVA;

  TSParser* parser = ts_parser_new();
  const TSLanguage* ts_lang = (lang == SR_LANG_JAVA) ? tree_sitter_java() : tree_sitter_c();
  if (!ts_parser_set_language(parser, ts_lang)) {
    fprintf(stderr, "[Error] Failed to load Tree-sitter grammar.\n");
    ts_parser_delete(parser);
    return 1;
  }

  /* 1. 查找入口函数源码 */
  char* root_code = NULL;
  if (sr_search_source(index_file, data_file, method, &root_code) != SR_SUCCESS) {
    fprintf(stderr, "[Error] Entrance function '%s' not found in index '%s'!\n", method, index_file);
    ts_parser_delete(parser);
    return 1;
  }

  /* 规范化根节点展示名（确保包含类名） */
  char root_key[128] = {0};
  strncpy(root_key, method, sizeof(root_key) - 1);
  if (lang == SR_LANG_JAVA && strchr(root_key, '#') == NULL) {
    TSTree* root_tree = ts_parser_parse_string(parser, NULL, root_code, strlen(root_code));
    if (root_tree) {
      TSNode root_node = ts_tree_root_node(root_tree);
      char* cls = sr_extract_class_name(root_node, root_code);
      if (cls) {
        snprintf(root_key, sizeof(root_key), "%s#%s", cls, method);
        free(cls);
      }
      ts_tree_delete(root_tree);
    }
  }

  /* 2. 初始化图追踪上下文 */
  sr_index_graph_ctx_t ctx = {
    .index_path = index_file,
    .data_path = data_file,
    .lang = lang,
    .parser = parser,
    .max_depth = max_depth,
    .edge_count = 0,
    .visited_count = 0
  };

  /* 3. 递归追踪索引内的调用关系 */
  sr_trace_from_index(&ctx, root_key, root_code, 0);
  free(root_code);

  /* 4. 输出 DOT 文件 */
  FILE* out_fp = stdout;
  if (output_file != NULL) {
    out_fp = fopen(output_file, "w");
    if (!out_fp) {
      fprintf(stderr, "[Error] Failed to open output file: %s\n", output_file);
      ts_parser_delete(parser);
      return 1;
    }
  }

  fprintf(out_fp, "digraph CallGraph {\n");
  fprintf(out_fp, "  rankdir = LR;\n");
  fprintf(out_fp, "  node [shape = box, style = \"rounded,filled\", fillcolor = \"#f1f5f9\", fontname = \"Menlo,Consolas,Courier\"];\n");
  fprintf(out_fp, "  edge [color = \"#475569\", arrowhead = vee, fontname = \"Menlo,Consolas,Courier\"];\n\n");

  fprintf(out_fp, "  /* Entrance Node */\n");
  fprintf(out_fp, "  \"%s\" [fillcolor = \"#bae6fd\", color = \"#0284c7\", penwidth = 2.0, style = \"rounded,filled,bold\"];\n\n",
          root_key);

  for (size_t i = 0; i < ctx.edge_count; i++) {
    fprintf(out_fp, "  \"%s\" -> \"%s\";\n", ctx.edges[i].from, ctx.edges[i].to);
  }
  fprintf(out_fp, "}\n");

  if (output_file != NULL) {
    fclose(out_fp);
    fprintf(stderr, "[*] Call graph successfully generated: %s (Total Edges: %zu)\n", output_file, ctx.edge_count);
  }

  ts_parser_delete(parser);
  return 0;
}