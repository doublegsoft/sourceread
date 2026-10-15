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

#include <argparse.h>
#include <tree_sitter/api.h>

#include "sourceread.h"

#define INDENT_SIZE 2
#define INITIAL_BUFFER_CAPACITY 256

/*!
** 辅助函数：根据节点在源码中的字节偏移提取字符串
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
** 函数名提取回调
*/
static char*
sr_fun_name(TSNode node, const char* source_code)
{
  if (ts_node_is_null(node) || !source_code) return NULL;

  if (strcmp(ts_node_type(node), "function_definition") != 0)
  {
    return NULL;
  }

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
            strcmp(child_type, "pointer_declarator") == 0)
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

/*!
** 结构体名称提取回调
** 节点类型：struct_specifier
*/
static char*
sr_struct_name(TSNode node, const char* source_code)
{
  if (ts_node_is_null(node) || !source_code) return NULL;

  if (strcmp(ts_node_type(node), "struct_specifier") != 0)
  {
    return NULL;
  }

  /* 1. 过滤：只索引有主体 field_declaration_list 的定义，跳过前向声明 (如: struct Node;) */
  TSNode body = ts_node_child_by_field_name(node, "body", 4);
  if (ts_node_is_null(body))
  {
    return NULL;
  }

  /* 2. 情况一：标准具名结构体 `struct MyStruct { ... };` */
  TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
  if (!ts_node_is_null(name_node))
  {
    return sr_copy_node_text(name_node, source_code);
  }

  /* 3. 情况二：typedef 匿名结构体 `typedef struct { ... } MyAlias;`
  **    逆推父节点到 type_definition，从父节点的 declarator 中获取类型别名 */
  TSNode parent = ts_node_parent(node);
  if (!ts_node_is_null(parent) && strcmp(ts_node_type(parent), "type_definition") == 0)
  {
    TSNode decl = ts_node_child_by_field_name(parent, "declarator", 10);
    if (!ts_node_is_null(decl))
    {
      /* 如果是简单类型标识符直接提取 */
      if (strcmp(ts_node_type(decl), "type_identifier") == 0)
      {
        return sr_copy_node_text(decl, source_code);
      }
    }
  }

  return NULL;
}

const TSLanguage* tree_sitter_c(void);

static const char* const usages[] = 
{
  "sourceread4c [options]",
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
    OPT_STRING('x', "extension", &ext, "file extension", NULL, 0, 0),
    OPT_STRING('t', "type", &type, "grammar node type (function_definition | struct_specifier)", NULL, 0, 0),
    OPT_STRING('i', "index_file", &index_file, "output index file", NULL, 0, 0),
    OPT_STRING('d', "data_file", &data_file, "output data file", NULL, 0, 0),
    OPT_END(),
  };

  struct argparse argparse;
  argparse_init(&argparse, options, usages, 0);
  argparse_describe(&argparse, "\nParse c file or projects to AST.", NULL);
  
  argc = argparse_parse(&argparse, argc, (const char**) argv);
  if (proj == NULL) 
  {
    argparse_usage(&argparse);
    return 1;
  }

  /* 默认构建函数索引 */
  if (type == NULL)
    type = "function_definition";
  if (ext == NULL)
    ext = ".c,.h";

  /* 智能默认输出文件名 */
  bool is_struct = (strcmp(type, "struct_specifier") == 0 || strcmp(type, "struct") == 0);
  if (index_file == NULL)
    index_file = is_struct ? "struct.sri" : "fun.sri";
  if (data_file == NULL)
    data_file = is_struct ? "struct.srd" : "fun.srd";

  TSParser* parser = ts_parser_new();

  if (!ts_parser_set_language(parser, tree_sitter_c())) {
    fprintf(stderr, "Error loading C grammar.\n");
    ts_parser_delete(parser);
    return 1;
  }

  /* 根据用户选择的 type 路由到对应的提取逻辑 */
  if (strcmp("function_definition", type) == 0) 
  {
    sr_build_index(parser, index_file, data_file, proj, ext, type, sr_fun_name);
    printf("Successfully built index for functions: %s, %s\n", index_file, data_file);
  }
  else if (is_struct)
  {
    /* 统一将 node_type 定位为 Tree-sitter 标准的 struct_specifier */
    sr_build_index(parser, index_file, data_file, proj, ext, "struct_specifier", sr_struct_name);
    printf("Successfully built index for structs: %s, %s\n", index_file, data_file);
  }
  else
  {
    fprintf(stderr, "Unsupported node type: '%s'. (Use 'function_definition' or 'struct_specifier')\n", type);
    ts_parser_delete(parser);
    return 1;
  }

  ts_parser_delete(parser);
  return 0;
}