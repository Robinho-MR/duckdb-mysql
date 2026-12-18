//===----------------------------------------------------------------------===//
//                         DuckDB
//
// mysql_types.hpp
//
// The mapping between the types of MySQL and DuckDB.
//===----------------------------------------------------------------------===//

#pragma once

#include "mysql_common.hpp"

#include <mysql.h>

namespace mysql_scanner {

//! A type as MySQL's catalog describes it
struct MySQLTypeData {
	//! information_schema.columns.data_type, e.g. "int"
	std::string type_name;
	//! information_schema.columns.column_type, e.g. "int(10) unsigned"
	std::string column_type;
	int64_t precision = -1;
	int64_t scale = -1;
};

//! The DuckDB type a MySQL type is read as, as DuckDB's SQL (e.g. "DECIMAL(10,2)")
std::string MySQLTypeToDuckDB(const MySQLTypeConfig &config, const MySQLTypeData &type);
//! The DuckDB type of a column of a result
std::string MySQLFieldToDuckDB(const MySQLTypeConfig &config, const MYSQL_FIELD &field);
//! The MySQL type a column of a DuckDB type is created with
std::string DuckDBTypeToMySQL(const MySQLTypeConfig &config, const LogicalType &type);

} // namespace mysql_scanner
