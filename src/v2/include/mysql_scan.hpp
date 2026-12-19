//===----------------------------------------------------------------------===//
//                         DuckDB
//
// mysql_scan.hpp
//
// Reads the rows of a MySQL table or query: the scan of the tables of an
// attached database, and mysql_query / mysql_execute.
//===----------------------------------------------------------------------===//

#pragma once

#include <optional>

#include "mysql_catalog.hpp"

namespace mysql_scanner {

struct MySQLScanBindData {
	std::string database_name;
	//! A table, or (when empty) the query in sql
	std::string schema_name;
	std::string table_name;
	//! The columns of the table: MySQL names, types and the type DuckDB reads them as
	std::vector<std::string> names;
	std::vector<MySQLTypeData> mysql_types;
	std::vector<std::string> duckdb_types;
	MySQLTypeConfig type_config;
	//! The conditions of the filters pushed into the query
	std::vector<std::string> conditions;

	//! mysql_query / mysql_execute
	std::string sql;
	std::vector<Value> params;
	std::vector<std::string> preliminary_queries;
	bool prepare = true;
	//! The statement produces no rows: the result is a row count
	bool command_only = false;
	bool clear_catalog_cache = false;
	uint64_t pinned_connection_id = 0;
	//! stream_results of mysql_query: false reads the whole result into memory when the scan starts
	std::optional<bool> stream_results;
	//! Whether the scan runs mysql_execute rather than mysql_query
	bool is_execute = false;
};

//! Writes a value as a MySQL literal
std::string MySQLLiteral(const Value &value);

} // namespace mysql_scanner
