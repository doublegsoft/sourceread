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

#include <argparse.h>
#include <tree_sitter/api.h>

#include "sourceread.h"

/* 声明 tree-sitter-java 的语法解析接口 */
const TSLanguage* tree_sitter_java(void);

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
** 辅助函数：判断 AST 节点是否带有指定的修饰符（如 "static"）
*/
static bool
sr_has_modifier(TSNode node, const char* modifier_name, const char* source_code)
{
  uint32_t count = ts_node_child_count(node);
  for (uint32_t i = 0; i < count; i++)
  {
    TSNode child = ts_node_child(node, i);
    if (strcmp(ts_node_type(child), "modifiers") == 0)
    {
      char* text = sr_copy_node_text(child, source_code);
      if (text)
      {
        bool found = (strstr(text, modifier_name) != NULL);
        free(text);
        return found;
      }
    }
  }
  return false;
}

/*!
** 辅助函数：计算方法的形参个数
*/
static uint32_t
sr_count_method_params(TSNode method_node)
{
  TSNode params_node = ts_node_child_by_field_name(method_node, "parameters", 10);
  if (ts_node_is_null(params_node)) return 0;

  uint32_t param_count = 0;
  uint32_t count = ts_node_child_count(params_node);
  for (uint32_t i = 0; i < count; i++)
  {
    TSNode child = ts_node_child(params_node, i);
    const char* type = ts_node_type(child);
    if (strcmp(type, "formal_parameter") == 0 || strcmp(type, "spread_parameter") == 0)
    {
      param_count++;
    }
  }
  return param_count;
}

/*!
** 辅助函数：分类实例方法签名
** 返回值：
**   1 -> 合法的 Bean 样板方法 (get/is、set、toString、equals 等)
**  -1 -> 业务逻辑方法 (违背纯数据载体特征)
*/
static int
sr_classify_method(TSNode method_node, const char* source_code)
{
  TSNode name_node = ts_node_child_by_field_name(method_node, "name", 4);
  if (ts_node_is_null(name_node)) return -1;

  char* name = sr_copy_node_text(name_node, source_code);
  if (!name) return -1;

  uint32_t params = sr_count_method_params(method_node);
  int res = -1;

  /* 0 参数的 getter 或 boolean is */
  if ((strncmp(name, "get", 3) == 0 || strncmp(name, "is", 2) == 0) && params == 0)
  {
    res = 1;
  }
  /* 1 参数的 setter */
  else if (strncmp(name, "set", 3) == 0 && params == 1)
  {
    res = 1;
  }
  /* 基础 Object 样板方法允许存在 */
  else if (strcmp(name, "toString") == 0 ||
           strcmp(name, "hashCode") == 0 ||
           strcmp(name, "equals") == 0 ||
           strcmp(name, "canEqual") == 0)
  {
    res = 1;
  }

  free(name);
  return res;
}

/*!
** 判定是否为合法的纯数据载体 Bean
** 严格规则：
** 1. 包含数据属性（非 static 字段）；
** 2. 绝不能有任何 static 方法（一票否决）；
** 3. 绝不能有任何业务逻辑方法（一票否决）；
** 4. 允许没有方法定义（纯属性载体，如 Lombok），或者仅有合法的实例 get/set 样板方法。
*/
static bool
sr_is_java_bean(TSNode class_node, const char* source_code)
{
  const char* type = ts_node_type(class_node);

  /* Java 16+ 的 record 是官方原生纯数据载体 */
  if (strcmp(type, "record_declaration") == 0) return true;

  if (strcmp(type, "class_declaration") != 0) return false;

  TSNode body = ts_node_child_by_field_name(class_node, "body", 4);
  if (ts_node_is_null(body)) return false;

  int instance_field_count = 0;
  bool has_disqualifying_method = false;

  uint32_t child_count = ts_node_child_count(body);
  for (uint32_t i = 0; i < child_count; i++)
  {
    TSNode child = ts_node_child(body, i);
    const char* ctype = ts_node_type(child);

    if (strcmp(ctype, "field_declaration") == 0)
    {
      /* 排除 static 常量，只统计真实承载数据的成员属性 */
      if (!sr_has_modifier(child, "static", source_code))
      {
        instance_field_count++;
      }
    }
    else if (strcmp(ctype, "method_declaration") == 0)
    {
      /* 规则 1：一旦含有 static 方法，立即一票否决 */
      if (sr_has_modifier(child, "static", source_code))
      {
        has_disqualifying_method = true;
        break;
      }

      /* 规则 2：非 static 方法必须是 get/set/样板方法，出现业务方法立即一票否决 */
      if (sr_classify_method(child, source_code) != 1)
      {
        has_disqualifying_method = true;
        break;
      }
    }
    else if (strcmp(ctype, "constructor_declaration") == 0)
    {
      continue; /* 允许构造函数存在 */
    }
  }

  /* 含有违规方法直接淘汰 */
  if (has_disqualifying_method) return false;

  /* 必须包含至少一个非 static 的成员属性 */
  if (instance_field_count == 0) return false;

  return true;
}

/*!
** Bean 索引键提取回调
*/
static char*
sr_java_bean_name(TSNode node, const char* source_code)
{
  if (ts_node_is_null(node) || !source_code) return NULL;

  /* 严格校验：不是纯 Bean 则返回 NULL */
  if (!sr_is_java_bean(node, source_code))
  {
    return NULL;
  }

  TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
  if (ts_node_is_null(name_node)) return NULL;

  char* bean_name = sr_copy_node_text(name_node, source_code);
  if (!bean_name) return NULL;

  /* 向上逆推，支持嵌套内部 Bean (例如 Outer.InnerBean) */
  char* hierarchy[16];
  int class_count = 0;
  TSNode curr = ts_node_parent(node);

  while (!ts_node_is_null(curr) && class_count < 16)
  {
    const char* curr_type = ts_node_type(curr);
    if (strcmp(curr_type, "class_declaration") == 0 ||
        strcmp(curr_type, "record_declaration") == 0)
    {
      TSNode p_name = ts_node_child_by_field_name(curr, "name", 4);
      if (!ts_node_is_null(p_name))
      {
        char* cname = sr_copy_node_text(p_name, source_code);
        if (cname) hierarchy[class_count++] = cname;
      }
    }
    curr = ts_node_parent(curr);
  }

  if (class_count == 0) return bean_name;

  size_t total_len = 0;
  for (int i = 0; i < class_count; i++) total_len += strlen(hierarchy[i]) + 1;
  total_len += strlen(bean_name) + 1;

  char* full_key = (char*)malloc(total_len);
  if (!full_key)
  {
    for (int i = 0; i < class_count; i++) free(hierarchy[i]);
    free(bean_name);
    return NULL;
  }

  full_key[0] = '\0';
  for (int i = class_count - 1; i >= 0; i--)
  {
    strcat(full_key, hierarchy[i]);
    strcat(full_key, ".");
    free(hierarchy[i]);
  }
  strcat(full_key, bean_name);
  free(bean_name);
  return full_key;
}

/*!
** 方法索引键提取回调：格式为 类名.方法名
*/
static char*
sr_java_method_name(TSNode node, const char* source_code)
{
  if (ts_node_is_null(node) || !source_code) return NULL;

  const char* type = ts_node_type(node);
  if (strcmp(type, "method_declaration") != 0 &&
      strcmp(type, "constructor_declaration") != 0)
  {
    return NULL;
  }

  TSNode method_name_node = ts_node_child_by_field_name(node, "name", 4);
  if (ts_node_is_null(method_name_node)) return NULL;

  char* method_name = sr_copy_node_text(method_name_node, source_code);
  if (!method_name) return NULL;

  char* class_hierarchy[16];
  int class_count = 0;
  TSNode curr = ts_node_parent(node);

  while (!ts_node_is_null(curr) && class_count < 16)
  {
    const char* curr_type = ts_node_type(curr);
    if (strcmp(curr_type, "class_declaration") == 0 ||
        strcmp(curr_type, "interface_declaration") == 0 ||
        strcmp(curr_type, "enum_declaration") == 0 ||
        strcmp(curr_type, "record_declaration") == 0)
    {
      TSNode cname_node = ts_node_child_by_field_name(curr, "name", 4);
      if (!ts_node_is_null(cname_node))
      {
        char* cname = sr_copy_node_text(cname_node, source_code);
        if (cname) class_hierarchy[class_count++] = cname;
      }
    }
    curr = ts_node_parent(curr);
  }

  if (class_count == 0) return method_name;

  size_t total_len = 0;
  for (int i = 0; i < class_count; i++) total_len += strlen(class_hierarchy[i]) + 1;
  total_len += strlen(method_name) + 1;

  char* full_key = (char*)malloc(total_len);
  if (!full_key)
  {
    for (int i = 0; i < class_count; i++) free(class_hierarchy[i]);
    free(method_name);
    return NULL;
  }

  full_key[0] = '\0';
  for (int i = class_count - 1; i >= 0; i--)
  {
    strcat(full_key, class_hierarchy[i]);
    strcat(full_key, ".");
    free(class_hierarchy[i]);
  }
  strcat(full_key, method_name);
  free(method_name);
  return full_key;
}

static const char* const usages[] = 
{
  "sourceread4java [options]",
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
    OPT_STRING('x', "extension", &ext, "file extension (default: .java)", NULL, 0, 0),
    OPT_STRING('t', "type", &type, "index target type (method | bean)", NULL, 0, 0),
    OPT_STRING('i', "index_file", &index_file, "output index file", NULL, 0, 0),
    OPT_STRING('d', "data_file", &data_file, "output data file", NULL, 0, 0),
    OPT_END(),
  };

  struct argparse argparse;
  argparse_init(&argparse, options, usages, 0);
  argparse_describe(&argparse, "\nBuild AST symbol index for Java (Bean / Method).", NULL);
  
  argc = argparse_parse(&argparse, argc, (const char**) argv);
  if (proj == NULL) 
  {
    argparse_usage(&argparse);
    return 1;
  }

  if (ext == NULL) ext = ".java";
  if (type == NULL) type = "method";

  bool is_bean = (strcmp(type, "bean") == 0);
  bool is_method = (strcmp(type, "method") == 0);

  if (index_file == NULL)
    index_file = is_bean ? "bean.sri" : "method.sri";
  if (data_file == NULL)
    data_file = is_bean ? "bean.srd" : "method.srd";

  TSParser* parser = ts_parser_new();
  if (!ts_parser_set_language(parser, tree_sitter_java())) {
    fprintf(stderr, "Error loading Java grammar.\n");
    ts_parser_delete(parser);
    return 1;
  }

  if (is_method)
  {
    printf("[*] Building Java Method Index...\n");
    sr_build_index(parser, index_file, data_file, proj, ext, "method_declaration", sr_java_method_name);
    printf("Successfully built Java method index: %s, %s\n", index_file, data_file);
  }
  else if (is_bean)
  {
    printf("[*] Building Java Pure Data Carrier Bean Index...\n");
    sr_build_index(parser, index_file, data_file, proj, ext, "class_declaration", sr_java_bean_name);
    printf("Successfully built Java bean index: %s, %s\n", index_file, data_file);
  }
  else
  {
    fprintf(stderr, "Unsupported type: '%s'. (Use 'method' or 'bean')\n", type);
    ts_parser_delete(parser);
    return 1;
  }

  ts_parser_delete(parser);
  return 0;
}