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
#define _DEFAULT_SOURCE

#include "sourceread-sqlite.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdatomic.h>

/* ── 主键生成器：本地时间毫秒数初始化 + 后续原子累加 1 ── */

static _Atomic int64_t g_sr_id_seq = 0;

static int64_t
sr_now_local_ms(void)
{
  struct timespec ts;
  timespec_get(&ts, TIME_UTC);
  time_t utc_sec = ts.tv_sec;
#if defined(_WIN32)
  struct tm gt;
  gmtime_s(&gt, &utc_sec);
  time_t g_as_local = mktime(&gt);
  int64_t offset_sec = (int64_t)(utc_sec - g_as_local);
#else
  struct tm lt;
  localtime_r(&utc_sec, &lt);
  int64_t offset_sec = (int64_t)lt.tm_gmtoff;
#endif
  return ((int64_t)utc_sec + offset_sec) * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void
sr_id_raise_to(int64_t min_next)
{
  int64_t cur = atomic_load(&g_sr_id_seq);
  while (cur < min_next)
  {
    if (atomic_compare_exchange_weak(&g_sr_id_seq, &cur, min_next)) break;
  }
}

int
sr_id_init(sqlite3* db)
{
  int64_t seed = sr_now_local_ms();
  if (db)
  {
    static const char* const max_sql =
      "SELECT COALESCE(MAX(mx), 0) FROM ("
      "  SELECT COALESCE(MAX(projid), 0)       AS mx FROM tn_sr_proj"
      "  UNION ALL SELECT COALESCE(MAX(fileid), 0)       FROM tn_sr_file"
      "  UNION ALL SELECT COALESCE(MAX(strctid), 0)      FROM tn_srd_strct"
      "  UNION ALL SELECT COALESCE(MAX(funcid), 0)       FROM tn_sr_func"
      "  UNION ALL SELECT COALESCE(MAX(calledgeid), 0)   FROM tn_srd_calledge"
      "  UNION ALL SELECT COALESCE(MAX(clstid), 0)       FROM tn_sr_clst"
      "  UNION ALL SELECT COALESCE(MAX(clstmbrid), 0)    FROM tn_srd_clstmbr"
      "  UNION ALL SELECT COALESCE(MAX(constelid), 0)    FROM tn_sr_constel"
      "  UNION ALL SELECT COALESCE(MAX(constelsubid), 0) FROM tv_srd_constelsub"
      "  UNION ALL SELECT COALESCE(MAX(funcknwlid), 0)   FROM tn_srd_funcknwl"
      ");";
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(db, max_sql, -1, &st, NULL) == SQLITE_OK)
    {
      if (sqlite3_step(st) == SQLITE_ROW)
      {
        int64_t max_db = sqlite3_column_int64(st, 0);
        if (max_db >= seed) seed = max_db + 1;
      }
      sqlite3_finalize(st);
    }
  }
  sr_id_raise_to(seed);
  return SR_OK;
}

int64_t
sr_next_id(void)
{
  int64_t cur = atomic_load(&g_sr_id_seq);
  if (cur <= 0)
  {
    int64_t expected = 0;
    int64_t seed = sr_now_local_ms();
    atomic_compare_exchange_strong(&g_sr_id_seq, &expected, seed);
  }
  return atomic_fetch_add(&g_sr_id_seq, 1);
}

static int64_t
sr_resolve_insert_id(int64_t* id_field)
{
  if (*id_field <= 0)
    *id_field = sr_next_id();
  else
    sr_id_raise_to(*id_field + 1);
  return *id_field;
}

/* ── 内部通用工具 ── */

static int
sr_map_rc(int rc)
{
  if (rc == SQLITE_OK || rc == SQLITE_ROW || rc == SQLITE_DONE) return SR_OK;
  if (rc == SQLITE_CONSTRAINT || rc == SQLITE_CONSTRAINT_UNIQUE ||
      rc == SQLITE_CONSTRAINT_FOREIGNKEY || rc == SQLITE_CONSTRAINT_CHECK ||
      rc == SQLITE_CONSTRAINT_NOTNULL)
    return SR_ERR_CONSTRAINT;
  if (rc == SQLITE_NOMEM) return SR_ERR_NOMEM;
  return SR_ERR_DB;
}

static void
sr_copy_text(char* dst, size_t dst_sz, sqlite3_stmt* st, int col)
{
  if (!dst || dst_sz == 0) return;
  const unsigned char* s = sqlite3_column_text(st, col);
  if (!s) { dst[0] = '\0'; return; }
  size_t n = (size_t)sqlite3_column_bytes(st, col);
  if (n >= dst_sz) n = dst_sz - 1;
  memcpy(dst, s, n);
  dst[n] = '\0';
}

static const char*
sr_or_default(const char* s, const char* def)
{
  return (s && s[0] != '\0') ? s : def;
}

static int
sr_bind_opt_text(sqlite3_stmt* st, int idx, const char* s)
{
  if (!s || s[0] == '\0') return sqlite3_bind_null(st, idx);
  return sqlite3_bind_text(st, idx, s, -1, SQLITE_TRANSIENT);
}

static int
sr_bind_opt_id(sqlite3_stmt* st, int idx, int64_t id)
{
  if (id <= 0) return sqlite3_bind_null(st, idx);
  return sqlite3_bind_int64(st, idx, id);
}

static int
sr_grow_buf(void** buf, int* cap, size_t elem_sz)
{
  int ncap = (*cap == 0) ? 16 : (*cap * 2);
  void* n = realloc(*buf, (size_t)ncap * elem_sz);
  if (!n) return SR_ERR_NOMEM;
  *buf = n;
  *cap = ncap;
  return SR_OK;
}

static int
sr_exec_simple(sqlite3* db, const char* sql)
{
  if (!db || !sql) return SR_ERR_INVALID_ARG;
  char* errmsg = NULL;
  int rc = sqlite3_exec(db, sql, NULL, NULL, &errmsg);
  if (errmsg) sqlite3_free(errmsg);
  return sr_map_rc(rc);
}

static int
sr_delete_by_id(sqlite3* db, const char* sql, int64_t id)
{
  if (!db || id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  rc = sqlite3_step(st);
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) return sr_map_rc(rc);
  return (sqlite3_changes(db) > 0) ? SR_OK : SR_ERR_NOT_FOUND;
}

static int
sr_exec_update_stmt(sqlite3* db, sqlite3_stmt* st)
{
  int rc = sqlite3_step(st);
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) return sr_map_rc(rc);
  return (sqlite3_changes(db) > 0) ? SR_OK : SR_ERR_NOT_FOUND;
}

static int
sr_exec_insert_stmt(sqlite3_stmt* st)
{
  int rc = sqlite3_step(st);
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_OK : sr_map_rc(rc);
}

/* ── 数据库连接与 Schema 初始化（无 AUTOINCREMENT，使用显式主键） ── */

int
sr_db_open(const char* db_path, sqlite3** out_db)
{
  if (!db_path || !out_db) return SR_ERR_INVALID_ARG;
  sqlite3* db = NULL;
  int rc = sqlite3_open(db_path, &db);
  if (rc != SQLITE_OK)
  {
    if (db) sqlite3_close(db);
    return sr_map_rc(rc);
  }
  sqlite3_busy_timeout(db, 5000);
  int st = sr_exec_simple(db, "PRAGMA foreign_keys = ON;");
  if (st != SR_OK) { sqlite3_close(db); return st; }
  *out_db = db;
  return SR_OK;
}

int
sr_db_init_schema(sqlite3* db)
{
  static const char* const ddl =
    "CREATE TABLE IF NOT EXISTS tn_sr_proj ("
    "  projid   INTEGER PRIMARY KEY NOT NULL,"
    "  projcd   VARCHAR(32)  NOT NULL UNIQUE,"
    "  projnm   VARCHAR(128) NOT NULL,"
    "  rootpath VARCHAR(500) NOT NULL,"
    "  lang     VARCHAR(4)   NOT NULL DEFAULT 'C' CHECK(lang IN ('C','CPP','JV','GO','PY','TS')),"
    "  exts     VARCHAR(64),"
    "  crttm    TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  updtm    TEXT NOT NULL DEFAULT (datetime('now','localtime'))"
    ");"

    "CREATE TABLE IF NOT EXISTS tn_sr_file ("
    "  fileid   INTEGER PRIMARY KEY NOT NULL,"
    "  projid   INTEGER NOT NULL REFERENCES tn_sr_proj(projid) ON DELETE CASCADE,"
    "  filepath VARCHAR(500) NOT NULL,"
    "  domain   VARCHAR(64),"
    "  fhash    VARCHAR(64)  NOT NULL,"
    "  bytesz   INTEGER,"
    "  linecnt  INTEGER,"
    "  crttm    TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  updtm    TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  UNIQUE(projid, filepath)"
    ");"

    "CREATE TABLE IF NOT EXISTS tn_srd_strct ("
    "  strctid INTEGER PRIMARY KEY NOT NULL,"
    "  fileid  INTEGER NOT NULL REFERENCES tn_sr_file(fileid) ON DELETE CASCADE,"
    "  strctnm VARCHAR(128) NOT NULL,"
    "  srtln   INTEGER NOT NULL,"
    "  endln   INTEGER NOT NULL,"
    "  istdef  VARCHAR(1) NOT NULL DEFAULT 'N' CHECK(istdef IN ('Y','N')),"
    "  snippet TEXT,"
    "  crttm   TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  updtm   TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  UNIQUE(fileid, strctnm, srtln)"
    ");"

    "CREATE TABLE IF NOT EXISTS tn_sr_func ("
    "  funcid   INTEGER PRIMARY KEY NOT NULL,"
    "  projid   INTEGER NOT NULL REFERENCES tn_sr_proj(projid) ON DELETE CASCADE,"
    "  symkey   VARCHAR(512) NOT NULL,"
    "  fileid   INTEGER NOT NULL REFERENCES tn_sr_file(fileid) ON DELETE CASCADE,"
    "  funcnm   VARCHAR(128) NOT NULL,"
    "  srtln    INTEGER NOT NULL,"
    "  endln    INTEGER NOT NULL,"
    "  isstatic VARCHAR(1) NOT NULL DEFAULT 'N' CHECK(isstatic IN ('Y','N')),"
    "  level    INTEGER NOT NULL DEFAULT 0,"
    "  incyc    VARCHAR(1) NOT NULL DEFAULT 'N' CHECK(incyc IN ('Y','N')),"
    "  isutil   VARCHAR(1) NOT NULL DEFAULT 'N' CHECK(isutil IN ('Y','N')),"
    "  role     VARCHAR(2) NOT NULL DEFAULT 'OR' CHECK(role IN ('OR','ST','UT','CL','OB','CN','GL')),"
    "  clrcnt   INTEGER NOT NULL DEFAULT 0,"
    "  clrcntf  INTEGER NOT NULL DEFAULT 0,"
    "  clecnt   INTEGER NOT NULL DEFAULT 0,"
    "  extcnt   INTEGER NOT NULL DEFAULT 0,"
    "  clstid   INTEGER REFERENCES tn_sr_clst(clstid) ON DELETE SET NULL,"
    "  posx     REAL NOT NULL DEFAULT 0,"
    "  posy     REAL NOT NULL DEFAULT 0,"
    "  snippet  TEXT,"
    "  crttm    TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  updtm    TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  UNIQUE(projid, symkey)"
    ");"

    "CREATE TABLE IF NOT EXISTS tn_srd_calledge ("
    "  calledgeid INTEGER PRIMARY KEY NOT NULL,"
    "  projid     INTEGER NOT NULL REFERENCES tn_sr_proj(projid) ON DELETE CASCADE,"
    "  srcfuncid  INTEGER NOT NULL REFERENCES tn_sr_func(funcid) ON DELETE CASCADE,"
    "  tgtfuncid  INTEGER NOT NULL REFERENCES tn_sr_func(funcid) ON DELETE CASCADE,"
    "  edgekind   VARCHAR(2) NOT NULL DEFAULT 'DR' CHECK(edgekind IN ('DR','FP','VT','FW')),"
    "  conf       INTEGER NOT NULL DEFAULT 100,"
    "  hitcnt     INTEGER NOT NULL DEFAULT 1,"
    "  clrlns     TEXT,"
    "  srtln      INTEGER,"
    "  endln      INTEGER,"
    "  snippet    TEXT,"
    "  crttm      TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  updtm      TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  CHECK(srcfuncid <> tgtfuncid),"
    "  UNIQUE(srcfuncid, tgtfuncid, edgekind)"
    ");"

    "CREATE TABLE IF NOT EXISTS tn_sr_clst ("
    "  clstid    INTEGER PRIMARY KEY NOT NULL,"
    "  projid    INTEGER NOT NULL REFERENCES tn_sr_proj(projid) ON DELETE CASCADE,"
    "  clstcd    VARCHAR(32) NOT NULL,"
    "  ancfuncid INTEGER NOT NULL REFERENCES tn_sr_func(funcid) ON DELETE CASCADE,"
    "  clsttyp   VARCHAR(2) NOT NULL DEFAULT 'CL' CHECK(clsttyp IN ('CL','OB')),"
    "  mbrcnt    INTEGER NOT NULL DEFAULT 0,"
    "  entcnt    INTEGER NOT NULL DEFAULT 0,"
    "  utlcnt    INTEGER NOT NULL DEFAULT 0,"
    "  summary   VARCHAR(1000),"
    "  srtln     INTEGER,"
    "  endln     INTEGER,"
    "  snippet   TEXT,"
    "  crttm     TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  updtm     TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  UNIQUE(projid, clstcd)"
    ");"

    "CREATE TABLE IF NOT EXISTS tn_srd_clstmbr ("
    "  clstmbrid INTEGER PRIMARY KEY NOT NULL,"
    "  clstid    INTEGER NOT NULL REFERENCES tn_sr_clst(clstid) ON DELETE CASCADE,"
    "  funcid    INTEGER NOT NULL REFERENCES tn_sr_func(funcid) ON DELETE CASCADE,"
    "  mbrrole   VARCHAR(2) NOT NULL DEFAULT 'MB' CHECK(mbrrole IN ('AN','EN','MB','UT')),"
    "  srtln     INTEGER,"
    "  endln     INTEGER,"
    "  snippet   TEXT,"
    "  crttm     TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  updtm     TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  UNIQUE(clstid, funcid, mbrrole)"
    ");"

    "CREATE TABLE IF NOT EXISTS tn_sr_constel ("
    "  constelid  INTEGER PRIMARY KEY NOT NULL,"
    "  projid     INTEGER NOT NULL REFERENCES tn_sr_proj(projid) ON DELETE CASCADE,"
    "  constelcd  VARCHAR(32) NOT NULL,"
    "  ancfuncid  INTEGER NOT NULL REFERENCES tn_sr_func(funcid) ON DELETE CASCADE,"
    "  consteltyp VARCHAR(2) NOT NULL DEFAULT 'CN' CHECK(consteltyp IN ('CN','GL')),"
    "  domain     VARCHAR(64),"
    "  maxlvl     INTEGER NOT NULL DEFAULT 2,"
    "  orchcnt    INTEGER NOT NULL DEFAULT 0,"
    "  subcnt     INTEGER NOT NULL DEFAULT 0,"
    "  entcnt     INTEGER NOT NULL DEFAULT 0,"
    "  summary    VARCHAR(1000),"
    "  posx       REAL NOT NULL DEFAULT 0,"
    "  posy       REAL NOT NULL DEFAULT 0,"
    "  srtln      INTEGER,"
    "  endln      INTEGER,"
    "  snippet    TEXT,"
    "  crttm      TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  updtm      TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  UNIQUE(projid, constelcd)"
    ");"

    "CREATE TABLE IF NOT EXISTS tv_srd_constelsub ("
    "  constelsubid INTEGER PRIMARY KEY NOT NULL,"
    "  constelid    INTEGER NOT NULL REFERENCES tn_sr_constel(constelid) ON DELETE CASCADE,"
    "  clstid       INTEGER NOT NULL REFERENCES tn_sr_clst(clstid) ON DELETE CASCADE,"
    "  crttm        TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  updtm        TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  UNIQUE(constelid, clstid)"
    ");"

    "CREATE TABLE IF NOT EXISTS tn_srd_funcknwl ("
    "  funcknwlid INTEGER PRIMARY KEY NOT NULL,"
    "  funcid     INTEGER NOT NULL UNIQUE REFERENCES tn_sr_func(funcid) ON DELETE CASCADE,"
    "  summary    VARCHAR(500) NOT NULL,"
    "  intent     VARCHAR(256),"
    "  effects    TEXT,"
    "  concepts   TEXT,"
    "  chash      VARCHAR(64) NOT NULL,"
    "  shash      VARCHAR(64),"
    "  dirty      VARCHAR(1) NOT NULL DEFAULT 'N' CHECK(dirty IN ('Y','N')),"
    "  srtln      INTEGER,"
    "  endln      INTEGER,"
    "  snippet    TEXT,"
    "  crttm      TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
    "  updtm      TEXT NOT NULL DEFAULT (datetime('now','localtime'))"
    ");";

  int rc = sr_exec_simple(db, ddl);
  if (rc != SR_OK) return rc;
  return sr_id_init(db);
}

void
sr_db_close(sqlite3* db)
{
  if (db) sqlite3_close(db);
}

int sr_tx_begin(sqlite3* db)    { return sr_exec_simple(db, "BEGIN TRANSACTION;"); }
int sr_tx_commit(sqlite3* db)   { return sr_exec_simple(db, "COMMIT;"); }
int sr_tx_rollback(sqlite3* db) { return sr_exec_simple(db, "ROLLBACK;"); }

/* ── 1. sr_project (tn_sr_proj) ── */

static void
sr_row_to_project(sqlite3_stmt* st, sr_project_t* o)
{
  memset(o, 0, sizeof(*o));
  o->id = sqlite3_column_int64(st, 0);
  sr_copy_text(o->code, sizeof(o->code), st, 1);
  sr_copy_text(o->name, sizeof(o->name), st, 2);
  sr_copy_text(o->root_path, sizeof(o->root_path), st, 3);
  sr_copy_text(o->language, sizeof(o->language), st, 4);
  sr_copy_text(o->extensions, sizeof(o->extensions), st, 5);
  sr_copy_text(o->created_time, sizeof(o->created_time), st, 6);
  sr_copy_text(o->updated_time, sizeof(o->updated_time), st, 7);
}

int
sr_project_create(sqlite3* db, sr_project_t* item)
{
  if (!db || !item || !item->code[0] || !item->name[0] || !item->root_path[0])
    return SR_ERR_INVALID_ARG;
  int64_t id = sr_resolve_insert_id(&item->id);
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "INSERT INTO tn_sr_proj (projid,projcd,projnm,rootpath,lang,exts) VALUES (?,?,?,?,?,?)",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  sqlite3_bind_text(st, 2, item->code, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 3, item->name, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 4, item->root_path, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 5, sr_or_default(item->language, "C"), -1, SQLITE_TRANSIENT);
  sr_bind_opt_text(st, 6, item->extensions);
  return sr_exec_insert_stmt(st);
}

int
sr_project_get_by_id(sqlite3* db, int64_t id, sr_project_t* out)
{
  if (!db || !out || id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT projid,projcd,projnm,rootpath,lang,exts,crttm,updtm FROM tn_sr_proj WHERE projid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_project(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

int
sr_project_get_by_code(sqlite3* db, const char* code, sr_project_t* out)
{
  if (!db || !code || !out) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT projid,projcd,projnm,rootpath,lang,exts,crttm,updtm FROM tn_sr_proj WHERE projcd=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_text(st, 1, code, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_project(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

int
sr_project_list(sqlite3* db, sr_project_t** out_items, int* out_count)
{
  if (!db || !out_items || !out_count) return SR_ERR_INVALID_ARG;
  *out_items = NULL; *out_count = 0;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT projid,projcd,projnm,rootpath,lang,exts,crttm,updtm FROM tn_sr_proj ORDER BY projid",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);

  sr_project_t* arr = NULL;
  int cnt = 0, cap = 0;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW)
  {
    if (cnt == cap && sr_grow_buf((void**)&arr, &cap, sizeof(*arr)) != SR_OK)
    {
      free(arr); sqlite3_finalize(st); return SR_ERR_NOMEM;
    }
    sr_row_to_project(st, &arr[cnt++]);
  }
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) { free(arr); return sr_map_rc(rc); }
  *out_items = arr; *out_count = cnt;
  return SR_OK;
}

int
sr_project_update(sqlite3* db, const sr_project_t* item)
{
  if (!db || !item || item->id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "UPDATE tn_sr_proj SET projcd=?,projnm=?,rootpath=?,lang=?,exts=?,updtm=datetime('now','localtime') "
    "WHERE projid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_text(st, 1, item->code, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, item->name, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 3, item->root_path, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 4, sr_or_default(item->language, "C"), -1, SQLITE_TRANSIENT);
  sr_bind_opt_text(st, 5, item->extensions);
  sqlite3_bind_int64(st, 6, item->id);
  return sr_exec_update_stmt(db, st);
}

int sr_project_delete(sqlite3* db, int64_t id)
{ return sr_delete_by_id(db, "DELETE FROM tn_sr_proj WHERE projid=?", id); }

/* ── 2. sr_file (tn_sr_file) ── */

static void
sr_row_to_file(sqlite3_stmt* st, sr_file_t* o)
{
  memset(o, 0, sizeof(*o));
  o->id = sqlite3_column_int64(st, 0);
  o->project_id = sqlite3_column_int64(st, 1);
  sr_copy_text(o->file_path, sizeof(o->file_path), st, 2);
  sr_copy_text(o->module_domain, sizeof(o->module_domain), st, 3);
  sr_copy_text(o->content_hash, sizeof(o->content_hash), st, 4);
  o->byte_size = sqlite3_column_int(st, 5);
  o->line_count = sqlite3_column_int(st, 6);
  sr_copy_text(o->created_time, sizeof(o->created_time), st, 7);
  sr_copy_text(o->updated_time, sizeof(o->updated_time), st, 8);
}

int
sr_file_create(sqlite3* db, sr_file_t* item)
{
  if (!db || !item || item->project_id <= 0 || !item->file_path[0] || !item->content_hash[0])
    return SR_ERR_INVALID_ARG;
  int64_t id = sr_resolve_insert_id(&item->id);
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "INSERT INTO tn_sr_file (fileid,projid,filepath,domain,fhash,bytesz,linecnt) VALUES (?,?,?,?,?,?,?)",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  sqlite3_bind_int64(st, 2, item->project_id);
  sqlite3_bind_text(st, 3, item->file_path, -1, SQLITE_TRANSIENT);
  sr_bind_opt_text(st, 4, item->module_domain);
  sqlite3_bind_text(st, 5, item->content_hash, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 6, item->byte_size);
  sqlite3_bind_int(st, 7, item->line_count);
  return sr_exec_insert_stmt(st);
}

int
sr_file_get_by_id(sqlite3* db, int64_t id, sr_file_t* out)
{
  if (!db || !out || id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT fileid,projid,filepath,domain,fhash,bytesz,linecnt,crttm,updtm FROM tn_sr_file WHERE fileid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_file(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

int
sr_file_get_by_path(sqlite3* db, int64_t project_id, const char* file_path, sr_file_t* out)
{
  if (!db || !file_path || !out || project_id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT fileid,projid,filepath,domain,fhash,bytesz,linecnt,crttm,updtm FROM tn_sr_file "
    "WHERE projid=? AND filepath=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, project_id);
  sqlite3_bind_text(st, 2, file_path, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_file(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

int
sr_file_list_by_project(sqlite3* db, int64_t project_id, sr_file_t** out_items, int* out_count)
{
  if (!db || !out_items || !out_count || project_id <= 0) return SR_ERR_INVALID_ARG;
  *out_items = NULL; *out_count = 0;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT fileid,projid,filepath,domain,fhash,bytesz,linecnt,crttm,updtm FROM tn_sr_file "
    "WHERE projid=? ORDER BY filepath",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, project_id);

  sr_file_t* arr = NULL;
  int cnt = 0, cap = 0;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW)
  {
    if (cnt == cap && sr_grow_buf((void**)&arr, &cap, sizeof(*arr)) != SR_OK)
    {
      free(arr); sqlite3_finalize(st); return SR_ERR_NOMEM;
    }
    sr_row_to_file(st, &arr[cnt++]);
  }
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) { free(arr); return sr_map_rc(rc); }
  *out_items = arr; *out_count = cnt;
  return SR_OK;
}

int
sr_file_update(sqlite3* db, const sr_file_t* item)
{
  if (!db || !item || item->id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "UPDATE tn_sr_file SET projid=?,filepath=?,domain=?,fhash=?,bytesz=?,linecnt=?,"
    "updtm=datetime('now','localtime') WHERE fileid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, item->project_id);
  sqlite3_bind_text(st, 2, item->file_path, -1, SQLITE_TRANSIENT);
  sr_bind_opt_text(st, 3, item->module_domain);
  sqlite3_bind_text(st, 4, item->content_hash, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 5, item->byte_size);
  sqlite3_bind_int(st, 6, item->line_count);
  sqlite3_bind_int64(st, 7, item->id);
  return sr_exec_update_stmt(db, st);
}

int sr_file_delete(sqlite3* db, int64_t id)
{ return sr_delete_by_id(db, "DELETE FROM tn_sr_file WHERE fileid=?", id); }

/* ── 3. sr_struct (tn_srd_strct) ── */

static void
sr_row_to_struct(sqlite3_stmt* st, sr_struct_t* o)
{
  memset(o, 0, sizeof(*o));
  o->id = sqlite3_column_int64(st, 0);
  o->file_id = sqlite3_column_int64(st, 1);
  sr_copy_text(o->name, sizeof(o->name), st, 2);
  o->start_line = sqlite3_column_int(st, 3);
  o->end_line = sqlite3_column_int(st, 4);
  sr_copy_text(o->is_typedef, sizeof(o->is_typedef), st, 5);
  sr_copy_text(o->snippet, sizeof(o->snippet), st, 6);
  sr_copy_text(o->created_time, sizeof(o->created_time), st, 7);
  sr_copy_text(o->updated_time, sizeof(o->updated_time), st, 8);
}

int
sr_struct_create(sqlite3* db, sr_struct_t* item)
{
  if (!db || !item || item->file_id <= 0 || !item->name[0]) return SR_ERR_INVALID_ARG;
  int64_t id = sr_resolve_insert_id(&item->id);
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "INSERT INTO tn_srd_strct (strctid,fileid,strctnm,srtln,endln,istdef,snippet) "
    "VALUES (?,?,?,?,?,?,?)",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  sqlite3_bind_int64(st, 2, item->file_id);
  sqlite3_bind_text(st, 3, item->name, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 4, item->start_line);
  sqlite3_bind_int(st, 5, item->end_line);
  sqlite3_bind_text(st, 6, sr_or_default(item->is_typedef, "N"), -1, SQLITE_TRANSIENT);
  sr_bind_opt_text(st, 7, item->snippet);
  return sr_exec_insert_stmt(st);
}

int
sr_struct_get_by_id(sqlite3* db, int64_t id, sr_struct_t* out)
{
  if (!db || !out || id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT strctid,fileid,strctnm,srtln,endln,istdef,snippet,crttm,updtm "
    "FROM tn_srd_strct WHERE strctid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_struct(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

static int
sr_struct_list_sql(sqlite3* db, const char* sql, int64_t id, sr_struct_t** out_items, int* out_count)
{
  if (!db || !out_items || !out_count || id <= 0) return SR_ERR_INVALID_ARG;
  *out_items = NULL; *out_count = 0;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);

  sr_struct_t* arr = NULL;
  int cnt = 0, cap = 0;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW)
  {
    if (cnt == cap && sr_grow_buf((void**)&arr, &cap, sizeof(*arr)) != SR_OK)
    {
      free(arr); sqlite3_finalize(st); return SR_ERR_NOMEM;
    }
    sr_row_to_struct(st, &arr[cnt++]);
  }
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) { free(arr); return sr_map_rc(rc); }
  *out_items = arr; *out_count = cnt;
  return SR_OK;
}

int sr_struct_list_by_file(sqlite3* db, int64_t file_id, sr_struct_t** out_items, int* out_count)
{
  return sr_struct_list_sql(db,
    "SELECT strctid,fileid,strctnm,srtln,endln,istdef,snippet,crttm,updtm "
    "FROM tn_srd_strct WHERE fileid=? ORDER BY srtln", file_id, out_items, out_count);
}

int sr_struct_list_by_project(sqlite3* db, int64_t project_id, sr_struct_t** out_items, int* out_count)
{
  return sr_struct_list_sql(db,
    "SELECT s.strctid,s.fileid,s.strctnm,s.srtln,s.endln,s.istdef,s.snippet,s.crttm,s.updtm "
    "FROM tn_srd_strct s JOIN tn_sr_file f ON f.fileid=s.fileid "
    "WHERE f.projid=? ORDER BY s.fileid,s.srtln", project_id, out_items, out_count);
}

int
sr_struct_update(sqlite3* db, const sr_struct_t* item)
{
  if (!db || !item || item->id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "UPDATE tn_srd_strct SET fileid=?,strctnm=?,srtln=?,endln=?,istdef=?,snippet=?,"
    "updtm=datetime('now','localtime') WHERE strctid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, item->file_id);
  sqlite3_bind_text(st, 2, item->name, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 3, item->start_line);
  sqlite3_bind_int(st, 4, item->end_line);
  sqlite3_bind_text(st, 5, sr_or_default(item->is_typedef, "N"), -1, SQLITE_TRANSIENT);
  sr_bind_opt_text(st, 6, item->snippet);
  sqlite3_bind_int64(st, 7, item->id);
  return sr_exec_update_stmt(db, st);
}

int sr_struct_delete(sqlite3* db, int64_t id)
{ return sr_delete_by_id(db, "DELETE FROM tn_srd_strct WHERE strctid=?", id); }

/* ── 4. sr_func (tn_sr_func) ── */

static void
sr_row_to_func(sqlite3_stmt* st, sr_func_t* o)
{
  memset(o, 0, sizeof(*o));
  o->id = sqlite3_column_int64(st, 0);
  o->project_id = sqlite3_column_int64(st, 1);
  sr_copy_text(o->sym_key, sizeof(o->sym_key), st, 2);
  o->file_id = sqlite3_column_int64(st, 3);
  sr_copy_text(o->name, sizeof(o->name), st, 4);
  o->start_line = sqlite3_column_int(st, 5);
  o->end_line = sqlite3_column_int(st, 6);
  sr_copy_text(o->is_static, sizeof(o->is_static), st, 7);
  o->level = sqlite3_column_int(st, 8);
  sr_copy_text(o->in_cycle, sizeof(o->in_cycle), st, 9);
  sr_copy_text(o->is_utility, sizeof(o->is_utility), st, 10);
  sr_copy_text(o->role, sizeof(o->role), st, 11);
  o->caller_count = sqlite3_column_int(st, 12);
  o->caller_file_count = sqlite3_column_int(st, 13);
  o->callee_count = sqlite3_column_int(st, 14);
  o->ext_calls = sqlite3_column_int(st, 15);
  o->cluster_id = (sqlite3_column_type(st, 16) == SQLITE_NULL) ? 0 : sqlite3_column_int64(st, 16);
  o->pos_x = sqlite3_column_double(st, 17);
  o->pos_y = sqlite3_column_double(st, 18);
  sr_copy_text(o->snippet, sizeof(o->snippet), st, 19);
  sr_copy_text(o->created_time, sizeof(o->created_time), st, 20);
  sr_copy_text(o->updated_time, sizeof(o->updated_time), st, 21);
}

static void
sr_bind_func_fields(sqlite3_stmt* st, int idx, const sr_func_t* f)
{
  sqlite3_bind_int64(st, idx++, f->project_id);
  sqlite3_bind_text(st, idx++, f->sym_key, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, idx++, f->file_id);
  sqlite3_bind_text(st, idx++, f->name, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, idx++, f->start_line);
  sqlite3_bind_int(st, idx++, f->end_line);
  sqlite3_bind_text(st, idx++, sr_or_default(f->is_static, "N"), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, idx++, f->level);
  sqlite3_bind_text(st, idx++, sr_or_default(f->in_cycle, "N"), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, idx++, sr_or_default(f->is_utility, "N"), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, idx++, sr_or_default(f->role, "OR"), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, idx++, f->caller_count);
  sqlite3_bind_int(st, idx++, f->caller_file_count);
  sqlite3_bind_int(st, idx++, f->callee_count);
  sqlite3_bind_int(st, idx++, f->ext_calls);
  sr_bind_opt_id(st, idx++, f->cluster_id);
  sqlite3_bind_double(st, idx++, f->pos_x);
  sqlite3_bind_double(st, idx++, f->pos_y);
  sr_bind_opt_text(st, idx++, f->snippet);
}

int
sr_func_create(sqlite3* db, sr_func_t* item)
{
  if (!db || !item || item->project_id <= 0 || item->file_id <= 0 ||
      !item->sym_key[0] || !item->name[0])
    return SR_ERR_INVALID_ARG;
  int64_t id = sr_resolve_insert_id(&item->id);
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "INSERT INTO tn_sr_func (funcid,projid,symkey,fileid,funcnm,srtln,endln,isstatic,level,"
    "incyc,isutil,role,clrcnt,clrcntf,clecnt,extcnt,clstid,posx,posy,snippet) "
    "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  sr_bind_func_fields(st, 2, item);
  return sr_exec_insert_stmt(st);
}

int
sr_func_get_by_id(sqlite3* db, int64_t id, sr_func_t* out)
{
  if (!db || !out || id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT funcid,projid,symkey,fileid,funcnm,srtln,endln,isstatic,level,incyc,isutil,"
    "role,clrcnt,clrcntf,clecnt,extcnt,clstid,posx,posy,snippet,crttm,updtm "
    "FROM tn_sr_func WHERE funcid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_func(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

int
sr_func_get_by_symkey(sqlite3* db, int64_t project_id, const char* sym_key, sr_func_t* out)
{
  if (!db || !sym_key || !out || project_id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT funcid,projid,symkey,fileid,funcnm,srtln,endln,isstatic,level,incyc,isutil,"
    "role,clrcnt,clrcntf,clecnt,extcnt,clstid,posx,posy,snippet,crttm,updtm "
    "FROM tn_sr_func WHERE projid=? AND symkey=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, project_id);
  sqlite3_bind_text(st, 2, sym_key, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_func(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

int
sr_func_list_by_project(sqlite3* db, int64_t project_id, sr_func_t** out_items, int* out_count)
{
  if (!db || !out_items || !out_count || project_id <= 0) return SR_ERR_INVALID_ARG;
  *out_items = NULL; *out_count = 0;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT funcid,projid,symkey,fileid,funcnm,srtln,endln,isstatic,level,incyc,isutil,"
    "role,clrcnt,clrcntf,clecnt,extcnt,clstid,posx,posy,snippet,crttm,updtm "
    "FROM tn_sr_func WHERE projid=? ORDER BY level DESC,funcid",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, project_id);

  sr_func_t* arr = NULL;
  int cnt = 0, cap = 0;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW)
  {
    if (cnt == cap && sr_grow_buf((void**)&arr, &cap, sizeof(*arr)) != SR_OK)
    {
      free(arr); sqlite3_finalize(st); return SR_ERR_NOMEM;
    }
    sr_row_to_func(st, &arr[cnt++]);
  }
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) { free(arr); return sr_map_rc(rc); }
  *out_items = arr; *out_count = cnt;
  return SR_OK;
}

int
sr_func_update(sqlite3* db, const sr_func_t* item)
{
  if (!db || !item || item->id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "UPDATE tn_sr_func SET projid=?,symkey=?,fileid=?,funcnm=?,srtln=?,endln=?,isstatic=?,"
    "level=?,incyc=?,isutil=?,role=?,clrcnt=?,clrcntf=?,clecnt=?,extcnt=?,clstid=?,posx=?,posy=?,"
    "snippet=?,updtm=datetime('now','localtime') WHERE funcid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sr_bind_func_fields(st, 1, item);
  sqlite3_bind_int64(st, 20, item->id);
  return sr_exec_update_stmt(db, st);
}

int sr_func_delete(sqlite3* db, int64_t id)
{ return sr_delete_by_id(db, "DELETE FROM tn_sr_func WHERE funcid=?", id); }

/* ── 5. sr_call_edge (tn_srd_calledge) ── */

static void
sr_row_to_call_edge(sqlite3_stmt* st, sr_call_edge_t* o)
{
  memset(o, 0, sizeof(*o));
  o->id = sqlite3_column_int64(st, 0);
  o->project_id = sqlite3_column_int64(st, 1);
  o->source_id = sqlite3_column_int64(st, 2);
  o->target_id = sqlite3_column_int64(st, 3);
  sr_copy_text(o->edge_kind, sizeof(o->edge_kind), st, 4);
  o->confidence = sqlite3_column_int(st, 5);
  o->hit_count = sqlite3_column_int(st, 6);
  sr_copy_text(o->call_lines, sizeof(o->call_lines), st, 7);
  o->start_line = sqlite3_column_int(st, 8);
  o->end_line = sqlite3_column_int(st, 9);
  sr_copy_text(o->snippet, sizeof(o->snippet), st, 10);
  sr_copy_text(o->created_time, sizeof(o->created_time), st, 11);
  sr_copy_text(o->updated_time, sizeof(o->updated_time), st, 12);
}

static void
sr_bind_call_edge_fields(sqlite3_stmt* st, int idx, const sr_call_edge_t* e)
{
  sqlite3_bind_int64(st, idx++, e->project_id);
  sqlite3_bind_int64(st, idx++, e->source_id);
  sqlite3_bind_int64(st, idx++, e->target_id);
  sqlite3_bind_text(st, idx++, sr_or_default(e->edge_kind, "DR"), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, idx++, e->confidence > 0 ? e->confidence : 100);
  sqlite3_bind_int(st, idx++, e->hit_count > 0 ? e->hit_count : 1);
  sr_bind_opt_text(st, idx++, e->call_lines);
  sqlite3_bind_int(st, idx++, e->start_line);
  sqlite3_bind_int(st, idx++, e->end_line);
  sr_bind_opt_text(st, idx++, e->snippet);
}

int
sr_call_edge_create(sqlite3* db, sr_call_edge_t* item)
{
  if (!db || !item || item->project_id <= 0 || item->source_id <= 0 || item->target_id <= 0 ||
      item->source_id == item->target_id)
    return SR_ERR_INVALID_ARG;
  int64_t id = sr_resolve_insert_id(&item->id);
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "INSERT INTO tn_srd_calledge (calledgeid,projid,srcfuncid,tgtfuncid,edgekind,conf,hitcnt,"
    "clrlns,srtln,endln,snippet) VALUES (?,?,?,?,?,?,?,?,?,?,?)",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  sr_bind_call_edge_fields(st, 2, item);
  return sr_exec_insert_stmt(st);
}

int
sr_call_edge_get_by_id(sqlite3* db, int64_t id, sr_call_edge_t* out)
{
  if (!db || !out || id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT calledgeid,projid,srcfuncid,tgtfuncid,edgekind,conf,hitcnt,clrlns,srtln,endln,"
    "snippet,crttm,updtm FROM tn_srd_calledge WHERE calledgeid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_call_edge(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

int
sr_call_edge_list_by_project(sqlite3* db, int64_t project_id, sr_call_edge_t** out_items, int* out_count)
{
  if (!db || !out_items || !out_count || project_id <= 0) return SR_ERR_INVALID_ARG;
  *out_items = NULL; *out_count = 0;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT calledgeid,projid,srcfuncid,tgtfuncid,edgekind,conf,hitcnt,clrlns,srtln,endln,"
    "snippet,crttm,updtm FROM tn_srd_calledge WHERE projid=? ORDER BY calledgeid",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, project_id);

  sr_call_edge_t* arr = NULL;
  int cnt = 0, cap = 0;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW)
  {
    if (cnt == cap && sr_grow_buf((void**)&arr, &cap, sizeof(*arr)) != SR_OK)
    {
      free(arr); sqlite3_finalize(st); return SR_ERR_NOMEM;
    }
    sr_row_to_call_edge(st, &arr[cnt++]);
  }
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) { free(arr); return sr_map_rc(rc); }
  *out_items = arr; *out_count = cnt;
  return SR_OK;
}

int
sr_call_edge_update(sqlite3* db, const sr_call_edge_t* item)
{
  if (!db || !item || item->id <= 0 || item->source_id == item->target_id)
    return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "UPDATE tn_srd_calledge SET projid=?,srcfuncid=?,tgtfuncid=?,edgekind=?,conf=?,hitcnt=?,"
    "clrlns=?,srtln=?,endln=?,snippet=?,updtm=datetime('now','localtime') WHERE calledgeid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sr_bind_call_edge_fields(st, 1, item);
  sqlite3_bind_int64(st, 11, item->id);
  return sr_exec_update_stmt(db, st);
}

int sr_call_edge_delete(sqlite3* db, int64_t id)
{ return sr_delete_by_id(db, "DELETE FROM tn_srd_calledge WHERE calledgeid=?", id); }

/* ── 6. sr_cluster (tn_sr_clst) ── */

static void
sr_row_to_cluster(sqlite3_stmt* st, sr_cluster_t* o)
{
  memset(o, 0, sizeof(*o));
  o->id = sqlite3_column_int64(st, 0);
  o->project_id = sqlite3_column_int64(st, 1);
  sr_copy_text(o->code, sizeof(o->code), st, 2);
  o->anchor_id = sqlite3_column_int64(st, 3);
  sr_copy_text(o->type, sizeof(o->type), st, 4);
  o->member_count = sqlite3_column_int(st, 5);
  o->entry_count = sqlite3_column_int(st, 6);
  o->util_count = sqlite3_column_int(st, 7);
  sr_copy_text(o->summary, sizeof(o->summary), st, 8);
  o->start_line = sqlite3_column_int(st, 9);
  o->end_line = sqlite3_column_int(st, 10);
  sr_copy_text(o->snippet, sizeof(o->snippet), st, 11);
  sr_copy_text(o->created_time, sizeof(o->created_time), st, 12);
  sr_copy_text(o->updated_time, sizeof(o->updated_time), st, 13);
}

static void
sr_bind_cluster_fields(sqlite3_stmt* st, int idx, const sr_cluster_t* c)
{
  sqlite3_bind_int64(st, idx++, c->project_id);
  sqlite3_bind_text(st, idx++, c->code, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, idx++, c->anchor_id);
  sqlite3_bind_text(st, idx++, sr_or_default(c->type, "CL"), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, idx++, c->member_count);
  sqlite3_bind_int(st, idx++, c->entry_count);
  sqlite3_bind_int(st, idx++, c->util_count);
  sr_bind_opt_text(st, idx++, c->summary);
  sqlite3_bind_int(st, idx++, c->start_line);
  sqlite3_bind_int(st, idx++, c->end_line);
  sr_bind_opt_text(st, idx++, c->snippet);
}

int
sr_cluster_create(sqlite3* db, sr_cluster_t* item)
{
  if (!db || !item || item->project_id <= 0 || !item->code[0] || item->anchor_id <= 0)
    return SR_ERR_INVALID_ARG;
  int64_t id = sr_resolve_insert_id(&item->id);
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "INSERT INTO tn_sr_clst (clstid,projid,clstcd,ancfuncid,clsttyp,mbrcnt,entcnt,utlcnt,"
    "summary,srtln,endln,snippet) VALUES (?,?,?,?,?,?,?,?,?,?,?,?)",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  sr_bind_cluster_fields(st, 2, item);
  return sr_exec_insert_stmt(st);
}

int
sr_cluster_get_by_id(sqlite3* db, int64_t id, sr_cluster_t* out)
{
  if (!db || !out || id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT clstid,projid,clstcd,ancfuncid,clsttyp,mbrcnt,entcnt,utlcnt,summary,srtln,endln,"
    "snippet,crttm,updtm FROM tn_sr_clst WHERE clstid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_cluster(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

int
sr_cluster_get_by_code(sqlite3* db, int64_t project_id, const char* code, sr_cluster_t* out)
{
  if (!db || !code || !out || project_id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT clstid,projid,clstcd,ancfuncid,clsttyp,mbrcnt,entcnt,utlcnt,summary,srtln,endln,"
    "snippet,crttm,updtm FROM tn_sr_clst WHERE projid=? AND clstcd=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, project_id);
  sqlite3_bind_text(st, 2, code, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_cluster(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

int
sr_cluster_list_by_project(sqlite3* db, int64_t project_id, sr_cluster_t** out_items, int* out_count)
{
  if (!db || !out_items || !out_count || project_id <= 0) return SR_ERR_INVALID_ARG;
  *out_items = NULL; *out_count = 0;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT clstid,projid,clstcd,ancfuncid,clsttyp,mbrcnt,entcnt,utlcnt,summary,srtln,endln,"
    "snippet,crttm,updtm FROM tn_sr_clst WHERE projid=? ORDER BY mbrcnt DESC,clstid",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, project_id);

  sr_cluster_t* arr = NULL;
  int cnt = 0, cap = 0;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW)
  {
    if (cnt == cap && sr_grow_buf((void**)&arr, &cap, sizeof(*arr)) != SR_OK)
    {
      free(arr); sqlite3_finalize(st); return SR_ERR_NOMEM;
    }
    sr_row_to_cluster(st, &arr[cnt++]);
  }
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) { free(arr); return sr_map_rc(rc); }
  *out_items = arr; *out_count = cnt;
  return SR_OK;
}

int
sr_cluster_update(sqlite3* db, const sr_cluster_t* item)
{
  if (!db || !item || item->id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "UPDATE tn_sr_clst SET projid=?,clstcd=?,ancfuncid=?,clsttyp=?,mbrcnt=?,entcnt=?,utlcnt=?,"
    "summary=?,srtln=?,endln=?,snippet=?,updtm=datetime('now','localtime') WHERE clstid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sr_bind_cluster_fields(st, 1, item);
  sqlite3_bind_int64(st, 12, item->id);
  return sr_exec_update_stmt(db, st);
}

int sr_cluster_delete(sqlite3* db, int64_t id)
{ return sr_delete_by_id(db, "DELETE FROM tn_sr_clst WHERE clstid=?", id); }

/* ── 7. sr_cluster_member (tn_srd_clstmbr) ── */

static void
sr_row_to_cluster_member(sqlite3_stmt* st, sr_cluster_member_t* o)
{
  memset(o, 0, sizeof(*o));
  o->id = sqlite3_column_int64(st, 0);
  o->cluster_id = sqlite3_column_int64(st, 1);
  o->func_id = sqlite3_column_int64(st, 2);
  sr_copy_text(o->member_role, sizeof(o->member_role), st, 3);
  o->start_line = sqlite3_column_int(st, 4);
  o->end_line = sqlite3_column_int(st, 5);
  sr_copy_text(o->snippet, sizeof(o->snippet), st, 6);
  sr_copy_text(o->created_time, sizeof(o->created_time), st, 7);
  sr_copy_text(o->updated_time, sizeof(o->updated_time), st, 8);
}

int
sr_cluster_member_create(sqlite3* db, sr_cluster_member_t* item)
{
  if (!db || !item || item->cluster_id <= 0 || item->func_id <= 0) return SR_ERR_INVALID_ARG;
  int64_t id = sr_resolve_insert_id(&item->id);
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "INSERT INTO tn_srd_clstmbr (clstmbrid,clstid,funcid,mbrrole,srtln,endln,snippet) "
    "VALUES (?,?,?,?,?,?,?)",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  sqlite3_bind_int64(st, 2, item->cluster_id);
  sqlite3_bind_int64(st, 3, item->func_id);
  sqlite3_bind_text(st, 4, sr_or_default(item->member_role, "MB"), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 5, item->start_line);
  sqlite3_bind_int(st, 6, item->end_line);
  sr_bind_opt_text(st, 7, item->snippet);
  return sr_exec_insert_stmt(st);
}

int
sr_cluster_member_get_by_id(sqlite3* db, int64_t id, sr_cluster_member_t* out)
{
  if (!db || !out || id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT clstmbrid,clstid,funcid,mbrrole,srtln,endln,snippet,crttm,updtm "
    "FROM tn_srd_clstmbr WHERE clstmbrid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_cluster_member(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

int
sr_cluster_member_list_by_cluster(sqlite3* db, int64_t cluster_id,
                                  sr_cluster_member_t** out_items, int* out_count)
{
  if (!db || !out_items || !out_count || cluster_id <= 0) return SR_ERR_INVALID_ARG;
  *out_items = NULL; *out_count = 0;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT clstmbrid,clstid,funcid,mbrrole,srtln,endln,snippet,crttm,updtm "
    "FROM tn_srd_clstmbr WHERE clstid=? ORDER BY clstmbrid",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, cluster_id);

  sr_cluster_member_t* arr = NULL;
  int cnt = 0, cap = 0;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW)
  {
    if (cnt == cap && sr_grow_buf((void**)&arr, &cap, sizeof(*arr)) != SR_OK)
    {
      free(arr); sqlite3_finalize(st); return SR_ERR_NOMEM;
    }
    sr_row_to_cluster_member(st, &arr[cnt++]);
  }
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) { free(arr); return sr_map_rc(rc); }
  *out_items = arr; *out_count = cnt;
  return SR_OK;
}

int
sr_cluster_member_update(sqlite3* db, const sr_cluster_member_t* item)
{
  if (!db || !item || item->id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "UPDATE tn_srd_clstmbr SET clstid=?,funcid=?,mbrrole=?,srtln=?,endln=?,snippet=?,"
    "updtm=datetime('now','localtime') WHERE clstmbrid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, item->cluster_id);
  sqlite3_bind_int64(st, 2, item->func_id);
  sqlite3_bind_text(st, 3, sr_or_default(item->member_role, "MB"), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 4, item->start_line);
  sqlite3_bind_int(st, 5, item->end_line);
  sr_bind_opt_text(st, 6, item->snippet);
  sqlite3_bind_int64(st, 7, item->id);
  return sr_exec_update_stmt(db, st);
}

int sr_cluster_member_delete(sqlite3* db, int64_t id)
{ return sr_delete_by_id(db, "DELETE FROM tn_srd_clstmbr WHERE clstmbrid=?", id); }

/* ── 8. sr_constel (tn_sr_constel) ── */

static void
sr_row_to_constel(sqlite3_stmt* st, sr_constel_t* o)
{
  memset(o, 0, sizeof(*o));
  o->id = sqlite3_column_int64(st, 0);
  o->project_id = sqlite3_column_int64(st, 1);
  sr_copy_text(o->code, sizeof(o->code), st, 2);
  o->anchor_id = sqlite3_column_int64(st, 3);
  sr_copy_text(o->type, sizeof(o->type), st, 4);
  sr_copy_text(o->module_domain, sizeof(o->module_domain), st, 5);
  o->max_level = sqlite3_column_int(st, 6);
  o->orch_count = sqlite3_column_int(st, 7);
  o->sub_count = sqlite3_column_int(st, 8);
  o->entry_count = sqlite3_column_int(st, 9);
  sr_copy_text(o->summary, sizeof(o->summary), st, 10);
  o->pos_x = sqlite3_column_double(st, 11);
  o->pos_y = sqlite3_column_double(st, 12);
  o->start_line = sqlite3_column_int(st, 13);
  o->end_line = sqlite3_column_int(st, 14);
  sr_copy_text(o->snippet, sizeof(o->snippet), st, 15);
  sr_copy_text(o->created_time, sizeof(o->created_time), st, 16);
  sr_copy_text(o->updated_time, sizeof(o->updated_time), st, 17);
}

static void
sr_bind_constel_fields(sqlite3_stmt* st, int idx, const sr_constel_t* c)
{
  sqlite3_bind_int64(st, idx++, c->project_id);
  sqlite3_bind_text(st, idx++, c->code, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, idx++, c->anchor_id);
  sqlite3_bind_text(st, idx++, sr_or_default(c->type, "CN"), -1, SQLITE_TRANSIENT);
  sr_bind_opt_text(st, idx++, c->module_domain);
  sqlite3_bind_int(st, idx++, c->max_level > 0 ? c->max_level : 2);
  sqlite3_bind_int(st, idx++, c->orch_count);
  sqlite3_bind_int(st, idx++, c->sub_count);
  sqlite3_bind_int(st, idx++, c->entry_count);
  sr_bind_opt_text(st, idx++, c->summary);
  sqlite3_bind_double(st, idx++, c->pos_x);
  sqlite3_bind_double(st, idx++, c->pos_y);
  sqlite3_bind_int(st, idx++, c->start_line);
  sqlite3_bind_int(st, idx++, c->end_line);
  sr_bind_opt_text(st, idx++, c->snippet);
}

int
sr_constel_create(sqlite3* db, sr_constel_t* item)
{
  if (!db || !item || item->project_id <= 0 || !item->code[0] || item->anchor_id <= 0)
    return SR_ERR_INVALID_ARG;
  int64_t id = sr_resolve_insert_id(&item->id);
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "INSERT INTO tn_sr_constel (constelid,projid,constelcd,ancfuncid,consteltyp,domain,maxlvl,"
    "orchcnt,subcnt,entcnt,summary,posx,posy,srtln,endln,snippet) "
    "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  sr_bind_constel_fields(st, 2, item);
  return sr_exec_insert_stmt(st);
}

int
sr_constel_get_by_id(sqlite3* db, int64_t id, sr_constel_t* out)
{
  if (!db || !out || id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT constelid,projid,constelcd,ancfuncid,consteltyp,domain,maxlvl,orchcnt,subcnt,"
    "entcnt,summary,posx,posy,srtln,endln,snippet,crttm,updtm FROM tn_sr_constel WHERE constelid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_constel(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

int
sr_constel_get_by_code(sqlite3* db, int64_t project_id, const char* code, sr_constel_t* out)
{
  if (!db || !code || !out || project_id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT constelid,projid,constelcd,ancfuncid,consteltyp,domain,maxlvl,orchcnt,subcnt,"
    "entcnt,summary,posx,posy,srtln,endln,snippet,crttm,updtm FROM tn_sr_constel "
    "WHERE projid=? AND constelcd=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, project_id);
  sqlite3_bind_text(st, 2, code, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_constel(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

int
sr_constel_list_by_project(sqlite3* db, int64_t project_id, sr_constel_t** out_items, int* out_count)
{
  if (!db || !out_items || !out_count || project_id <= 0) return SR_ERR_INVALID_ARG;
  *out_items = NULL; *out_count = 0;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT constelid,projid,constelcd,ancfuncid,consteltyp,domain,maxlvl,orchcnt,subcnt,"
    "entcnt,summary,posx,posy,srtln,endln,snippet,crttm,updtm FROM tn_sr_constel "
    "WHERE projid=? ORDER BY maxlvl DESC,subcnt DESC,constelid",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, project_id);

  sr_constel_t* arr = NULL;
  int cnt = 0, cap = 0;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW)
  {
    if (cnt == cap && sr_grow_buf((void**)&arr, &cap, sizeof(*arr)) != SR_OK)
    {
      free(arr); sqlite3_finalize(st); return SR_ERR_NOMEM;
    }
    sr_row_to_constel(st, &arr[cnt++]);
  }
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) { free(arr); return sr_map_rc(rc); }
  *out_items = arr; *out_count = cnt;
  return SR_OK;
}

int
sr_constel_update(sqlite3* db, const sr_constel_t* item)
{
  if (!db || !item || item->id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "UPDATE tn_sr_constel SET projid=?,constelcd=?,ancfuncid=?,consteltyp=?,domain=?,maxlvl=?,"
    "orchcnt=?,subcnt=?,entcnt=?,summary=?,posx=?,posy=?,srtln=?,endln=?,snippet=?,"
    "updtm=datetime('now','localtime') WHERE constelid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sr_bind_constel_fields(st, 1, item);
  sqlite3_bind_int64(st, 16, item->id);
  return sr_exec_update_stmt(db, st);
}

int sr_constel_delete(sqlite3* db, int64_t id)
{ return sr_delete_by_id(db, "DELETE FROM tn_sr_constel WHERE constelid=?", id); }

/* ── 9. sr_constel_sub (tv_srd_constelsub) ── */

static void
sr_row_to_constel_sub(sqlite3_stmt* st, sr_constel_sub_t* o)
{
  memset(o, 0, sizeof(*o));
  o->id = sqlite3_column_int64(st, 0);
  o->constel_id = sqlite3_column_int64(st, 1);
  o->cluster_id = sqlite3_column_int64(st, 2);
  sr_copy_text(o->created_time, sizeof(o->created_time), st, 3);
  sr_copy_text(o->updated_time, sizeof(o->updated_time), st, 4);
}

int
sr_constel_sub_create(sqlite3* db, sr_constel_sub_t* item)
{
  if (!db || !item || item->constel_id <= 0 || item->cluster_id <= 0) return SR_ERR_INVALID_ARG;
  int64_t id = sr_resolve_insert_id(&item->id);
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "INSERT INTO tv_srd_constelsub (constelsubid,constelid,clstid) VALUES (?,?,?)",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  sqlite3_bind_int64(st, 2, item->constel_id);
  sqlite3_bind_int64(st, 3, item->cluster_id);
  return sr_exec_insert_stmt(st);
}

int
sr_constel_sub_get_by_id(sqlite3* db, int64_t id, sr_constel_sub_t* out)
{
  if (!db || !out || id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT constelsubid,constelid,clstid,crttm,updtm FROM tv_srd_constelsub WHERE constelsubid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_constel_sub(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

static int
sr_constel_sub_list_sql(sqlite3* db, const char* sql, int64_t id,
                        sr_constel_sub_t** out_items, int* out_count)
{
  if (!db || !out_items || !out_count || id <= 0) return SR_ERR_INVALID_ARG;
  *out_items = NULL; *out_count = 0;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);

  sr_constel_sub_t* arr = NULL;
  int cnt = 0, cap = 0;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW)
  {
    if (cnt == cap && sr_grow_buf((void**)&arr, &cap, sizeof(*arr)) != SR_OK)
    {
      free(arr); sqlite3_finalize(st); return SR_ERR_NOMEM;
    }
    sr_row_to_constel_sub(st, &arr[cnt++]);
  }
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) { free(arr); return sr_map_rc(rc); }
  *out_items = arr; *out_count = cnt;
  return SR_OK;
}

int sr_constel_sub_list_by_constel(sqlite3* db, int64_t constel_id,
                                   sr_constel_sub_t** out_items, int* out_count)
{
  return sr_constel_sub_list_sql(db,
    "SELECT constelsubid,constelid,clstid,crttm,updtm FROM tv_srd_constelsub "
    "WHERE constelid=? ORDER BY constelsubid", constel_id, out_items, out_count);
}

int sr_constel_sub_list_by_project(sqlite3* db, int64_t project_id,
                                   sr_constel_sub_t** out_items, int* out_count)
{
  return sr_constel_sub_list_sql(db,
    "SELECT x.constelsubid,x.constelid,x.clstid,x.crttm,x.updtm "
    "FROM tv_srd_constelsub x JOIN tn_sr_constel c ON c.constelid=x.constelid "
    "WHERE c.projid=? ORDER BY x.constelsubid", project_id, out_items, out_count);
}

int
sr_constel_sub_update(sqlite3* db, const sr_constel_sub_t* item)
{
  if (!db || !item || item->id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "UPDATE tv_srd_constelsub SET constelid=?,clstid=?,updtm=datetime('now','localtime') "
    "WHERE constelsubid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, item->constel_id);
  sqlite3_bind_int64(st, 2, item->cluster_id);
  sqlite3_bind_int64(st, 3, item->id);
  return sr_exec_update_stmt(db, st);
}

int sr_constel_sub_delete(sqlite3* db, int64_t id)
{ return sr_delete_by_id(db, "DELETE FROM tv_srd_constelsub WHERE constelsubid=?", id); }

/* ── 10. sr_func_knowledge (tn_srd_funcknwl) ── */

static void
sr_row_to_knowledge(sqlite3_stmt* st, sr_func_knowledge_t* o)
{
  memset(o, 0, sizeof(*o));
  o->id = sqlite3_column_int64(st, 0);
  o->func_id = sqlite3_column_int64(st, 1);
  sr_copy_text(o->summary, sizeof(o->summary), st, 2);
  sr_copy_text(o->business_intent, sizeof(o->business_intent), st, 3);
  sr_copy_text(o->side_effects, sizeof(o->side_effects), st, 4);
  sr_copy_text(o->domain_concepts, sizeof(o->domain_concepts), st, 5);
  sr_copy_text(o->code_hash, sizeof(o->code_hash), st, 6);
  sr_copy_text(o->semantic_hash, sizeof(o->semantic_hash), st, 7);
  sr_copy_text(o->dirty, sizeof(o->dirty), st, 8);
  o->start_line = sqlite3_column_int(st, 9);
  o->end_line = sqlite3_column_int(st, 10);
  sr_copy_text(o->snippet, sizeof(o->snippet), st, 11);
  sr_copy_text(o->created_time, sizeof(o->created_time), st, 12);
  sr_copy_text(o->updated_time, sizeof(o->updated_time), st, 13);
}

static void
sr_bind_knowledge_fields(sqlite3_stmt* st, int idx, const sr_func_knowledge_t* k)
{
  sqlite3_bind_int64(st, idx++, k->func_id);
  sqlite3_bind_text(st, idx++, k->summary, -1, SQLITE_TRANSIENT);
  sr_bind_opt_text(st, idx++, k->business_intent);
  sr_bind_opt_text(st, idx++, k->side_effects);
  sr_bind_opt_text(st, idx++, k->domain_concepts);
  sqlite3_bind_text(st, idx++, k->code_hash, -1, SQLITE_TRANSIENT);
  sr_bind_opt_text(st, idx++, k->semantic_hash);
  sqlite3_bind_text(st, idx++, sr_or_default(k->dirty, "N"), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, idx++, k->start_line);
  sqlite3_bind_int(st, idx++, k->end_line);
  sr_bind_opt_text(st, idx++, k->snippet);
}

int
sr_func_knowledge_create(sqlite3* db, sr_func_knowledge_t* item)
{
  if (!db || !item || item->func_id <= 0 || !item->summary[0] || !item->code_hash[0])
    return SR_ERR_INVALID_ARG;
  int64_t id = sr_resolve_insert_id(&item->id);
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "INSERT INTO tn_srd_funcknwl (funcknwlid,funcid,summary,intent,effects,concepts,chash,shash,"
    "dirty,srtln,endln,snippet) VALUES (?,?,?,?,?,?,?,?,?,?,?,?)",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  sr_bind_knowledge_fields(st, 2, item);
  return sr_exec_insert_stmt(st);
}

int
sr_func_knowledge_get_by_id(sqlite3* db, int64_t id, sr_func_knowledge_t* out)
{
  if (!db || !out || id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT funcknwlid,funcid,summary,intent,effects,concepts,chash,shash,dirty,srtln,endln,"
    "snippet,crttm,updtm FROM tn_srd_funcknwl WHERE funcknwlid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, id);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_knowledge(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

int
sr_func_knowledge_get_by_func(sqlite3* db, int64_t func_id, sr_func_knowledge_t* out)
{
  if (!db || !out || func_id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT funcknwlid,funcid,summary,intent,effects,concepts,chash,shash,dirty,srtln,endln,"
    "snippet,crttm,updtm FROM tn_srd_funcknwl WHERE funcid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, func_id);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) { sr_row_to_knowledge(st, out); sqlite3_finalize(st); return SR_OK; }
  sqlite3_finalize(st);
  return (rc == SQLITE_DONE) ? SR_ERR_NOT_FOUND : sr_map_rc(rc);
}

int
sr_func_knowledge_list_dirty(sqlite3* db, int64_t project_id,
                             sr_func_knowledge_t** out_items, int* out_count)
{
  if (!db || !out_items || !out_count || project_id <= 0) return SR_ERR_INVALID_ARG;
  *out_items = NULL; *out_count = 0;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT k.funcknwlid,k.funcid,k.summary,k.intent,k.effects,k.concepts,k.chash,k.shash,"
    "k.dirty,k.srtln,k.endln,k.snippet,k.crttm,k.updtm FROM tn_srd_funcknwl k "
    "JOIN tn_sr_func fn ON fn.funcid=k.funcid "
    "WHERE fn.projid=? AND k.dirty='Y' ORDER BY k.funcknwlid",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sqlite3_bind_int64(st, 1, project_id);

  sr_func_knowledge_t* arr = NULL;
  int cnt = 0, cap = 0;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW)
  {
    if (cnt == cap && sr_grow_buf((void**)&arr, &cap, sizeof(*arr)) != SR_OK)
    {
      free(arr); sqlite3_finalize(st); return SR_ERR_NOMEM;
    }
    sr_row_to_knowledge(st, &arr[cnt++]);
  }
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) { free(arr); return sr_map_rc(rc); }
  *out_items = arr; *out_count = cnt;
  return SR_OK;
}

int
sr_func_knowledge_update(sqlite3* db, const sr_func_knowledge_t* item)
{
  if (!db || !item || item->id <= 0) return SR_ERR_INVALID_ARG;
  sqlite3_stmt* st = NULL;
  int rc = sqlite3_prepare_v2(db,
    "UPDATE tn_srd_funcknwl SET funcid=?,summary=?,intent=?,effects=?,concepts=?,chash=?,"
    "shash=?,dirty=?,srtln=?,endln=?,snippet=?,updtm=datetime('now','localtime') "
    "WHERE funcknwlid=?",
    -1, &st, NULL);
  if (rc != SQLITE_OK) return sr_map_rc(rc);
  sr_bind_knowledge_fields(st, 1, item);
  sqlite3_bind_int64(st, 12, item->id);
  return sr_exec_update_stmt(db, st);
}

int sr_func_knowledge_delete(sqlite3* db, int64_t id)
{ return sr_delete_by_id(db, "DELETE FROM tn_srd_funcknwl WHERE funcknwlid=?", id); }