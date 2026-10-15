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
  char* class_name;
  char* method_name;
  char* full_name;    /* Class#method */
  char* code;
} sr_java_method_meta_t;

typedef struct {
  sr_java_method_meta_t* items;
  size_t count;
  size_t capacity;
} sr_method_repo_t;

#define MAX_ACTIONS 8

/* 方法节点上的数据处理行为画像 */
typedef struct {
  char method_full[128];

  /* 行为 1: 通过入参条件查询出的数据 */
  char queries[MAX_ACTIONS][128];
  size_t query_count;

  /* 行为 2: 对数据做的加工/组装/计算 */
  char transforms[MAX_ACTIONS][128];
  size_t transform_count;

  /* 行为 3: 加工后再次存入数据库的操作 */
  char storages[MAX_ACTIONS][128];
  size_t storage_count;

  /* 行为 4: 返回给前端/上层的数据 */
  char return_data[128];
  bool has_return;

  bool is_controller;
} sr_method_data_profile_t;

/* 调用关系边（携带传递的数据） */
typedef struct {
  char from[128];
  char to[128];
  char data_passed[128]; /* 传递的数据实参 */
} sr_data_call_edge_t;

#define MAX_PROFILE_NODES 128
#define MAX_CALL_EDGES 256

typedef struct {
  sr_method_data_profile_t profiles[MAX_PROFILE_NODES];
  size_t profile_count;

  sr_data_call_edge_t edges[MAX_CALL_EDGES];
  size_t edge_count;

  char visited_methods[64][128];
  size_t visited_count;
} sr_data_callgraph_t;

/* ========================================================================== */
/*                              图构建工具函数                                */
/* ========================================================================== */

static sr_method_data_profile_t*
sr_get_or_create_profile(sr_data_callgraph_t* g, const char* method_full)
{
  for (size_t i = 0; i < g->profile_count; i++) {
    if (strcmp(g->profiles[i].method_full, method_full) == 0) {
      return &g->profiles[i];
    }
  }
  if (g->profile_count < MAX_PROFILE_NODES) {
    sr_method_data_profile_t* p = &g->profiles[g->profile_count++];
    memset(p, 0, sizeof(*p));
    strncpy(p->method_full, method_full, 127);
    return p;
  }
  return NULL;
}

static void
sr_add_data_edge(sr_data_callgraph_t* g, const char* from, const char* to, const char* data_passed)
{
  for (size_t i = 0; i < g->edge_count; i++) {
    if (strcmp(g->edges[i].from, from) == 0 && strcmp(g->edges[i].to, to) == 0) {
      return;
    }
  }
  if (g->edge_count < MAX_CALL_EDGES) {
    strncpy(g->edges[g->edge_count].from, from, 127);
    strncpy(g->edges[g->edge_count].to, to, 127);
    strncpy(g->edges[g->edge_count].data_passed, data_passed ? data_passed : "", 127);
    g->edge_count++;
  }
}

static void
sr_escape_label(const char* in, char* out, size_t max_len)
{
  if (!in || !out || max_len == 0) return;
  size_t j = 0;
  for (size_t i = 0; in[i] && j + 2 < max_len; i++) {
    if (in[i] == '"') {
      out[j++] = '\\';
      out[j++] = '"';
    } else if (in[i] == '\n' || in[i] == '\r') {
      out[j++] = ' ';
    } else {
      out[j++] = in[i];
    }
  }
  out[j] = '\0';
}

/* ========================================================================== */
/*                           AST 辅助工具函数                                 */
/* ========================================================================== */

static char*
sr_get_enclosing_class_name(TSNode method_node, const char* source_code)
{
  TSNode parent = ts_node_parent(method_node);
  while (!ts_node_is_null(parent)) {
    const char* type = ts_node_type(parent);
    if (strcmp(type, "class_declaration") == 0 ||
        strcmp(type, "interface_declaration") == 0 ||
        strcmp(type, "enum_declaration") == 0) {
      TSNode class_name_node = ts_node_child_by_field_name(parent, "name", 4);
      if (!ts_node_is_null(class_name_node)) {
        return sr_node_text(class_name_node, source_code);
      }
      return strdup("AnonymousClass");
    }
    parent = ts_node_parent(parent);
  }
  return strdup("TopLevel");
}

static const sr_java_method_meta_t*
sr_resolve_callee(const sr_method_repo_t* repo, const char* callee_obj, const char* callee_method)
{
  if (callee_obj) {
    for (size_t i = 0; i < repo->count; i++) {
      if (strcmp(repo->items[i].method_name, callee_method) == 0) {
        char lower_obj[64] = {0}, lower_cls[64] = {0};
        for (int k = 0; callee_obj[k] && k < 63; k++) lower_obj[k] = (char)tolower((unsigned char)callee_obj[k]);
        for (int k = 0; repo->items[i].class_name[k] && k < 63; k++) lower_cls[k] = (char)tolower((unsigned char)repo->items[i].class_name[k]);

        if (strstr(lower_cls, lower_obj) != NULL) return &repo->items[i];
      }
    }
  }
  for (size_t i = 0; i < repo->count; i++) {
    if (strcmp(repo->items[i].method_name, callee_method) == 0) return &repo->items[i];
  }
  return NULL;
}

static TSNode
sr_find_first_method_declaration(TSNode node)
{
  if (ts_node_is_null(node)) return node;
  if (strcmp(ts_node_type(node), "method_declaration") == 0) return node;

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    TSNode found = sr_find_first_method_declaration(ts_node_child(node, i));
    if (!ts_node_is_null(found)) return found;
  }
  TSNode null_node = {0};
  return null_node;
}

/* ========================================================================== */
/*              Phase 1: 扫描全局方法到 Repo                                  */
/* ========================================================================== */

static void
sr_collect_methods_visitor(TSNode node, const char* nodetype, const char* source_code, sr_method_repo_t* repo)
{
  if (ts_node_is_null(node)) return;

  const char* type = ts_node_type(node);
  if (strcmp(type, nodetype) == 0) {
    TSNode method_name_node = ts_node_child_by_field_name(node, "name", 4);
    if (!ts_node_is_null(method_name_node)) {
      char* mname = sr_node_text(method_name_node, source_code);
      char* cname = sr_get_enclosing_class_name(node, source_code);
      char* code = sr_node_text(node, source_code);

      if (mname && cname && code) {
        if (repo->count >= repo->capacity) {
          repo->capacity = (repo->capacity == 0) ? 64 : repo->capacity * 2;
          repo->items = (sr_java_method_meta_t*)realloc(repo->items, repo->capacity * sizeof(sr_java_method_meta_t));
        }
        size_t full_len = strlen(cname) + 1 + strlen(mname) + 1;
        char* full_name = (char*)malloc(full_len);
        snprintf(full_name, full_len, "%s#%s", cname, mname);

        repo->items[repo->count].class_name = cname;
        repo->items[repo->count].method_name = mname;
        repo->items[repo->count].full_name = full_name;
        repo->items[repo->count].code = code;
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
  (void)nodetype;
  sr_method_repo_t* repo = (sr_method_repo_t*)userdata;
  char* source_code = sr_read_file(filepath);
  if (!source_code) return;

  TSTree* tree = ts_parser_parse_string(parser, NULL, source_code, strlen(source_code));
  if (tree) {
    TSNode root = ts_tree_root_node(tree);
    sr_collect_methods_visitor(root, "method_declaration", source_code, repo);
    ts_tree_delete(tree);
  }
  free(source_code);
}

/* ========================================================================== */
/*              Phase 2: 递归分析每个方法对数据做了哪些处理                   */
/* ========================================================================== */

static void
sr_trace_method_data_behavior(TSParser* parser,
                              const sr_method_repo_t* repo,
                              const sr_java_method_meta_t* current_method,
                              sr_data_callgraph_t* g);

static void
sr_parse_actions_in_body(TSNode node,
                         const char* src,
                         const sr_java_method_meta_t* current_method,
                         sr_method_data_profile_t* profile,
                         TSParser* parser,
                         const sr_method_repo_t* repo,
                         sr_data_callgraph_t* g)
{
  if (ts_node_is_null(node)) return;

  const char* type = ts_node_type(node);

  /* A. 变量定义：识别【条件查库】与【业务加工/计算】 */
  if (strcmp(type, "local_variable_declaration") == 0) {
    uint32_t ccount = ts_node_child_count(node);
    for (uint32_t i = 0; i < ccount; i++) {
      TSNode declarator = ts_node_child(node, i);
      if (strcmp(ts_node_type(declarator), "variable_declarator") == 0) {
        TSNode name_node = ts_node_child_by_field_name(declarator, "name", 4);
        TSNode val_node = ts_node_child_by_field_name(declarator, "value", 5);

        if (!ts_node_is_null(name_node) && !ts_node_is_null(val_node)) {
          char* var_name = sr_node_text(name_node, src);
          const char* val_type = ts_node_type(val_node);

          /* 1. 【行为一：条件查库】var = mapper.select*(cond) */
          if (strcmp(val_type, "method_invocation") == 0) {
            TSNode mobj_node = ts_node_child_by_field_name(val_node, "object", 6);
            TSNode mname_node = ts_node_child_by_field_name(val_node, "name", 4);
            TSNode args_node = ts_node_child_by_field_name(val_node, "arguments", 9);

            char* mobj = !ts_node_is_null(mobj_node) ? sr_node_text(mobj_node, src) : NULL;
            char* mname = !ts_node_is_null(mname_node) ? sr_node_text(mname_node, src) : NULL;

            if (mobj && mname && (strstr(mobj, "Mapper") || strstr(mobj, "Dao"))) {
              if (strstr(mname, "select") || strstr(mname, "get") || strstr(mname, "find") || strstr(mname, "query")) {
                char* cond_text = (!ts_node_is_null(args_node)) ? sr_node_text(args_node, src) : NULL;
                char qbuf[128];
                snprintf(qbuf, sizeof(qbuf), "以条件(%s)查询产出: %s",
                         cond_text ? cond_text : "入参", var_name);

                if (profile->query_count < MAX_ACTIONS) {
                  strncpy(profile->queries[profile->query_count++], qbuf, 127);
                }
                free(cond_text);
              }
            }
            free(mobj);
            free(mname);
          }

          /* 2. 【行为二：数据加工】计算数值或创建新实体对象 */
          if (strcmp(val_type, "binary_expression") == 0 ||
              strcmp(val_type, "ternary_expression") == 0 ||
              strcmp(val_type, "object_creation_expression") == 0 ||
              strstr(var_name, "Amount") || strstr(var_name, "Fee") || strstr(var_name, "Bill")) {
            
            char* expr_code = sr_node_text(val_node, src);
            char tbuf[128];
            snprintf(tbuf, sizeof(tbuf), "加工构建: %s = %.40s", var_name, expr_code ? expr_code : "计算逻辑");

            if (profile->transform_count < MAX_ACTIONS) {
              strncpy(profile->transforms[profile->transform_count++], tbuf, 127);
            }
            free(expr_code);
          }

          free(var_name);
        }
      }
    }
  }

  /* B. 方法调用：识别【再次存入数据库】与【调用链下钻】 */
  if (strcmp(type, "method_invocation") == 0) {
    TSNode mobj_node = ts_node_child_by_field_name(node, "object", 6);
    TSNode mname_node = ts_node_child_by_field_name(node, "name", 4);
    TSNode args_node = ts_node_child_by_field_name(node, "arguments", 9);

    char* mobj = !ts_node_is_null(mobj_node) ? sr_node_text(mobj_node, src) : NULL;
    char* mname = !ts_node_is_null(mname_node) ? sr_node_text(mname_node, src) : NULL;

    if (mobj && mname) {
      /* 1. 【行为三：再次存入数据库】mapper.insert / save / update */
      if ((strstr(mobj, "Mapper") || strstr(mobj, "Dao")) &&
          (strstr(mname, "insert") || strstr(mname, "save") || strstr(mname, "update") || strstr(mname, "batch"))) {
        
        char* saved_data = (!ts_node_is_null(args_node)) ? sr_node_text(args_node, src) : NULL;
        char sbuf[128];
        snprintf(sbuf, sizeof(sbuf), "将加工数据(%s)存入数据库 (通过 %s.%s)",
                 saved_data ? saved_data : "entity", mobj, mname);

        if (profile->storage_count < MAX_ACTIONS) {
          strncpy(profile->storages[profile->storage_count++], sbuf, 127);
        }
        free(saved_data);
      }

      /* 2. 【行为二补充：Setter 属性装配加工】 */
      if (strncmp(mname, "set", 3) == 0 && strlen(mname) > 3) {
        char* val_arg = (!ts_node_is_null(args_node)) ? sr_node_text(args_node, src) : NULL;
        char tbuf[128];
        snprintf(tbuf, sizeof(tbuf), "装配属性: %s.%s(%.30s)", mobj, mname, val_arg ? val_arg : "");

        if (profile->transform_count < MAX_ACTIONS) {
          strncpy(profile->transforms[profile->transform_count++], tbuf, 127);
        }
        free(val_arg);
      }

      /* 3. 调用链递归追踪 (沿 Call Graph 向下穿透) */
      if (strstr(mobj, "Service") != NULL || strstr(mobj, "Manager") != NULL) {
        const sr_java_method_meta_t* next_method = sr_resolve_callee(repo, mobj, mname);
        if (next_method && strcmp(next_method->full_name, current_method->full_name) != 0) {
          char* call_args = (!ts_node_is_null(args_node)) ? sr_node_text(args_node, src) : NULL;
          sr_add_data_edge(g, current_method->full_name, next_method->full_name, call_args ? call_args : "传递数据");
          free(call_args);

          sr_trace_method_data_behavior(parser, repo, next_method, g);
        }
      }
    }
    free(mobj);
    free(mname);
  }

  /* C. 返回语句：识别【行为四：返回给前端】 */
  if (strcmp(type, "return_statement") == 0) {
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; i++) {
      TSNode c = ts_node_child(node, i);
      if (strcmp(ts_node_type(c), "identifier") == 0) {
        char* ret_text = sr_node_text(c, src);
        if (ret_text) {
          strncpy(profile->return_data, ret_text, 127);
          profile->has_return = true;
          free(ret_text);
          break;
        }
      }
    }
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    sr_parse_actions_in_body(ts_node_child(node, i), src, current_method, profile, parser, repo, g);
  }
}

static void
sr_trace_method_data_behavior(TSParser* parser,
                              const sr_method_repo_t* repo,
                              const sr_java_method_meta_t* current_method,
                              sr_data_callgraph_t* g)
{
  for (size_t i = 0; i < g->visited_count; i++) {
    if (strcmp(g->visited_methods[i], current_method->full_name) == 0) return;
  }
  if (g->visited_count >= 64) return;
  strncpy(g->visited_methods[g->visited_count++], current_method->full_name, 127);

  sr_method_data_profile_t* profile = sr_get_or_create_profile(g, current_method->full_name);
  if (strstr(current_method->class_name, "Controller") != NULL) {
    profile->is_controller = true;
  }

  size_t wlen = strlen(current_method->code) + 128;
  char* wcode = (char*)malloc(wlen);
  snprintf(wcode, wlen, "class _DummyScope_ {\n%s\n}", current_method->code);

  TSTree* tree = ts_parser_parse_string(parser, NULL, wcode, strlen(wcode));
  if (!tree) {
    free(wcode);
    return;
  }

  TSNode root = ts_tree_root_node(tree);
  TSNode method_node = sr_find_first_method_declaration(root);

  if (!ts_node_is_null(method_node)) {
    TSNode body_node = ts_node_child_by_field_name(method_node, "body", 4);
    if (!ts_node_is_null(body_node)) {
      sr_parse_actions_in_body(body_node, wcode, current_method, profile, parser, repo, g);
    }
  }

  ts_tree_delete(tree);
  free(wcode);
}

/* ========================================================================== */
/*              Phase 3: 渲染带有数据处理行为的 CallGraph DOT                 */
/* ========================================================================== */

void
sr_generate_data_behavior_callgraph_dot(const char* proj_path, const char* target_controller_method)
{
  TSParser* parser = ts_parser_new();
  if (!ts_parser_set_language(parser, tree_sitter_java())) {
    fprintf(stderr, "Failed to load Java grammar\n");
    ts_parser_delete(parser);
    return;
  }

  sr_method_repo_t repo = {0};
  sr_walk_dir(proj_path, ".java", parser, "method_declaration", sr_collect_file_handler, &repo);

  const sr_java_method_meta_t* root_method = NULL;
  for (size_t i = 0; i < repo.count; i++) {
    if (strcmp(repo.items[i].full_name, target_controller_method) == 0) {
      root_method = &repo.items[i];
      break;
    }
  }

  if (!root_method) {
    fprintf(stderr, "[Error] Method '%s' not found!\n", target_controller_method);
    goto cleanup;
  }

  sr_data_callgraph_t* g = (sr_data_callgraph_t*)calloc(1, sizeof(sr_data_callgraph_t));

  sr_trace_method_data_behavior(parser, &repo, root_method, g);

  /* 输出可视化 DOT 脚本 */
  printf("digraph DataProcessingCallGraph {\n");
  printf("  rankdir = TB;\n");
  printf("  node [shape = box, style = \"rounded,filled\", fontname = \"Helvetica,Arial,PingFang SC\", fontsize = 10];\n");
  printf("  edge [fontname = \"Helvetica,Arial,PingFang SC\", fontsize = 9, color = \"#334155\", penwidth = 1.6, arrowhead = vee];\n\n");

  /* 打印每一个方法节点的数据行为卡片 */
  for (size_t i = 0; i < g->profile_count; i++) {
    sr_method_data_profile_t* p = &g->profiles[i];

    char safe_method[256];
    sr_escape_label(p->method_full, safe_method, sizeof(safe_method));

    const char* border_color = p->is_controller ? "#0284c7" : "#475569";
    const char* fill_color = p->is_controller ? "#f0f9ff" : "#f8fafc";
    double penwidth = p->is_controller ? 2.2 : 1.5;

    printf("  \"%s\" [\n", p->method_full);
    printf("    fillcolor = \"%s\", color = \"%s\", penwidth = %.1f,\n", fill_color, border_color, penwidth);
    printf("    label = \"【方法调用】 %s\\n────────────────────────────────────────────────", safe_method);

    /* 1. 条件查库情况 */
    if (p->query_count > 0) {
      printf("\\n🔍 [1. 条件查库产出]:");
      for (size_t q = 0; q < p->query_count; q++) {
        char safe_q[256];
        sr_escape_label(p->queries[q], safe_q, sizeof(safe_q));
        printf("\\n  • %s", safe_q);
      }
    }

    /* 2. 数据加工情况 */
    if (p->transform_count > 0) {
      printf("\\n⚙️ [2. 数据加工/组装]:");
      for (size_t t = 0; t < p->transform_count; t++) {
        char safe_t[256];
        sr_escape_label(p->transforms[t], safe_t, sizeof(safe_t));
        printf("\\n  • %s", safe_t);
      }
    }

    /* 3. 再次存库情况 */
    if (p->storage_count > 0) {
      printf("\\n💾 [3. 再次存入数据库]:");
      for (size_t s = 0; s < p->storage_count; s++) {
        char safe_s[256];
        sr_escape_label(p->storages[s], safe_s, sizeof(safe_s));
        printf("\\n  • %s", safe_s);
      }
    }

    /* 4. 返回前端情况 */
    if (p->has_return) {
      char safe_ret[256];
      sr_escape_label(p->return_data, safe_ret, sizeof(safe_ret));
      printf("\\n📤 [4. 返回输出]: 交付给前端/上层 (%s)", safe_ret);
    } else {
      printf("\\n📤 [4. 返回输出]: 无返回值 / Void");
    }

    printf("\"\n  ];\n\n");
  }

  /* 打印带有传递实参的调用边 */
  printf("  /* 方法调用与数据实参流向 */\n");
  for (size_t e = 0; e < g->edge_count; e++) {
    char safe_arg[256];
    sr_escape_label(g->edges[e].data_passed, safe_arg, sizeof(safe_arg));

    printf("  \"%s\" -> \"%s\" [label = \" 传递数据: %s \"];\n",
           g->edges[e].from, g->edges[e].to, safe_arg);
  }

  printf("}\n");

  free(g);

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
  
  /* 指定你要分析的入口 Controller 方法: "类名#方法名" */
  const char* controller_method = "ScenarioBillController#generate";

  sr_generate_data_behavior_callgraph_dot(project_dir, controller_method);
  return 0;
}