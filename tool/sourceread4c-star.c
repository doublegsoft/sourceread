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
  uint32_t start_byte;   /* ★ 完整函数定义在源文件中的起始字节 */
  uint32_t end_byte;     /* ★ 完整函数定义在源文件中的结束字节 */
  bool     is_static;
  TSNode   body;

  /* 正向出边：调用的其他项目自有函数（去重、排除自递归） */
  int*     callees;
  int      callee_count;
  int      callee_cap;

  /* 反向入边：引用了当前函数的项目函数（用于看单星如何构成星群） */
  int*     callers;
  int      caller_count;
  int      caller_cap;

  /* 外部/库函数调用计数 */
  int      ext_calls;

  /* 层级：0 = 单星(out==0)；>=1 = k 阶星群；-1 = 未计算；-2 = 计算中；-3 = 涉及互调环 */
  int      level;
  bool     in_cycle;
} sr_func_t;

/* 链地址法哈希节点（按函数短名索引所有候选函数 ID） */
typedef struct sr_name_entry_s {
  char*                    name;
  int*                     func_ids;
  int                      count;
  int                      cap;
  struct sr_name_entry_s*  next;
} sr_name_entry_t;

typedef struct sr_ctx_s {
  sr_file_t*        files;
  int               file_count;
  int               file_cap;

  sr_func_t*        funcs;
  int               func_count;
  int               func_cap;

  sr_name_entry_t** name_buckets;
  size_t            bucket_count;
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
sr_json_print_strn(FILE* fp, const char* s, size_t len)
{
  fputc('"', fp);
  for (size_t i = 0; s && i < len; i++)
  {
    unsigned char c = (unsigned char)s[i];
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

static void
sr_json_print_str(FILE* fp, const char* s)
{
  sr_json_print_strn(fp, s, s ? strlen(s) : 0);
}

/*!
** 直接从源文件缓冲区切片输出函数源代码（零拷贝）
*/
static void
sr_print_func_source_text(FILE* fp, const sr_ctx_t* ctx, const sr_func_t* f)
{
  const sr_file_t* file = &ctx->files[f->file_idx];
  if (!file->source || f->end_byte < f->start_byte || f->end_byte > file->len)
  {
    fprintf(fp, "    [source unavailable]\n");
    return;
  }

  size_t len = (size_t)(f->end_byte - f->start_byte);
  const char* src = file->source + f->start_byte;

  fprintf(fp, "    ----- source (%s:%u-%u) -----\n", file->path, f->start_line, f->end_line);
  fwrite(src, 1, len, fp);
  if (len == 0 || src[len - 1] != '\n')
  {
    fputc('\n', fp);
  }
  fprintf(fp, "    ----- end source -----\n\n");
}

static bool
sr_int_vec_push_unique(int** arr, int* count, int* cap, int val)
{
  for (int i = 0; i < *count; i++)
  {
    if ((*arr)[i] == val) return false;
  }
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

/* ── 上下文与索引管理 ── */

static int
sr_ctx_init(sr_ctx_t* ctx, size_t bucket_count)
{
  memset(ctx, 0, sizeof(*ctx));
  ctx->bucket_count = bucket_count;
  ctx->name_buckets = (sr_name_entry_t**)calloc(bucket_count, sizeof(sr_name_entry_t*));
  return ctx->name_buckets ? 0 : -1;
}

static void
sr_ctx_destroy(sr_ctx_t* ctx)
{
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
  f->start_byte = ts_node_start_byte(def_node);
  f->end_byte = ts_node_end_byte(def_node);
  f->is_static = is_static;
  f->body = body;
  f->level = -1;

  sr_name_index_add(ctx, name, id);
  return id;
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

/*!
** 解析调用目标是否命中项目自有函数白名单
** 1. 同文件定义优先（支持 static 函数）
** 2. 跨文件仅当非 static 同名函数唯一时建立连边（保守原则，宁缺毋滥）
*/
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

/* ── 自底向上计算星层 level（0 = 单星，>=1 = 星群） ── */

static int
sr_compute_level(sr_ctx_t* ctx, int id)
{
  sr_func_t* f = &ctx->funcs[id];
  if (f->level >= 0) return f->level;
  if (f->level == -3) return 1;      /* 已知环节点，避免死循环 */
  if (f->level == -2)                /* 检测到互调环 */
  {
    f->in_cycle = true;
    f->level = -3;
    return 1;
  }

  if (f->callee_count == 0)          /* ★ calling == 0 即单星 */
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

  if (f->level == -3)
  {
    f->in_cycle = true;
    f->level = max_child + 1;
  }
  else
  {
    f->level = max_child + 1;
  }
  return f->level;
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

/* ── 排序与输出 ── */

static const sr_ctx_t* g_sort_ctx = NULL;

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

static const char*
sr_node_role(const sr_func_t* f)
{
  if (f->callee_count == 0)
  {
    return (f->caller_count > 0) ? "ACTIVE_STAR" : "ORPHAN_STAR";
  }
  if (f->in_cycle) return "CYCLE_GROUP";
  return (f->caller_count == 0) ? "TOP_GROUP" : "STAR_GROUP";
}

static void
sr_output_text(FILE* fp, const sr_ctx_t* ctx, const int* list, int list_count,
               int active_stars, int orphan_stars, int groups, bool show_code)
{
  fprintf(fp, "# Star & Constellation Layer (calling==0 -> STAR, referenced by callers -> STAR_GROUP)\n");
  fprintf(fp, "# files=%d, total_funcs=%d, active_stars=%d, orphan_stars=%d, groups=%d\n\n",
          ctx->file_count, ctx->func_count, active_stars, orphan_stars, groups);

  int cur_level = -999;
  for (int i = 0; i < list_count; i++)
  {
    const sr_func_t* f = &ctx->funcs[list[i]];
    if (f->level != cur_level)
    {
      cur_level = f->level;
      if (cur_level == 0)
        fprintf(fp, "=== L0: STARS (calling == 0, atomic nodes) ===\n");
      else
        fprintf(fp, "\n=== L%d: STAR GROUPS (composed of lower levels) ===\n", cur_level);
    }

    fprintf(fp, "[%-11s] %s%s (%s:%u-%u) callers=%d callees=%d ext=%d\n",
            sr_node_role(f),
            f->is_static ? "static " : "",
            f->name,
            ctx->files[f->file_idx].path,
            f->start_line,
            f->end_line,
            f->caller_count,
            f->callee_count,
            f->ext_calls);

    if (f->level == 0)
    {
      for (int j = 0; j < f->caller_count; j++)
      {
        const sr_func_t* p = &ctx->funcs[f->callers[j]];
        fprintf(fp, "    <- %s [L%d] (%s:%u)\n", p->name, p->level, ctx->files[p->file_idx].path, p->start_line);
      }
    }
    else
    {
      for (int j = 0; j < f->callee_count; j++)
      {
        const sr_func_t* c = &ctx->funcs[f->callees[j]];
        fprintf(fp, "    -> %s [L%d] (%s:%u)\n", c->name, c->level, ctx->files[c->file_idx].path, c->start_line);
      }
    }

    if (show_code)
    {
      sr_print_func_source_text(fp, ctx, f);
    }
  }
}

static void
sr_output_json(FILE* fp, const sr_ctx_t* ctx, const int* list, int list_count,
               int active_stars, int orphan_stars, int groups, bool show_code)
{
  fprintf(fp, "{\n");
  fprintf(fp, "  \"stats\": {\"files\": %d, \"total_funcs\": %d, \"active_stars\": %d, \"orphan_stars\": %d, \"groups\": %d},\n",
          ctx->file_count, ctx->func_count, active_stars, orphan_stars, groups);
  fprintf(fp, "  \"nodes\": [\n");

  for (int i = 0; i < list_count; i++)
  {
    const sr_func_t* f = &ctx->funcs[list[i]];
    const sr_file_t* file = &ctx->files[f->file_idx];

    fprintf(fp, "    {\"id\": %d, \"level\": %d, \"role\": \"%s\", \"in_cycle\": %s, \"name\": ",
            f->id, f->level, sr_node_role(f), f->in_cycle ? "true" : "false");
    sr_json_print_str(fp, f->name);
    fprintf(fp, ", \"static\": %s, \"file\": ", f->is_static ? "true" : "false");
    sr_json_print_str(fp, file->path);
    fprintf(fp, ", \"start_line\": %u, \"end_line\": %u, \"ext_calls\": %d, \"callers\": [",
            f->start_line, f->end_line, f->ext_calls);

    for (int j = 0; j < f->caller_count; j++)
    {
      if (j > 0) fputs(", ", fp);
      fprintf(fp, "%d", f->callers[j]);
    }
    fprintf(fp, "], \"callees\": [");
    for (int j = 0; j < f->callee_count; j++)
    {
      if (j > 0) fputs(", ", fp);
      fprintf(fp, "%d", f->callees[j]);
    }
    fputc(']', fp);

    if (show_code)
    {
      fprintf(fp, ", \"code\": ");
      if (file->source && f->end_byte >= f->start_byte && f->end_byte <= file->len)
      {
        sr_json_print_strn(fp, file->source + f->start_byte, (size_t)(f->end_byte - f->start_byte));
      }
      else
      {
        fputs("\"\"", fp);
      }
    }

    fprintf(fp, "}%s\n", (i + 1 < list_count) ? "," : "");
  }

  fprintf(fp, "  ]\n}\n");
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
  int no_code = 0;

  struct argparse_option options[] = {
    OPT_HELP(),
    OPT_STRING('p', "project",    &proj,           "input C project path or file", NULL, 0, 0),
    OPT_STRING('x', "extension",  &ext,            "file extensions (default: .c,.h)", NULL, 0, 0),
    OPT_STRING('m', "mode",       &mode,           "output mode: stars | groups | all (default: stars)", NULL, 0, 0),
    OPT_BOOLEAN('a', "all-stars", &include_orphan, "include orphan stars (in==0 && out==0)", NULL, 0, 0),
    OPT_BOOLEAN('n', "no-code",   &no_code,        "hide function source code in output", NULL, 0, 0),
    OPT_STRING('f', "format",     &format,         "output format: text | json (default: text)", NULL, 0, 0),
    OPT_STRING('o', "output",     &out_file,       "output file path (default: stdout)", NULL, 0, 0),
    OPT_END(),
  };

  struct argparse argparse;
  argparse_init(&argparse, options, usages, 0);
  argparse_describe(&argparse,
    "\nExtract STAR layer (calling==0, atomic project functions) with source code and bottom-up STAR GROUPS.", NULL);

  argc = argparse_parse(&argparse, argc, (const char**)argv);
  if (!proj)
  {
    argparse_usage(&argparse);
    return 1;
  }

  if (!ext) ext = ".c,.h";
  if (!mode) mode = "stars";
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

  /* Pass 4: 按模式过滤 */
  int* list = (int*)malloc((size_t)(ctx.func_count > 0 ? ctx.func_count : 1) * sizeof(int));
  if (!list)
  {
    fprintf(stderr, "Out of memory.\n");
    sr_ctx_destroy(&ctx);
    ts_parser_delete(parser);
    return 1;
  }

  int list_count = 0;
  int active_stars = 0;
  int orphan_stars = 0;
  int groups = 0;

  bool want_stars = (strcmp(mode, "stars") == 0 || strcmp(mode, "all") == 0);
  bool want_groups = (strcmp(mode, "groups") == 0 || strcmp(mode, "all") == 0);

  for (int i = 0; i < ctx.func_count; i++)
  {
    const sr_func_t* f = &ctx.funcs[i];
    if (f->callee_count == 0)
    {
      if (f->caller_count > 0)
      {
        active_stars++;
        if (want_stars) list[list_count++] = i;
      }
      else
      {
        orphan_stars++;
        if (want_stars && include_orphan) list[list_count++] = i;
      }
    }
    else
    {
      groups++;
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

  bool show_code = !no_code;
  if (strcmp(format, "json") == 0)
  {
    sr_output_json(fp, &ctx, list, list_count, active_stars, orphan_stars, groups, show_code);
  }
  else
  {
    sr_output_text(fp, &ctx, list, list_count, active_stars, orphan_stars, groups, show_code);
  }

  if (out_file) fclose(fp);
  free(list);
  sr_ctx_destroy(&ctx);
  ts_parser_delete(parser);
  return 0;
}