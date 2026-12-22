/*
**                                                         __
**    _________  __  _______________  ________  ____ _____/ /
**   / ___/ __ \/ / / / ___/ ___/ _ \/ ___/ _ \/ __ `/ __  /
**  (__  ) /_/ / /_/ / /  / /__/  __/ /  /  __/ /_/ / /_/ /
** /____/\____/\__,_/_/   \___/\___/_/   \___/\__,_/\__,_/
**
** Copyright [yyyy] [name of copyright owner]
**
** Licensed under the Apache License, Version 2.0 (the "License");
** you may not use this file except in compliance with the License.
** You may obtain a copy of the License at
**
**     http://www.apache.org/licenses/LICENSE-2.0
**
** Unless required by applicable law or agreed to in writing, software
** distributed under the License is distributed on an "AS IS" BASIS,
** WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
** See the License for the specific language governing permissions and
** limitations under the License.
*/

/*!
** ============================================================================
**  starfilter4c — C Call Graph 分层与 Cluster（星团）提取工具
** ============================================================================
**
**  一、核心层级概念（天文 × 代码 双关）
**    - ORPHAN_STAR   : L0, callee == 0 && caller == 0（孤星：未发现静态引用）
**    - STAR          : L0, callee == 0 && caller > 0 （单星：只调库或不调的原子节点）
**    - UTILITY_STAR  : 扇入过高或跨文件广泛复用的 STAR（公共工具星/背景星）
**    - CLUSTER       : L1, 只直接引用 L0 STAR 的领头函数，及其收编的专属 STAR 子图
**    - ORBIT         : Tarjan SCC 强连通分量（>= 2 个函数互相递归形成的闭合环）
**    - CONSTELLATION : L2+, caller > 0（由多个星团/单星编排而成的中层能力）
**    - GALAXY        : L1+, caller == 0 && callee > 0（顶层业务入口，如 main）
**
**  二、寻找 Cluster（星团）的 6 条实现原则
**    1. 隔离万能背景星（UTILITY_STAR）：
**       跨文件引用数 >= --util-files（默认 3）或总调用者 >= --util-callers（默认 6）
**       的 STAR 标记为公共工具星，只记录到 used_utils[] 边界中，绝不充当粘合桥梁。
**    2. 专属依赖收编：
**       每个 L1（level == 1 && !in_cycle）领头函数作为初始种子，沿出边收编其直接
**       调用的非 UTILITY_STAR 单星构成 initial cluster。
**    3. 互调环整体缩点（ORBIT）：
**       通过 Tarjan 算法识别所有强连通互调环（size >= 2），每个环整体作为一个不可
**       拆分的 Cluster（in_cycle = true），防止环内逻辑被切碎。
**    4. 共同依赖亲和合并（Jaccard）：
**       若两个非环 Cluster 共享的非工具 STAR 集合满足 Jaccard >= --jaccard%（默认 50%），
**       且合并后成员数不超过 --max-size（默认 15），则合并为一个星团。
**    5. 认知粒度护栏：
**       通过 --max-size 防止滚雪球成巨型毛球（Hairball）；合并后按统一规则确定性排序。
**    6. 明确边界与代表锚点：
**       每个 Cluster 显式输出：
**         - anchor_id   : 代表/领头函数（最高层级、否则被引用最多者）
**         - members[]   : 本星团内部成员（含种子与专属单星）
**         - entry_ids[] : 对外接口（被 Cluster 外部函数调用或无调用者的成员）
**         - used_utils[]: 外部依赖的公共工具星（不混入成员）
**
**  三、编译方式
**    gcc -O2 -Wall -Wextra starfilter4c.c -o starfilter4c \
**        -ltree-sitter -ltree-sitter-c -largparse
**
**  四、常用示例
**    # 默认提取并打印 Cluster（星团）视图
**    ./starfilter4c -p /path/to/c_project
**
**    # 查看所有分层视图（stars + clusters + groups）并导出 JSON
**    ./starfilter4c -p /path/to/c_project -m all -f json -o starmap.json
**
**    # 调整公共工具星阈值与 Jaccard 合并阈值（60%）
**    ./starfilter4c -p /path/to/c_project -u 2 -c 5 -j 60 -s 12
** ============================================================================
*/

#include <stdio.h>
#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/stat.h>

#include <argparse.h>
#include <tree_sitter/api.h>

const TSLanguage* tree_sitter_c(void);

/* ── 数据结构定义 ── */

typedef struct sr_file_s {
  char*   path;
  char*   source;
  size_t  len;
  TSTree* tree;
} sr_file_t;

typedef struct sr_func_s {
  int      id;
  char*    name;
  int      file_idx;
  uint32_t start_line;
  uint32_t end_line;
  bool     is_static;
  TSNode   body;

  /* 正向出边：调用的其他项目自有函数（去重、排除自递归、排除库函数） */
  int*     callees;
  int      callee_count;
  int      callee_cap;

  /* 反向入边：引用了当前函数的项目函数 */
  int*     callers;
  int      caller_count;
  int      caller_cap;

  /* 跨文件引用统计与公共工具星标记 */
  int      caller_file_count;
  bool     is_utility;

  /* 外部/库函数调用计数 */
  int      ext_calls;

  /* 层级：0 = 单星(out==0)；>=1 = k 阶；-1 未算；-2 计算中；-3 环 */
  int      level;
  bool     in_cycle;
} sr_func_t;

typedef struct sr_cluster_s {
  int   id;
  int   anchor_id;
  bool  in_cycle;
  bool  merged;

  /* 种子/领头函数（合并后可能包含多个 L1 领头函数） */
  int*  anchors;
  int   anchor_count;
  int   anchor_cap;

  /* 本星团成员（种子 + 收编的非 UTILITY_STAR 单星，或整个 SCC 环） */
  int*  members;
  int   member_count;
  int   member_cap;

  /* 对外边界：被星团外部调用或 caller==0 的成员 */
  int*  entry_ids;
  int   entry_count;
  int   entry_cap;

  /* 外部依赖的公共工具星（仅记边界，不混入 members） */
  int*  used_utils;
  int   util_count;
  int   util_cap;
} sr_cluster_t;

typedef struct sr_name_entry_s {
  char*                   name;
  int*                    func_ids;
  int                     count;
  int                     cap;
  struct sr_name_entry_s* next;
} sr_name_entry_t;

typedef struct sr_ctx_s {
  sr_file_t*        files;
  int               file_count;
  int               file_cap;

  sr_func_t*        funcs;
  int               func_count;
  int               func_cap;

  sr_cluster_t*     clusters;
  int               cluster_count;
  int               cluster_cap;

  sr_name_entry_t** name_buckets;
  size_t            bucket_count;

  /* 聚簇可调参数 */
  int               util_min_files;
  int               util_min_callers;
  int               jaccard_pct;
  int               max_cluster_size;
} sr_ctx_t;

/* ── 基础工具函数 ── */

static char*
sr_strdup_safe(const char* s)
{
  if (!s) return NULL;
  size_t n = strlen(s);
  char* p = (char*)malloc(n + 1);
  if (!p) return NULL;
  memcpy(p, s, n + 1);
  return p;
}

static uint64_t
sr_hash_str(const char* s)
{
  uint64_t h = 1469598103934665603ULL;
  while (*s)
  {
    h ^= (unsigned char)(*s++);
    h *= 1099511628211ULL;
  }
  return h;
}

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
sr_match_ext(const char* filename, const char* exts)
{
  if (!filename || !exts) return false;
  size_t flen = strlen(filename);
  const char* p = exts;

  while (*p)
  {
    while (*p == ' ' || *p == ',') p++;
    if (!*p) break;
    const char* start = p;
    while (*p && *p != ',' && *p != ' ') p++;
    size_t elen = (size_t)(p - start);
    if (elen > 0 && flen >= elen && strncmp(filename + flen - elen, start, elen) == 0)
    {
      return true;
    }
  }
  return false;
}

static bool
sr_is_ignored_dir(const char* name)
{
  static const char* const ignored[] = {
    ".", "..", ".git", ".vscode", ".idea", "build", "dist", "out", "node_modules", NULL
  };
  for (int i = 0; ignored[i]; i++)
  {
    if (strcmp(name, ignored[i]) == 0) return true;
  }
  return false;
}

static char*
sr_read_file_all(const char* path, size_t* out_len)
{
  FILE* fp = fopen(path, "rb");
  if (!fp) return NULL;

  if (fseek(fp, 0, SEEK_END) != 0)
  {
    fclose(fp);
    return NULL;
  }
  long sz = ftell(fp);
  if (sz < 0)
  {
    fclose(fp);
    return NULL;
  }
  rewind(fp);

  char* buf = (char*)malloc((size_t)sz + 1);
  if (!buf)
  {
    fclose(fp);
    return NULL;
  }

  size_t nread = fread(buf, 1, (size_t)sz, fp);
  fclose(fp);
  buf[nread] = '\0';
  if (out_len) *out_len = nread;
  return buf;
}

static void
sr_json_print_str(FILE* fp, const char* s)
{
  fputc('"', fp);
  for (; s && *s; s++)
  {
    unsigned char c = (unsigned char)*s;
    if (c == '"')       fputs("\\\"", fp);
    else if (c == '\\') fputs("\\\\", fp);
    else if (c == '\n') fputs("\\n", fp);
    else if (c == '\r') fputs("\\r", fp);
    else if (c == '\t') fputs("\\t", fp);
    else if (c < 0x20)  fprintf(fp, "\\u%04x", c);
    else                fputc(c, fp);
  }
  fputc('"', fp);
}

static bool
sr_int_vec_contains(const int* arr, int count, int val)
{
  for (int i = 0; i < count; i++)
  {
    if (arr[i] == val) return true;
  }
  return false;
}

static bool
sr_int_vec_push_unique(int** arr, int* count, int* cap, int val)
{
  if (sr_int_vec_contains(*arr, *count, val)) return false;
  if (*count == *cap)
  {
    int ncap = *cap ? *cap * 2 : 8;
    int* n = (int*)realloc(*arr, (size_t)ncap * sizeof(int));
    if (!n) return false;
    *arr = n;
    *cap = ncap;
  }
  (*arr)[(*count)++] = val;
  return true;
}

static void
sr_cluster_free(sr_cluster_t* c)
{
  free(c->anchors);
  free(c->members);
  free(c->entry_ids);
  free(c->used_utils);
  memset(c, 0, sizeof(*c));
}

/* ── 上下文与索引管理 ── */

static int
sr_ctx_init(sr_ctx_t* ctx, size_t bucket_count)
{
  memset(ctx, 0, sizeof(*ctx));
  ctx->bucket_count = bucket_count;
  ctx->name_buckets = (sr_name_entry_t**)calloc(bucket_count, sizeof(sr_name_entry_t*));
  ctx->util_min_files = 3;
  ctx->util_min_callers = 6;
  ctx->jaccard_pct = 50;
  ctx->max_cluster_size = 15;
  return ctx->name_buckets ? 0 : -1;
}

static void
sr_ctx_destroy(sr_ctx_t* ctx)
{
  for (int i = 0; i < ctx->cluster_count; i++)
  {
    sr_cluster_free(&ctx->clusters[i]);
  }
  free(ctx->clusters);

  for (int i = 0; i < ctx->func_count; i++)
  {
    free(ctx->funcs[i].name);
    free(ctx->funcs[i].callees);
    free(ctx->funcs[i].callers);
  }
  free(ctx->funcs);

  for (int i = 0; i < ctx->file_count; i++)
  {
    if (ctx->files[i].tree) ts_tree_delete(ctx->files[i].tree);
    free(ctx->files[i].path);
    free(ctx->files[i].source);
  }
  free(ctx->files);

  if (ctx->name_buckets)
  {
    for (size_t i = 0; i < ctx->bucket_count; i++)
    {
      sr_name_entry_t* e = ctx->name_buckets[i];
      while (e)
      {
        sr_name_entry_t* next = e->next;
        free(e->name);
        free(e->func_ids);
        free(e);
        e = next;
      }
    }
    free(ctx->name_buckets);
  }
  memset(ctx, 0, sizeof(*ctx));
}

static sr_name_entry_t*
sr_name_find(const sr_ctx_t* ctx, const char* name)
{
  size_t idx = (size_t)(sr_hash_str(name) % ctx->bucket_count);
  for (sr_name_entry_t* e = ctx->name_buckets[idx]; e; e = e->next)
  {
    if (strcmp(e->name, name) == 0) return e;
  }
  return NULL;
}

static void
sr_name_index_add(sr_ctx_t* ctx, const char* name, int func_id)
{
  size_t idx = (size_t)(sr_hash_str(name) % ctx->bucket_count);
  sr_name_entry_t* e = sr_name_find(ctx, name);
  if (!e)
  {
    e = (sr_name_entry_t*)calloc(1, sizeof(*e));
    if (!e) return;
    e->name = sr_strdup_safe(name);
    e->next = ctx->name_buckets[idx];
    ctx->name_buckets[idx] = e;
  }
  sr_int_vec_push_unique(&e->func_ids, &e->count, &e->cap, func_id);
}

static int
sr_ctx_add_file(sr_ctx_t* ctx, const char* path, char* source, size_t len, TSTree* tree)
{
  if (ctx->file_count == ctx->file_cap)
  {
    int ncap = ctx->file_cap ? ctx->file_cap * 2 : 64;
    sr_file_t* nf = (sr_file_t*)realloc(ctx->files, (size_t)ncap * sizeof(sr_file_t));
    if (!nf) return -1;
    ctx->files = nf;
    ctx->file_cap = ncap;
  }
  int id = ctx->file_count++;
  ctx->files[id].path = sr_strdup_safe(path);
  ctx->files[id].source = source;
  ctx->files[id].len = len;
  ctx->files[id].tree = tree;
  return id;
}

static int
sr_ctx_add_func(sr_ctx_t* ctx, char* name, int file_idx, TSNode def_node, TSNode body, bool is_static)
{
  if (ctx->func_count == ctx->func_cap)
  {
    int ncap = ctx->func_cap ? ctx->func_cap * 2 : 256;
    sr_func_t* nf = (sr_func_t*)realloc(ctx->funcs, (size_t)ncap * sizeof(sr_func_t));
    if (!nf) return -1;
    ctx->funcs = nf;
    ctx->func_cap = ncap;
  }
  int id = ctx->func_count++;
  sr_func_t* f = &ctx->funcs[id];
  memset(f, 0, sizeof(*f));
  f->id = id;
  f->name = name;
  f->file_idx = file_idx;
  f->start_line = ts_node_start_point(def_node).row + 1;
  f->end_line = ts_node_end_point(def_node).row + 1;
  f->is_static = is_static;
  f->body = body;
  f->level = -1;

  sr_name_index_add(ctx, name, id);
  return id;
}

static sr_cluster_t*
sr_ctx_new_cluster(sr_ctx_t* ctx)
{
  if (ctx->cluster_count == ctx->cluster_cap)
  {
    int ncap = ctx->cluster_cap ? ctx->cluster_cap * 2 : 32;
    sr_cluster_t* nc = (sr_cluster_t*)realloc(ctx->clusters, (size_t)ncap * sizeof(sr_cluster_t));
    if (!nc) return NULL;
    ctx->clusters = nc;
    ctx->cluster_cap = ncap;
  }
  int id = ctx->cluster_count++;
  sr_cluster_t* c = &ctx->clusters[id];
  memset(c, 0, sizeof(*c));
  c->id = id;
  c->anchor_id = -1;
  return c;
}

static void
sr_graph_add_edge(sr_ctx_t* ctx, int caller_id, int callee_id)
{
  if (caller_id == callee_id) return; /* 排除自递归，避免把单星误判为星群 */
  if (sr_int_vec_push_unique(&ctx->funcs[caller_id].callees,
                             &ctx->funcs[caller_id].callee_count,
                             &ctx->funcs[caller_id].callee_cap,
                             callee_id))
  {
    sr_int_vec_push_unique(&ctx->funcs[callee_id].callers,
                           &ctx->funcs[callee_id].caller_count,
                           &ctx->funcs[callee_id].caller_cap,
                           caller_id);
  }
}

/* ── Tree-sitter 解析（Pass 1 建白名单 / Pass 2 提取边） ── */

static char*
sr_fun_name(TSNode node, const char* source_code)
{
  if (ts_node_is_null(node) || !source_code) return NULL;
  if (strcmp(ts_node_type(node), "function_definition") != 0) return NULL;

  TSNode decl = ts_node_child_by_field_name(node, "declarator", 10);

  while (!ts_node_is_null(decl))
  {
    const char* type = ts_node_type(decl);
    if (strcmp(type, "identifier") == 0)
    {
      return sr_copy_node_text(decl, source_code);
    }

    TSNode inner = ts_node_child_by_field_name(decl, "declarator", 10);
    if (!ts_node_is_null(inner))
    {
      decl = inner;
    }
    else
    {
      uint32_t count = ts_node_child_count(decl);
      bool advanced = false;
      for (uint32_t i = 0; i < count; i++)
      {
        TSNode child = ts_node_child(decl, i);
        const char* child_type = ts_node_type(child);
        if (strcmp(child_type, "identifier") == 0 ||
            strcmp(child_type, "function_declarator") == 0 ||
            strcmp(child_type, "pointer_declarator") == 0 ||
            strcmp(child_type, "parenthesized_declarator") == 0)
        {
          decl = child;
          advanced = true;
          break;
        }
      }
      if (!advanced) break;
    }
  }
  return NULL;
}

static bool
sr_is_static_func(TSNode node, const char* source_code)
{
  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++)
  {
    TSNode ch = ts_node_child(node, i);
    const char* t = ts_node_type(ch);
    if (strcmp(t, "storage_class_specifier") == 0)
    {
      char* txt = sr_copy_node_text(ch, source_code);
      bool is_st = (txt && strcmp(txt, "static") == 0);
      free(txt);
      if (is_st) return true;
    }
    if (strcmp(t, "function_declarator") == 0 || strcmp(t, "compound_statement") == 0)
    {
      break;
    }
  }
  return false;
}

static void
sr_collect_defs(sr_ctx_t* ctx, int file_idx, TSNode node, const char* source_code)
{
  if (ts_node_is_null(node)) return;

  if (strcmp(ts_node_type(node), "function_definition") == 0)
  {
    TSNode body = ts_node_child_by_field_name(node, "body", 4);
    char* name = sr_fun_name(node, source_code);
    if (name && !ts_node_is_null(body))
    {
      bool is_st = sr_is_static_func(node, source_code);
      sr_ctx_add_func(ctx, name, file_idx, node, body, is_st);
    }
    else
    {
      free(name);
    }
    return;
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++)
  {
    sr_collect_defs(ctx, file_idx, ts_node_child(node, i), source_code);
  }
}

static int
sr_resolve_callee(const sr_ctx_t* ctx, const sr_func_t* caller, const char* callee_name)
{
  sr_name_entry_t* e = sr_name_find(ctx, callee_name);
  if (!e) return -1;

  for (int i = 0; i < e->count; i++)
  {
    const sr_func_t* cand = &ctx->funcs[e->func_ids[i]];
    if (cand->file_idx == caller->file_idx) return cand->id;
  }

  int match_id = -1;
  int match_cnt = 0;
  for (int i = 0; i < e->count; i++)
  {
    const sr_func_t* cand = &ctx->funcs[e->func_ids[i]];
    if (!cand->is_static)
    {
      match_id = cand->id;
      match_cnt++;
    }
  }
  return (match_cnt == 1) ? match_id : -1;
}

static void
sr_collect_calls(sr_ctx_t* ctx, int caller_id, TSNode node, const char* source_code)
{
  if (ts_node_is_null(node)) return;

  const char* type = ts_node_type(node);
  if (strcmp(type, "function_definition") == 0) return;

  if (strcmp(type, "call_expression") == 0)
  {
    TSNode fn_node = ts_node_child_by_field_name(node, "function", 8);
    if (!ts_node_is_null(fn_node))
    {
      if (strcmp(ts_node_type(fn_node), "identifier") == 0)
      {
        char* callee_name = sr_copy_node_text(fn_node, source_code);
        if (callee_name)
        {
          int target_id = sr_resolve_callee(ctx, &ctx->funcs[caller_id], callee_name);
          if (target_id >= 0)
          {
            sr_graph_add_edge(ctx, caller_id, target_id);
          }
          else
          {
            ctx->funcs[caller_id].ext_calls++;
          }
          free(callee_name);
        }
      }
      else
      {
        ctx->funcs[caller_id].ext_calls++;
      }
    }
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++)
  {
    sr_collect_calls(ctx, caller_id, ts_node_child(node, i), source_code);
  }
}

/* ── 层级计算 + 公共工具星识别 ── */

static int
sr_compute_level(sr_ctx_t* ctx, int id)
{
  sr_func_t* f = &ctx->funcs[id];
  if (f->level >= 0) return f->level;
  if (f->level == -3) return 1;
  if (f->level == -2)
  {
    f->in_cycle = true;
    f->level = -3;
    return 1;
  }

  if (f->callee_count == 0)
  {
    f->level = 0;
    return 0;
  }

  f->level = -2;
  int max_child = 0;
  for (int i = 0; i < f->callee_count; i++)
  {
    int cl = sr_compute_level(ctx, f->callees[i]);
    if (ctx->funcs[f->callees[i]].in_cycle) f->in_cycle = true;
    if (cl > max_child) max_child = cl;
  }
  f->level = max_child + 1;
  return f->level;
}

/*!
** 原则 1：计算每个 STAR 被多少个不同文件引用，标记 UTILITY_STAR（公共背景星）
*/
static void
sr_mark_utility_stars(sr_ctx_t* ctx)
{
  for (int i = 0; i < ctx->func_count; i++)
  {
    sr_func_t* f = &ctx->funcs[i];
    if (f->callee_count != 0 || f->caller_count == 0) continue;

    int* seen_files = NULL;
    int seen_cnt = 0;
    int seen_cap = 0;
    for (int j = 0; j < f->caller_count; j++)
    {
      int fidx = ctx->funcs[f->callers[j]].file_idx;
      sr_int_vec_push_unique(&seen_files, &seen_cnt, &seen_cap, fidx);
    }
    f->caller_file_count = seen_cnt;
    free(seen_files);

    if (f->caller_file_count >= ctx->util_min_files ||
        f->caller_count >= ctx->util_min_callers)
    {
      f->is_utility = true;
    }
  }
}

/* ── Tarjan SCC：原则 3（互调环 ORBIT 整体作为一个不可拆分的 Cluster） ── */

typedef struct sr_tarjan_s {
  sr_ctx_t* ctx;
  int*      dfn;
  int*      low;
  bool*     on_stack;
  int*      stack;
  int       top;
  int       timer;
} sr_tarjan_t;

static void
sr_tarjan_dfs(sr_tarjan_t* tj, int u)
{
  tj->dfn[u] = tj->low[u] = ++tj->timer;
  tj->stack[tj->top++] = u;
  tj->on_stack[u] = true;

  const sr_func_t* fu = &tj->ctx->funcs[u];
  for (int i = 0; i < fu->callee_count; i++)
  {
    int v = fu->callees[i];
    if (tj->dfn[v] == 0)
    {
      sr_tarjan_dfs(tj, v);
      if (tj->low[v] < tj->low[u]) tj->low[u] = tj->low[v];
    }
    else if (tj->on_stack[v])
    {
      if (tj->dfn[v] < tj->low[u]) tj->low[u] = tj->dfn[v];
    }
  }

  if (tj->low[u] == tj->dfn[u])
  {
    int* comp = NULL;
    int comp_cnt = 0;
    int comp_cap = 0;
    int w;
    do {
      w = tj->stack[--tj->top];
      tj->on_stack[w] = false;
      sr_int_vec_push_unique(&comp, &comp_cnt, &comp_cap, w);
    } while (w != u);

    if (comp_cnt >= 2)
    {
      sr_cluster_t* c = sr_ctx_new_cluster(tj->ctx);
      if (c)
      {
        c->in_cycle = true;
        for (int i = 0; i < comp_cnt; i++)
        {
          int mid = comp[i];
          tj->ctx->funcs[mid].in_cycle = true;
          sr_int_vec_push_unique(&c->anchors, &c->anchor_count, &c->anchor_cap, mid);
          sr_int_vec_push_unique(&c->members, &c->member_count, &c->member_cap, mid);

          /* 收编环节点直接引用的专属 STAR，公共工具星记入 used_utils[] */
          const sr_func_t* fm = &tj->ctx->funcs[mid];
          for (int j = 0; j < fm->callee_count; j++)
          {
            int cid = fm->callees[j];
            const sr_func_t* fc = &tj->ctx->funcs[cid];
            if (fc->callee_count == 0)
            {
              if (fc->is_utility)
                sr_int_vec_push_unique(&c->used_utils, &c->util_count, &c->util_cap, cid);
              else
                sr_int_vec_push_unique(&c->members, &c->member_count, &c->member_cap, cid);
            }
          }
        }
      }
    }
    free(comp);
  }
}

/* ── Cluster 亲和度、合并、边界提取与排序 ── */

static int
sr_cluster_star_jaccard_pct(const sr_ctx_t* ctx, const sr_cluster_t* a, const sr_cluster_t* b)
{
  int shared = 0;
  int total_a = 0;
  int total_b = 0;

  for (int i = 0; i < a->member_count; i++)
  {
    int id = a->members[i];
    const sr_func_t* f = &ctx->funcs[id];
    if (f->callee_count != 0 || f->is_utility) continue;
    total_a++;
    if (sr_int_vec_contains(b->members, b->member_count, id)) shared++;
  }
  for (int i = 0; i < b->member_count; i++)
  {
    const sr_func_t* f = &ctx->funcs[b->members[i]];
    if (f->callee_count == 0 && !f->is_utility) total_b++;
  }

  int uni = total_a + total_b - shared;
  if (shared == 0 || uni <= 0) return 0;
  return (shared * 100) / uni;
}

static const sr_ctx_t* g_sort_ctx = NULL;

static int
sr_cmp_member_id(const void* a, const void* b)
{
  const sr_func_t* fa = &g_sort_ctx->funcs[*(const int*)a];
  const sr_func_t* fb = &g_sort_ctx->funcs[*(const int*)b];
  if (fb->level != fa->level) return fb->level - fa->level;               /* 领头函数在前 */
  if (fb->caller_count != fa->caller_count) return fb->caller_count - fa->caller_count;
  return strcmp(fa->name, fb->name);
}

static int
sr_cmp_cluster(const void* a, const void* b)
{
  const sr_cluster_t* ca = (const sr_cluster_t*)a;
  const sr_cluster_t* cb = (const sr_cluster_t*)b;
  if (cb->member_count != ca->member_count) return cb->member_count - ca->member_count;
  if (ca->anchor_id >= 0 && cb->anchor_id >= 0)
  {
    const sr_func_t* fa = &g_sort_ctx->funcs[ca->anchor_id];
    const sr_func_t* fb = &g_sort_ctx->funcs[cb->anchor_id];
    if (fb->caller_count != fa->caller_count) return fb->caller_count - fa->caller_count;
    return strcmp(fa->name, fb->name);
  }
  return ca->id - cb->id;
}

static int
sr_pick_anchor(const sr_ctx_t* ctx, const sr_cluster_t* c)
{
  int best = -1;
  for (int i = 0; i < c->anchor_count; i++)
  {
    int id = c->anchors[i];
    if (best < 0)
    {
      best = id;
      continue;
    }
    const sr_func_t* fb = &ctx->funcs[best];
    const sr_func_t* fc = &ctx->funcs[id];
    if (fc->caller_count > fb->caller_count ||
        (fc->caller_count == fb->caller_count && fc->callee_count > fb->callee_count))
    {
      best = id;
    }
  }
  return (best >= 0) ? best : (c->member_count > 0 ? c->members[0] : -1);
}

static void
sr_find_clusters(sr_ctx_t* ctx)
{
  if (ctx->func_count == 0) return;

  /* 1. Tarjan SCC：互调环 ORBIT 整体作为一个不可拆分的 Cluster */
  sr_tarjan_t tj;
  memset(&tj, 0, sizeof(tj));
  tj.ctx = ctx;
  tj.dfn = (int*)calloc((size_t)ctx->func_count, sizeof(int));
  tj.low = (int*)calloc((size_t)ctx->func_count, sizeof(int));
  tj.on_stack = (bool*)calloc((size_t)ctx->func_count, sizeof(bool));
  tj.stack = (int*)malloc((size_t)ctx->func_count * sizeof(int));

  if (tj.dfn && tj.low && tj.on_stack && tj.stack)
  {
    for (int i = 0; i < ctx->func_count; i++)
    {
      if (tj.dfn[i] == 0) sr_tarjan_dfs(&tj, i);
    }
  }
  free(tj.dfn);
  free(tj.low);
  free(tj.on_stack);
  free(tj.stack);

  /* 2. 为每个 L1 (level==1 && !in_cycle) 领头函数创建初始 Cluster，并收编专属 STAR */
  for (int i = 0; i < ctx->func_count; i++)
  {
    const sr_func_t* f = &ctx->funcs[i];
    if (f->level != 1 || f->in_cycle) continue;

    sr_cluster_t* c = sr_ctx_new_cluster(ctx);
    if (!c) return;
    sr_int_vec_push_unique(&c->anchors, &c->anchor_count, &c->anchor_cap, f->id);
    sr_int_vec_push_unique(&c->members, &c->member_count, &c->member_cap, f->id);

    for (int j = 0; j < f->callee_count; j++)
    {
      int cid = f->callees[j];
      const sr_func_t* fc = &ctx->funcs[cid];
      if (fc->is_utility)
        sr_int_vec_push_unique(&c->used_utils, &c->util_count, &c->util_cap, cid);
      else
        sr_int_vec_push_unique(&c->members, &c->member_count, &c->member_cap, cid);
    }
  }

  /* 3. 按共同依赖的非工具 STAR 集合 Jaccard 亲和度合并（受 max_cluster_size 护栏约束） */
  bool changed = true;
  while (changed)
  {
    changed = false;
    for (int i = 0; i < ctx->cluster_count; i++)
    {
      sr_cluster_t* a = &ctx->clusters[i];
      if (a->merged || a->in_cycle) continue;

      for (int j = i + 1; j < ctx->cluster_count; j++)
      {
        sr_cluster_t* b = &ctx->clusters[j];
        if (b->merged || b->in_cycle) continue;

        int jpct = sr_cluster_star_jaccard_pct(ctx, a, b);
        if (jpct < ctx->jaccard_pct) continue;

        /* 预估合并后大小 */
        int union_members = a->member_count;
        for (int k = 0; k < b->member_count; k++)
        {
          if (!sr_int_vec_contains(a->members, a->member_count, b->members[k]))
            union_members++;
        }
        if (union_members > ctx->max_cluster_size) continue;

        /* 将 b 合并入 a */
        for (int k = 0; k < b->anchor_count; k++)
          sr_int_vec_push_unique(&a->anchors, &a->anchor_count, &a->anchor_cap, b->anchors[k]);
        for (int k = 0; k < b->member_count; k++)
          sr_int_vec_push_unique(&a->members, &a->member_count, &a->member_cap, b->members[k]);
        for (int k = 0; k < b->util_count; k++)
          sr_int_vec_push_unique(&a->used_utils, &a->util_count, &a->util_cap, b->used_utils[k]);

        b->merged = true;
        changed = true;
      }
    }
  }

  /* 4. 紧凑保留未合并的 Cluster，计算 anchor_id、entry_ids 并确定性排序 */
  int out = 0;
  for (int i = 0; i < ctx->cluster_count; i++)
  {
    if (ctx->clusters[i].merged)
    {
      sr_cluster_free(&ctx->clusters[i]);
      continue;
    }
    if (out != i)
    {
      ctx->clusters[out] = ctx->clusters[i];
      memset(&ctx->clusters[i], 0, sizeof(ctx->clusters[i]));
    }
    out++;
  }
  ctx->cluster_count = out;

  g_sort_ctx = ctx;
  for (int i = 0; i < ctx->cluster_count; i++)
  {
    sr_cluster_t* c = &ctx->clusters[i];
    qsort(c->members, (size_t)c->member_count, sizeof(int), sr_cmp_member_id);
    c->anchor_id = sr_pick_anchor(ctx, c);

    /* 提取对外边界 entry_ids：被外部调用或无调用者的成员 */
    for (int j = 0; j < c->member_count; j++)
    {
      int mid = c->members[j];
      const sr_func_t* fm = &ctx->funcs[mid];
      bool is_entry = (fm->caller_count == 0);
      if (!is_entry)
      {
        for (int k = 0; k < fm->caller_count; k++)
        {
          if (!sr_int_vec_contains(c->members, c->member_count, fm->callers[k]))
          {
            is_entry = true;
            break;
          }
        }
      }
      if (is_entry)
      {
        sr_int_vec_push_unique(&c->entry_ids, &c->entry_count, &c->entry_cap, mid);
      }
    }
  }

  qsort(ctx->clusters, (size_t)ctx->cluster_count, sizeof(sr_cluster_t), sr_cmp_cluster);
  for (int i = 0; i < ctx->cluster_count; i++)
  {
    ctx->clusters[i].id = i;
  }
}

/* ── 目录扫描 ── */

static void
sr_parse_single_file(sr_ctx_t* ctx, TSParser* parser, const char* path)
{
  size_t len = 0;
  char* source = sr_read_file_all(path, &len);
  if (!source) return;

  TSTree* tree = ts_parser_parse_string(parser, NULL, source, (uint32_t)len);
  if (!tree)
  {
    free(source);
    return;
  }
  int file_idx = sr_ctx_add_file(ctx, path, source, len, tree);
  if (file_idx >= 0)
  {
    sr_collect_defs(ctx, file_idx, ts_tree_root_node(tree), source);
  }
}

static void
sr_scan_dir(sr_ctx_t* ctx, TSParser* parser, const char* dir_path, const char* exts)
{
  struct stat st;
  if (stat(dir_path, &st) != 0)
  {
    fprintf(stderr, "Cannot stat %s: %s\n", dir_path, strerror(errno));
    return;
  }
  if (S_ISREG(st.st_mode))
  {
    sr_parse_single_file(ctx, parser, dir_path);
    return;
  }
  if (!S_ISDIR(st.st_mode)) return;

  DIR* dir = opendir(dir_path);
  if (!dir)
  {
    fprintf(stderr, "Cannot open dir %s: %s\n", dir_path, strerror(errno));
    return;
  }

  struct dirent* ent;
  while ((ent = readdir(dir)) != NULL)
  {
    if (sr_is_ignored_dir(ent->d_name)) continue;

    size_t plen = strlen(dir_path) + strlen(ent->d_name) + 2;
    char* full = (char*)malloc(plen);
    if (!full) continue;
    snprintf(full, plen, "%s/%s", dir_path, ent->d_name);

    struct stat cst;
    if (stat(full, &cst) == 0)
    {
      if (S_ISDIR(cst.st_mode))
      {
        sr_scan_dir(ctx, parser, full, exts);
      }
      else if (S_ISREG(cst.st_mode) && sr_match_ext(ent->d_name, exts))
      {
        sr_parse_single_file(ctx, parser, full);
      }
    }
    free(full);
  }
  closedir(dir);
}

/* ── 角色定义与输出 ── */

static const char*
sr_node_role(const sr_func_t* f)
{
  if (f->callee_count == 0)
  {
    if (f->caller_count == 0) return "ORPHAN_STAR";
    return f->is_utility ? "UTILITY_STAR" : "STAR";
  }
  if (f->in_cycle) return "ORBIT";
  if (f->caller_count == 0) return "GALAXY";
  if (f->level == 1) return "CLUSTER";
  return "CONSTELLATION";
}

static int
sr_cmp_star_group(const void* a, const void* b)
{
  const sr_func_t* fa = &g_sort_ctx->funcs[*(const int*)a];
  const sr_func_t* fb = &g_sort_ctx->funcs[*(const int*)b];
  if (fa->level != fb->level) return fa->level - fb->level;
  if (fb->caller_count != fa->caller_count) return fb->caller_count - fa->caller_count;
  if (fa->callee_count != fb->callee_count) return fa->callee_count - fb->callee_count;
  return strcmp(fa->name, fb->name);
}

typedef struct sr_stats_s {
  int stars;
  int utility_stars;
  int orphan_stars;
  int orbits;
  int constellations;
  int galaxies;
} sr_stats_t;

static void
sr_output_clusters_text(FILE* fp, const sr_ctx_t* ctx)
{
  fprintf(fp, "=== CLUSTERS (count=%d, util_files>=%d, util_callers>=%d, jaccard>=%d%%, max_size=%d) ===\n",
          ctx->cluster_count, ctx->util_min_files, ctx->util_min_callers,
          ctx->jaccard_pct, ctx->max_cluster_size);

  for (int i = 0; i < ctx->cluster_count; i++)
  {
    const sr_cluster_t* c = &ctx->clusters[i];
    const sr_func_t* anc = (c->anchor_id >= 0) ? &ctx->funcs[c->anchor_id] : NULL;
    fprintf(fp, "\n[Cluster #%d] type=%s anchor=%s size=%d entries=%d utils=%d\n",
            c->id,
            c->in_cycle ? "ORBIT" : "CLUSTER",
            anc ? anc->name : "(none)",
            c->member_count,
            c->entry_count,
            c->util_count);

    for (int j = 0; j < c->member_count; j++)
    {
      const sr_func_t* fm = &ctx->funcs[c->members[j]];
      bool is_entry = sr_int_vec_contains(c->entry_ids, c->entry_count, fm->id);
      fprintf(fp, "    %s %-13s %s%s (%s:%u-%u) in=%d out=%d\n",
              is_entry ? "[E]" : "   ",
              sr_node_role(fm),
              fm->is_static ? "static " : "",
              fm->name,
              ctx->files[fm->file_idx].path,
              fm->start_line,
              fm->end_line,
              fm->caller_count,
              fm->callee_count);
    }
    if (c->util_count > 0)
    {
      fprintf(fp, "    uses_utils:");
      for (int j = 0; j < c->util_count; j++)
      {
        fprintf(fp, "%s %s", (j > 0) ? "," : "", ctx->funcs[c->used_utils[j]].name);
      }
      fputc('\n', fp);
    }
  }
}

static void
sr_output_nodes_text(FILE* fp, const sr_ctx_t* ctx, const int* list, int list_count)
{
  int cur_level = -999;
  for (int i = 0; i < list_count; i++)
  {
    const sr_func_t* f = &ctx->funcs[list[i]];
    if (f->level != cur_level)
    {
      cur_level = f->level;
      if (cur_level == 0)
        fprintf(fp, "\n=== L0: STARS (calling == 0, atomic nodes) ===\n");
      else
        fprintf(fp, "\n=== L%d: HIGHER LAYERS ===\n", cur_level);
    }

    fprintf(fp, "[%-13s] %s%s (%s:%u-%u) callers=%d(files=%d) callees=%d ext=%d\n",
            sr_node_role(f),
            f->is_static ? "static " : "",
            f->name,
            ctx->files[f->file_idx].path,
            f->start_line,
            f->end_line,
            f->caller_count,
            f->caller_file_count,
            f->callee_count,
            f->ext_calls);

    if (f->level == 0)
    {
      for (int j = 0; j < f->caller_count; j++)
      {
        const sr_func_t* p = &ctx->funcs[f->callers[j]];
        fprintf(fp, "    <- %s [L%d] (%s:%u)\n",
                p->name, p->level, ctx->files[p->file_idx].path, p->start_line);
      }
    }
    else
    {
      for (int j = 0; j < f->callee_count; j++)
      {
        const sr_func_t* c = &ctx->funcs[f->callees[j]];
        fprintf(fp, "    -> %s [L%d] (%s:%u)\n",
                c->name, c->level, ctx->files[c->file_idx].path, c->start_line);
      }
    }
  }
}

static void
sr_output_json_int_arr(FILE* fp, const int* arr, int count)
{
  fputc('[', fp);
  for (int i = 0; i < count; i++)
  {
    if (i > 0) fputs(", ", fp);
    fprintf(fp, "%d", arr[i]);
  }
  fputc(']', fp);
}

static void
sr_output_json(FILE* fp, const sr_ctx_t* ctx, const sr_stats_t* st,
               const int* list, int list_count, bool emit_clusters, bool emit_nodes)
{
  fprintf(fp, "{\n");
  fprintf(fp, "  \"stats\": {\"files\": %d, \"total_funcs\": %d, \"stars\": %d, "
              "\"utility_stars\": %d, \"orphan_stars\": %d, \"clusters\": %d, "
              "\"orbits\": %d, \"constellations\": %d, \"galaxies\": %d}",
          ctx->file_count, ctx->func_count, st->stars, st->utility_stars,
          st->orphan_stars, ctx->cluster_count, st->orbits, st->constellations, st->galaxies);

  if (emit_clusters)
  {
    fprintf(fp, ",\n  \"clusters\": [\n");
    for (int i = 0; i < ctx->cluster_count; i++)
    {
      const sr_cluster_t* c = &ctx->clusters[i];
      fprintf(fp, "    {\"id\": %d, \"type\": \"%s\", \"anchor_id\": %d, \"anchor_name\": ",
              c->id, c->in_cycle ? "ORBIT" : "CLUSTER", c->anchor_id);
      sr_json_print_str(fp, (c->anchor_id >= 0) ? ctx->funcs[c->anchor_id].name : "");
      fprintf(fp, ", \"members\": ");
      sr_output_json_int_arr(fp, c->members, c->member_count);
      fprintf(fp, ", \"entry_ids\": ");
      sr_output_json_int_arr(fp, c->entry_ids, c->entry_count);
      fprintf(fp, ", \"used_utils\": ");
      sr_output_json_int_arr(fp, c->used_utils, c->util_count);
      fprintf(fp, "}%s\n", (i + 1 < ctx->cluster_count) ? "," : "");
    }
    fprintf(fp, "  ]");
  }

  if (emit_nodes)
  {
    fprintf(fp, ",\n  \"nodes\": [\n");
    for (int i = 0; i < list_count; i++)
    {
      const sr_func_t* f = &ctx->funcs[list[i]];
      fprintf(fp, "    {\"id\": %d, \"level\": %d, \"role\": \"%s\", \"in_cycle\": %s, "
                  "\"is_utility\": %s, \"name\": ",
              f->id, f->level, sr_node_role(f),
              f->in_cycle ? "true" : "false",
              f->is_utility ? "true" : "false");
      sr_json_print_str(fp, f->name);
      fprintf(fp, ", \"static\": %s, \"file\": ", f->is_static ? "true" : "false");
      sr_json_print_str(fp, ctx->files[f->file_idx].path);
      fprintf(fp, ", \"start_line\": %u, \"end_line\": %u, \"ext_calls\": %d, \"callers\": ",
              f->start_line, f->end_line, f->ext_calls);
      sr_output_json_int_arr(fp, f->callers, f->caller_count);
      fprintf(fp, ", \"callees\": ");
      sr_output_json_int_arr(fp, f->callees, f->callee_count);
      fprintf(fp, "}%s\n", (i + 1 < list_count) ? "," : "");
    }
    fprintf(fp, "  ]");
  }

  fprintf(fp, "\n}\n");
}

/* ── 主入口 ── */

static const char* const usages[] =
{
  "starfilter4c [options]",
  NULL,
};

int main(int argc, char* argv[])
{
  char* proj = NULL;
  char* ext = NULL;
  char* mode = NULL;
  char* format = NULL;
  char* out_file = NULL;
  int include_orphan = 0;
  int util_files = 3;
  int util_callers = 6;
  int jaccard_pct = 50;
  int max_size = 15;

  struct argparse_option options[] = {
    OPT_HELP(),
    OPT_STRING('p',  "project",      &proj,           "input C project path or file", NULL, 0, 0),
    OPT_STRING('x',  "extension",    &ext,            "file extensions (default: .c,.h)", NULL, 0, 0),
    OPT_STRING('m',  "mode",         &mode,           "output mode: clusters | stars | groups | all (default: clusters)", NULL, 0, 0),
    OPT_BOOLEAN('a', "all-stars",    &include_orphan, "include orphan stars (in==0 && out==0)", NULL, 0, 0),
    OPT_INTEGER('u', "util-files",   &util_files,     "min distinct caller files for UTILITY_STAR (default: 3)", NULL, 0, 0),
    OPT_INTEGER('c', "util-callers", &util_callers,   "min total callers for UTILITY_STAR (default: 6)", NULL, 0, 0),
    OPT_INTEGER('j', "jaccard",      &jaccard_pct,    "min shared-star Jaccard %% to merge clusters (default: 50)", NULL, 0, 0),
    OPT_INTEGER('s', "max-size",     &max_size,       "max merged cluster size (default: 15)", NULL, 0, 0),
    OPT_STRING('f',  "format",       &format,         "output format: text | json (default: text)", NULL, 0, 0),
    OPT_STRING('o',  "output",       &out_file,       "output file path (default: stdout)", NULL, 0, 0),
    OPT_END(),
  };

  struct argparse argparse;
  argparse_init(&argparse, options, usages, 0);
  argparse_describe(&argparse,
    "\nExtract STAR layer, UTILITY_STARs, ORBITs (SCC), and bottom-up CLUSTERs from C Call Graph.", NULL);

  argc = argparse_parse(&argparse, argc, (const char**)argv);
  if (!proj)
  {
    argparse_usage(&argparse);
    return 1;
  }

  if (!ext) ext = ".c,.h";
  if (!mode) mode = "clusters";
  if (!format) format = "text";

  TSParser* parser = ts_parser_new();
  if (!parser || !ts_parser_set_language(parser, tree_sitter_c()))
  {
    fprintf(stderr, "Error loading C grammar.\n");
    if (parser) ts_parser_delete(parser);
    return 1;
  }

  sr_ctx_t ctx;
  if (sr_ctx_init(&ctx, 1021) != 0)
  {
    fprintf(stderr, "Out of memory.\n");
    ts_parser_delete(parser);
    return 1;
  }
  ctx.util_min_files = (util_files > 0) ? util_files : 3;
  ctx.util_min_callers = (util_callers > 0) ? util_callers : 6;
  ctx.jaccard_pct = (jaccard_pct >= 0 && jaccard_pct <= 100) ? jaccard_pct : 50;
  ctx.max_cluster_size = (max_size >= 2) ? max_size : 15;

  /* Pass 1: 收集项目内所有函数定义（建立白名单） */
  sr_scan_dir(&ctx, parser, proj, ext);

  /* Pass 2: 构建双向调用边（仅项目内部函数，排除库函数与自递归） */
  for (int i = 0; i < ctx.func_count; i++)
  {
    const sr_func_t* f = &ctx.funcs[i];
    sr_collect_calls(&ctx, i, f->body, ctx.files[f->file_idx].source);
  }

  /* Pass 3: 自底向上计算星层 (L0 = 单星 calling==0，L1+ = 星群) */
  for (int i = 0; i < ctx.func_count; i++)
  {
    sr_compute_level(&ctx, i);
  }

  /* Pass 4: 识别公共工具星 (UTILITY_STAR) */
  sr_mark_utility_stars(&ctx);

  /* Pass 5: 识别 ORBIT (Tarjan SCC) 并构建 / 合并 Cluster */
  sr_find_clusters(&ctx);

  /* 统计各层角色并按模式收集节点 */
  sr_stats_t st;
  memset(&st, 0, sizeof(st));

  int* list = (int*)malloc((size_t)(ctx.func_count > 0 ? ctx.func_count : 1) * sizeof(int));
  if (!list)
  {
    fprintf(stderr, "Out of memory.\n");
    sr_ctx_destroy(&ctx);
    ts_parser_delete(parser);
    return 1;
  }
  int list_count = 0;

  bool want_clusters = (strcmp(mode, "clusters") == 0 || strcmp(mode, "all") == 0);
  bool want_stars = (strcmp(mode, "stars") == 0 || strcmp(mode, "all") == 0);
  bool want_groups = (strcmp(mode, "groups") == 0 || strcmp(mode, "all") == 0);

  for (int i = 0; i < ctx.func_count; i++)
  {
    const sr_func_t* f = &ctx.funcs[i];
    if (f->callee_count == 0)
    {
      if (f->caller_count == 0)
      {
        st.orphan_stars++;
        if (want_stars && include_orphan) list[list_count++] = i;
      }
      else
      {
        if (f->is_utility) st.utility_stars++;
        else st.stars++;
        if (want_stars) list[list_count++] = i;
      }
    }
    else
    {
      if (f->in_cycle) st.orbits++;
      else if (f->caller_count == 0) st.galaxies++;
      else if (f->level >= 2) st.constellations++;
      if (want_groups) list[list_count++] = i;
    }
  }

  g_sort_ctx = &ctx;
  qsort(list, (size_t)list_count, sizeof(int), sr_cmp_star_group);

  FILE* fp = stdout;
  if (out_file)
  {
    fp = fopen(out_file, "wb");
    if (!fp)
    {
      fprintf(stderr, "Cannot open output file %s: %s\n", out_file, strerror(errno));
      free(list);
      sr_ctx_destroy(&ctx);
      ts_parser_delete(parser);
      return 1;
    }
  }

  if (strcmp(format, "json") == 0)
  {
    sr_output_json(fp, &ctx, &st, list, list_count, want_clusters, (want_stars || want_groups));
  }
  else
  {
    fprintf(fp, "# files=%d, total_funcs=%d, stars=%d, utility_stars=%d, orphan_stars=%d, "
                "clusters=%d, orbits=%d, constellations=%d, galaxies=%d\n\n",
            ctx.file_count, ctx.func_count, st.stars, st.utility_stars,
            st.orphan_stars, ctx.cluster_count, st.orbits, st.constellations, st.galaxies);
    if (want_clusters) sr_output_clusters_text(fp, &ctx);
    if (want_stars || want_groups) sr_output_nodes_text(fp, &ctx, list, list_count);
  }

  if (ctx.cluster_count == 0 && want_clusters)
  {
    fprintf(stderr, "[warn] 0 clusters found (total_funcs=%d). Try -m all -a to inspect all layers.\n",
            ctx.func_count);
  }

  if (out_file) fclose(fp);
  free(list);
  sr_ctx_destroy(&ctx);
  ts_parser_delete(parser);
  return 0;
}