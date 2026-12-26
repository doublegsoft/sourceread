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
**  sourceread4c-atlas — C CONSTELLATION（星座）分析、复杂度评估与星图持久化工具
**  (与 starconstel4java 功能对等：函数指针/回调扇出、头文件 API、6 类 Galaxy、
**   module_domain、qual_name，额外采集 C struct（含 typedef 匿名与嵌套）到 tn_srd_strct)
**
**  编译:
**    gcc -O2 -Wall -Wextra -std=c11 sourceread4c-atlas.c sourceread-sqlite.c \
**        -o sourceread4c-atlas -ltree-sitter -ltree-sitter-c -largparse -lsqlite3 -lm
**
**  常用示例:
**    ./sourceread4c-atlas -p /path/to/c_project
**    ./sourceread4c-atlas -p /path/to/c_project -d starmap.db
**    ./sourceread4c-atlas -p /path/to/c_project -d starmap.db -f json -o constellations.json -C
** ============================================================================
*/

#define _DEFAULT_SOURCE

#include <stdio.h>
#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <ctype.h>
#include <math.h>
#include <sys/stat.h>

#include <argparse.h>
#include <tree_sitter/api.h>

#include "sourceread-sqlite.h"

const TSLanguage* tree_sitter_c(void);

#define SR_MAX_FP_FANOUT 8

/* ── 枚举与内存分析数据结构 ── */

typedef enum sr_galaxy_kind_e {
  SR_GAL_NONE = 0,
  SR_GAL_API,
  SR_GAL_EVENT,
  SR_GAL_JOB,
  SR_GAL_HOOK,
  SR_GAL_PUBLIC,
  SR_GAL_TEST
} sr_galaxy_kind_t;

typedef struct sr_local_metrics_s {
  int  branches;        /* if / ?: / case / && / || */
  int  loops;           /* for / while / do */
  int  max_loop_nest;   /* 单函数内部最大循环嵌套深度 */
  int  calls_in_loop;   /* 循环体内调用其他项目函数的次数 */
  bool has_self_rec;    /* 是否存在自递归 */
} sr_local_metrics_t;

typedef struct sr_complexity_s {
  bool        computed;
  int         max_depth;
  int         unique_nodes;
  int         unique_edges;
  int         star_count;
  int         util_count;
  int         total_branches;
  int         total_loops;
  int         calls_in_loop;
  int         max_eff_loop_depth;
  int         cycle_edges;
  double      raw_score;
  double      score;
  const char* grade;
} sr_complexity_t;

typedef struct sr_str_set_s {
  char** items;
  int    count;
  int    cap;
} sr_str_set_t;

typedef struct sr_ana_file_s {
  char*   path;
  char*   module_domain;
  char*   unit_name;    /* 文件名去扩展名，用于构造 qual_name */
  char*   source;
  size_t  len;
  bool    is_header;
  bool    is_test_file;
  TSTree* tree;
} sr_ana_file_t;

typedef struct sr_ana_struct_s {
  char*    name;
  int      file_idx;
  uint32_t start_line;
  uint32_t end_line;
  uint32_t start_byte;
  uint32_t end_byte;
  bool     is_typedef;
} sr_ana_struct_t;

typedef struct sr_ana_func_s {
  int                id;
  char*              name;
  char*              qual_name;    /* unit_name.name，对等 Java Class.method */
  int                file_idx;
  uint32_t           start_line;
  uint32_t           end_line;
  uint32_t           start_byte;
  uint32_t           end_byte;
  bool               is_static;
  bool               is_exported;  /* 是否在非测试 .h 头文件中声明原型 */
  bool               is_utility;
  bool               in_cycle;
  bool               is_fp_target; /* 是否曾作为函数指针/回调被绑定或传入 */
  sr_galaxy_kind_t   ann_galaxy;   /* 由 __attribute__((constructor/destructor)) 等推导 */
  sr_galaxy_kind_t   galaxy_kind;
  int                caller_file_count;
  int                cluster_id;
  int                level;
  int                ext_calls;
  sr_local_metrics_t metrics;
  sr_complexity_t    complexity;
  TSNode             def_node;
  TSNode             body;

  int*               callees;
  int*               callee_loop_depth;
  int*               callee_confidence; /* 100=直接调用, 80=函数指针/回调间接边 */
  uint32_t*          callee_start_line;
  uint32_t*          callee_end_line;
  char**             callee_snippet;
  int                callee_count;
  int                callee_cap;

  int*               callers;
  int                caller_count;
  int                caller_cap;
} sr_ana_func_t;

typedef struct sr_ana_cluster_s {
  int  id;
  int  anchor_id;
  bool in_cycle;
  bool merged;

  int* anchors;
  int  anchor_count;
  int  anchor_cap;

  int* members;
  int  member_count;
  int  member_cap;

  int* entry_ids;
  int  entry_count;
  int  entry_cap;

  int* used_utils;
  int  util_count;
  int  util_cap;
} sr_ana_cluster_t;

typedef struct sr_ana_constel_s {
  int             id;
  int             anchor_id;
  int             max_level;
  bool            has_galaxy;
  bool            merged;
  sr_complexity_t complexity;

  int*            orchestrators;
  int             orch_count;
  int             orch_cap;

  int*            sub_clusters;
  int             sub_count;
  int             sub_cap;

  int*            entry_ids;
  int             entry_count;
  int             entry_cap;

  int*            direct_stars;
  int             dstar_count;
  int             dstar_cap;

  int*            used_utils;
  int             util_count;
  int             util_cap;
} sr_ana_constel_t;

typedef struct sr_name_entry_s {
  char*                   name;
  int*                    ids;
  int                     count;
  int                     cap;
  struct sr_name_entry_s* next;
} sr_name_entry_t;

typedef struct sr_ctx_s {
  sr_ana_file_t*    files;
  int               file_count;
  int               file_cap;
  sr_ana_struct_t*  structs;
  int               struct_count;
  int               struct_cap;
  sr_ana_func_t*    funcs;
  int               func_count;
  int               func_cap;
  sr_ana_cluster_t* clusters;
  int               cluster_count;
  int               cluster_cap;
  sr_ana_constel_t* constels;
  int               constel_count;
  int               constel_cap;
  sr_name_entry_t** name_buckets;
  size_t            bucket_count;
  sr_name_entry_t** fp_buckets;          /* struct 字段名 -> 绑定的函数 ID 列表 */
  size_t            fp_bucket_count;
  sr_name_entry_t** header_proto_buckets;/* 头文件声明的函数原型名索引 */
  size_t            header_bucket_count;
  int               fp_edges;            /* 间接调用/回调边统计 */
  int               util_min_files;
  int               util_min_callers;
  int               jaccard_pct;
  int               max_cluster_size;
  int               constel_jaccard_pct;
  int               max_constel_clusters;
  int               scale_k;
} sr_ctx_t;

/* ── 基础工具函数 ── */

static void
sr_copy_utf8_trunc(char* dst, size_t dst_sz, const char* src, size_t src_len)
{
  if (!dst || dst_sz == 0) return;
  if (!src || src_len == 0) { dst[0] = '\0'; return; }
  size_t n = src_len;
  if (n >= dst_sz) {
    n = dst_sz - 1;
    while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
  }
  memcpy(dst, src, n);
  dst[n] = '\0';
}

static void
sr_copy_trunc(char* dst, size_t dst_sz, const char* src)
{
  if (!src) { if (dst && dst_sz > 0) dst[0] = '\0'; return; }
  sr_copy_utf8_trunc(dst, dst_sz, src, strlen(src));
}

static void
sr_fill_slice_snippet(const sr_ctx_t* ctx, int file_idx,
                      uint32_t start_line, uint32_t end_line,
                      uint32_t start_byte, uint32_t end_byte,
                      int* out_start, int* out_end, char* dst, size_t dst_sz)
{
  if (out_start) *out_start = (int)start_line;
  if (out_end) *out_end = (int)end_line;
  if (!dst || dst_sz == 0) return;
  dst[0] = '\0';
  if (file_idx < 0 || file_idx >= ctx->file_count) return;
  const sr_ana_file_t* file = &ctx->files[file_idx];
  if (!file->source || end_byte < start_byte || end_byte > file->len) return;
  sr_copy_utf8_trunc(dst, dst_sz, file->source + start_byte, (size_t)(end_byte - start_byte));
}

static void
sr_fill_func_snippet(const sr_ctx_t* ctx, const sr_ana_func_t* af,
                     int* out_start, int* out_end, char* dst, size_t dst_sz)
{
  sr_fill_slice_snippet(ctx, af->file_idx, af->start_line, af->end_line,
                        af->start_byte, af->end_byte, out_start, out_end, dst, dst_sz);
}

static const char*
sr_basename_ptr(const char* path)
{
  if (!path) return "";
  const char* p = path;
  for (const char* s = path; *s; s++)
    if (*s == '/' || *s == '\\') p = s + 1;
  return p;
}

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

static char*
sr_join_name(const char* a, const char* b)
{
  if (!a || !*a) return sr_strdup_safe(b);
  if (!b || !*b) return sr_strdup_safe(a);
  size_t la = strlen(a), lb = strlen(b);
  char* out = (char*)malloc(la + 1 + lb + 1);
  if (!out) return NULL;
  memcpy(out, a, la);
  out[la] = '.';
  memcpy(out + la + 1, b, lb + 1);
  return out;
}

static char*
sr_derive_unit_name(const char* path)
{
  const char* base = sr_basename_ptr(path);
  const char* dot = strrchr(base, '.');
  size_t len = (dot && dot > base) ? (size_t)(dot - base) : strlen(base);
  if (len == 0) return sr_strdup_safe("unit");
  char* out = (char*)malloc(len + 1);
  if (!out) return NULL;
  memcpy(out, base, len);
  out[len] = '\0';
  return out;
}

static const char*
sr_rel_path(const char* proj_path, const char* full_path)
{
  if (!proj_path || !full_path) return full_path ? full_path : "";
  size_t plen = strlen(proj_path);
  while (plen > 0 && (proj_path[plen - 1] == '/' || proj_path[plen - 1] == '\\')) plen--;
  if (plen > 0 && strncmp(full_path, proj_path, plen) == 0 &&
      (full_path[plen] == '/' || full_path[plen] == '\\')) return full_path + plen + 1;
  return full_path;
}

static char*
sr_derive_module_domain(const char* proj_path, const char* full_path)
{
  const char* rel = sr_rel_path(proj_path, full_path);
  const char* last_sep = NULL;
  for (const char* s = rel; *s; s++)
    if (*s == '/' || *s == '\\') last_sep = s;
  if (!last_sep || last_sep == rel) return sr_strdup_safe("root");
  size_t len = (size_t)(last_sep - rel);
  char* out = (char*)malloc(len + 1);
  if (!out) return NULL;
  for (size_t i = 0; i < len; i++)
    out[i] = (rel[i] == '/' || rel[i] == '\\') ? '.' : rel[i];
  out[len] = '\0';
  return out;
}

static bool
sr_ends_with(const char* s, const char* suffix)
{
  if (!s || !suffix) return false;
  size_t ls = strlen(s), lf = strlen(suffix);
  return ls >= lf && strcmp(s + ls - lf, suffix) == 0;
}

static bool
sr_starts_with(const char* s, const char* prefix)
{
  if (!s || !prefix) return false;
  return strncmp(s, prefix, strlen(prefix)) == 0;
}

static bool
sr_is_header_path(const char* path)
{
  return sr_ends_with(path, ".h") || sr_ends_with(path, ".hh") || sr_ends_with(path, ".hpp");
}

static bool
sr_is_test_path(const char* path)
{
  if (!path) return false;
  if (strstr(path, "/test/") || strstr(path, "/tests/") ||
      strstr(path, "\\test\\") || strstr(path, "\\tests\\") ||
      sr_starts_with(path, "test/") || sr_starts_with(path, "tests/") ||
      sr_starts_with(path, "test\\") || sr_starts_with(path, "tests\\"))
    return true;
  const char* base = sr_basename_ptr(path);
  if (sr_starts_with(base, "test_") || sr_ends_with(base, "_test.c") ||
      sr_ends_with(base, "_test.h") || sr_ends_with(base, "Test.c"))
    return true;
  return false;
}

static uint64_t
sr_hash_str(const char* s)
{
  uint64_t h = 1469598103934665603ULL;
  while (*s) { h ^= (unsigned char)(*s++); h *= 1099511628211ULL; }
  return h;
}

static void
sr_content_hash_hex32(const char* data, size_t len, char out[33])
{
  uint64_t h1 = 1469598103934665603ULL;
  uint64_t h2 = 1099511628211ULL ^ 0x9e3779b97f4a7c15ULL;
  for (size_t i = 0; data && i < len; i++) {
    unsigned char c = (unsigned char)data[i];
    h1 ^= c; h1 *= 1099511628211ULL;
    h2 ^= (uint64_t)(c + (i & 0xff)); h2 *= 1099511628211ULL;
  }
  snprintf(out, 33, "%016llx%016llx", (unsigned long long)h1, (unsigned long long)h2);
}

static int
sr_count_lines(const char* data, size_t len)
{
  if (!data || len == 0) return 0;
  int lines = 0;
  for (size_t i = 0; i < len; i++) if (data[i] == '\n') lines++;
  if (data[len - 1] != '\n') lines++;
  return lines;
}

static char*
sr_copy_node_text(TSNode node, const char* source_code)
{
  if (ts_node_is_null(node) || ts_node_is_missing(node) || !source_code) return NULL;
  uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
  if (end <= start) return NULL;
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
  while (*p) {
    while (*p == ' ' || *p == ',') p++;
    if (!*p) break;
    const char* start = p;
    while (*p && *p != ',' && *p != ' ') p++;
    size_t elen = (size_t)(p - start);
    if (elen > 0 && flen >= elen && strncmp(filename + flen - elen, start, elen) == 0) return true;
  }
  return false;
}

static bool
sr_is_ignored_dir(const char* name)
{
  static const char* const ignored[] = {
    ".", "..", ".git", ".vscode", ".idea", "build", "dist", "out", "node_modules", NULL
  };
  for (int i = 0; ignored[i]; i++) if (strcmp(name, ignored[i]) == 0) return true;
  return false;
}

static char*
sr_read_file_all(const char* path, size_t* out_len)
{
  FILE* fp = fopen(path, "rb");
  if (!fp) return NULL;
  if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
  long sz = ftell(fp);
  if (sz < 0) { fclose(fp); return NULL; }
  rewind(fp);
  char* buf = (char*)malloc((size_t)sz + 1);
  if (!buf) { fclose(fp); return NULL; }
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
  for (size_t i = 0; s && i < len; i++) {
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

static void sr_json_print_str(FILE* fp, const char* s) { sr_json_print_strn(fp, s, s ? strlen(s) : 0); }

static void
sr_json_print_complexity(FILE* fp, const sr_complexity_t* cx)
{
  fprintf(fp, "{\"score\": %.2f, \"raw_score\": %.2f, \"grade\": \"%s\", "
              "\"max_depth\": %d, \"unique_nodes\": %d, \"unique_edges\": %d, "
              "\"star_count\": %d, \"util_count\": %d, \"total_branches\": %d, "
              "\"total_loops\": %d, \"calls_in_loop\": %d, \"max_eff_loop_depth\": %d, "
              "\"cycle_edges\": %d}",
          cx->score, cx->raw_score, cx->grade,
          cx->max_depth, cx->unique_nodes, cx->unique_edges,
          cx->star_count, cx->util_count, cx->total_branches,
          cx->total_loops, cx->calls_in_loop, cx->max_eff_loop_depth, cx->cycle_edges);
}

static void
sr_print_func_source_text(FILE* fp, const sr_ctx_t* ctx, const sr_ana_func_t* f)
{
  const sr_ana_file_t* file = &ctx->files[f->file_idx];
  if (!file->source || f->end_byte < f->start_byte || f->end_byte > file->len) {
    fprintf(fp, "             [source unavailable]\n");
    return;
  }
  size_t len = (size_t)(f->end_byte - f->start_byte);
  const char* src = file->source + f->start_byte;
  fprintf(fp, "             ----- source (%s:%u-%u) -----\n", file->path, f->start_line, f->end_line);
  fwrite(src, 1, len, fp);
  if (len == 0 || src[len - 1] != '\n') fputc('\n', fp);
  fprintf(fp, "             ----- end source -----\n");
}

static bool
sr_int_vec_contains(const int* arr, int count, int val)
{
  for (int i = 0; i < count; i++) if (arr[i] == val) return true;
  return false;
}

static bool
sr_int_vec_push_unique(int** arr, int* count, int* cap, int val)
{
  if (sr_int_vec_contains(*arr, *count, val)) return false;
  if (*count == *cap) {
    int ncap = *cap ? *cap * 2 : 8;
    int* n = (int*)realloc(*arr, (size_t)ncap * sizeof(int));
    if (!n) return false;
    *arr = n; *cap = ncap;
  }
  (*arr)[(*count)++] = val;
  return true;
}

static bool
sr_str_vec_contains(const char** arr, int count, const char* val)
{
  for (int i = 0; i < count; i++) if (strcmp(arr[i], val) == 0) return true;
  return false;
}

static void
sr_str_vec_push_unique(const char*** arr, int* count, int* cap, const char* val)
{
  if (!val || sr_str_vec_contains(*arr, *count, val)) return;
  if (*count == *cap) {
    int ncap = *cap ? *cap * 2 : 8;
    const char** ni = (const char**)realloc(*arr, (size_t)ncap * sizeof(const char*));
    if (!ni) return;
    *arr = ni; *cap = ncap;
  }
  (*arr)[(*count)++] = val;
}

static bool
sr_str_set_contains(const sr_str_set_t* set, const char* val)
{
  if (!set || !val) return false;
  for (int i = 0; i < set->count; i++) if (strcmp(set->items[i], val) == 0) return true;
  return false;
}

static void
sr_str_set_add(sr_str_set_t* set, char* val)
{
  if (!val) return;
  if (sr_str_set_contains(set, val)) { free(val); return; }
  if (set->count == set->cap) {
    int ncap = set->cap ? set->cap * 2 : 8;
    char** ni = (char**)realloc(set->items, (size_t)ncap * sizeof(char*));
    if (!ni) { free(val); return; }
    set->items = ni; set->cap = ncap;
  }
  set->items[set->count++] = val;
}

static void
sr_str_set_free(sr_str_set_t* set)
{
  for (int i = 0; i < set->count; i++) free(set->items[i]);
  free(set->items);
  memset(set, 0, sizeof(*set));
}

static int sr_cmp_int_asc(const void* a, const void* b) { return (*(const int*)a) - (*(const int*)b); }

static int
sr_int_set_jaccard_pct(const int* a, int na, const int* b, int nb)
{
  int shared = 0;
  for (int i = 0; i < na; i++) if (sr_int_vec_contains(b, nb, a[i])) shared++;
  int uni = na + nb - shared;
  return (shared == 0 || uni <= 0) ? 0 : (shared * 100) / uni;
}

static void sr_ana_cluster_free(sr_ana_cluster_t* c)
{ free(c->anchors); free(c->members); free(c->entry_ids); free(c->used_utils); memset(c, 0, sizeof(*c)); }

static void sr_ana_constel_free(sr_ana_constel_t* c)
{ free(c->orchestrators); free(c->sub_clusters); free(c->entry_ids); free(c->direct_stars); free(c->used_utils); memset(c, 0, sizeof(*c)); }

/* ── 上下文与哈希索引管理 ── */

static int
sr_ctx_init(sr_ctx_t* ctx, size_t bucket_count)
{
  memset(ctx, 0, sizeof(*ctx));
  ctx->bucket_count = bucket_count;
  ctx->fp_bucket_count = 1021;
  ctx->header_bucket_count = 1021;
  ctx->name_buckets = (sr_name_entry_t**)calloc(bucket_count, sizeof(sr_name_entry_t*));
  ctx->fp_buckets = (sr_name_entry_t**)calloc(ctx->fp_bucket_count, sizeof(sr_name_entry_t*));
  ctx->header_proto_buckets = (sr_name_entry_t**)calloc(ctx->header_bucket_count, sizeof(sr_name_entry_t*));
  ctx->util_min_files = 3; ctx->util_min_callers = 6;
  ctx->jaccard_pct = 50; ctx->max_cluster_size = 15;
  ctx->constel_jaccard_pct = 50; ctx->max_constel_clusters = 8;
  ctx->scale_k = 120;
  if (!ctx->name_buckets || !ctx->fp_buckets || !ctx->header_proto_buckets) {
    free(ctx->name_buckets); free(ctx->fp_buckets); free(ctx->header_proto_buckets);
    memset(ctx, 0, sizeof(*ctx));
    return -1;
  }
  return 0;
}

static void
sr_free_buckets(sr_name_entry_t** buckets, size_t bcount)
{
  if (!buckets) return;
  for (size_t i = 0; i < bcount; i++) {
    sr_name_entry_t* e = buckets[i];
    while (e) { sr_name_entry_t* nx = e->next; free(e->name); free(e->ids); free(e); e = nx; }
  }
  free(buckets);
}

static void
sr_ctx_destroy(sr_ctx_t* ctx)
{
  for (int i = 0; i < ctx->constel_count; i++) sr_ana_constel_free(&ctx->constels[i]);
  free(ctx->constels);
  for (int i = 0; i < ctx->cluster_count; i++) sr_ana_cluster_free(&ctx->clusters[i]);
  free(ctx->clusters);
  for (int i = 0; i < ctx->func_count; i++) {
    free(ctx->funcs[i].name);
    free(ctx->funcs[i].qual_name);
    for (int j = 0; j < ctx->funcs[i].callee_count; j++) free(ctx->funcs[i].callee_snippet[j]);
    free(ctx->funcs[i].callee_snippet);
    free(ctx->funcs[i].callee_start_line);
    free(ctx->funcs[i].callee_end_line);
    free(ctx->funcs[i].callees);
    free(ctx->funcs[i].callee_loop_depth);
    free(ctx->funcs[i].callee_confidence);
    free(ctx->funcs[i].callers);
  }
  free(ctx->funcs);
  for (int i = 0; i < ctx->struct_count; i++) free(ctx->structs[i].name);
  free(ctx->structs);
  for (int i = 0; i < ctx->file_count; i++) {
    if (ctx->files[i].tree) ts_tree_delete(ctx->files[i].tree);
    free(ctx->files[i].path);
    free(ctx->files[i].module_domain);
    free(ctx->files[i].unit_name);
    free(ctx->files[i].source);
  }
  free(ctx->files);
  sr_free_buckets(ctx->name_buckets, ctx->bucket_count);
  sr_free_buckets(ctx->fp_buckets, ctx->fp_bucket_count);
  sr_free_buckets(ctx->header_proto_buckets, ctx->header_bucket_count);
  memset(ctx, 0, sizeof(*ctx));
}

static sr_name_entry_t*
sr_bucket_find(sr_name_entry_t** buckets, size_t bcount, const char* name)
{
  size_t idx = (size_t)(sr_hash_str(name) % bcount);
  for (sr_name_entry_t* e = buckets[idx]; e; e = e->next)
    if (strcmp(e->name, name) == 0) return e;
  return NULL;
}

static void
sr_bucket_add(sr_name_entry_t** buckets, size_t bcount, const char* name, int id)
{
  size_t idx = (size_t)(sr_hash_str(name) % bcount);
  sr_name_entry_t* e = sr_bucket_find(buckets, bcount, name);
  if (!e) {
    e = (sr_name_entry_t*)calloc(1, sizeof(*e));
    if (!e) return;
    e->name = sr_strdup_safe(name); e->next = buckets[idx]; buckets[idx] = e;
  }
  sr_int_vec_push_unique(&e->ids, &e->count, &e->cap, id);
}

static int
sr_ctx_add_file(sr_ctx_t* ctx, const char* proj_path, const char* path, char* source, size_t len, TSTree* tree)
{
  if (ctx->file_count == ctx->file_cap) {
    int ncap = ctx->file_cap ? ctx->file_cap * 2 : 64;
    sr_ana_file_t* nf = (sr_ana_file_t*)realloc(ctx->files, (size_t)ncap * sizeof(sr_ana_file_t));
    if (!nf) return -1;
    ctx->files = nf; ctx->file_cap = ncap;
  }
  int id = ctx->file_count++;
  ctx->files[id].path = sr_strdup_safe(path);
  ctx->files[id].module_domain = sr_derive_module_domain(proj_path, path);
  ctx->files[id].unit_name = sr_derive_unit_name(path);
  ctx->files[id].source = source;
  ctx->files[id].len = len;
  ctx->files[id].is_header = sr_is_header_path(path);
  ctx->files[id].is_test_file = sr_is_test_path(path);
  ctx->files[id].tree = tree;
  return id;
}

static int
sr_ctx_add_struct(sr_ctx_t* ctx, char* name, int file_idx, TSNode node, bool is_typedef)
{
  if (!name || !name[0]) { free(name); return -1; }
  uint32_t sline = ts_node_start_point(node).row + 1;
  uint32_t eline = ts_node_end_point(node).row + 1;
  for (int i = 0; i < ctx->struct_count; i++) {
    if (ctx->structs[i].file_idx == file_idx && ctx->structs[i].start_line == sline &&
        strcmp(ctx->structs[i].name, name) == 0) { free(name); return i; }
  }
  if (ctx->struct_count == ctx->struct_cap) {
    int ncap = ctx->struct_cap ? ctx->struct_cap * 2 : 64;
    sr_ana_struct_t* ns = (sr_ana_struct_t*)realloc(ctx->structs, (size_t)ncap * sizeof(sr_ana_struct_t));
    if (!ns) { free(name); return -1; }
    ctx->structs = ns; ctx->struct_cap = ncap;
  }
  int id = ctx->struct_count++;
  sr_ana_struct_t* s = &ctx->structs[id];
  s->name = name; s->file_idx = file_idx;
  s->start_line = sline; s->end_line = eline;
  s->start_byte = ts_node_start_byte(node); s->end_byte = ts_node_end_byte(node);
  s->is_typedef = is_typedef;
  return id;
}

static int
sr_ctx_add_func(sr_ctx_t* ctx, char* name, int file_idx, TSNode def_node, TSNode body,
                bool is_static, sr_galaxy_kind_t ann_gal)
{
  if (!name || !name[0]) { free(name); return -1; }
  if (ctx->func_count == ctx->func_cap) {
    int ncap = ctx->func_cap ? ctx->func_cap * 2 : 256;
    sr_ana_func_t* nf = (sr_ana_func_t*)realloc(ctx->funcs, (size_t)ncap * sizeof(sr_ana_func_t));
    if (!nf) { free(name); return -1; }
    ctx->funcs = nf; ctx->func_cap = ncap;
  }
  int id = ctx->func_count++;
  sr_ana_func_t* f = &ctx->funcs[id];
  memset(f, 0, sizeof(*f));
  f->id = id; f->name = name;
  f->qual_name = sr_join_name(ctx->files[file_idx].unit_name, name);
  f->file_idx = file_idx;
  f->start_line = ts_node_start_point(def_node).row + 1;
  f->end_line = ts_node_end_point(def_node).row + 1;
  f->start_byte = ts_node_start_byte(def_node);
  f->end_byte = ts_node_end_byte(def_node);
  f->is_static = is_static;
  f->ann_galaxy = ann_gal;
  f->galaxy_kind = SR_GAL_NONE;
  f->def_node = def_node; f->body = body;
  f->level = -1; f->cluster_id = -1;
  sr_bucket_add(ctx->name_buckets, ctx->bucket_count, name, id);
  return id;
}

static sr_ana_cluster_t*
sr_ctx_new_cluster(sr_ctx_t* ctx)
{
  if (ctx->cluster_count == ctx->cluster_cap) {
    int ncap = ctx->cluster_cap ? ctx->cluster_cap * 2 : 32;
    sr_ana_cluster_t* nc = (sr_ana_cluster_t*)realloc(ctx->clusters, (size_t)ncap * sizeof(sr_ana_cluster_t));
    if (!nc) return NULL;
    ctx->clusters = nc; ctx->cluster_cap = ncap;
  }
  int id = ctx->cluster_count++;
  sr_ana_cluster_t* c = &ctx->clusters[id];
  memset(c, 0, sizeof(*c)); c->id = id; c->anchor_id = -1;
  return c;
}

static sr_ana_constel_t*
sr_ctx_new_constel(sr_ctx_t* ctx)
{
  if (ctx->constel_count == ctx->constel_cap) {
    int ncap = ctx->constel_cap ? ctx->constel_cap * 2 : 16;
    sr_ana_constel_t* nc = (sr_ana_constel_t*)realloc(ctx->constels, (size_t)ncap * sizeof(sr_ana_constel_t));
    if (!nc) return NULL;
    ctx->constels = nc; ctx->constel_cap = ncap;
  }
  int id = ctx->constel_count++;
  sr_ana_constel_t* c = &ctx->constels[id];
  memset(c, 0, sizeof(*c)); c->id = id; c->anchor_id = -1;
  return c;
}

static void
sr_graph_add_edge(sr_ctx_t* ctx, int caller_id, int callee_id, int loop_depth, int confidence,
                  uint32_t call_sline, uint32_t call_eline, const char* call_snippet)
{
  if (caller_id == callee_id) { ctx->funcs[caller_id].metrics.has_self_rec = true; return; }
  if (loop_depth > 0) ctx->funcs[caller_id].metrics.calls_in_loop++;
  sr_ana_func_t* caller = &ctx->funcs[caller_id];
  for (int i = 0; i < caller->callee_count; i++) {
    if (caller->callees[i] == callee_id) {
      if (loop_depth > caller->callee_loop_depth[i]) caller->callee_loop_depth[i] = loop_depth;
      if (confidence > caller->callee_confidence[i]) caller->callee_confidence[i] = confidence;
      return;
    }
  }
  if (caller->callee_count == caller->callee_cap) {
    int ncap = caller->callee_cap ? caller->callee_cap * 2 : 8;
    int* nc = (int*)realloc(caller->callees, (size_t)ncap * sizeof(int));
    if (nc) caller->callees = nc;
    int* nl = (int*)realloc(caller->callee_loop_depth, (size_t)ncap * sizeof(int));
    if (nl) caller->callee_loop_depth = nl;
    int* ncf = (int*)realloc(caller->callee_confidence, (size_t)ncap * sizeof(int));
    if (ncf) caller->callee_confidence = ncf;
    uint32_t* ns = (uint32_t*)realloc(caller->callee_start_line, (size_t)ncap * sizeof(uint32_t));
    if (ns) caller->callee_start_line = ns;
    uint32_t* ne = (uint32_t*)realloc(caller->callee_end_line, (size_t)ncap * sizeof(uint32_t));
    if (ne) caller->callee_end_line = ne;
    char** nsn = (char**)realloc(caller->callee_snippet, (size_t)ncap * sizeof(char*));
    if (nsn) caller->callee_snippet = nsn;
    if (!nc || !nl || !ncf || !ns || !ne || !nsn) return;
    caller->callee_cap = ncap;
  }
  int pos = caller->callee_count++;
  caller->callees[pos] = callee_id;
  caller->callee_loop_depth[pos] = loop_depth;
  caller->callee_confidence[pos] = confidence;
  caller->callee_start_line[pos] = call_sline;
  caller->callee_end_line[pos] = call_eline;
  caller->callee_snippet[pos] = sr_strdup_safe(call_snippet);
  if (confidence < 100) ctx->fp_edges++;
  sr_int_vec_push_unique(&ctx->funcs[callee_id].callers,
                         &ctx->funcs[callee_id].caller_count,
                         &ctx->funcs[callee_id].caller_cap, caller_id);
}

/* ── Tree-sitter C 解析辅助 ── */

static char*
sr_c_extract_decl_ident(TSNode decl, const char* source_code)
{
  while (!ts_node_is_null(decl)) {
    const char* type = ts_node_type(decl);
    if (strcmp(type, "identifier") == 0 || strcmp(type, "type_identifier") == 0)
      return sr_copy_node_text(decl, source_code);
    TSNode inner = ts_node_child_by_field_name(decl, "declarator", 10);
    if (!ts_node_is_null(inner)) { decl = inner; continue; }
    uint32_t count = ts_node_child_count(decl);
    bool advanced = false;
    for (uint32_t i = 0; i < count; i++) {
      TSNode child = ts_node_child(decl, i);
      const char* ct = ts_node_type(child);
      if (strcmp(ct, "identifier") == 0 || strcmp(ct, "type_identifier") == 0 ||
          strcmp(ct, "function_declarator") == 0 || strcmp(ct, "pointer_declarator") == 0 ||
          strcmp(ct, "parenthesized_declarator") == 0 || strcmp(ct, "array_declarator") == 0) {
        decl = child; advanced = true; break;
      }
    }
    if (!advanced) break;
  }
  return NULL;
}

static char*
sr_fun_name(TSNode node, const char* source_code)
{
  if (ts_node_is_null(node) || !source_code) return NULL;
  if (strcmp(ts_node_type(node), "function_definition") != 0) return NULL;
  TSNode decl = ts_node_child_by_field_name(node, "declarator", 10);
  return sr_c_extract_decl_ident(decl, source_code);
}

static void
sr_c_inspect_func_specifiers(TSNode node, const char* source_code,
                             bool* out_static, sr_galaxy_kind_t* out_gal)
{
  *out_static = false;
  *out_gal = SR_GAL_NONE;
  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) {
    TSNode ch = ts_node_child(node, i);
    const char* t = ts_node_type(ch);
    if (strcmp(t, "storage_class_specifier") == 0) {
      char* txt = sr_copy_node_text(ch, source_code);
      if (txt && strcmp(txt, "static") == 0) *out_static = true;
      free(txt);
    } else if (strcmp(t, "attribute_specifier") == 0 || strcmp(t, "attribute_declaration") == 0) {
      char* txt = sr_copy_node_text(ch, source_code);
      if (txt && (strstr(txt, "constructor") || strstr(txt, "destructor")))
        *out_gal = SR_GAL_HOOK;
      free(txt);
    }
    if (strcmp(t, "function_declarator") == 0 || strcmp(t, "compound_statement") == 0) break;
  }
}

static bool
sr_c_decl_is_func_proto(TSNode decl_node, const char* source_code, char** out_name, bool* out_static)
{
  *out_name = NULL;
  *out_static = false;
  uint32_t count = ts_node_child_count(decl_node);
  bool has_func_decl = false;
  TSNode fdecl = {0};
  for (uint32_t i = 0; i < count; i++) {
    TSNode ch = ts_node_child(decl_node, i);
    const char* t = ts_node_type(ch);
    if (strcmp(t, "storage_class_specifier") == 0) {
      char* txt = sr_copy_node_text(ch, source_code);
      if (txt && strcmp(txt, "static") == 0) *out_static = true;
      free(txt);
    } else if (strcmp(t, "function_declarator") == 0) {
      has_func_decl = true; fdecl = ch; break;
    } else if (strcmp(t, "pointer_declarator") == 0) {
      TSNode inner = ch;
      while (!ts_node_is_null(inner) && strcmp(ts_node_type(inner), "pointer_declarator") == 0)
        inner = ts_node_child_by_field_name(inner, "declarator", 10);
      if (!ts_node_is_null(inner) && strcmp(ts_node_type(inner), "function_declarator") == 0) {
        has_func_decl = true; fdecl = inner; break;
      }
    }
  }
  if (!has_func_decl) return false;
  *out_name = sr_c_extract_decl_ident(fdecl, source_code);
  return *out_name != NULL && (*out_name)[0] != '\0';
}

static char*
sr_c_unwrap_func_ident(TSNode node, const char* source_code)
{
  while (!ts_node_is_null(node)) {
    const char* t = ts_node_type(node);
    if (strcmp(t, "identifier") == 0)
      return sr_copy_node_text(node, source_code);
    if (strcmp(t, "parenthesized_expression") == 0) {
      node = ts_node_named_child(node, 0);
      continue;
    }
    if (strcmp(t, "cast_expression") == 0) {
      node = ts_node_child_by_field_name(node, "value", 5);
      continue;
    }
    if (strcmp(t, "unary_expression") == 0) {
      TSNode op = ts_node_child_by_field_name(node, "operator", 8);
      if (!ts_node_is_null(op)) {
        char* opt = sr_copy_node_text(op, source_code);
        bool is_addr = (opt && strcmp(opt, "&") == 0);
        free(opt);
        if (is_addr) {
          node = ts_node_child_by_field_name(node, "argument", 8);
          continue;
        }
      }
    }
    break;
  }
  return NULL;
}

static void
sr_c_collect_locals(sr_str_set_t* locals, TSNode node, const char* source_code)
{
  if (ts_node_is_null(node)) return;
  const char* t = ts_node_type(node);
  if (strcmp(t, "parameter_declaration") == 0) {
    TSNode d = ts_node_child_by_field_name(node, "declarator", 10);
    char* name = sr_c_extract_decl_ident(d, source_code);
    if (name) sr_str_set_add(locals, name);
    return;
  }
  if (strcmp(t, "declaration") == 0) {
    uint32_t n = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < n; i++) {
      TSNode ch = ts_node_named_child(node, i);
      const char* ct = ts_node_type(ch);
      if (strcmp(ct, "init_declarator") == 0) {
        char* name = sr_c_extract_decl_ident(ts_node_child_by_field_name(ch, "declarator", 10), source_code);
        if (name) sr_str_set_add(locals, name);
      } else if (strcmp(ct, "identifier") == 0 || strcmp(ct, "pointer_declarator") == 0 ||
                 strcmp(ct, "array_declarator") == 0) {
        char* name = sr_c_extract_decl_ident(ch, source_code);
        if (name) sr_str_set_add(locals, name);
      }
    }
    return;
  }
  uint32_t n = ts_node_named_child_count(node);
  for (uint32_t i = 0; i < n; i++)
    sr_c_collect_locals(locals, ts_node_named_child(node, i), source_code);
}

/* ── Pass 1: 收集 C struct（含 typedef 匿名与嵌套）、头文件原型与函数定义 ── */

static void
sr_collect_defs(sr_ctx_t* ctx, int file_idx, TSNode node, const char* source_code)
{
  if (ts_node_is_null(node)) return;
  const char* type = ts_node_type(node);

  if (strcmp(type, "struct_specifier") == 0) {
    TSNode body = ts_node_child_by_field_name(node, "body", 4);
    TSNode name_n = ts_node_child_by_field_name(node, "name", 4);
    if (!ts_node_is_null(body)) {
      TSNode parent = ts_node_parent(node);
      bool is_td = (!ts_node_is_null(parent) && strcmp(ts_node_type(parent), "type_definition") == 0);
      char* sname = NULL;
      if (!ts_node_is_null(name_n)) {
        sname = sr_copy_node_text(name_n, source_code);
      } else if (is_td) {
        TSNode td_decl = ts_node_child_by_field_name(parent, "declarator", 10);
        sname = sr_c_extract_decl_ident(td_decl, source_code);
      }
      if (sname && sname[0]) sr_ctx_add_struct(ctx, sname, file_idx, is_td ? parent : node, is_td);
      else free(sname);
      /* 继续递归体内的嵌套 struct 定义 */
      uint32_t bc = ts_node_child_count(body);
      for (uint32_t i = 0; i < bc; i++)
        sr_collect_defs(ctx, file_idx, ts_node_child(body, i), source_code);
    }
    return;
  }

  if (strcmp(type, "function_definition") == 0) {
    TSNode body = ts_node_child_by_field_name(node, "body", 4);
    char* name = sr_fun_name(node, source_code);
    if (name && name[0] && !ts_node_is_null(body)) {
      bool is_st = false;
      sr_galaxy_kind_t agal = SR_GAL_NONE;
      sr_c_inspect_func_specifiers(node, source_code, &is_st, &agal);
      sr_ctx_add_func(ctx, name, file_idx, node, body, is_st, agal);
    } else free(name);
    return;
  }

  if (strcmp(type, "declaration") == 0 && ctx->files[file_idx].is_header &&
      !ctx->files[file_idx].is_test_file) {
    char* pname = NULL;
    bool is_st = false;
    if (sr_c_decl_is_func_proto(node, source_code, &pname, &is_st)) {
      if (!is_st && pname && pname[0]) sr_bucket_add(ctx->header_proto_buckets, ctx->header_bucket_count, pname, file_idx);
      free(pname);
    }
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++) sr_collect_defs(ctx, file_idx, ts_node_child(node, i), source_code);
}

/* ── 解析目标函数（避免测试文件中的同名 mock 污染生产调用图） ── */

static int
sr_resolve_callee(const sr_ctx_t* ctx, int caller_file_idx, const char* callee_name)
{
  sr_name_entry_t* e = sr_bucket_find(ctx->name_buckets, ctx->bucket_count, callee_name);
  if (!e) return -1;
  /* 1. 同文件优先 */
  for (int i = 0; i < e->count; i++) {
    const sr_ana_func_t* cand = &ctx->funcs[e->ids[i]];
    if (cand->file_idx == caller_file_idx) return cand->id;
  }
  bool caller_is_test = (caller_file_idx >= 0 && ctx->files[caller_file_idx].is_test_file);
  /* 2. 非测试调用方优先在非测试非 static 函数中唯一匹配 */
  int match_id = -1, match_cnt = 0;
  for (int i = 0; i < e->count; i++) {
    const sr_ana_func_t* cand = &ctx->funcs[e->ids[i]];
    if (cand->is_static) continue;
    if (!caller_is_test && ctx->files[cand->file_idx].is_test_file) continue;
    match_id = cand->id; match_cnt++;
  }
  if (match_cnt == 1) return match_id;
  /* 3. 测试文件调用方允许回退匹配同名非 static 测试函数 */
  if (match_cnt == 0 && caller_is_test) {
    for (int i = 0; i < e->count; i++) {
      const sr_ana_func_t* cand = &ctx->funcs[e->ids[i]];
      if (!cand->is_static) { match_id = cand->id; match_cnt++; }
    }
    if (match_cnt == 1) return match_id;
  }
  return -1;
}

/* ── Pass 1.5: 收集函数指针字段绑定（对等 Java 接口实现表） ── */

static void
sr_collect_fp_bindings(sr_ctx_t* ctx, int file_idx, TSNode node, const char* source_code)
{
  if (ts_node_is_null(node)) return;
  const char* type = ts_node_type(node);

  /* .field = func_name  (struct designated initializer) */
  if (strcmp(type, "initializer_pair") == 0) {
    TSNode desig = ts_node_child_by_field_name(node, "designator", 10);
    TSNode val = ts_node_child_by_field_name(node, "value", 5);
    if (!ts_node_is_null(desig) && !ts_node_is_null(val) &&
        strcmp(ts_node_type(desig), "field_designator") == 0) {
      char* rhs = sr_c_unwrap_func_ident(val, source_code);
      if (rhs) {
        int target_id = sr_resolve_callee(ctx, file_idx, rhs);
        if (target_id >= 0) {
          TSNode fn = ts_node_named_child(desig, 0);
          char* field_name = !ts_node_is_null(fn) ? sr_copy_node_text(fn, source_code) : NULL;
          if (field_name) {
            sr_bucket_add(ctx->fp_buckets, ctx->fp_bucket_count, field_name, target_id);
            ctx->funcs[target_id].is_fp_target = true;
            free(field_name);
          }
        }
        free(rhs);
      }
    }
  }
  /* ops->field = func_name / obj.field = func_name */
  else if (strcmp(type, "assignment_expression") == 0) {
    TSNode left = ts_node_child_by_field_name(node, "left", 4);
    TSNode right = ts_node_child_by_field_name(node, "right", 5);
    if (!ts_node_is_null(left) && !ts_node_is_null(right) &&
        strcmp(ts_node_type(left), "field_expression") == 0) {
      char* rhs = sr_c_unwrap_func_ident(right, source_code);
      if (rhs) {
        int target_id = sr_resolve_callee(ctx, file_idx, rhs);
        if (target_id >= 0) {
          TSNode fn = ts_node_child_by_field_name(left, "field", 5);
          char* field_name = !ts_node_is_null(fn) ? sr_copy_node_text(fn, source_code) : NULL;
          if (field_name) {
            sr_bucket_add(ctx->fp_buckets, ctx->fp_bucket_count, field_name, target_id);
            ctx->funcs[target_id].is_fp_target = true;
            free(field_name);
          }
        }
        free(rhs);
      }
    }
  }

  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++)
    sr_collect_fp_bindings(ctx, file_idx, ts_node_child(node, i), source_code);
}

/* ── Pass 2: 调用边（含函数指针/回调扇出） + loop_depth + snippet + 指标采集 ── */

static bool
sr_c_is_loop_node(const char* type)
{
  return strcmp(type, "for_statement") == 0 || strcmp(type, "while_statement") == 0 ||
         strcmp(type, "do_statement") == 0;
}

static bool
sr_c_is_logic_op(TSNode bin_node, const char* source_code)
{
  TSNode op = ts_node_child_by_field_name(bin_node, "operator", 8);
  if (ts_node_is_null(op)) return false;
  char* txt = sr_copy_node_text(op, source_code);
  bool hit = (txt && (strcmp(txt, "&&") == 0 || strcmp(txt, "||") == 0));
  free(txt);
  return hit;
}

static void
sr_add_call_with_snippet(sr_ctx_t* ctx, int caller_id, int target_id, int loop_depth,
                         int confidence, TSNode call_node, const char* source_code)
{
  uint32_t csline = ts_node_start_point(call_node).row + 1;
  uint32_t celine = ts_node_end_point(call_node).row + 1;
  uint32_t sb = ts_node_start_byte(call_node), eb = ts_node_end_byte(call_node);
  char csnip[1001];
  sr_copy_utf8_trunc(csnip, sizeof(csnip), source_code + sb, (eb >= sb) ? (size_t)(eb - sb) : 0);
  sr_graph_add_edge(ctx, caller_id, target_id, loop_depth, confidence, csline, celine, csnip);
}

static int
sr_fanout_fp_field_call(sr_ctx_t* ctx, int caller_id, const char* field_name,
                        int loop_depth, TSNode call_node, const char* source_code)
{
  sr_name_entry_t* e = sr_bucket_find(ctx->fp_buckets, ctx->fp_bucket_count, field_name);
  if (!e || e->count == 0) return 0;
  bool caller_is_test = ctx->files[ctx->funcs[caller_id].file_idx].is_test_file;
  int added = 0;
  for (int i = 0; i < e->count && added < SR_MAX_FP_FANOUT; i++) {
    int tid = e->ids[i];
    if (!caller_is_test && ctx->files[ctx->funcs[tid].file_idx].is_test_file) continue;
    sr_add_call_with_snippet(ctx, caller_id, tid, loop_depth, 80, call_node, source_code);
    added++;
  }
  return added;
}

static void
sr_collect_calls_and_metrics(sr_ctx_t* ctx, int caller_id, const sr_str_set_t* locals,
                             TSNode node, const char* source_code, int loop_depth)
{
  if (ts_node_is_null(node)) return;
  const char* type = ts_node_type(node);
  if (strcmp(type, "function_definition") == 0) return;

  int next_loop = loop_depth;
  if (sr_c_is_loop_node(type)) {
    ctx->funcs[caller_id].metrics.loops++;
    next_loop = loop_depth + 1;
    if (next_loop > ctx->funcs[caller_id].metrics.max_loop_nest)
      ctx->funcs[caller_id].metrics.max_loop_nest = next_loop;
  } else if (strcmp(type, "if_statement") == 0 || strcmp(type, "conditional_expression") == 0 ||
             strcmp(type, "case_statement") == 0) {
    ctx->funcs[caller_id].metrics.branches++;
  } else if (strcmp(type, "binary_expression") == 0 && sr_c_is_logic_op(node, source_code)) {
    ctx->funcs[caller_id].metrics.branches++;
  } else if (strcmp(type, "call_expression") == 0) {
    TSNode fn_node = ts_node_child_by_field_name(node, "function", 8);
    int caller_file = ctx->funcs[caller_id].file_idx;
    if (!ts_node_is_null(fn_node)) {
      const char* ft = ts_node_type(fn_node);
      if (strcmp(ft, "identifier") == 0) {
        char* callee_name = sr_copy_node_text(fn_node, source_code);
        if (callee_name) {
          int target_id = sr_resolve_callee(ctx, caller_file, callee_name);
          if (target_id >= 0) {
            sr_add_call_with_snippet(ctx, caller_id, target_id, loop_depth, 100, node, source_code);
          } else {
            ctx->funcs[caller_id].ext_calls++;
          }
          free(callee_name);
        }
      } else if (strcmp(ft, "field_expression") == 0) {
        /* 间接虚表/结构体函数指针调用：ops->handle(...) / obj.cb(...) */
        TSNode field_n = ts_node_child_by_field_name(fn_node, "field", 5);
        char* fname = !ts_node_is_null(field_n) ? sr_copy_node_text(field_n, source_code) : NULL;
        int hit = fname ? sr_fanout_fp_field_call(ctx, caller_id, fname, loop_depth, node, source_code) : 0;
        if (hit == 0) ctx->funcs[caller_id].ext_calls++;
        free(fname);
      } else {
        ctx->funcs[caller_id].ext_calls++;
      }
    }

    /* 识别以实参形式传入的回调函数，例如 qsort(..., cmp)、pthread_create(..., worker, arg) */
    TSNode args_n = ts_node_child_by_field_name(node, "arguments", 9);
    if (!ts_node_is_null(args_n)) {
      uint32_t ac = ts_node_named_child_count(args_n);
      for (uint32_t i = 0; i < ac; i++) {
        TSNode arg = ts_node_named_child(args_n, i);
        char* cb_name = sr_c_unwrap_func_ident(arg, source_code);
        if (cb_name) {
          if (!sr_str_set_contains(locals, cb_name)) {
            int cb_id = sr_resolve_callee(ctx, caller_file, cb_name);
            if (cb_id >= 0) {
              ctx->funcs[cb_id].is_fp_target = true;
              sr_add_call_with_snippet(ctx, caller_id, cb_id, loop_depth, 80, node, source_code);
            }
          }
          free(cb_name);
        }
      }
    }
  }
  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++)
    sr_collect_calls_and_metrics(ctx, caller_id, locals, ts_node_child(node, i), source_code, next_loop);
}

/* ── GALAXY 分类、层级计算与 UTILITY_STAR ── */

static const char*
sr_galaxy_kind_str(sr_galaxy_kind_t k)
{
  switch (k) {
    case SR_GAL_API:    return "API_GALAXY";
    case SR_GAL_EVENT:  return "EVENT_GALAXY";
    case SR_GAL_JOB:    return "JOB_GALAXY";
    case SR_GAL_HOOK:   return "HOOK_GALAXY";
    case SR_GAL_PUBLIC: return "PUBLIC_GALAXY";
    case SR_GAL_TEST:   return "TEST_GALAXY";
    default:            return "NONE";
  }
}

static bool
sr_is_c_api_name(const char* name)
{
  return sr_starts_with(name, "cmd_") || sr_starts_with(name, "handle_") ||
         sr_starts_with(name, "api_") || sr_starts_with(name, "rpc_") ||
         sr_ends_with(name, "_cmd") || sr_ends_with(name, "_handler") ||
         sr_ends_with(name, "_api") || sr_ends_with(name, "_rpc");
}

static bool
sr_is_c_event_name(const char* name)
{
  return sr_starts_with(name, "on_") || sr_starts_with(name, "sig_") ||
         sr_ends_with(name, "_cb") || sr_ends_with(name, "_callback") ||
         sr_ends_with(name, "_listener") || sr_ends_with(name, "_event");
}

static bool
sr_is_c_job_name(const char* name)
{
  return sr_ends_with(name, "_worker") || sr_ends_with(name, "_thread") ||
         sr_ends_with(name, "_job") || sr_ends_with(name, "_task");
}

static bool
sr_is_c_hook_name(const char* name)
{
  return strcmp(name, "init") == 0 || strcmp(name, "fini") == 0 ||
         sr_ends_with(name, "_init") || sr_ends_with(name, "_destroy") ||
         sr_ends_with(name, "_cleanup") || sr_ends_with(name, "_fini") ||
         sr_ends_with(name, "_setup") || sr_ends_with(name, "_teardown");
}

static int
sr_effective_caller_count(const sr_ctx_t* ctx, const sr_ana_func_t* f, bool include_tests)
{
  if (include_tests) return f->caller_count;
  int cnt = 0;
  for (int i = 0; i < f->caller_count; i++)
    if (ctx->funcs[f->callers[i]].galaxy_kind != SR_GAL_TEST) cnt++;
  return cnt;
}

static void
sr_classify_all_galaxies(sr_ctx_t* ctx, bool include_tests)
{
  /* 第一遍：标记 TEST_GALAXY 与头文件导出标记 */
  for (int i = 0; i < ctx->func_count; i++) {
    sr_ana_func_t* f = &ctx->funcs[i];
    if (!f->is_static && sr_bucket_find(ctx->header_proto_buckets, ctx->header_bucket_count, f->name))
      f->is_exported = true;
    if (ctx->files[f->file_idx].is_test_file ||
        sr_starts_with(f->name, "test_") || sr_ends_with(f->name, "_test"))
      f->galaxy_kind = SR_GAL_TEST;
  }

  /* 第二遍：按与 Java 版对等的 6 类规则分类入口 Galaxy */
  for (int i = 0; i < ctx->func_count; i++) {
    sr_ana_func_t* f = &ctx->funcs[i];
    if (f->galaxy_kind == SR_GAL_TEST) continue;
    int eff_callers = sr_effective_caller_count(ctx, f, include_tests);
    if (f->ann_galaxy == SR_GAL_HOOK) { f->galaxy_kind = SR_GAL_HOOK; continue; }
    if (!f->is_static && strcmp(f->name, "main") == 0) { f->galaxy_kind = SR_GAL_JOB; continue; }
    if (eff_callers == 0 && f->callee_count > 0) {
      if (sr_is_c_hook_name(f->name) && !f->is_static)      f->galaxy_kind = SR_GAL_HOOK;
      else if (sr_is_c_job_name(f->name))                   f->galaxy_kind = SR_GAL_JOB;
      else if (sr_is_c_event_name(f->name))                 f->galaxy_kind = SR_GAL_EVENT;
      else if (!f->is_static && (f->is_exported || sr_is_c_api_name(f->name)))
        f->galaxy_kind = SR_GAL_API;
      else if (!f->is_static && !f->is_fp_target)
        f->galaxy_kind = SR_GAL_PUBLIC;
    }
  }
}

/* 仅计算调用层级，不修改/向上传染 in_cycle（in_cycle 统一由 Tarjan SCC 精确标记） */
static int
sr_compute_level(sr_ctx_t* ctx, int id)
{
  sr_ana_func_t* f = &ctx->funcs[id];
  if (f->level >= 0) return f->level;
  if (f->level == -3) return 1;
  if (f->level == -2) { f->level = -3; return 1; }
  if (f->callee_count == 0) { f->level = 0; return 0; }
  f->level = -2;
  int max_child = 0;
  for (int i = 0; i < f->callee_count; i++) {
    int cl = sr_compute_level(ctx, f->callees[i]);
    if (cl > max_child) max_child = cl;
  }
  f->level = max_child + 1;
  return f->level;
}

static void
sr_mark_utility_stars(sr_ctx_t* ctx)
{
  for (int i = 0; i < ctx->func_count; i++) {
    sr_ana_func_t* f = &ctx->funcs[i];
    if (f->callee_count != 0 || f->caller_count == 0) continue;
    int* seen = NULL; int cnt = 0, cap = 0;
    for (int j = 0; j < f->caller_count; j++)
      sr_int_vec_push_unique(&seen, &cnt, &cap, ctx->funcs[f->callers[j]].file_idx);
    f->caller_file_count = cnt;
    free(seen);
    if (f->caller_file_count >= ctx->util_min_files || f->caller_count >= ctx->util_min_callers)
      f->is_utility = true;
  }
}

/* ── 通用复杂度评估引擎 ── */

typedef struct sr_cx_dfs_s {
  const sr_ctx_t*  ctx;
  sr_complexity_t* out;
  bool*            visited;
  bool*            on_path;
  int*             best_loop;
  int*             best_depth;
} sr_cx_dfs_t;

static void
sr_cx_dfs(sr_cx_dfs_t* s, int u, int depth, int in_loop)
{
  const sr_ana_func_t* f = &s->ctx->funcs[u];
  sr_complexity_t* o = s->out;
  if (f->is_utility) {
    if (!s->visited[u]) { s->visited[u] = true; o->util_count++; }
    if (depth > o->max_depth) o->max_depth = depth;
    return;
  }
  int local_total_loop = in_loop + f->metrics.max_loop_nest;
  if (depth > o->max_depth) o->max_depth = depth;
  if (local_total_loop > o->max_eff_loop_depth) o->max_eff_loop_depth = local_total_loop;
  bool first_visit = !s->visited[u];
  if (first_visit) {
    s->visited[u] = true; o->unique_nodes++;
    if (f->callee_count == 0) o->star_count++;
    o->total_branches += f->metrics.branches;
    o->total_loops += f->metrics.loops;
    o->calls_in_loop += f->metrics.calls_in_loop;
    if (f->metrics.has_self_rec) o->cycle_edges++;
  } else if (in_loop <= s->best_loop[u] && depth <= s->best_depth[u]) return;
  if (in_loop > s->best_loop[u]) s->best_loop[u] = in_loop;
  if (depth > s->best_depth[u]) s->best_depth[u] = depth;
  s->on_path[u] = true;
  for (int i = 0; i < f->callee_count; i++) {
    int v = f->callees[i];
    if (first_visit) o->unique_edges++;
    if (s->on_path[v]) { o->cycle_edges++; continue; }
    sr_cx_dfs(s, v, depth + 1, in_loop + f->callee_loop_depth[i]);
  }
  s->on_path[u] = false;
}

static void
sr_cx_finalize_score(const sr_ctx_t* ctx, sr_complexity_t* out)
{
  int mesh = out->unique_edges - out->unique_nodes + 1;
  if (mesh < 0) mesh = 0;
  int extra_loop = (out->max_eff_loop_depth > 1) ? (out->max_eff_loop_depth - 1) : 0;
  double raw = 1.5 * out->unique_nodes + 0.4 * out->util_count + 3.0 * out->max_depth
             + 2.0 * mesh + 1.0 * out->total_branches + 4.0 * out->total_loops
             + 8.0 * (double)(extra_loop * extra_loop) + 3.0 * out->calls_in_loop
             + 12.0 * out->cycle_edges;
  double k = (ctx->scale_k > 0) ? (double)ctx->scale_k : 120.0;
  out->raw_score = raw;
  out->score = 100.0 * (1.0 - exp(-raw / k));
  out->grade = (out->score >= 75.0) ? "CRITICAL" : (out->score >= 50.0) ? "HIGH"
             : (out->score >= 25.0) ? "MEDIUM" : "LOW";
  out->computed = true;
}

static void
sr_eval_complexity_multi(const sr_ctx_t* ctx, const int* roots, int root_count, sr_complexity_t* out)
{
  memset(out, 0, sizeof(*out)); out->grade = "LOW";
  if (ctx->func_count <= 0 || root_count <= 0) return;
  sr_cx_dfs_t st = {
    ctx, out,
    (bool*)calloc((size_t)ctx->func_count, sizeof(bool)),
    (bool*)calloc((size_t)ctx->func_count, sizeof(bool)),
    (int*)malloc((size_t)ctx->func_count * sizeof(int)),
    (int*)malloc((size_t)ctx->func_count * sizeof(int))
  };
  if (!st.visited || !st.on_path || !st.best_loop || !st.best_depth) {
    free(st.visited); free(st.on_path); free(st.best_loop); free(st.best_depth);
    return;
  }
  for (int i = 0; i < ctx->func_count; i++) { st.best_loop[i] = -1; st.best_depth[i] = -1; }
  for (int i = 0; i < root_count; i++) sr_cx_dfs(&st, roots[i], 0, 0);
  sr_cx_finalize_score(ctx, out);
  free(st.visited); free(st.on_path); free(st.best_loop); free(st.best_depth);
}

static void sr_eval_node_complexity(const sr_ctx_t* ctx, int func_id, sr_complexity_t* out)
{ sr_eval_complexity_multi(ctx, &func_id, 1, out); }

/* ── Tarjan SCC + Cluster + Constellation ── */

typedef struct sr_tarjan_s { sr_ctx_t* ctx; int* dfn; int* low; bool* on_stack; int* stack; int top, timer; } sr_tarjan_t;

static void
sr_tarjan_dfs(sr_tarjan_t* tj, int u)
{
  tj->dfn[u] = tj->low[u] = ++tj->timer;
  tj->stack[tj->top++] = u; tj->on_stack[u] = true;
  const sr_ana_func_t* fu = &tj->ctx->funcs[u];
  for (int i = 0; i < fu->callee_count; i++) {
    int v = fu->callees[i];
    if (tj->dfn[v] == 0) {
      sr_tarjan_dfs(tj, v);
      if (tj->low[v] < tj->low[u]) tj->low[u] = tj->low[v];
    } else if (tj->on_stack[v] && tj->dfn[v] < tj->low[u]) tj->low[u] = tj->dfn[v];
  }
  if (tj->low[u] == tj->dfn[u]) {
    int* comp = NULL; int cnt = 0, cap = 0, w;
    do { w = tj->stack[--tj->top]; tj->on_stack[w] = false; sr_int_vec_push_unique(&comp, &cnt, &cap, w); } while (w != u);
    if (cnt >= 2) {
      sr_ana_cluster_t* c = sr_ctx_new_cluster(tj->ctx);
      if (c) {
        c->in_cycle = true;
        for (int i = 0; i < cnt; i++) {
          int mid = comp[i]; tj->ctx->funcs[mid].in_cycle = true;
          sr_int_vec_push_unique(&c->anchors, &c->anchor_count, &c->anchor_cap, mid);
          sr_int_vec_push_unique(&c->members, &c->member_count, &c->member_cap, mid);
          const sr_ana_func_t* fm = &tj->ctx->funcs[mid];
          for (int j = 0; j < fm->callee_count; j++) {
            int cid = fm->callees[j];
            const sr_ana_func_t* fc = &tj->ctx->funcs[cid];
            if (fc->callee_count == 0) {
              if (fc->is_utility) sr_int_vec_push_unique(&c->used_utils, &c->util_count, &c->util_cap, cid);
              else sr_int_vec_push_unique(&c->members, &c->member_count, &c->member_cap, cid);
            }
          }
        }
      }
    }
    free(comp);
  }
}

static const sr_ctx_t* g_sort_ctx = NULL;

static int
sr_cmp_member_id(const void* a, const void* b)
{
  const sr_ana_func_t* fa = &g_sort_ctx->funcs[*(const int*)a];
  const sr_ana_func_t* fb = &g_sort_ctx->funcs[*(const int*)b];
  if (fa->complexity.computed && fb->complexity.computed) {
    if (fb->complexity.score > fa->complexity.score) return 1;
    if (fb->complexity.score < fa->complexity.score) return -1;
  }
  if (fb->level != fa->level) return fb->level - fa->level;
  if (fb->caller_count != fa->caller_count) return fb->caller_count - fa->caller_count;
  return strcmp(fa->qual_name, fb->qual_name);
}

static int
sr_cluster_star_jaccard_pct(const sr_ctx_t* ctx, const sr_ana_cluster_t* a, const sr_ana_cluster_t* b)
{
  int shared = 0, ta = 0, tb = 0;
  for (int i = 0; i < a->member_count; i++) {
    const sr_ana_func_t* f = &ctx->funcs[a->members[i]];
    if (f->callee_count != 0 || f->is_utility) continue;
    ta++;
    if (sr_int_vec_contains(b->members, b->member_count, a->members[i])) shared++;
  }
  for (int i = 0; i < b->member_count; i++) {
    const sr_ana_func_t* f = &ctx->funcs[b->members[i]];
    if (f->callee_count == 0 && !f->is_utility) tb++;
  }
  int u = ta + tb - shared;
  return (shared == 0 || u <= 0) ? 0 : (shared * 100) / u;
}

static int
sr_cmp_cluster(const void* a, const void* b)
{
  const sr_ana_cluster_t* ca = (const sr_ana_cluster_t*)a;
  const sr_ana_cluster_t* cb = (const sr_ana_cluster_t*)b;
  if (cb->member_count != ca->member_count) return cb->member_count - ca->member_count;
  if (ca->anchor_id >= 0 && cb->anchor_id >= 0)
    return strcmp(g_sort_ctx->funcs[ca->anchor_id].qual_name, g_sort_ctx->funcs[cb->anchor_id].qual_name);
  return ca->id - cb->id;
}

static void
sr_find_clusters(sr_ctx_t* ctx)
{
  if (ctx->func_count == 0) return;
  sr_tarjan_t tj = {
    ctx,
    (int*)calloc((size_t)ctx->func_count, sizeof(int)),
    (int*)calloc((size_t)ctx->func_count, sizeof(int)),
    (bool*)calloc((size_t)ctx->func_count, sizeof(bool)),
    (int*)malloc((size_t)ctx->func_count * sizeof(int)), 0, 0
  };
  if (tj.dfn && tj.low && tj.on_stack && tj.stack)
    for (int i = 0; i < ctx->func_count; i++) if (tj.dfn[i] == 0) sr_tarjan_dfs(&tj, i);
  free(tj.dfn); free(tj.low); free(tj.on_stack); free(tj.stack);

  for (int i = 0; i < ctx->func_count; i++) {
    const sr_ana_func_t* f = &ctx->funcs[i];
    if (f->level != 1 || f->in_cycle) continue;
    sr_ana_cluster_t* c = sr_ctx_new_cluster(ctx);
    if (!c) return;
    sr_int_vec_push_unique(&c->anchors, &c->anchor_count, &c->anchor_cap, f->id);
    sr_int_vec_push_unique(&c->members, &c->member_count, &c->member_cap, f->id);
    for (int j = 0; j < f->callee_count; j++) {
      int cid = f->callees[j];
      if (ctx->funcs[cid].is_utility) sr_int_vec_push_unique(&c->used_utils, &c->util_count, &c->util_cap, cid);
      else sr_int_vec_push_unique(&c->members, &c->member_count, &c->member_cap, cid);
    }
  }

  bool changed = true;
  while (changed) {
    changed = false;
    for (int i = 0; i < ctx->cluster_count; i++) {
      sr_ana_cluster_t* a = &ctx->clusters[i];
      if (a->merged || a->in_cycle) continue;
      for (int j = i + 1; j < ctx->cluster_count; j++) {
        sr_ana_cluster_t* b = &ctx->clusters[j];
        if (b->merged || b->in_cycle) continue;
        if (sr_cluster_star_jaccard_pct(ctx, a, b) < ctx->jaccard_pct) continue;
        int um = a->member_count;
        for (int k = 0; k < b->member_count; k++)
          if (!sr_int_vec_contains(a->members, a->member_count, b->members[k])) um++;
        if (um > ctx->max_cluster_size) continue;
        for (int k = 0; k < b->anchor_count; k++) sr_int_vec_push_unique(&a->anchors, &a->anchor_count, &a->anchor_cap, b->anchors[k]);
        for (int k = 0; k < b->member_count; k++) sr_int_vec_push_unique(&a->members, &a->member_count, &a->member_cap, b->members[k]);
        for (int k = 0; k < b->util_count; k++) sr_int_vec_push_unique(&a->used_utils, &a->util_count, &a->util_cap, b->used_utils[k]);
        b->merged = true; changed = true;
      }
    }
  }

  int out = 0;
  for (int i = 0; i < ctx->cluster_count; i++) {
    if (ctx->clusters[i].merged) { sr_ana_cluster_free(&ctx->clusters[i]); continue; }
    if (out != i) { ctx->clusters[out] = ctx->clusters[i]; memset(&ctx->clusters[i], 0, sizeof(ctx->clusters[i])); }
    out++;
  }
  ctx->cluster_count = out;

  g_sort_ctx = ctx;
  for (int i = 0; i < ctx->cluster_count; i++) {
    sr_ana_cluster_t* c = &ctx->clusters[i];
    qsort(c->members, (size_t)c->member_count, sizeof(int), sr_cmp_member_id);
    c->anchor_id = c->anchor_count > 0 ? c->anchors[0] : (c->member_count > 0 ? c->members[0] : -1);
    for (int j = 0; j < c->member_count; j++) {
      int mid = c->members[j];
      const sr_ana_func_t* fm = &ctx->funcs[mid];
      bool ent = (fm->caller_count == 0);
      if (!ent) for (int k = 0; k < fm->caller_count; k++)
        if (!sr_int_vec_contains(c->members, c->member_count, fm->callers[k])) { ent = true; break; }
      if (ent) sr_int_vec_push_unique(&c->entry_ids, &c->entry_count, &c->entry_cap, mid);
    }
  }
  qsort(ctx->clusters, (size_t)ctx->cluster_count, sizeof(sr_ana_cluster_t), sr_cmp_cluster);
  for (int i = 0; i < ctx->cluster_count; i++) {
    ctx->clusters[i].id = i;
    for (int j = 0; j < ctx->clusters[i].member_count; j++) {
      int mid = ctx->clusters[i].members[j];
      if (ctx->funcs[mid].cluster_id < 0 || ctx->funcs[mid].level >= 1) ctx->funcs[mid].cluster_id = i;
    }
  }
}

static void
sr_collect_subclusters_dfs(const sr_ctx_t* ctx, sr_ana_constel_t* con, int func_id, bool* visited)
{
  const sr_ana_func_t* f = &ctx->funcs[func_id];
  for (int i = 0; i < f->callee_count; i++) {
    int cid = f->callees[i];
    const sr_ana_func_t* fc = &ctx->funcs[cid];
    if (fc->callee_count == 0) {
      if (fc->is_utility) sr_int_vec_push_unique(&con->used_utils, &con->util_count, &con->util_cap, cid);
      else sr_int_vec_push_unique(&con->direct_stars, &con->dstar_count, &con->dstar_cap, cid);
      continue;
    }
    if (fc->cluster_id >= 0) {
      sr_int_vec_push_unique(&con->sub_clusters, &con->sub_count, &con->sub_cap, fc->cluster_id);
      const sr_ana_cluster_t* cl = &ctx->clusters[fc->cluster_id];
      for (int u = 0; u < cl->util_count; u++)
        sr_int_vec_push_unique(&con->used_utils, &con->util_count, &con->util_cap, cl->used_utils[u]);
      continue;
    }
    if (!visited[cid]) { visited[cid] = true; sr_collect_subclusters_dfs(ctx, con, cid, visited); }
  }
}

static int
sr_cmp_constel(const void* a, const void* b)
{
  const sr_ana_constel_t* ca = (const sr_ana_constel_t*)a;
  const sr_ana_constel_t* cb = (const sr_ana_constel_t*)b;
  if (cb->complexity.score > ca->complexity.score) return 1;
  if (cb->complexity.score < ca->complexity.score) return -1;
  if (cb->sub_count != ca->sub_count) return cb->sub_count - ca->sub_count;
  if (ca->anchor_id >= 0 && cb->anchor_id >= 0)
    return strcmp(g_sort_ctx->funcs[ca->anchor_id].qual_name, g_sort_ctx->funcs[cb->anchor_id].qual_name);
  return ca->id - cb->id;
}

static void
sr_find_constellations(sr_ctx_t* ctx, bool include_tests)
{
  if (ctx->func_count == 0) return;
  bool* visited = (bool*)calloc((size_t)ctx->func_count, sizeof(bool));
  if (!visited) return;
  for (int i = 0; i < ctx->func_count; i++) {
    const sr_ana_func_t* f = &ctx->funcs[i];
    if (f->level < 2 || f->in_cycle) continue;
    if (f->galaxy_kind == SR_GAL_TEST && !include_tests) continue;
    sr_ana_constel_t* con = sr_ctx_new_constel(ctx);
    if (!con) break;
    sr_int_vec_push_unique(&con->orchestrators, &con->orch_count, &con->orch_cap, f->id);
    con->max_level = f->level;
    con->has_galaxy = (f->galaxy_kind != SR_GAL_NONE && f->galaxy_kind != SR_GAL_TEST);
    memset(visited, 0, (size_t)ctx->func_count * sizeof(bool));
    visited[f->id] = true;
    sr_collect_subclusters_dfs(ctx, con, f->id, visited);
  }
  free(visited);

  bool changed = true;
  while (changed) {
    changed = false;
    for (int i = 0; i < ctx->constel_count; i++) {
      sr_ana_constel_t* a = &ctx->constels[i];
      if (a->merged || a->sub_count == 0) continue;
      for (int j = i + 1; j < ctx->constel_count; j++) {
        sr_ana_constel_t* b = &ctx->constels[j];
        if (b->merged || b->sub_count == 0) continue;
        if (sr_int_set_jaccard_pct(a->sub_clusters, a->sub_count, b->sub_clusters, b->sub_count) < ctx->constel_jaccard_pct) continue;
        int us = a->sub_count;
        for (int k = 0; k < b->sub_count; k++)
          if (!sr_int_vec_contains(a->sub_clusters, a->sub_count, b->sub_clusters[k])) us++;
        if (us > ctx->max_constel_clusters) continue;
        for (int k = 0; k < b->orch_count; k++) sr_int_vec_push_unique(&a->orchestrators, &a->orch_count, &a->orch_cap, b->orchestrators[k]);
        for (int k = 0; k < b->sub_count; k++) sr_int_vec_push_unique(&a->sub_clusters, &a->sub_count, &a->sub_cap, b->sub_clusters[k]);
        for (int k = 0; k < b->dstar_count; k++) sr_int_vec_push_unique(&a->direct_stars, &a->dstar_count, &a->dstar_cap, b->direct_stars[k]);
        for (int k = 0; k < b->util_count; k++) sr_int_vec_push_unique(&a->used_utils, &a->util_count, &a->util_cap, b->used_utils[k]);
        if (b->max_level > a->max_level) a->max_level = b->max_level;
        if (b->has_galaxy) a->has_galaxy = true;
        b->merged = true; changed = true;
      }
    }
  }

  int out = 0;
  for (int i = 0; i < ctx->constel_count; i++) {
    if (ctx->constels[i].merged) { sr_ana_constel_free(&ctx->constels[i]); continue; }
    if (out != i) { ctx->constels[out] = ctx->constels[i]; memset(&ctx->constels[i], 0, sizeof(ctx->constels[i])); }
    out++;
  }
  ctx->constel_count = out;

  g_sort_ctx = ctx;
  for (int i = 0; i < ctx->constel_count; i++) {
    sr_ana_constel_t* c = &ctx->constels[i];
    qsort(c->orchestrators, (size_t)c->orch_count, sizeof(int), sr_cmp_member_id);
    qsort(c->sub_clusters, (size_t)c->sub_count, sizeof(int), sr_cmp_int_asc);
    c->anchor_id = (c->orch_count > 0) ? c->orchestrators[0] : -1;
    for (int j = 0; j < c->orch_count; j++) {
      int oid = c->orchestrators[j];
      const sr_ana_func_t* fo = &ctx->funcs[oid];
      bool ent = (fo->caller_count == 0 || (fo->galaxy_kind != SR_GAL_NONE && fo->galaxy_kind != SR_GAL_TEST));
      if (!ent) for (int k = 0; k < fo->caller_count; k++)
        if (!sr_int_vec_contains(c->orchestrators, c->orch_count, fo->callers[k])) { ent = true; break; }
      if (ent) sr_int_vec_push_unique(&c->entry_ids, &c->entry_count, &c->entry_cap, oid);
    }
    sr_eval_complexity_multi(ctx, c->orchestrators, c->orch_count, &c->complexity);
  }
  qsort(ctx->constels, (size_t)ctx->constel_count, sizeof(sr_ana_constel_t), sr_cmp_constel);
  for (int i = 0; i < ctx->constel_count; i++) ctx->constels[i].id = i;
}

/* ── 目录扫描 ── */

static void
sr_parse_single_file(sr_ctx_t* ctx, TSParser* parser, const char* proj_path, const char* path)
{
  size_t len = 0;
  char* source = sr_read_file_all(path, &len);
  if (!source) return;
  TSTree* tree = ts_parser_parse_string(parser, NULL, source, (uint32_t)len);
  if (!tree) { free(source); return; }
  int file_idx = sr_ctx_add_file(ctx, proj_path, path, source, len, tree);
  if (file_idx >= 0) sr_collect_defs(ctx, file_idx, ts_tree_root_node(tree), source);
}

static void
sr_scan_dir(sr_ctx_t* ctx, TSParser* parser, const char* proj_path, const char* dir_path, const char* exts)
{
  struct stat st;
  if (stat(dir_path, &st) != 0) { fprintf(stderr, "Cannot stat %s: %s\n", dir_path, strerror(errno)); return; }
  if (S_ISREG(st.st_mode)) { sr_parse_single_file(ctx, parser, proj_path, dir_path); return; }
  if (!S_ISDIR(st.st_mode)) return;
  DIR* dir = opendir(dir_path);
  if (!dir) { fprintf(stderr, "Cannot open dir %s: %s\n", dir_path, strerror(errno)); return; }
  struct dirent* ent;
  while ((ent = readdir(dir)) != NULL) {
    if (sr_is_ignored_dir(ent->d_name)) continue;
    size_t plen = strlen(dir_path) + strlen(ent->d_name) + 2;
    char* full = (char*)malloc(plen);
    if (!full) continue;
    snprintf(full, plen, "%s/%s", dir_path, ent->d_name);
    struct stat cst;
    if (stat(full, &cst) == 0) {
      if (S_ISDIR(cst.st_mode)) sr_scan_dir(ctx, parser, proj_path, full, exts);
      else if (S_ISREG(cst.st_mode) && sr_match_ext(ent->d_name, exts)) sr_parse_single_file(ctx, parser, proj_path, full);
    }
    free(full);
  }
  closedir(dir);
}

/* ── 角色映射 ── */

static const char*
sr_node_role(const sr_ana_func_t* f)
{
  if (f->galaxy_kind != SR_GAL_NONE) return sr_galaxy_kind_str(f->galaxy_kind);
  if (f->callee_count == 0) return (f->caller_count == 0) ? "ORPHAN_STAR" : (f->is_utility ? "UTILITY_STAR" : "STAR");
  if (f->in_cycle) return "ORBIT";
  return (f->level == 1) ? "CLUSTER" : "CONSTELLATION";
}

static const char*
sr_func_role_code(const sr_ana_func_t* f)
{
  if (f->galaxy_kind != SR_GAL_NONE) return "GL";
  if (f->callee_count == 0) return (f->caller_count == 0) ? "OR" : (f->is_utility ? "UT" : "ST");
  if (f->in_cycle) return "OB";
  return (f->level == 1) ? "CL" : "CN";
}

/* ── 数据库持久化（通过 sourceread-sqlite.h） ── */

static void
sr_derive_proj_code_name(const char* proj_path, char code_out[33], char name_out[129])
{
  size_t len = proj_path ? strlen(proj_path) : 0;
  while (len > 1 && (proj_path[len - 1] == '/' || proj_path[len - 1] == '\\')) len--;
  const char* base = proj_path ? proj_path : "C_PROJ";
  for (size_t i = len; i > 0; i--)
    if (proj_path[i - 1] == '/' || proj_path[i - 1] == '\\') { base = proj_path + i; break; }
  size_t blen = proj_path ? (size_t)((proj_path + len) - base) : strlen(base);
  if (blen == 0) { base = "C_PROJ"; blen = strlen(base); }
  if (blen >= 129) blen = 128;
  memcpy(name_out, base, blen); name_out[blen] = '\0';
  size_t cpos = 0;
  for (size_t i = 0; i < blen && cpos < 32; i++) {
    unsigned char ch = (unsigned char)base[i];
    code_out[cpos++] = (isalnum(ch) || ch == '_' || ch == '-') ? (char)ch : '_';
  }
  if (cpos == 0) memcpy(code_out, "C_PROJ", 7);
  else code_out[cpos] = '\0';
}

static int
sr_save_cluster_member(sqlite3* db, const sr_ctx_t* ctx, const int64_t* func_ids,
                       int64_t cluster_id, int func_idx, const char* role)
{
  sr_cluster_member_t mbr; memset(&mbr, 0, sizeof(mbr));
  mbr.cluster_id = cluster_id; mbr.func_id = func_ids[func_idx];
  sr_copy_trunc(mbr.member_role, sizeof(mbr.member_role), role);
  sr_fill_func_snippet(ctx, &ctx->funcs[func_idx], &mbr.start_line, &mbr.end_line, mbr.snippet, sizeof(mbr.snippet));
  return sr_cluster_member_create(db, &mbr);
}

static int
sr_persist_to_db(const sr_ctx_t* ctx, const char* db_path, const char* proj_path,
                 const char* ext, bool include_tests)
{
  sqlite3* db = NULL;
  int rc = sr_db_open(db_path, &db);
  if (rc != SR_OK) { fprintf(stderr, "[db] Failed to open %s (rc=%d)\n", db_path, rc); return rc; }
  rc = sr_db_init_schema(db);
  if (rc != SR_OK) { fprintf(stderr, "[db] Failed to init schema (rc=%d)\n", rc); sr_db_close(db); return rc; }

  int64_t* file_ids = (ctx->file_count > 0) ? (int64_t*)calloc((size_t)ctx->file_count, sizeof(int64_t)) : NULL;
  int64_t* func_ids = (ctx->func_count > 0) ? (int64_t*)calloc((size_t)ctx->func_count, sizeof(int64_t)) : NULL;
  int64_t* cluster_ids = (ctx->cluster_count > 0) ? (int64_t*)calloc((size_t)ctx->cluster_count, sizeof(int64_t)) : NULL;
  bool* gal_saved = (ctx->func_count > 0) ? (bool*)calloc((size_t)ctx->func_count, sizeof(bool)) : NULL;
  if ((ctx->file_count > 0 && !file_ids) || (ctx->func_count > 0 && (!func_ids || !gal_saved)) ||
      (ctx->cluster_count > 0 && !cluster_ids)) {
    fprintf(stderr, "[db] Out of memory.\n");
    free(file_ids); free(func_ids); free(cluster_ids); free(gal_saved); sr_db_close(db); return SR_ERR_NOMEM;
  }

  const char* step = "begin";
  bool in_tx = false;
  if ((rc = sr_tx_begin(db)) != SR_OK) goto fail;
  in_tx = true;

  /* 1. tn_sr_proj */
  step = "proj";
  sr_project_t proj; memset(&proj, 0, sizeof(proj));
  sr_derive_proj_code_name(proj_path, proj.code, proj.name);
  sr_copy_trunc(proj.root_path, sizeof(proj.root_path), proj_path);
  sr_copy_trunc(proj.language, sizeof(proj.language), "C");
  sr_copy_trunc(proj.extensions, sizeof(proj.extensions), ext);
  sr_project_t existing;
  if (sr_project_get_by_code(db, proj.code, &existing) == SR_OK && existing.id > 0)
    if ((rc = sr_project_delete(db, existing.id)) != SR_OK) goto fail;
  if ((rc = sr_project_create(db, &proj)) != SR_OK) goto fail;

  /* 2. tn_sr_file */
  step = "file";
  for (int i = 0; i < ctx->file_count; i++) {
    const sr_ana_file_t* af = &ctx->files[i];
    sr_file_t row; memset(&row, 0, sizeof(row));
    row.project_id = proj.id;
    sr_copy_trunc(row.file_path, sizeof(row.file_path), sr_rel_path(proj_path, af->path));
    sr_copy_trunc(row.module_domain, sizeof(row.module_domain), af->module_domain);
    sr_content_hash_hex32(af->source, af->len, row.content_hash);
    row.byte_size = (int)af->len;
    row.line_count = sr_count_lines(af->source, af->len);
    if ((rc = sr_file_create(db, &row)) != SR_OK) goto fail;
    file_ids[i] = row.id;
  }

  /* 3. tn_srd_strct */
  step = "struct";
  for (int i = 0; i < ctx->struct_count; i++) {
    const sr_ana_struct_t* as = &ctx->structs[i];
    if (!as->name || !as->name[0]) continue;
    sr_struct_t row; memset(&row, 0, sizeof(row));
    row.file_id = file_ids[as->file_idx];
    sr_copy_trunc(row.name, sizeof(row.name), as->name);
    sr_copy_trunc(row.is_typedef, sizeof(row.is_typedef), as->is_typedef ? "Y" : "N");
    sr_fill_slice_snippet(ctx, as->file_idx, as->start_line, as->end_line,
                          as->start_byte, as->end_byte,
                          &row.start_line, &row.end_line, row.snippet, sizeof(row.snippet));
    if ((rc = sr_struct_create(db, &row)) != SR_OK) goto fail;
  }

  /* 4. tn_sr_func（包含 ST/UT/OR star、CL/OB cluster、CN constel、GL galaxy） */
  step = "func";
  int star_saved = 0;
  for (int i = 0; i < ctx->func_count; i++) {
    const sr_ana_func_t* af = &ctx->funcs[i];
    const char* rel = sr_rel_path(proj_path, ctx->files[af->file_idx].path);
    const char* role_code = sr_func_role_code(af);
    sr_func_t row; memset(&row, 0, sizeof(row));
    row.project_id = proj.id; row.file_id = file_ids[af->file_idx];
    snprintf(row.sym_key, sizeof(row.sym_key), "%s::%s@%u", rel, af->name, af->start_line);
    sr_copy_trunc(row.name, sizeof(row.name), af->name);
    sr_copy_trunc(row.is_static, sizeof(row.is_static), af->is_static ? "Y" : "N");
    row.level = (af->level >= 0) ? af->level : 0;
    sr_copy_trunc(row.in_cycle, sizeof(row.in_cycle), af->in_cycle ? "Y" : "N");
    sr_copy_trunc(row.is_utility, sizeof(row.is_utility), af->is_utility ? "Y" : "N");
    sr_copy_trunc(row.role, sizeof(row.role), role_code);
    row.caller_count = af->caller_count; row.caller_file_count = af->caller_file_count;
    row.callee_count = af->callee_count; row.ext_calls = af->ext_calls;
    sr_fill_func_snippet(ctx, af, &row.start_line, &row.end_line, row.snippet, sizeof(row.snippet));
    if ((rc = sr_func_create(db, &row)) != SR_OK) goto fail;
    func_ids[i] = row.id;
    if (strcmp(role_code, "ST") == 0 || strcmp(role_code, "UT") == 0 || strcmp(role_code, "OR") == 0)
      star_saved++;
  }

  /* 5. tn_srd_calledge（直接调用 DR / 函数指针与回调边 FP） */
  step = "calledge";
  int edge_saved = 0, fp_edge_saved = 0;
  for (int i = 0; i < ctx->func_count; i++) {
    const sr_ana_func_t* af = &ctx->funcs[i];
    for (int j = 0; j < af->callee_count; j++) {
      int tgt = af->callees[j];
      if (tgt == i || tgt < 0 || tgt >= ctx->func_count) continue;
      sr_call_edge_t edge; memset(&edge, 0, sizeof(edge));
      edge.project_id = proj.id; edge.source_id = func_ids[i]; edge.target_id = func_ids[tgt];
      edge.confidence = (af->callee_confidence[j] > 0) ? af->callee_confidence[j] : 100;
      sr_copy_trunc(edge.edge_kind, sizeof(edge.edge_kind), (edge.confidence < 100) ? "FP" : "DR");
      edge.hit_count = 1;
      edge.start_line = (int)af->callee_start_line[j];
      edge.end_line = (int)af->callee_end_line[j];
      if (af->callee_start_line[j] > 0) snprintf(edge.call_lines, sizeof(edge.call_lines), "[%u]", af->callee_start_line[j]);
      sr_copy_trunc(edge.snippet, sizeof(edge.snippet), af->callee_snippet[j]);
      if ((rc = sr_call_edge_create(db, &edge)) != SR_OK) goto fail;
      edge_saved++;
      if (edge.confidence < 100) fp_edge_saved++;
    }
  }

  /* 6. tn_sr_clst + tn_srd_clstmbr */
  step = "cluster";
  int cluster_saved = 0;
  for (int i = 0; i < ctx->cluster_count; i++) {
    const sr_ana_cluster_t* ac = &ctx->clusters[i];
    int anc_idx = (ac->anchor_id >= 0) ? ac->anchor_id : ((ac->member_count > 0) ? ac->members[0] : -1);
    if (anc_idx < 0) continue;
    sr_cluster_t row; memset(&row, 0, sizeof(row));
    row.project_id = proj.id;
    snprintf(row.code, sizeof(row.code), "CL_%05d", ac->id);
    row.anchor_id = func_ids[anc_idx];
    sr_copy_trunc(row.type, sizeof(row.type), ac->in_cycle ? "OB" : "CL");
    row.member_count = ac->member_count; row.entry_count = ac->entry_count; row.util_count = ac->util_count;
    sr_copy_trunc(row.summary, sizeof(row.summary), ctx->funcs[anc_idx].qual_name);
    sr_fill_func_snippet(ctx, &ctx->funcs[anc_idx], &row.start_line, &row.end_line, row.snippet, sizeof(row.snippet));
    if ((rc = sr_cluster_create(db, &row)) != SR_OK) goto fail;
    cluster_ids[i] = row.id;
    cluster_saved++;
    for (int j = 0; j < ac->anchor_count; j++)
      if ((rc = sr_save_cluster_member(db, ctx, func_ids, row.id, ac->anchors[j], "AN")) != SR_OK) goto fail;
    for (int j = 0; j < ac->entry_count; j++)
      if ((rc = sr_save_cluster_member(db, ctx, func_ids, row.id, ac->entry_ids[j], "EN")) != SR_OK) goto fail;
    for (int j = 0; j < ac->member_count; j++)
      if ((rc = sr_save_cluster_member(db, ctx, func_ids, row.id, ac->members[j], "MB")) != SR_OK) goto fail;
    for (int j = 0; j < ac->util_count; j++)
      if ((rc = sr_save_cluster_member(db, ctx, func_ids, row.id, ac->used_utils[j], "UT")) != SR_OK) goto fail;
  }

  /* 7. 回填 tn_sr_func.clstid */
  step = "func.clstid";
  {
    sqlite3_stmt* upd = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE tn_sr_func SET clstid=? WHERE funcid=?", -1, &upd, NULL) != SQLITE_OK) { rc = SR_ERR_DB; goto fail; }
    for (int i = 0; i < ctx->func_count; i++) {
      int cid = ctx->funcs[i].cluster_id;
      if (cid < 0 || cid >= ctx->cluster_count || cluster_ids[cid] <= 0) continue;
      sqlite3_reset(upd);
      sqlite3_bind_int64(upd, 1, cluster_ids[cid]);
      sqlite3_bind_int64(upd, 2, func_ids[i]);
      if (sqlite3_step(upd) != SQLITE_DONE) { sqlite3_finalize(upd); rc = SR_ERR_DB; goto fail; }
    }
    sqlite3_finalize(upd);
  }

  /* 8. tn_sr_constel + tv_srd_constelsub（Constellation: CN / Galaxy: GL） */
  step = "constel";
  int constel_saved = 0, galaxy_saved = 0;
  for (int i = 0; i < ctx->constel_count; i++) {
    const sr_ana_constel_t* ac = &ctx->constels[i];
    if (ac->anchor_id < 0 || ac->anchor_id >= ctx->func_count) continue;
    const sr_ana_func_t* anc = &ctx->funcs[ac->anchor_id];
    const sr_complexity_t* cx = &ac->complexity;
    bool is_gal = ac->has_galaxy || (include_tests && anc->galaxy_kind == SR_GAL_TEST);
    sr_galaxy_kind_t gk = anc->galaxy_kind;
    if (is_gal && gk == SR_GAL_NONE) {
      for (int j = 0; j < ac->orch_count; j++) {
        sr_galaxy_kind_t ogk = ctx->funcs[ac->orchestrators[j]].galaxy_kind;
        if (ogk != SR_GAL_NONE && (include_tests || ogk != SR_GAL_TEST)) { gk = ogk; break; }
      }
    }
    sr_constel_t row; memset(&row, 0, sizeof(row));
    row.project_id = proj.id;
    snprintf(row.code, sizeof(row.code), "%s_%05d", is_gal ? "GL" : "CN", ac->id);
    row.anchor_id = func_ids[ac->anchor_id];
    sr_copy_trunc(row.type, sizeof(row.type), is_gal ? "GL" : "CN");
    sr_copy_trunc(row.module_domain, sizeof(row.module_domain), ctx->files[anc->file_idx].module_domain);
    row.max_level = (ac->max_level >= 2) ? ac->max_level : 2;
    row.orch_count = ac->orch_count; row.sub_count = ac->sub_count; row.entry_count = ac->entry_count;
    if (is_gal && gk != SR_GAL_NONE) {
      snprintf(row.summary, sizeof(row.summary),
               "%s | %s %.1f | %s | depth=%d nodes=%d edges=%d stars=%d utils=%d branches=%d loops=%d cycles=%d",
               sr_galaxy_kind_str(gk), cx->grade ? cx->grade : "LOW", cx->score, anc->qual_name,
               cx->max_depth, cx->unique_nodes, cx->unique_edges, cx->star_count, cx->util_count,
               cx->total_branches, cx->total_loops, cx->cycle_edges);
    } else {
      snprintf(row.summary, sizeof(row.summary),
               "%s %.1f | %s | depth=%d nodes=%d edges=%d stars=%d utils=%d branches=%d loops=%d cycles=%d",
               cx->grade ? cx->grade : "LOW", cx->score, anc->qual_name,
               cx->max_depth, cx->unique_nodes, cx->unique_edges, cx->star_count, cx->util_count,
               cx->total_branches, cx->total_loops, cx->cycle_edges);
    }
    sr_fill_func_snippet(ctx, anc, &row.start_line, &row.end_line, row.snippet, sizeof(row.snippet));
    if ((rc = sr_constel_create(db, &row)) != SR_OK) goto fail;
    if (is_gal) {
      galaxy_saved++;
      gal_saved[ac->anchor_id] = true;
      for (int j = 0; j < ac->orch_count; j++)
        gal_saved[ac->orchestrators[j]] = true;
    } else {
      constel_saved++;
    }
    for (int j = 0; j < ac->sub_count; j++) {
      int cid = ac->sub_clusters[j];
      if (cid < 0 || cid >= ctx->cluster_count || cluster_ids[cid] <= 0) continue;
      sr_constel_sub_t sub; memset(&sub, 0, sizeof(sub));
      sub.constel_id = row.id; sub.cluster_id = cluster_ids[cid];
      if ((rc = sr_constel_sub_create(db, &sub)) != SR_OK) goto fail;
    }
  }

  /* 9. 补录未出现在 L2+ constels 中的 Galaxy（例如 L0/L1 或环内入口函数） */
  step = "galaxy";
  for (int i = 0; i < ctx->func_count; i++) {
    const sr_ana_func_t* f = &ctx->funcs[i];
    if (f->galaxy_kind == SR_GAL_NONE) continue;
    if (f->galaxy_kind == SR_GAL_TEST && !include_tests) continue;
    if (gal_saved[i]) continue;
    sr_complexity_t cx = f->complexity;
    if (!cx.computed) sr_eval_node_complexity(ctx, i, &cx);
    bool has_cl = (f->cluster_id >= 0 && f->cluster_id < ctx->cluster_count && cluster_ids[f->cluster_id] > 0);
    sr_constel_t row; memset(&row, 0, sizeof(row));
    row.project_id = proj.id;
    snprintf(row.code, sizeof(row.code), "GL_F%05d", i);
    row.anchor_id = func_ids[i];
    sr_copy_trunc(row.type, sizeof(row.type), "GL");
    sr_copy_trunc(row.module_domain, sizeof(row.module_domain), ctx->files[f->file_idx].module_domain);
    row.max_level = (f->level >= 0) ? f->level : 0;
    row.orch_count = 1; row.sub_count = has_cl ? 1 : 0; row.entry_count = 1;
    snprintf(row.summary, sizeof(row.summary),
             "%s | %s %.1f | %s | level=%d depth=%d nodes=%d edges=%d stars=%d utils=%d branches=%d loops=%d cycles=%d",
             sr_galaxy_kind_str(f->galaxy_kind), cx.grade ? cx.grade : "LOW", cx.score, f->qual_name,
             row.max_level, cx.max_depth, cx.unique_nodes, cx.unique_edges, cx.star_count, cx.util_count,
             cx.total_branches, cx.total_loops, cx.cycle_edges);
    sr_fill_func_snippet(ctx, f, &row.start_line, &row.end_line, row.snippet, sizeof(row.snippet));
    if ((rc = sr_constel_create(db, &row)) != SR_OK) goto fail;
    galaxy_saved++;
    gal_saved[i] = true;
    if (has_cl) {
      sr_constel_sub_t sub; memset(&sub, 0, sizeof(sub));
      sub.constel_id = row.id; sub.cluster_id = cluster_ids[f->cluster_id];
      if ((rc = sr_constel_sub_create(db, &sub)) != SR_OK) goto fail;
    }
  }

  step = "commit";
  if ((rc = sr_tx_commit(db)) != SR_OK) goto fail;
  in_tx = false;
  fprintf(stderr,
          "[db] persisted to %s (project=%s, files=%d, structs=%d, funcs=%d, stars=%d, edges=%d(fp=%d), clusters=%d, constels=%d, galaxies=%d)\n",
          db_path, proj.code, ctx->file_count, ctx->struct_count, ctx->func_count,
          star_saved, edge_saved, fp_edge_saved, cluster_saved, constel_saved, galaxy_saved);
  free(file_ids); free(func_ids); free(cluster_ids); free(gal_saved); sr_db_close(db);
  return SR_OK;

fail:
  fprintf(stderr, "[db] persist failed at step=%s on %s (rc=%d, sqlite=%d/%d: %s)\n",
          step, db_path, rc, sqlite3_errcode(db), sqlite3_extended_errcode(db), sqlite3_errmsg(db));
  if (in_tx) sr_tx_rollback(db);
  free(file_ids); free(func_ids); free(cluster_ids); free(gal_saved); sr_db_close(db);
  return rc;
}

/* ── 统计与输出 ── */

typedef struct sr_stats_s {
  int stars, utility_stars, orphan_stars, orbits, constellations, galaxies, test_galaxies, orphan_clusters;
} sr_stats_t;

static int
sr_count_orphan_clusters(const sr_ctx_t* ctx)
{
  int orphan = 0;
  for (int i = 0; i < ctx->cluster_count; i++) {
    bool owned = false;
    for (int j = 0; j < ctx->constel_count; j++)
      if (sr_int_vec_contains(ctx->constels[j].sub_clusters, ctx->constels[j].sub_count, i)) { owned = true; break; }
    if (!owned) orphan++;
  }
  return orphan;
}

static void
sr_output_json_int_arr(FILE* fp, const int* arr, int count)
{
  fputc('[', fp);
  for (int i = 0; i < count; i++) { if (i > 0) fputs(", ", fp); fprintf(fp, "%d", arr[i]); }
  fputc(']', fp);
}

typedef struct sr_func_group_s { const char* group_name; const char** funcs; int count, cap; } sr_func_group_t;

static void
sr_print_grouped_funcs_text(FILE* fp, const sr_ctx_t* ctx, const char* label, const int* func_ids, int count)
{
  if (count <= 0) return;
  sr_func_group_t* groups = NULL; int gcount = 0, gcap = 0;
  for (int i = 0; i < count; i++) {
    const sr_ana_func_t* f = &ctx->funcs[func_ids[i]];
    const char* gname = ctx->files[f->file_idx].unit_name;
    int gi = -1;
    for (int k = 0; k < gcount; k++) if (strcmp(groups[k].group_name, gname) == 0) { gi = k; break; }
    if (gi < 0) {
      if (gcount == gcap) {
        int ncap = gcap ? gcap * 2 : 8;
        sr_func_group_t* ng = (sr_func_group_t*)realloc(groups, (size_t)ncap * sizeof(sr_func_group_t));
        if (!ng) break;
        groups = ng; gcap = ncap;
      }
      gi = gcount++;
      groups[gi].group_name = gname; groups[gi].funcs = NULL; groups[gi].count = 0; groups[gi].cap = 0;
    }
    sr_str_vec_push_unique(&groups[gi].funcs, &groups[gi].count, &groups[gi].cap, f->name);
  }
  for (int k = 0; k < gcount; k++) {
    fprintf(fp, "  %-9s: %s (", label, groups[k].group_name);
    for (int m = 0; m < groups[k].count; m++) { if (m > 0) fputs(", ", fp); fputs(groups[k].funcs[m], fp); }
    fputs(")\n", fp);
    free(groups[k].funcs);
  }
  free(groups);
}

static void
sr_output_constels_text(FILE* fp, const sr_ctx_t* ctx, const sr_stats_t* st, bool show_code)
{
  fprintf(fp, "# files=%d, structs=%d, total_funcs=%d, fp_edges=%d, stars=%d, utility_stars=%d, orphan_stars=%d, "
              "clusters=%d(orphan=%d), constel_groups=%d, orbits=%d, constellations=%d, galaxies=%d, test_galaxies=%d\n",
          ctx->file_count, ctx->struct_count, ctx->func_count, ctx->fp_edges,
          st->stars, st->utility_stars, st->orphan_stars,
          ctx->cluster_count, st->orphan_clusters, ctx->constel_count, st->orbits, st->constellations,
          st->galaxies, st->test_galaxies);
  for (int i = 0; i < ctx->constel_count; i++) {
    const sr_ana_constel_t* c = &ctx->constels[i];
    const sr_complexity_t* cx = &c->complexity;
    const char* aname = (c->anchor_id >= 0) ? ctx->funcs[c->anchor_id].qual_name : "(none)";
    const char* amod = (c->anchor_id >= 0) ? ctx->files[ctx->funcs[c->anchor_id].file_idx].module_domain : "";
    fprintf(fp, "\n=== CONSTELLATION #%d | %s | %s %.1f | %s [%s] ===\n",
            c->id, c->has_galaxy ? "GALAXY" : "CONSTELLATION",
            cx->grade ? cx->grade : "LOW", cx->score, aname, amod ? amod : "root");
    fprintf(fp, "  STATS    : max_L=%d  orch=%d  sub=%d  entries=%d\n",
            c->max_level, c->orch_count, c->sub_count, c->entry_count);
    fprintf(fp, "  COMPLEX  : depth=%d  nodes=%d  edges=%-2d  stars=%d  utils=%d\n",
            cx->max_depth, cx->unique_nodes, cx->unique_edges, cx->star_count, cx->util_count);
    fprintf(fp, "  FLOW     : branches=%d  loops=%d  eff_loop=%d  calls_in_loop=%d  cycles=%d\n",
            cx->total_branches, cx->total_loops, cx->max_eff_loop_depth, cx->calls_in_loop, cx->cycle_edges);
    for (int j = 0; j < c->orch_count; j++) {
      const sr_ana_func_t* fo = &ctx->funcs[c->orchestrators[j]];
      bool is_e = sr_int_vec_contains(c->entry_ids, c->entry_count, fo->id);
      fprintf(fp, "  ORCH     : %s L%d %-13s %s %.1f  in=%d out=%d  %s%s\n",
              is_e ? "[E]" : "   ", fo->level, sr_node_role(fo),
              fo->complexity.grade ? fo->complexity.grade : "LOW", fo->complexity.score,
              fo->caller_count, fo->callee_count, fo->is_static ? "static " : "", fo->qual_name);
      fprintf(fp, "             @ %s:%u-%u\n", ctx->files[fo->file_idx].path, fo->start_line, fo->end_line);
      if (show_code) sr_print_func_source_text(fp, ctx, fo);
    }
    for (int j = 0; j < c->sub_count; j++) {
      const sr_ana_cluster_t* cl = &ctx->clusters[c->sub_clusters[j]];
      const char* cn = (cl->anchor_id >= 0) ? ctx->funcs[cl->anchor_id].qual_name : "(none)";
      fprintf(fp, "  CLUSTER  : #%-4d %-7s size=%d  %s\n", cl->id, cl->in_cycle ? "ORBIT" : "CLUSTER", cl->member_count, cn);
    }
    if (c->dstar_count > 0) sr_print_grouped_funcs_text(fp, ctx, "DIRECT", c->direct_stars, c->dstar_count);
    if (c->util_count > 0) sr_print_grouped_funcs_text(fp, ctx, "UTIL", c->used_utils, c->util_count);
  }
}

static void
sr_output_constels_json(FILE* fp, const sr_ctx_t* ctx, const sr_stats_t* st, bool show_code)
{
  fprintf(fp, "{\n  \"stats\": {\"files\": %d, \"structs\": %d, \"total_funcs\": %d, \"fp_edges\": %d, "
              "\"stars\": %d, \"utility_stars\": %d, \"orphan_stars\": %d, "
              "\"clusters\": %d, \"orphan_clusters\": %d, \"constel_groups\": %d, "
              "\"orbits\": %d, \"constellations\": %d, \"galaxies\": %d, \"test_galaxies\": %d},\n",
          ctx->file_count, ctx->struct_count, ctx->func_count, ctx->fp_edges,
          st->stars, st->utility_stars, st->orphan_stars,
          ctx->cluster_count, st->orphan_clusters, ctx->constel_count, st->orbits, st->constellations,
          st->galaxies, st->test_galaxies);
  fprintf(fp, "  \"constellations\": [\n");
  for (int i = 0; i < ctx->constel_count; i++) {
    const sr_ana_constel_t* c = &ctx->constels[i];
    const char* amod = (c->anchor_id >= 0) ? ctx->files[ctx->funcs[c->anchor_id].file_idx].module_domain : "";
    fprintf(fp, "    {\"id\": %d, \"type\": \"%s\", \"max_level\": %d, \"module\": ",
            c->id, c->has_galaxy ? "GALAXY" : "CONSTELLATION", c->max_level);
    sr_json_print_str(fp, amod ? amod : "root");
    fprintf(fp, ", \"anchor_name\": ");
    sr_json_print_str(fp, (c->anchor_id >= 0) ? ctx->funcs[c->anchor_id].qual_name : "");
    fprintf(fp, ", \"complexity\": "); sr_json_print_complexity(fp, &c->complexity);
    fprintf(fp, ", \"orchestrators\": [");
    for (int j = 0; j < c->orch_count; j++) {
      const sr_ana_func_t* fo = &ctx->funcs[c->orchestrators[j]];
      const sr_ana_file_t* file = &ctx->files[fo->file_idx];
      if (j > 0) fputs(", ", fp);
      fprintf(fp, "{\"id\": %d, \"level\": %d, \"role\": \"%s\", \"is_entry\": %s, \"name\": ",
              fo->id, fo->level, sr_node_role(fo),
              sr_int_vec_contains(c->entry_ids, c->entry_count, fo->id) ? "true" : "false");
      sr_json_print_str(fp, fo->qual_name);
      fprintf(fp, ", \"file\": "); sr_json_print_str(fp, file->path);
      fprintf(fp, ", \"start_line\": %u, \"end_line\": %u, \"complexity\": ", fo->start_line, fo->end_line);
      sr_json_print_complexity(fp, &fo->complexity);
      if (show_code) {
        fprintf(fp, ", \"code\": ");
        if (file->source && fo->end_byte >= fo->start_byte && fo->end_byte <= file->len)
          sr_json_print_strn(fp, file->source + fo->start_byte, (size_t)(fo->end_byte - fo->start_byte));
        else fputs("\"\"", fp);
      }
      fputc('}', fp);
    }
    fprintf(fp, "], \"sub_clusters\": [");
    for (int j = 0; j < c->sub_count; j++) {
      const sr_ana_cluster_t* cl = &ctx->clusters[c->sub_clusters[j]];
      if (j > 0) fputs(", ", fp);
      fprintf(fp, "{\"id\": %d, \"type\": \"%s\", \"size\": %d, \"anchor\": ",
              cl->id, cl->in_cycle ? "ORBIT" : "CLUSTER", cl->member_count);
      sr_json_print_str(fp, (cl->anchor_id >= 0) ? ctx->funcs[cl->anchor_id].qual_name : "");
      fputc('}', fp);
    }
    fprintf(fp, "], \"direct_stars\": "); sr_output_json_int_arr(fp, c->direct_stars, c->dstar_count);
    fprintf(fp, ", \"used_utils\": "); sr_output_json_int_arr(fp, c->used_utils, c->util_count);
    fprintf(fp, "}%s\n", (i + 1 < ctx->constel_count) ? "," : "");
  }
  fprintf(fp, "  ]\n}\n");
}

/* ── 主入口 ── */

static const char* const usages[] = { "sourceread4c-atlas [options]", NULL };

int main(int argc, char* argv[])
{
  char *proj = NULL, *ext = NULL, *format = NULL, *out_file = NULL, *db_path = NULL;
  int include_tests = 0, show_code = 0;
  int util_files = 3, util_callers = 6, jaccard_pct = 50, max_size = 15;
  int constel_jaccard_pct = 50, max_constel = 8, scale_k = 120;

  struct argparse_option options[] = {
    OPT_HELP(),
    OPT_STRING('p',  "project",         &proj,                "input C project path or file", NULL, 0, 0),
    OPT_STRING('x',  "extension",       &ext,                 "file extensions (default: .c,.h)", NULL, 0, 0),
    OPT_STRING('d',  "database",        &db_path,             "SQLite database path to persist results", NULL, 0, 0),
    OPT_BOOLEAN('t', "include-tests",   &include_tests,       "include TEST_GALAXY functions in analysis", NULL, 0, 0),
    OPT_BOOLEAN('C', "code",            &show_code,           "include orchestrator function source code", NULL, 0, 0),
    OPT_INTEGER('K', "scale-k",         &scale_k,             "complexity normalization scale K (default: 120)", NULL, 0, 0),
    OPT_INTEGER('u', "util-files",      &util_files,          "min distinct caller files for UTILITY_STAR (default: 3)", NULL, 0, 0),
    OPT_INTEGER('c', "util-callers",    &util_callers,        "min total callers for UTILITY_STAR (default: 6)", NULL, 0, 0),
    OPT_INTEGER('j', "jaccard",         &jaccard_pct,         "min shared-star Jaccard %% to merge clusters (default: 50)", NULL, 0, 0),
    OPT_INTEGER('s', "max-size",        &max_size,            "max merged cluster size (default: 15)", NULL, 0, 0),
    OPT_INTEGER('k', "constel-jaccard", &constel_jaccard_pct, "min sub-cluster Jaccard %% to merge constellations (default: 50)", NULL, 0, 0),
    OPT_INTEGER('M', "max-constel",     &max_constel,         "max sub-clusters per merged constellation (default: 8)", NULL, 0, 0),
    OPT_STRING('f',  "format",          &format,              "output format: text | json (default: text)", NULL, 0, 0),
    OPT_STRING('o',  "output",          &out_file,            "output file path (default: stdout)", NULL, 0, 0),
    OPT_END(),
  };

  struct argparse argparse;
  argparse_init(&argparse, options, usages, 0);
  argparse_describe(&argparse, "\nAnalyze C CONSTELLATIONs with end-to-end complexity scoring (sorted DESC).", NULL);
  argc = argparse_parse(&argparse, argc, (const char**)argv);
  if (!proj) { argparse_usage(&argparse); return 1; }
  if (!ext) ext = ".c,.h";
  if (!format) format = "text";

  TSParser* parser = ts_parser_new();
  if (!parser || !ts_parser_set_language(parser, tree_sitter_c())) {
    fprintf(stderr, "Error loading C grammar.\n");
    if (parser) ts_parser_delete(parser);
    return 1;
  }

  sr_ctx_t ctx;
  if (sr_ctx_init(&ctx, 2039) != 0) {
    fprintf(stderr, "Out of memory.\n");
    ts_parser_delete(parser);
    return 1;
  }
  ctx.util_min_files = (util_files > 0) ? util_files : 3;
  ctx.util_min_callers = (util_callers > 0) ? util_callers : 6;
  ctx.jaccard_pct = (jaccard_pct >= 0 && jaccard_pct <= 100) ? jaccard_pct : 50;
  ctx.max_cluster_size = (max_size >= 2) ? max_size : 15;
  ctx.constel_jaccard_pct = (constel_jaccard_pct >= 0 && constel_jaccard_pct <= 100) ? constel_jaccard_pct : 50;
  ctx.max_constel_clusters = (max_constel >= 2) ? max_constel : 8;
  ctx.scale_k = (scale_k > 0) ? scale_k : 120;

  /* Pass 1: 扫描文件，收集 struct（含匿名 typedef 与嵌套）、.h 原型、函数定义 */
  sr_scan_dir(&ctx, parser, proj, proj, ext);

  /* Pass 1.5: 收集函数指针字段绑定（.field = fn / ops->field = fn） */
  for (int i = 0; i < ctx.file_count; i++)
    sr_collect_fp_bindings(&ctx, i, ts_tree_root_node(ctx.files[i].tree), ctx.files[i].source);

  /* Pass 2: 收集直接/间接调用边、回调边及分支/循环复杂度指标 */
  for (int i = 0; i < ctx.func_count; i++) {
    const sr_ana_func_t* f = &ctx.funcs[i];
    const char* src = ctx.files[f->file_idx].source;
    sr_str_set_t locals; memset(&locals, 0, sizeof(locals));
    sr_c_collect_locals(&locals, f->def_node, src);
    sr_collect_calls_and_metrics(&ctx, i, &locals, f->body, src, 0);
    sr_str_set_free(&locals);
  }

  sr_classify_all_galaxies(&ctx, include_tests != 0);
  for (int i = 0; i < ctx.func_count; i++) sr_compute_level(&ctx, i);
  sr_mark_utility_stars(&ctx);

  /* 先运行 Tarjan SCC，只将真正的强连通环内节点标记为 in_cycle=true */
  sr_find_clusters(&ctx);

  for (int i = 0; i < ctx.func_count; i++) {
    sr_ana_func_t* f = &ctx.funcs[i];
    if (f->level >= 2 && !f->in_cycle && (f->galaxy_kind != SR_GAL_TEST || include_tests))
      sr_eval_node_complexity(&ctx, i, &f->complexity);
  }

  sr_find_constellations(&ctx, include_tests != 0);

  sr_stats_t st; memset(&st, 0, sizeof(st));
  st.orphan_clusters = sr_count_orphan_clusters(&ctx);
  for (int i = 0; i < ctx.func_count; i++) {
    const sr_ana_func_t* f = &ctx.funcs[i];
    if (f->galaxy_kind == SR_GAL_TEST) { st.test_galaxies++; continue; }
    if (f->galaxy_kind != SR_GAL_NONE) st.galaxies++;
    if (f->callee_count == 0) {
      if (f->caller_count == 0) st.orphan_stars++;
      else if (f->is_utility) st.utility_stars++;
      else st.stars++;
    } else {
      if (f->in_cycle) st.orbits++;
      else if (f->level >= 2) st.constellations++;
    }
  }

  int exit_code = 0;
  if (db_path && db_path[0] != '\0')
    if (sr_persist_to_db(&ctx, db_path, proj, ext, include_tests != 0) != SR_OK) exit_code = 1;

  FILE* fp = stdout;
  if (out_file) {
    fp = fopen(out_file, "wb");
    if (!fp) {
      fprintf(stderr, "Cannot open output file %s: %s\n", out_file, strerror(errno));
      sr_ctx_destroy(&ctx); ts_parser_delete(parser);
      return 1;
    }
  }
  if (strcmp(format, "json") == 0) sr_output_constels_json(fp, &ctx, &st, show_code != 0);
  else sr_output_constels_text(fp, &ctx, &st, show_code != 0);

  if (ctx.constel_count == 0)
    fprintf(stderr, "[warn] 0 constellations found (files=%d, total_funcs=%d, clusters=%d).\n",
            ctx.file_count, ctx.func_count, ctx.cluster_count);

  if (out_file) fclose(fp);
  sr_ctx_destroy(&ctx);
  ts_parser_delete(parser);
  return exit_code;
}