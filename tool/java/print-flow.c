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

#define MAX_CFG_NODES 2048
#define MAX_CFG_EDGES 4096
#define MAX_EXITS     64

typedef enum {
  CFG_NODE_START,     /* 入口节点 (绿色椭圆) */
  CFG_NODE_END,       /* 结束节点 (红色椭圆) */
  CFG_NODE_STMT,      /* 普通执行语句 (灰色圆角矩形) */
  CFG_NODE_DECISION,  /* 判断/分支条件 (黄色菱形) */
  CFG_NODE_LOOP_COND  /* 循环条件 (紫色菱形) */
} sr_cfg_node_type_t;

typedef struct {
  int id;
  sr_cfg_node_type_t type;
  char label[256];
  
  /* 重点函数标注字段 */
  bool is_key_call;
  char key_call_detail[128]; /* 重点调用摘要，如 "userMapper.insert" */
} sr_cfg_node_t;

typedef struct {
  int from;
  int to;
  char label[32];   /* "True", "False", 或空 */
} sr_cfg_edge_t;

/* 控制流出口集合 */
typedef struct {
  int node_ids[MAX_EXITS];
  char edge_labels[MAX_EXITS][32];
  size_t count;
} sr_exit_set_t;

/* 流程图上下文管理器 */
typedef struct {
  sr_cfg_node_t nodes[MAX_CFG_NODES];
  size_t node_count;

  sr_cfg_edge_t edges[MAX_CFG_EDGES];
  size_t edge_count;

  int start_node_id;
  int end_node_id;
} sr_cfg_graph_t;

/* 方法定位查找上下文 */
typedef struct {
  const char* target_class;
  const char* target_method;
  char* found_code;
  TSNode found_node;
} sr_find_method_ctx_t;

/* ========================================================================== */
/*                           重点函数与组件判别逻辑                             */
/* ========================================================================== */

/* 过滤常见 JDK 噪音 */
static bool
sr_is_builtin_or_ignored(const char* mname)
{
  if (!mname) return true;
  const char* ignored[] = {
    "equals", "hashCode", "toString", "getClass", "clone",
    "add", "put", "remove", "size", "isEmpty", "get",
    "println", "print", "format", "builder", "build", "of",
    "orElse", "orElseGet", "orElseThrow", "map", "filter"
  };
  for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
    if (strcmp(mname, ignored[i]) == 0) return true;
  }
  return false;
}

/* 判别是否属于重点组件 (如 Mapper, Service, Remote Client, Manager 等) */
static bool
sr_is_component_keyword(const char* name)
{
  if (!name) return false;
  char lower[128] = {0};
  for (int i = 0; name[i] && i < 127; i++) {
    lower[i] = tolower((unsigned char)name[i]);
  }
  return (strstr(lower, "mapper") != NULL ||
          strstr(lower, "dao") != NULL ||
          strstr(lower, "service") != NULL ||
          strstr(lower, "repository") != NULL ||
          strstr(lower, "client") != NULL ||
          strstr(lower, "manager") != NULL ||
          strstr(lower, "remote") != NULL ||
          strstr(lower, "feign") != NULL);
}

/* 递归检查某条语句的语法子树中是否存在重点函数调用 */
static bool
sr_detect_key_call_in_node(TSNode node, const char* source_code, char* out_call, size_t max_len)
{
  if (ts_node_is_null(node)) return false;

  const char* type = ts_node_type(node);
  if (strcmp(type, "method_invocation") == 0) {
    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    TSNode obj_node = ts_node_child_by_field_name(node, "object", 6);

    if (!ts_node_is_null(name_node)) {
      char* callee_name = sr_node_text(name_node, source_code);
      char* callee_obj = !ts_node_is_null(obj_node) ? sr_node_text(obj_node, source_code) : NULL;

      if (callee_name && !sr_is_builtin_or_ignored(callee_name)) {
        /* 条件 1: 调用者是关键组件 (userMapper, billService 等) */
        /* 条件 2: 包含了关键动作词 (execute, sync, send, publish 等) */
        bool is_key = false;
        if (callee_obj && sr_is_component_keyword(callee_obj)) {
          is_key = true;
        } else {
          char lower_name[64] = {0};
          for (int i = 0; callee_name[i] && i < 63; i++) lower_name[i] = tolower((unsigned char)callee_name[i]);
          if (strstr(lower_name, "execute") || strstr(lower_name, "process") ||
              strstr(lower_name, "dispatch") || strstr(lower_name, "publish") ||
              strstr(lower_name, "commit") || strstr(lower_name, "rollback")) {
            is_key = true;
          }
        }

        if (is_key) {
          if (callee_obj) {
            snprintf(out_call, max_len, "%s.%s(...)", callee_obj, callee_name);
          } else {
            snprintf(out_call, max_len, "%s(...)", callee_name);
          }
          free(callee_name);
          free(callee_obj);
          return true;
        }
      }
      free(callee_name);
      free(callee_obj);
    }
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    if (sr_detect_key_call_in_node(ts_node_child(node, i), source_code, out_call, max_len)) {
      return true;
    }
  }
  return false;
}

/* ========================================================================== */
/*                             AST 辅助判别逻辑                               */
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

/* ========================================================================== */
/*                             Graph 辅助操作函数                             */
/* ========================================================================== */

static void
sr_sanitize_dot_label(const char* input, char* output, size_t max_len)
{
  size_t oi = 0;
  bool last_was_space = false;

  for (size_t i = 0; input[i] && oi < max_len - 8; i++) {
    char c = input[i];
    if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
      if (!last_was_space) {
        output[oi++] = ' ';
        last_was_space = true;
      }
    } else if (c == '"' || c == '\\') {
      output[oi++] = '\\';
      output[oi++] = c;
      last_was_space = false;
    } else {
      output[oi++] = c;
      last_was_space = false;
    }
  }

  if (strlen(input) > max_len - 8) {
    strcpy(&output[oi], "...");
  } else {
    output[oi] = '\0';
  }
}

static int
sr_add_cfg_node(sr_cfg_graph_t* g, sr_cfg_node_type_t type, const char* raw_label)
{
  if (g->node_count >= MAX_CFG_NODES) return -1;
  int id = (int)g->node_count++;
  g->nodes[id].id = id;
  g->nodes[id].type = type;
  g->nodes[id].is_key_call = false;
  g->nodes[id].key_call_detail[0] = '\0';
  sr_sanitize_dot_label(raw_label, g->nodes[id].label, sizeof(g->nodes[id].label));
  return id;
}

static void
sr_add_cfg_edge(sr_cfg_graph_t* g, int from, int to, const char* label)
{
  if (from < 0 || to < 0 || g->edge_count >= MAX_CFG_EDGES) return;
  for (size_t i = 0; i < g->edge_count; i++) {
    if (g->edges[i].from == from && g->edges[i].to == to) return;
  }
  g->edges[g->edge_count].from = from;
  g->edges[g->edge_count].to = to;
  strncpy(g->edges[g->edge_count].label, label ? label : "", 31);
  g->edge_count++;
}

static void
sr_connect_exits_to_target(sr_cfg_graph_t* g, const sr_exit_set_t* exits, int target_node_id)
{
  for (size_t i = 0; i < exits->count; i++) {
    sr_add_cfg_edge(g, exits->node_ids[i], target_node_id, exits->edge_labels[i]);
  }
}

static void
sr_exit_set_init(sr_exit_set_t* set, int node_id, const char* edge_label)
{
  set->count = 0;
  if (node_id >= 0) {
    set->node_ids[0] = node_id;
    strncpy(set->edge_labels[0], edge_label ? edge_label : "", 31);
    set->count = 1;
  }
}

static void
sr_exit_set_merge(sr_exit_set_t* dest, const sr_exit_set_t* src)
{
  for (size_t i = 0; i < src->count && dest->count < MAX_EXITS; i++) {
    dest->node_ids[dest->count] = src->node_ids[i];
    strncpy(dest->edge_labels[dest->count], src->edge_labels[i], 31);
    dest->count++;
  }
}

/* ========================================================================== */
/*              Phase 1: AST 控制流解析引擎 (CFG Generation)                  */
/* ========================================================================== */

static sr_exit_set_t
sr_build_stmt_flow(TSNode node, const char* source_code, sr_cfg_graph_t* g, sr_exit_set_t in_exits);

static sr_exit_set_t
sr_build_block_flow(TSNode block_node, const char* source_code, sr_cfg_graph_t* g, sr_exit_set_t in_exits)
{
  sr_exit_set_t current_exits = in_exits;
  uint32_t count = ts_node_child_count(block_node);

  for (uint32_t i = 0; i < count; i++) {
    TSNode child = ts_node_child(block_node, i);
    const char* type = ts_node_type(child);

    if (strcmp(type, "{") == 0 || strcmp(type, "}") == 0 || strcmp(type, ";") == 0) {
      continue;
    }
    if (current_exits.count == 0) break;

    current_exits = sr_build_stmt_flow(child, source_code, g, current_exits);
  }
  return current_exits;
}

static sr_exit_set_t
sr_build_stmt_flow(TSNode node, const char* source_code, sr_cfg_graph_t* g, sr_exit_set_t in_exits)
{
  sr_exit_set_t out_exits = {0};
  if (ts_node_is_null(node)) return in_exits;

  const char* type = ts_node_type(node);

  /* 1. If 判定分支 */
  if (strcmp(type, "if_statement") == 0) {
    TSNode cond_node = ts_node_child_by_field_name(node, "condition", 9);
    TSNode consequence = ts_node_child_by_field_name(node, "consequence", 11);
    TSNode alternative = ts_node_child_by_field_name(node, "alternative", 11);

    char* cond_txt = sr_node_text(cond_node, source_code);
    int cond_id = sr_add_cfg_node(g, CFG_NODE_DECISION, cond_txt ? cond_txt : "if (?)");
    free(cond_txt);

    sr_connect_exits_to_target(g, &in_exits, cond_id);

    sr_exit_set_t then_in;
    sr_exit_set_init(&then_in, cond_id, "True");
    sr_exit_set_t then_out = sr_build_stmt_flow(consequence, source_code, g, then_in);
    sr_exit_set_merge(&out_exits, &then_out);

    if (!ts_node_is_null(alternative)) {
      sr_exit_set_t else_in;
      sr_exit_set_init(&else_in, cond_id, "False");
      sr_exit_set_t else_out = sr_build_stmt_flow(alternative, source_code, g, else_in);
      sr_exit_set_merge(&out_exits, &else_out);
    } else {
      sr_exit_set_t else_bypass;
      sr_exit_set_init(&else_bypass, cond_id, "False");
      sr_exit_set_merge(&out_exits, &else_bypass);
    }
    return out_exits;
  }

  /* 2. While 循环 */
  if (strcmp(type, "while_statement") == 0) {
    TSNode cond_node = ts_node_child_by_field_name(node, "condition", 9);
    TSNode body = ts_node_child_by_field_name(node, "body", 4);

    char* cond_txt = sr_node_text(cond_node, source_code);
    int cond_id = sr_add_cfg_node(g, CFG_NODE_LOOP_COND, cond_txt ? cond_txt : "while (?)");
    free(cond_txt);

    sr_connect_exits_to_target(g, &in_exits, cond_id);

    sr_exit_set_t body_in;
    sr_exit_set_init(&body_in, cond_id, "True");
    sr_exit_set_t body_out = sr_build_stmt_flow(body, source_code, g, body_in);

    sr_connect_exits_to_target(g, &body_out, cond_id);
    sr_exit_set_init(&out_exits, cond_id, "False");
    return out_exits;
  }

  /* 3. For 循环 */
  if (strcmp(type, "for_statement") == 0 || strcmp(type, "enhanced_for_statement") == 0) {
    TSNode body = ts_node_child_by_field_name(node, "body", 4);
    
    char* stmt_txt = sr_node_text(node, source_code);
    char head_txt[128] = "for (...)";
    char* paren_end = strchr(stmt_txt, ')');
    if (paren_end) {
      size_t len = (size_t)(paren_end - stmt_txt + 1);
      if (len < 127) {
        strncpy(head_txt, stmt_txt, len);
        head_txt[len] = '\0';
      }
    }
    free(stmt_txt);

    int cond_id = sr_add_cfg_node(g, CFG_NODE_LOOP_COND, head_txt);
    sr_connect_exits_to_target(g, &in_exits, cond_id);

    sr_exit_set_t body_in;
    sr_exit_set_init(&body_in, cond_id, "True");
    sr_exit_set_t body_out = sr_build_stmt_flow(body, source_code, g, body_in);

    sr_connect_exits_to_target(g, &body_out, cond_id);
    sr_exit_set_init(&out_exits, cond_id, "False");
    return out_exits;
  }

  /* 4. 代码块 */
  if (strcmp(type, "block") == 0) {
    return sr_build_block_flow(node, source_code, g, in_exits);
  }

  /* 5. 终止态 */
  if (strcmp(type, "return_statement") == 0 || strcmp(type, "throw_statement") == 0) {
    char* code = sr_node_text(node, source_code);
    int stmt_id = sr_add_cfg_node(g, CFG_NODE_STMT, code ? code : type);
    free(code);

    sr_connect_exits_to_target(g, &in_exits, stmt_id);
    sr_add_cfg_edge(g, stmt_id, g->end_node_id, strcmp(type, "throw_statement") == 0 ? "Throw" : NULL);
    return out_exits; 
  }

  /* 6. 普通顺序执行语句 (重点函数标注) */
  char* code = sr_node_text(node, source_code);
  int stmt_id = sr_add_cfg_node(g, CFG_NODE_STMT, code ? code : type);
  free(code);

  /* 【核心探测】：检测当前语句是否触发重点函数 */
  char key_call[128] = {0};
  if (sr_detect_key_call_in_node(node, source_code, key_call, sizeof(key_call))) {
    g->nodes[stmt_id].is_key_call = true;
    strncpy(g->nodes[stmt_id].key_call_detail, key_call, 127);
  }

  sr_connect_exits_to_target(g, &in_exits, stmt_id);
  sr_exit_set_init(&out_exits, stmt_id, NULL);
  return out_exits;
}

/* ========================================================================== */
/*              Phase 2: 目标方法定位与检索 (忽略 interface)                    */
/* ========================================================================== */

static void
sr_find_method_visitor(TSNode node, const char* nodetype, const char* source_code, sr_find_method_ctx_t* ctx)
{
  if (ctx->found_code || ts_node_is_null(node)) return;

  const char* type = ts_node_type(node);
  if (strcmp(type, nodetype) == 0) {
    if (sr_is_inside_interface(node)) return;

    TSNode body = ts_node_child_by_field_name(node, "body", 4);
    if (ts_node_is_null(body)) return;

    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    if (!ts_node_is_null(name_node)) {
      char* mname = sr_node_text(name_node, source_code);
      if (mname && strcmp(mname, ctx->target_method) == 0) {
        char* cname = sr_get_enclosing_class_name(node, source_code);
        if (!ctx->target_class || (cname && strcmp(cname, ctx->target_class) == 0)) {
          ctx->found_code = strdup(source_code);
          ctx->found_node = node;
        }
        free(cname);
      }
      free(mname);
    }
  }

  if (ctx->found_code) return;
  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    sr_find_method_visitor(ts_node_child(node, i), nodetype, source_code, ctx);
  }
}

static void
sr_file_handler_find_method(TSParser* parser, const char* nodetype, const char* filepath, void* userdata)
{
  sr_find_method_ctx_t* ctx = (sr_find_method_ctx_t*)userdata;
  if (ctx->found_code) return;

  char* source = sr_read_file(filepath);
  if (!source) return;

  TSTree* tree = ts_parser_parse_string(parser, NULL, source, strlen(source));
  if (tree) {
    TSNode root = ts_tree_root_node(tree);
    sr_find_method_visitor(root, nodetype, source, ctx);
    ts_tree_delete(tree);
  }

  if (!ctx->found_code) {
    free(source);
  }
}

/* ========================================================================== */
/*              Phase 3: 渲染并输出带有重点标注的 DOT 流程图                   */
/* ========================================================================== */

void
sr_generate_method_flowchart_dot(const char* proj_path, const char* class_name, const char* method_name)
{
  TSParser* parser = ts_parser_new();
  if (!ts_parser_set_language(parser, tree_sitter_java())) {
    fprintf(stderr, "Failed to load Java grammar\n");
    ts_parser_delete(parser);
    return;
  }

  sr_find_method_ctx_t ctx = {
    .target_class = class_name,
    .target_method = method_name,
    .found_code = NULL
  };
  sr_walk_dir(proj_path, ".java", parser, "method_declaration", sr_file_handler_find_method, &ctx);

  if (!ctx.found_code) {
    fprintf(stderr, "[Error] Concrete method '%s#%s' not found!\n",
            class_name ? class_name : "*", method_name);
    ts_parser_delete(parser);
    return;
  }

  TSTree* tree = ts_parser_parse_string(parser, NULL, ctx.found_code, strlen(ctx.found_code));
  TSNode root = ts_tree_root_node(tree);
  
  sr_find_method_ctx_t re_ctx = {
    .target_class = class_name,
    .target_method = method_name,
    .found_code = NULL
  };
  sr_find_method_visitor(root, "method_declaration", ctx.found_code, &re_ctx);
  TSNode target_node = re_ctx.found_node;
  TSNode body_node = ts_node_child_by_field_name(target_node, "body", 4);

  sr_cfg_graph_t graph = {0};
  char start_label[128];
  snprintf(start_label, sizeof(start_label), "Start: %s#%s", 
           class_name ? class_name : "Method", method_name);

  graph.start_node_id = sr_add_cfg_node(&graph, CFG_NODE_START, start_label);
  graph.end_node_id = sr_add_cfg_node(&graph, CFG_NODE_END, "End");

  sr_exit_set_t initial_exits;
  sr_exit_set_init(&initial_exits, graph.start_node_id, NULL);

  sr_exit_set_t final_exits = sr_build_block_flow(body_node, ctx.found_code, &graph, initial_exits);
  sr_connect_exits_to_target(&graph, &final_exits, graph.end_node_id);

  /* 输出 DOT 图形语言 */
  printf("digraph Flowchart {\n");
  printf("  rankdir = TB;\n");
  printf("  node [fontname = \"Menlo,Consolas,Courier\", fontsize = 10];\n");
  printf("  edge [fontname = \"Menlo,Consolas,Courier\", fontsize = 9, color = \"#475569\", arrowhead = vee];\n\n");

  for (size_t i = 0; i < graph.node_count; i++) {
    sr_cfg_node_t* nd = &graph.nodes[i];
    switch (nd->type) {
      case CFG_NODE_START:
        printf("  node_%d [shape = ellipse, style = \"filled,bold\", fillcolor = \"#dcfce7\", color = \"#16a34a\", label = \"%s\"];\n",
               nd->id, nd->label);
        break;
      case CFG_NODE_END:
        printf("  node_%d [shape = ellipse, style = \"filled,bold\", fillcolor = \"#fee2e2\", color = \"#dc2626\", label = \"%s\"];\n",
               nd->id, nd->label);
        break;
      case CFG_NODE_DECISION:
        printf("  node_%d [shape = diamond, style = filled, fillcolor = \"#fef3c7\", color = \"#d97706\", label = \"%s?\"];\n",
               nd->id, nd->label);
        break;
      case CFG_NODE_LOOP_COND:
        printf("  node_%d [shape = diamond, style = \"filled,rounded\", fillcolor = \"#f3e8ff\", color = \"#9333ea\", label = \"%s\"];\n",
               nd->id, nd->label);
        break;
      case CFG_NODE_STMT:
      default:
        /* 【关键渲染】：针对重点函数使用 Predefined Process (双线边框 + 天空蓝背景) 进行高亮 */
        if (nd->is_key_call) {
          printf("  node_%d [shape = box, peripheries = 2, style = \"rounded,filled,bold\", "
                 "fillcolor = \"#e0f2fe\", color = \"#0284c7\", penwidth = 2.0, "
                 "label = \"%s\\n-------------------\\n[KEY CALL] %s\"];\n",
                 nd->id, nd->label, nd->key_call_detail);
        } else {
          printf("  node_%d [shape = box, style = \"rounded,filled\", fillcolor = \"#f8fafc\", color = \"#64748b\", label = \"%s\"];\n",
                 nd->id, nd->label);
        }
        break;
    }
  }

  printf("\n  /* Edges */\n");
  for (size_t i = 0; i < graph.edge_count; i++) {
    sr_cfg_edge_t* ed = &graph.edges[i];
    if (strlen(ed->label) > 0) {
      const char* color = (strcmp(ed->label, "True") == 0) ? "#16a34a" :
                          (strcmp(ed->label, "False") == 0) ? "#dc2626" : "#64748b";
      printf("  node_%d -> node_%d [label = \" %s \", fontcolor = \"%s\", color = \"%s\"];\n",
             ed->from, ed->to, ed->label, color, color);
    } else {
      printf("  node_%d -> node_%d;\n", ed->from, ed->to);
    }
  }
  printf("}\n");

cleanup:
  if (tree) ts_tree_delete(tree);
  free(ctx.found_code);
  ts_parser_delete(parser);
}

/* ========================================================================== */
/*                                   main                                     */
/* ========================================================================== */

int main(void)
{
  const char* project_dir = "/Users/christian/export/local/works/koron.com/abpms/03.Development/abpms-java";
  
  const char* class_name = "BillMainBatchServiceImpl";
  const char* method_name = "executeGenBill";

  sr_generate_method_flowchart_dot(project_dir, class_name, method_name);
  return 0;
}