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

/* 声明 tree-sitter-sql 的语法解析接口 */
const TSLanguage* tree_sitter_sql(void);

/*!
** 辅助函数：根据节点在源码中的字节偏移截取字符串
*/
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

/*!
** 递归查找 AST 中代表表名的标识符
** 兼容 tree-sitter-sql 常见的 table_name / table_reference / relation / identifier 结构
*/
static char*
sr_find_table_identifier(TSNode node, const char* source_code)
{
  if (ts_node_is_null(node)) return NULL;

  const char* type = ts_node_type(node);

  /* 命中叶子标识符 */
  if (strcmp(type, "identifier") == 0 || strcmp(type, "field_identifier") == 0)
  {
    return sr_copy_node_text(node, source_code);
  }

  uint32_t child_count = ts_node_child_count(node);
  for (uint32_t i = 0; i < child_count; i++)
  {
    TSNode child = ts_node_child(node, i);
    const char* ctype = ts_node_type(child);

    /* 优先深入常见的表引用包装节点 */
    if (strcmp(ctype, "table_reference") == 0 ||
        strcmp(ctype, "table_name") == 0 ||
        strcmp(ctype, "relation") == 0 ||
        strcmp(ctype, "object_reference") == 0 ||
        strcmp(ctype, "from_clause") == 0 ||
        strcmp(ctype, "identifier") == 0)
    {
      char* res = sr_find_table_identifier(child, source_code);
      if (res) return res;
    }
  }

  return NULL;
}

/*!
** 从 SELECT 语句中提取 "表名.select"
*/
static char*
sr_sql_select_name(TSNode node, const char* source_code)
{
  if (ts_node_is_null(node) || !source_code) return NULL;

  const char* type = ts_node_type(node);
  if (strstr(type, "select") == NULL) return NULL;

  /* 查找 FROM 子句中的表名 */
  char* table_name = NULL;
  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++)
  {
    TSNode child = ts_node_child(node, i);
    const char* ctype = ts_node_type(child);
    if (strstr(ctype, "from") != NULL)
    {
      table_name = sr_find_table_identifier(child, source_code);
      if (table_name) break;
    }
  }

  /* 如果 SELECT 没有 FROM 子句 (如 SELECT 1;)，标记为 dual */
  if (!table_name)
  {
    table_name = strdup("dual");
  }

  /* 拼接为 "table.select" */
  size_t full_len = strlen(table_name) + strlen(".select") + 1;
  char* full_key = (char*)malloc(full_len);
  if (full_key)
  {
    snprintf(full_key, full_len, "%s.select", table_name);
  }
  free(table_name);
  return full_key;
}

/*!
** 从 INSERT / UPDATE / DELETE 语句中提取 "表名.操作"
** 例如: "users.insert", "orders.update", "logs.delete"
*/
static char*
sr_sql_other_name(TSNode node, const char* source_code)
{
  if (ts_node_is_null(node) || !source_code) return NULL;

  const char* type = ts_node_type(node);
  const char* op = "other";

  if (strstr(type, "insert") != NULL)      op = "insert";
  else if (strstr(type, "update") != NULL) op = "update";
  else if (strstr(type, "delete") != NULL) op = "delete";
  else return NULL;

  /* 递归查找受影响的目标表名 */
  char* table_name = sr_find_table_identifier(node, source_code);
  if (!table_name)
  {
    table_name = strdup("unknown_table");
  }

  /* 拼接为 "table_name.op" */
  size_t full_len = strlen(table_name) + 1 + strlen(op) + 1;
  char* full_key = (char*)malloc(full_len);
  if (full_key)
  {
    snprintf(full_key, full_len, "%s.%s", table_name, op);
  }
  free(table_name);
  return full_key;
}

static const char* const usages[] = 
{
  "sourceread4sql [options]",
  NULL,
};

int main(int argc, char *argv[]) 
{
  char* proj = NULL;
  char* type = NULL;
  char* ext = NULL;
  char* index_file = NULL;
  char* data_file = NULL;

  struct argparse_option options[] = {
    OPT_HELP(),
    OPT_STRING('p', "project", &proj, "input project path", NULL, 0, 0),
    OPT_STRING('x', "extension", &ext, "file extension (default: .sql)", NULL, 0, 0),
    OPT_STRING('t', "type", &type, "index target type (select | other)", NULL, 0, 0),
    OPT_STRING('i', "index_file", &index_file, "output index file", NULL, 0, 0),
    OPT_STRING('d', "data_file", &data_file, "output data file", NULL, 0, 0),
    OPT_END(),
  };

  struct argparse argparse;
  argparse_init(&argparse, options, usages, 0);
  argparse_describe(&argparse, "\nBuild AST symbol index for SQL (Select / Other DML).", NULL);
  
  argc = argparse_parse(&argparse, argc, (const char**) argv);
  if (proj == NULL) 
  {
    argparse_usage(&argparse);
    return 1;
  }

  if (ext == NULL) ext = ".sql";
  if (type == NULL) type = "select";

  bool is_select = (strcmp(type, "select") == 0);
  bool is_other = (strcmp(type, "other") == 0 || strcmp(type, "dml") == 0);

  /* 智能默认输出文件名 */
  if (index_file == NULL)
    index_file = is_select ? "select.sri" : "other.sri";
  if (data_file == NULL)
    data_file = is_select ? "select.srd" : "other.srd";

  TSParser* parser = ts_parser_new();
  if (!ts_parser_set_language(parser, tree_sitter_sql())) {
    fprintf(stderr, "Error loading SQL grammar.\n");
    ts_parser_delete(parser);
    return 1;
  }

  if (is_select)
  {
    printf("[*] Building SQL SELECT Index...\n");
    sr_build_index(parser, 
                    index_file, 
                    data_file, 
                    proj, 
                    ext, 
                    "select_statement", 
                    sr_sql_select_name);
    printf("Successfully built SQL SELECT index: %s, %s\n", index_file, data_file);
  }
  else if (is_other)
  {
    printf("[*] Building SQL OTHER (INSERT/UPDATE/DELETE) Index...\n");
    /* 传入逗号分隔的多节点类型 */
    sr_build_index(parser, 
                    index_file, 
                    data_file, 
                    proj, 
                    ext, 
                    "insert_statement,update_statement,delete_statement", 
                    sr_sql_other_name);
    printf("Successfully built SQL OTHER index: %s, %s\n", index_file, data_file);
  }
  else
  {
    fprintf(stderr, "Unsupported type: '%s'. (Use 'select' or 'other')\n", type);
    ts_parser_delete(parser);
    return 1;
  }

  ts_parser_delete(parser);
  return SR_SUCCESS;
}