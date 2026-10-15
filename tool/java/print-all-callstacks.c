#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <tree_sitter/api.h>

#include "sourceread-file.h"
#include "sourceread-treesitter.h"

extern const TSLanguage* tree_sitter_java(void);

/* ========================================================================== */
/*                              数据结构定义                                   */
/* ========================================================================== */

/* 方法元数据 */
typedef struct {
  char* class_name;
  char* method_name;
  char* full_name;    /* Class#method */
  char* code;
} sr_java_method_meta_t;

/* 项目全局方法仓库 */
typedef struct {
  sr_java_method_meta_t* items;
  size_t count;
  size_t capacity;
} sr_method_repo_t;

/* 提取到的 Controller 方法目标列表 */
typedef struct {
  char* class_name;
  char* method_name;
  char* full_name;
} sr_target_method_t;

typedef struct {
  sr_target_method_t* items;
  size_t count;
  size_t capacity;
} sr_target_list_t;

/* 调用图边及访问集 */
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
} sr_call_graph_t;

/* ========================================================================== */
/*                              辅助与判定函数                                */
/* ========================================================================== */

/* 递归创建目录 (POSIX) */
static void
sr_ensure_dir_exists(const char* dir_path)
{
  char tmp[512];
  snprintf(tmp, sizeof(tmp), "%s", dir_path);
  size_t len = strlen(tmp);
  if (tmp[len - 1] == '/') tmp[len - 1] = '\0';

  for (char* p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      mkdir(tmp, 0755);
      *p = '/';
    }
  }
  mkdir(tmp, 0755);
}

static char*
sr_get_enclosing_class_name(TSNode method_node, const char* source_code)
{
  TSNode parent = ts_node_parent(method_node);
  while (!ts_node_is_null(parent)) {
    const char* type = ts_node_type(parent);
    if (strcmp(type, "class_declaration") == 0 ||
        strcmp(type, "interface_declaration") == 0 ||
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
  return strdup("TopLevel");
}

/* 判断是否属于组件 (Mapper, Dao, Service, Repository 等) */
static bool
sr_is_component_keyword(const char* name)
{
  if (!name) return false;
  char lower[128] = {0};
  for (int i = 0; name[i] && i < 127; i++) {
    lower[i] = (char)tolower((unsigned char)name[i]);
  }
  return (strstr(lower, "mapper") != NULL ||
          strstr(lower, "dao") != NULL ||
          strstr(lower, "repository") != NULL ||
          strstr(lower, "service") != NULL ||
          strstr(lower, "manager") != NULL ||
          strstr(lower, "client") != NULL);
}

/* 属性存取器命名格式检查 (get/set/is + 大写字母) */
static bool
sr_looks_like_property_accessor(const char* mname)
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

/* 过滤内置与常规 JDK 无关方法 */
static bool
sr_is_builtin_or_ignored(const char* mname)
{
  if (!mname) return true;
  const char* ignored[] = {
    "equals", "hashCode", "toString", "getClass", "clone",
    "add", "put", "remove", "size", "isEmpty",
    "println", "print", "format", "builder", "build", "of",
    "orElse", "orElseGet", "orElseThrow", "map", "filter"
  };
  for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
    if (strcmp(mname, ignored[i]) == 0) return true;
  }
  return false;
}

/* 区分 JavaBean 属性方法与 Mapper/Service 方法 */
static bool
sr_is_bean_getter_or_setter(const char* callee_obj, const char* callee_method, const sr_java_method_meta_t* target)
{
  if (!sr_looks_like_property_accessor(callee_method)) return false;

  /* 调用方对象为 Mapper/DAO/Service，绝非 Bean 方法 */
  if (callee_obj && sr_is_component_keyword(callee_obj)) return false;

  if (target) {
    if (sr_is_component_keyword(target->class_name)) return false;

    char lower_cls[128] = {0};
    for (int i = 0; target->class_name[i] && i < 127; i++) {
      lower_cls[i] = (char)tolower((unsigned char)target->class_name[i]);
    }
    if (strstr(lower_cls, "entity") || strstr(lower_cls, "dto") ||
        strstr(lower_cls, "vo") || strstr(lower_cls, "model") ||
        strstr(lower_cls, "do") || strstr(lower_cls, "po") ||
        strstr(lower_cls, "bean") || strstr(lower_cls, "req") ||
        strstr(lower_cls, "resp")) {
      return true;
    }
  }

  return true;
}

/* 判断当前类是否为 Controller */
static bool
sr_is_controller_class(TSNode class_node, const char* class_name, const char* source_code)
{
  if (class_name) {
    size_t len = strlen(class_name);
    if (len >= 10 && strcmp(class_name + len - 10, "Controller") == 0) return true;
  }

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
            bool matched = (strcmp(ann_name, "RestController") == 0 || strcmp(ann_name, "Controller") == 0);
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
/*                Phase 1: 全局扫描方法与 Controller 入口方法                 */
/* ========================================================================== */

typedef struct {
  sr_method_repo_t* repo;
  sr_target_list_t* targets;
} sr_scan_context_t;

static void
sr_scan_file_ast(TSNode node, const char* source_code, sr_scan_context_t* ctx)
{
  if (ts_node_is_null(node)) return;

  const char* type = ts_node_type(node);

  /* 检查 Controller 类并提取其所有方法 (包含 private / protected / public) */
  if (strcmp(type, "class_declaration") == 0) {
    TSNode cname_node = ts_node_child_by_field_name(node, "name", 4);
    if (!ts_node_is_null(cname_node)) {
      char* cname = sr_node_text(cname_node, source_code);
      if (sr_is_controller_class(node, cname, source_code)) {
        TSNode body_node = ts_node_child_by_field_name(node, "body", 4);
        if (!ts_node_is_null(body_node)) {
          uint32_t mcount = ts_node_child_count(body_node);
          for (uint32_t j = 0; j < mcount; j++) {
            TSNode member = ts_node_child(body_node, j);
            /* 提取 Controller 的所有方法声明 (不再做 public 限制) */
            if (strcmp(ts_node_type(member), "method_declaration") == 0) {
              TSNode mname_node = ts_node_child_by_field_name(member, "name", 4);
              if (!ts_node_is_null(mname_node)) {
                char* mname = sr_node_text(mname_node, source_code);
                if (ctx->targets->count >= ctx->targets->capacity) {
                  ctx->targets->capacity = (ctx->targets->capacity == 0) ? 32 : ctx->targets->capacity * 2;
                  ctx->targets->items = (sr_target_method_t*)realloc(ctx->targets->items, ctx->targets->capacity * sizeof(sr_target_method_t));
                }
                size_t len = strlen(cname) + 1 + strlen(mname) + 1;
                char* full = (char*)malloc(len);
                snprintf(full, len, "%s#%s", cname, mname);

                ctx->targets->items[ctx->targets->count].class_name = strdup(cname);
                ctx->targets->items[ctx->targets->count].method_name = mname;
                ctx->targets->items[ctx->targets->count].full_name = full;
                ctx->targets->count++;
              }
            }
          }
        }
      }
      free(cname);
    }
  }

  /* 收集所有方法实现到 Repo 供后续调用分析 */
  if (strcmp(type, "method_declaration") == 0 || strcmp(type, "constructor_declaration") == 0) {
    TSNode mname_node = ts_node_child_by_field_name(node, "name", 4);
    if (!ts_node_is_null(mname_node)) {
      char* mname = sr_node_text(mname_node, source_code);
      char* cname = sr_get_enclosing_class_name(node, source_code);
      char* code = sr_node_text(node, source_code);

      if (mname && cname && code) {
        if (ctx->repo->count >= ctx->repo->capacity) {
          ctx->repo->capacity = (ctx->repo->capacity == 0) ? 128 : ctx->repo->capacity * 2;
          ctx->repo->items = (sr_java_method_meta_t*)realloc(ctx->repo->items, ctx->repo->capacity * sizeof(sr_java_method_meta_t));
        }
        size_t len = strlen(cname) + 1 + strlen(mname) + 1;
        char* full = (char*)malloc(len);
        snprintf(full, len, "%s#%s", cname, mname);

        ctx->repo->items[ctx->repo->count].class_name = cname;
        ctx->repo->items[ctx->repo->count].method_name = mname;
        ctx->repo->items[ctx->repo->count].full_name = full;
        ctx->repo->items[ctx->repo->count].code = code;
        ctx->repo->count++;
      } else {
        free(mname);
        free(cname);
        free(code);
      }
    }
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    sr_scan_file_ast(ts_node_child(node, i), source_code, ctx);
  }
}

static void
sr_scan_file_handler(TSParser* parser, const char* nodetype, const char* filepath, void* userdata)
{
  (void)nodetype;
  sr_scan_context_t* ctx = (sr_scan_context_t*)userdata;
  char* source_code = sr_read_file(filepath);
  if (!source_code) return;

  TSTree* tree = ts_parser_parse_string(parser, NULL, source_code, strlen(source_code));
  if (tree) {
    TSNode root = ts_tree_root_node(tree);
    sr_scan_file_ast(root, source_code, ctx);
    ts_tree_delete(tree);
  }
  free(source_code);
}

/* ========================================================================== */
/*                Phase 2: 递归追踪 Call Graph 调用栈                         */
/* ========================================================================== */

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

static bool
sr_is_visited(const sr_call_graph_t* graph, const char* full_name)
{
  for (size_t i = 0; i < graph->visited_count; i++) {
    if (strcmp(graph->visited[i], full_name) == 0) return true;
  }
  return false;
}

static void
sr_add_edge(sr_call_graph_t* graph, const char* from, const char* to)
{
  for (size_t i = 0; i < graph->edge_count; i++) {
    if (strcmp(graph->edges[i].from, from) == 0 && strcmp(graph->edges[i].to, to) == 0) return;
  }
  if (graph->edge_count < MAX_EDGES) {
    strncpy(graph->edges[graph->edge_count].from, from, 127);
    graph->edges[graph->edge_count].from[127] = '\0';
    strncpy(graph->edges[graph->edge_count].to, to, 127);
    graph->edges[graph->edge_count].to[127] = '\0';
    graph->edge_count++;
  }
}

static void
sr_trace_calls(TSParser* parser, const sr_method_repo_t* repo, const sr_java_method_meta_t* current, sr_call_graph_t* graph);

static void
sr_find_invocations_dfs(TSNode node, const char* source_code, TSParser* parser,
                        const sr_method_repo_t* repo, const sr_java_method_meta_t* current, sr_call_graph_t* graph)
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
        if (!sr_is_bean_getter_or_setter(callee_obj, callee_name, target)) {
          if (target && strcmp(target->full_name, current->full_name) != 0) {
            sr_add_edge(graph, current->full_name, target->full_name);
            sr_trace_calls(parser, repo, target, graph);
          }
        }
      }
      free(callee_name);
      free(callee_obj);
    }
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    sr_find_invocations_dfs(ts_node_child(node, i), source_code, parser, repo, current, graph);
  }
}

static void
sr_trace_calls(TSParser* parser, const sr_method_repo_t* repo, const sr_java_method_meta_t* current, sr_call_graph_t* graph)
{
  if (sr_is_visited(graph, current->full_name)) return;

  if (graph->visited_count < MAX_VISITED) {
    strncpy(graph->visited[graph->visited_count], current->full_name, 127);
    graph->visited[graph->visited_count][127] = '\0';
    graph->visited_count++;
  }

  TSTree* tree = ts_parser_parse_string(parser, NULL, current->code, strlen(current->code));
  if (tree) {
    TSNode root = ts_tree_root_node(tree);
    sr_find_invocations_dfs(root, current->code, parser, repo, current, graph);
    ts_tree_delete(tree);
  }
}

/* ========================================================================== */
/*                Phase 3: 生成 DOT 文件写入目录                              */
/* ========================================================================== */

static void
sr_export_single_dot(const char* output_dir, const sr_target_method_t* target, const sr_call_graph_t* graph)
{
  char filepath[1024];
  snprintf(filepath, sizeof(filepath), "%s/%s_%s.dot", output_dir, target->class_name, target->method_name);

  FILE* fp = fopen(filepath, "w");
  if (!fp) {
    fprintf(stderr, "Failed to write file: %s\n", filepath);
    return;
  }

  fprintf(fp, "digraph CallGraph {\n");
  fprintf(fp, "  rankdir = LR;\n");
  fprintf(fp, "  node [shape = box, style = \"rounded,filled\", fillcolor = \"#f1f5f9\", fontname = \"Menlo,Consolas,Courier\"];\n");
  fprintf(fp, "  edge [color = \"#475569\", arrowhead = vee, fontname = \"Menlo,Consolas,Courier\"];\n\n");

  /* 入口 Controller 方法高亮 */
  fprintf(fp, "  /* Entrance Method */\n");
  fprintf(fp, "  \"%s\" [fillcolor = \"#bae6fd\", color = \"#0284c7\", penwidth = 2.0, style = \"rounded,filled,bold\"];\n\n",
          target->full_name);

  fprintf(fp, "  /* Call Stacks */\n");
  for (size_t i = 0; i < graph->edge_count; i++) {
    fprintf(fp, "  \"%s\" -> \"%s\";\n", graph->edges[i].from, graph->edges[i].to);
  }

  fprintf(fp, "}\n");
  fclose(fp);
  printf("  -> Generated: %s\n", filepath);
}

void
sr_generate_all_controller_dots(const char* proj_path, const char* output_dir)
{
  TSParser* parser = ts_parser_new();
  if (!ts_parser_set_language(parser, tree_sitter_java())) {
    fprintf(stderr, "Failed to load Java grammar\n");
    ts_parser_delete(parser);
    return;
  }

  sr_ensure_dir_exists(output_dir);

  sr_method_repo_t repo = {0};
  sr_target_list_t targets = {0};
  sr_scan_context_t ctx = { .repo = &repo, .targets = &targets };

  printf("[1/3] Scanning project methods and all Controller methods...\n");
  sr_walk_dir(proj_path, ".java", parser, "class_declaration", sr_scan_file_handler, &ctx);
  printf("      Found %zu Controller methods in total across the project.\n", targets.count);

  printf("[2/3] Tracing call graphs and generating DOT files to '%s'...\n", output_dir);
  for (size_t i = 0; i < targets.count; i++) {
    const sr_target_method_t* tgt = &targets.items[i];
    
    /* 找到 repo 中的 root 方法 */
    const sr_java_method_meta_t* root_method = NULL;
    for (size_t j = 0; j < repo.count; j++) {
      if (strcmp(repo.items[j].full_name, tgt->full_name) == 0) {
        root_method = &repo.items[j];
        break;
      }
    }

    if (root_method) {
      sr_call_graph_t graph = {0};
      sr_trace_calls(parser, &repo, root_method, &graph);
      sr_export_single_dot(output_dir, tgt, &graph);
    }
  }

  printf("[3/3] Done!\n");

  /* 释放内存 */
  for (size_t i = 0; i < targets.count; i++) {
    free(targets.items[i].class_name);
    free(targets.items[i].method_name);
    free(targets.items[i].full_name);
  }
  free(targets.items);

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
  
  /* 设置你要输出 .dot 文件的目标文件夹 */
  const char* output_dir = "./callgraphs";

  sr_generate_all_controller_dots(project_dir, output_dir);

  return 0;
}