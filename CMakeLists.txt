##
##                                                         __
##    _________  __  _______________  ________  ____ _____/ /
##   / ___/ __ \/ / / / ___/ ___/ _ \/ ___/ _ \/ __ `/ __  / 
##  (__  ) /_/ / /_/ / /  / /__/  __/ /  /  __/ /_/ / /_/ /  
## /____/\____/\__,_/_/   \___/\___/_/   \___/\__,_/\__,_/  
##
cmake_minimum_required(VERSION 3.16)

project(together LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if (CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  set(BUILD "build/darwin")
elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(BUILD "build/linux")
elseif (MINGW)
  set(BUILD "build/mingw")
elseif (WIN32)
  set(BUILD "build/windows")
else()
  message(FATAL_ERROR "Unsupported operating system: '${CMAKE_SYSTEM_NAME}'. Configuration halted.")
endif() 

################################################################################
##                                                                            ##
##                                   argparse                                 ##
##                                                                            ##
################################################################################
set(ARGPARSE_ROOT                     "${CMAKE_CURRENT_SOURCE_DIR}/../sourceread-3rd/argparse-1.1.0")
set(ARGPARSE_INCLUDE_DIR              "${ARGPARSE_ROOT}")
set(ARGPARSE_LIBRARY_DIR              "${ARGPARSE_ROOT}/${BUILD}")
set(ARGPARSE_LIBRARIES                argparse)

################################################################################
##                                                                            ##
##                                   sqlite3                                  ##
##                                                                            ##
################################################################################
set(SQLITE_ROOT                       "${CMAKE_CURRENT_SOURCE_DIR}/../sourceread-3rd/sqlite-3.55.0")
set(SQLITE_INCLUDE_DIR                "${SQLITE_ROOT}/src")
set(SQLITE_LIBRARY_DIR                "${SQLITE_ROOT}/${BUILD}")
set(SQLITE_LIBRARIES                  "${SQLITE_LIBRARY_DIR}/libsqlite3.a")

################################################################################
##                                                                            ##
##                                  tree-sitter                               ##
##                                                                            ##
################################################################################
set(TREE_SITTER_ROOT                  "${CMAKE_CURRENT_SOURCE_DIR}/../sourceread-3rd/tree-sitter-0.27.0")
set(TREE_SITTER_INCLUDE_DIR           "${TREE_SITTER_ROOT}/src"
                                      "${TREE_SITTER_ROOT}/lib/include")
set(TREE_SITTER_LIBRARY_DIR           "${TREE_SITTER_ROOT}/${BUILD}")
set(TREE_SITTER_LIBRARIES             "${TREE_SITTER_LIBRARY_DIR}/libtree-sitter.a")

################################################################################
##                                                                            ##
##                               tree-sitter-java                             ##
##                                                                            ##
################################################################################
set(TREE_SITTER_JAVA_ROOT             "${CMAKE_CURRENT_SOURCE_DIR}/../sourceread-3rd/tree-sitter-java-0.23.5")
set(TREE_SITTER_JAVA_INCLUDE_DIR      "${TREE_SITTER_JAVA_ROOT}/src")
set(TREE_SITTER_JAVA_LIBRARY_DIR      "${TREE_SITTER_JAVA_ROOT}/${BUILD}")
set(TREE_SITTER_JAVA_LIBRARIES        "${TREE_SITTER_JAVA_LIBRARY_DIR}/libtree-sitter-java.a")

################################################################################
##                                                                            ##
##                               tree-sitter-sql                              ##
##                                                                            ##
################################################################################
set(TREE_SITTER_SQL_ROOT             "${CMAKE_CURRENT_SOURCE_DIR}/../sourceread-3rd/tree-sitter-sql-0.3.11")
set(TREE_SITTER_SQL_INCLUDE_DIR      "${TREE_SITTER_SQL_ROOT}/src")
set(TREE_SITTER_SQL_LIBRARY_DIR      "${TREE_SITTER_SQL_ROOT}/${BUILD}")
set(TREE_SITTER_SQL_LIBRARIES        "${TREE_SITTER_SQL_LIBRARY_DIR}/libtree-sitter-sql.a")

################################################################################
##                                                                            ##
##                                tree-sitter-c                               ##
##                                                                            ##
################################################################################
set(TREE_SITTER_C_ROOT             "${CMAKE_CURRENT_SOURCE_DIR}/../sourceread-3rd/tree-sitter-c-0.24.2")
set(TREE_SITTER_C_INCLUDE_DIR      "${TREE_SITTER_C_ROOT}/src")
set(TREE_SITTER_C_LIBRARY_DIR      "${TREE_SITTER_C_ROOT}/${BUILD}")
set(TREE_SITTER_C_LIBRARIES        "${TREE_SITTER_C_LIBRARY_DIR}/libtree-sitter-c.a")

################################################################################
##                                                                            ##
##                                 sourceread                                 ##
##                                                                            ##
################################################################################

include_directories(
  "src"
  "${ARGPARSE_INCLUDE_DIR}"
  "${TREE_SITTER_INCLUDE_DIR}"
  "${TREE_SITTER_JAVA_INCLUDE_DIR}"
  "${TREE_SITTER_C_INCLUDE_DIR}"
)

link_directories(
  "${ARGPARSE_LIBRARY_DIR}"
  "${TREE_SITTER_LIBRARY_DIR}"
  "${TREE_SITTER_JAVA_LIBRARY_DIR}"
)

add_library(sourceread STATIC
  src/sourceread-file.c
  src/sourceread-graph.c
  src/sourceread-storage.c
  src/sourceread-treesitter.c
  src/sourceread-sqlite.c
)

################################################################################
##                                                                            ##
##                                    tool                                    ##
##                                                                            ##
################################################################################

add_executable(sourceread4java tool/sourceread4java.c)

target_link_libraries(sourceread4java PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_JAVA_LIBRARIES}
)

add_executable(sourceread4sql tool/sourceread4sql.c)

target_link_libraries(sourceread4sql PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_SQL_LIBRARIES}
)

add_executable(sourceread-search tool/sourceread-search.c)

target_link_libraries(sourceread-search PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_C_LIBRARIES}
)

add_executable(sourceread-nodepfun tool/sourceread-nodepfun.c)

target_link_libraries(sourceread-nodepfun PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_C_LIBRARIES}
)

add_executable(sourceread-callgraph tool/sourceread-callgraph.c)

target_link_libraries(sourceread-callgraph PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_C_LIBRARIES}
  ${TREE_SITTER_JAVA_LIBRARIES}
)

add_executable(print-methods tool/java/print-methods.c)

target_link_libraries(print-methods PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_JAVA_LIBRARIES}
)

add_executable(print-callgraph tool/java/print-callgraph.c)

target_link_libraries(print-callgraph PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_JAVA_LIBRARIES}
)

add_executable(print-flow tool/java/print-flow.c)

target_link_libraries(print-flow PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_JAVA_LIBRARIES}
)

add_executable(print-dataflow tool/java/print-dataflow.c)

target_link_libraries(print-dataflow PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_JAVA_LIBRARIES}
)

add_executable(print-keycall tool/java/print-keycall.c)

target_link_libraries(print-keycall PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_JAVA_LIBRARIES}
)

add_executable(print-controllers tool/java/print-controllers.c)

target_link_libraries(print-controllers PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_JAVA_LIBRARIES}
)

add_executable(print-all-callstacks tool/java/print-all-callstacks.c)

target_link_libraries(print-all-callstacks PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_JAVA_LIBRARIES}
)

add_executable(print-nodepfuns tool/java/print-nodepfuns.c)

target_link_libraries(print-nodepfuns PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_JAVA_LIBRARIES}
)

add_executable(print-beans tool/java/print-beans.c)

target_link_libraries(print-beans PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_JAVA_LIBRARIES}
)

add_executable(print-level1funs tool/java/print-level1funs.c)

target_link_libraries(print-level1funs PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_JAVA_LIBRARIES}
)

add_executable(print-mappers tool/java/print-mappers.c)

target_link_libraries(print-mappers PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_JAVA_LIBRARIES}
)

add_executable(print-services tool/java/print-services.c)

target_link_libraries(print-services PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_JAVA_LIBRARIES}
)

################################################################################
##                                                                            ##
##                                sourceread4c                                ##
##                                                                            ##
################################################################################
add_executable(sourceread4c tool/sourceread4c.c)

target_link_libraries(sourceread4c PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_C_LIBRARIES}
)

add_executable(sourceread4c-atlas tool/sourceread4c-atlas.c)

target_link_libraries(sourceread4c-atlas PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${SQLITE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_C_LIBRARIES}
  ${SQLITE_LIBRARIES}
)
################################################################################
##                                                                            ##
##                                sourceread4java                             ##
##                                                                            ##
################################################################################
add_executable(sourceread4java-atlas tool/sourceread4java-atlas.c)

target_link_libraries(sourceread4java-atlas PRIVATE
  sourceread
  ${ARGPARSE_LIBRARIES}
  ${TREE_SITTER_LIBRARIES}
  ${TREE_SITTER_JAVA_LIBRARIES}
  ${SQLITE_LIBRARIES}
)