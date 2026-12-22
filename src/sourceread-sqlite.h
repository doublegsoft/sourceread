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
#ifndef __SOURCEREAD_SQLITE_H__
#define __SOURCEREAD_SQLITE_H__

#include <stdint.h>
#include <stdbool.h>
#include <sqlite3.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── 返回状态码 ── */
typedef enum {
  SR_OK              =  0,
  SR_ERR_NOT_FOUND   = -1,
  SR_ERR_CONSTRAINT  = -2,
  SR_ERR_INVALID_ARG = -3,
  SR_ERR_NOMEM       = -4,
  SR_ERR_DB          = -5
} sr_status_t;

/* ── 1. 代码项目 (tn_sr_proj) ── */
typedef struct {
  int64_t id;
  char    code[33];
  char    name[129];
  char    root_path[501];
  char    language[8];     /* C | CPP | JV | GO | PY | TS */
  char    extensions[65];
  char    created_time[32];
  char    updated_time[32];
} sr_project_t;

/* ── 2. 源码文件 (tn_sr_file) ── */
typedef struct {
  int64_t id;
  int64_t project_id;
  char    file_path[501];
  char    module_domain[65];
  char    content_hash[65];
  int     byte_size;
  int     line_count;
  char    created_time[32];
  char    updated_time[32];
} sr_file_t;

/* ── 3. 结构体定义 (tv_srd_strct) ── */
typedef struct {
  int64_t id;
  int64_t file_id;
  char    name[129];
  int     start_line;
  int     end_line;
  char    is_typedef[4];   /* Y | N */
  char    snippet[4001];
  char    created_time[32];
  char    updated_time[32];
} sr_struct_t;

/* ── 4. 函数节点 (tn_sr_func) ── */
typedef struct {
  int64_t id;
  int64_t project_id;
  char    sym_key[513];
  int64_t file_id;
  char    name[129];
  int     start_line;
  int     end_line;
  char    is_static[4];    /* Y | N */
  int     level;
  char    in_cycle[4];     /* Y | N */
  char    is_utility[4];   /* Y | N */
  char    role[4];         /* OR | ST | UT | CL | OB | CN | GL */
  int     caller_count;
  int     caller_file_count;
  int     callee_count;
  int     ext_calls;
  int64_t cluster_id;      /* <= 0 表示 SQL NULL */
  double  pos_x;
  double  pos_y;
  char    snippet[8001];
  char    created_time[32];
  char    updated_time[32];
} sr_func_t;

/* ── 5. 函数调用边 (tv_srd_calledge) ── */
typedef struct {
  int64_t id;
  int64_t project_id;
  int64_t source_id;
  int64_t target_id;
  char    edge_kind[4];    /* DR | FP | VT | FW */
  int     confidence;
  int     hit_count;
  char    call_lines[2048];
  int     start_line;
  int     end_line;
  char    snippet[1001];
  char    created_time[32];
  char    updated_time[32];
} sr_call_edge_t;

/* ── 6. 星团 / 互调环 (tn_sr_clst) ── */
typedef struct {
  int64_t id;
  int64_t project_id;
  char    code[33];
  int64_t anchor_id;
  char    type[4];         /* CL | OB */
  int     member_count;
  int     entry_count;
  int     util_count;
  char    summary[1001];
  int     start_line;
  int     end_line;
  char    snippet[4001];
  char    created_time[32];
  char    updated_time[32];
} sr_cluster_t;

/* ── 7. 星团成员明细 (tv_srd_clstmbr) ── */
typedef struct {
  int64_t id;
  int64_t cluster_id;
  int64_t func_id;
  char    member_role[4];  /* AN | EN | MB | UT */
  int     start_line;
  int     end_line;
  char    snippet[4001];
  char    created_time[32];
  char    updated_time[32];
} sr_cluster_member_t;

/* ── 8. 星座 / 顶层星系 (tn_sr_constel) ── */
typedef struct {
  int64_t id;
  int64_t project_id;
  char    code[33];
  int64_t anchor_id;
  char    type[4];         /* CN | GL */
  char    module_domain[65];
  int     max_level;
  int     orch_count;
  int     sub_count;
  int     entry_count;
  char    summary[1001];
  double  pos_x;
  double  pos_y;
  int     start_line;
  int     end_line;
  char    snippet[8001];
  char    created_time[32];
  char    updated_time[32];
} sr_constel_t;

/* ── 9. 星座下层星团关联 (tx_srd_constelsub) ── */
typedef struct {
  int64_t id;
  int64_t constel_id;
  int64_t cluster_id;
  char    created_time[32];
  char    updated_time[32];
} sr_constel_sub_t;

/* ── 10. 节点知识归纳卡 (tv_srd_funcknwl) ── */
typedef struct {
  int64_t id;
  int64_t func_id;
  char    summary[501];
  char    business_intent[257];
  char    side_effects[2048];
  char    domain_concepts[2048];
  char    code_hash[65];
  char    semantic_hash[65];
  char    dirty[4];        /* Y | N */
  int     start_line;
  int     end_line;
  char    snippet[8001];
  char    created_time[32];
  char    updated_time[32];
} sr_func_knowledge_t;

/* ── 本地毫秒时间戳初始化、单调 +1 主键生成器 ── */
int     sr_id_init(sqlite3* db);   /* 取 max(本地时间ms, 现有表最大ID+1) */
int64_t sr_next_id(void);          /* 每次原子递增 +1 */

/* ── 数据库与事务管理 ── */
int  sr_db_open(const char* db_path, sqlite3** out_db);
int  sr_db_init_schema(sqlite3* db);
void sr_db_close(sqlite3* db);

int sr_tx_begin(sqlite3* db);
int sr_tx_commit(sqlite3* db);
int sr_tx_rollback(sqlite3* db);

/* ── 1. sr_project (tn_sr_proj) CRUD ── */
int sr_project_create(sqlite3* db, sr_project_t* item);
int sr_project_get_by_id(sqlite3* db, int64_t id, sr_project_t* out);
int sr_project_get_by_code(sqlite3* db, const char* code, sr_project_t* out);
int sr_project_list(sqlite3* db, sr_project_t** out_items, int* out_count);
int sr_project_update(sqlite3* db, const sr_project_t* item);
int sr_project_delete(sqlite3* db, int64_t id);

/* ── 2. sr_file (tn_sr_file) CRUD ── */
int sr_file_create(sqlite3* db, sr_file_t* item);
int sr_file_get_by_id(sqlite3* db, int64_t id, sr_file_t* out);
int sr_file_get_by_path(sqlite3* db, int64_t project_id, const char* file_path, sr_file_t* out);
int sr_file_list_by_project(sqlite3* db, int64_t project_id, sr_file_t** out_items, int* out_count);
int sr_file_update(sqlite3* db, const sr_file_t* item);
int sr_file_delete(sqlite3* db, int64_t id);

/* ── 3. sr_struct (tv_srd_strct) CRUD ── */
int sr_struct_create(sqlite3* db, sr_struct_t* item);
int sr_struct_get_by_id(sqlite3* db, int64_t id, sr_struct_t* out);
int sr_struct_list_by_file(sqlite3* db, int64_t file_id, sr_struct_t** out_items, int* out_count);
int sr_struct_list_by_project(sqlite3* db, int64_t project_id, sr_struct_t** out_items, int* out_count);
int sr_struct_update(sqlite3* db, const sr_struct_t* item);
int sr_struct_delete(sqlite3* db, int64_t id);

/* ── 4. sr_func (tn_sr_func) CRUD ── */
int sr_func_create(sqlite3* db, sr_func_t* item);
int sr_func_get_by_id(sqlite3* db, int64_t id, sr_func_t* out);
int sr_func_get_by_symkey(sqlite3* db, int64_t project_id, const char* sym_key, sr_func_t* out);
int sr_func_list_by_project(sqlite3* db, int64_t project_id, sr_func_t** out_items, int* out_count);
int sr_func_update(sqlite3* db, const sr_func_t* item);
int sr_func_delete(sqlite3* db, int64_t id);

/* ── 5. sr_call_edge (tv_srd_calledge) CRUD ── */
int sr_call_edge_create(sqlite3* db, sr_call_edge_t* item);
int sr_call_edge_get_by_id(sqlite3* db, int64_t id, sr_call_edge_t* out);
int sr_call_edge_list_by_project(sqlite3* db, int64_t project_id, sr_call_edge_t** out_items, int* out_count);
int sr_call_edge_update(sqlite3* db, const sr_call_edge_t* item);
int sr_call_edge_delete(sqlite3* db, int64_t id);

/* ── 6. sr_cluster (tn_sr_clst) CRUD ── */
int sr_cluster_create(sqlite3* db, sr_cluster_t* item);
int sr_cluster_get_by_id(sqlite3* db, int64_t id, sr_cluster_t* out);
int sr_cluster_get_by_code(sqlite3* db, int64_t project_id, const char* code, sr_cluster_t* out);
int sr_cluster_list_by_project(sqlite3* db, int64_t project_id, sr_cluster_t** out_items, int* out_count);
int sr_cluster_update(sqlite3* db, const sr_cluster_t* item);
int sr_cluster_delete(sqlite3* db, int64_t id);

/* ── 7. sr_cluster_member (tv_srd_clstmbr) CRUD ── */
int sr_cluster_member_create(sqlite3* db, sr_cluster_member_t* item);
int sr_cluster_member_get_by_id(sqlite3* db, int64_t id, sr_cluster_member_t* out);
int sr_cluster_member_list_by_cluster(sqlite3* db, int64_t cluster_id, sr_cluster_member_t** out_items, int* out_count);
int sr_cluster_member_update(sqlite3* db, const sr_cluster_member_t* item);
int sr_cluster_member_delete(sqlite3* db, int64_t id);

/* ── 8. sr_constel (tn_sr_constel) CRUD ── */
int sr_constel_create(sqlite3* db, sr_constel_t* item);
int sr_constel_get_by_id(sqlite3* db, int64_t id, sr_constel_t* out);
int sr_constel_get_by_code(sqlite3* db, int64_t project_id, const char* code, sr_constel_t* out);
int sr_constel_list_by_project(sqlite3* db, int64_t project_id, sr_constel_t** out_items, int* out_count);
int sr_constel_update(sqlite3* db, const sr_constel_t* item);
int sr_constel_delete(sqlite3* db, int64_t id);

/* ── 9. sr_constel_sub (tx_srd_constelsub) CRUD ── */
int sr_constel_sub_create(sqlite3* db, sr_constel_sub_t* item);
int sr_constel_sub_get_by_id(sqlite3* db, int64_t id, sr_constel_sub_t* out);
int sr_constel_sub_list_by_constel(sqlite3* db, int64_t constel_id, sr_constel_sub_t** out_items, int* out_count);
int sr_constel_sub_list_by_project(sqlite3* db, int64_t project_id, sr_constel_sub_t** out_items, int* out_count);
int sr_constel_sub_update(sqlite3* db, const sr_constel_sub_t* item);
int sr_constel_sub_delete(sqlite3* db, int64_t id);

/* ── 10. sr_func_knowledge (tv_srd_funcknwl) CRUD ── */
int sr_func_knowledge_create(sqlite3* db, sr_func_knowledge_t* item);
int sr_func_knowledge_get_by_id(sqlite3* db, int64_t id, sr_func_knowledge_t* out);
int sr_func_knowledge_get_by_func(sqlite3* db, int64_t func_id, sr_func_knowledge_t* out);
int sr_func_knowledge_list_dirty(sqlite3* db, int64_t project_id, sr_func_knowledge_t** out_items, int* out_count);
int sr_func_knowledge_update(sqlite3* db, const sr_func_knowledge_t* item);
int sr_func_knowledge_delete(sqlite3* db, int64_t id);

#ifdef __cplusplus
}
#endif

#endif /* __SOURCEREAD_SQLITE_H__ */