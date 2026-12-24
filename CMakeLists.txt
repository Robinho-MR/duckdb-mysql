cmake_minimum_required(VERSION 3.5...3.29)

project(MySQLScannerExtension)

# The mysql_scanner extension is written against DuckDB's stable C++ API only
# (tools/cpp/duckdb_cpp.hpp): it includes nothing of the engine. It is built
# twice from the same sources: mysql_scanner_extension, a static archive linked
# into the DuckDB binaries, and mysql_scanner_loadable_extension
# (mysql_scanner.duckdb_extension), which routes every engine call through the
# extension vtable.

set_extension_version_sources(mysql_scanner)

set(libmariadb_DIR ${CMAKE_CURRENT_LIST_DIR}/vcpkg_ports/libmariadb)
find_package(libmariadb REQUIRED)

get_target_property(MYSQL_INCLUDE_DIRS unofficial::libmariadb
                    INTERFACE_INCLUDE_DIRECTORIES)
set(MYSQL_SCANNER_INCLUDE_DIRS
    ${CMAKE_CURRENT_LIST_DIR}/src/v2/include
    ${DUCKDB_MODULE_BASE_DIR}/tools/cpp
    ${CMAKE_CURRENT_LIST_DIR}/database-connector/src/include)
foreach(dir ${MYSQL_INCLUDE_DIRS})
  list(APPEND MYSQL_SCANNER_INCLUDE_DIRS ${dir} ${dir}/mysql)
endforeach()

set(MYSQL_SCANNER_EXTENSION_FILES
    src/v2/mysql_catalog.cpp
    src/v2/mysql_common.cpp
    src/v2/mysql_connection.cpp
    src/v2/mysql_extension.cpp
    src/v2/mysql_pushdown.cpp
    src/v2/mysql_scan.cpp
    src/v2/mysql_types.cpp)

build_static_extension_capi_unstable(mysql_scanner ""
                                     ${MYSQL_SCANNER_EXTENSION_FILES})
target_include_directories(mysql_scanner_extension
                           PRIVATE ${MYSQL_SCANNER_INCLUDE_DIRS})
target_link_libraries(mysql_scanner_extension duckdb_cpp_api ${MYSQL_LIBRARIES})

build_loadable_extension_capi_unstable(mysql_scanner ""
                                       ${MYSQL_SCANNER_EXTENSION_FILES})
target_link_libraries(mysql_scanner_loadable_extension duckdb_cpp_api_loadable
                      ${MYSQL_LIBRARIES})
target_compile_definitions(mysql_scanner_loadable_extension
                           PRIVATE DUCKDB_CPP_API_LOADABLE)
target_include_directories(mysql_scanner_loadable_extension
                           PRIVATE ${MYSQL_SCANNER_INCLUDE_DIRS})
# Keeps calls of the extension to libmariadb inside it when it is loaded into a
# process that has its own MySQL client library
if(NOT WIN32 AND NOT APPLE)
  target_link_options(mysql_scanner_loadable_extension PRIVATE
                      "-Wl,-Bsymbolic")
endif()

install(
  TARGETS mysql_scanner_extension
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
