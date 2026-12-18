//===----------------------------------------------------------------------===//
//                         DuckDB
//
// mysql_common.hpp
//
// What the files of the MySQL scanner share: errors, string helpers and the
// settings of the extension. The extension is written against DuckDB's
// stable C++ API only (tools/cpp/duckdb_cpp.hpp).
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb_cpp.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mysql_scanner {

using namespace duckdb::cxx;
using duckdb::cxx::idx_t;

//! The name the virtual catalog is registered under, as ATTACH ... (TYPE mysql) resolves it
constexpr const char *MYSQL_CATALOG_TYPE = "mysql_scanner";

//! The error codes of the C API (DUCKDB_V2_ERROR), which decide the kind of error DuckDB reports
enum class ErrorCode : int {
	IO = 1004,
	INVALID_INPUT = 2001,
	OUT_OF_RANGE = 2003,
	CONNECTION = 3003,
	CONVERSION = 4001,
	MISMATCH_TYPE = 4004,
	PARSER = 5001,
	BINDER = 5003,
	NOT_IMPLEMENTED = 5009,
	CATALOG = 6001,
	TRANSACTION = 6002,
	CONSTRAINT = 6003,
	PERMISSION = 7003,
	INTERNAL = 8001,
	INTERRUPT = 8003,
};

[[noreturn]] void ThrowError(ErrorCode code, const std::string &message);

namespace mysqlutil {

std::string Lower(std::string_view text);
std::string Upper(std::string_view text);
bool CIEquals(std::string_view a, std::string_view b);
bool StartsWith(std::string_view text, std::string_view prefix);
bool Contains(std::string_view text, std::string_view needle);
std::string Replace(std::string text, std::string_view from, std::string_view to);
std::string Trim(const std::string &text);
//! A MySQL identifier, quoted with backticks
std::string WriteIdentifier(const std::string &identifier);
//! A MySQL string literal
std::string WriteLiteral(const std::string &literal);
//! A blob as a hex literal, x'..'
std::string WriteBlob(std::string_view blob);
//! A DuckDB identifier / string literal
std::string DuckIdentifier(const std::string &identifier);
std::string DuckLiteral(const std::string &text);
//! The first keyword of a statement, upper case, after comments and spaces
std::string FirstKeyword(const std::string &sql);
//! Whether the statement controls the transaction: MySQL cannot prepare those
bool IsTransactionControl(const std::string &sql);

//! The days since 1970-01-01 of a date of the proleptic Gregorian calendar
int64_t DaysFromCivil(int64_t year, int64_t month, int64_t day);
//! The date of days since 1970-01-01
void CivilFromDays(int64_t days, int64_t &year, int64_t &month, int64_t &day);

} // namespace mysqlutil

//! Reads a setting of the context, nothing if it is not set (or NULL)
std::optional<Value> GetSetting(Context &context, const char *name);
bool BooleanSetting(Context &context, const char *name, bool default_value);
std::optional<uint64_t> UnsignedSetting(Context &context, const char *name);
std::optional<std::string> StringSetting(Context &context, const char *name);
//! Where a non-empty default_collation is set: DuckDB then compares strings differently than MySQL does here
enum class CollationScope : uint8_t { NONE, GLOBAL, SESSION };
CollationScope DefaultCollationScope(Context &context);
//! Fails a query or modification MySQL would run while default_collation is set only in the session, as the original
//! extension did: the catalog decides at bind time from the global setting only
void CheckSessionCollation(Context &context);

//! mysql_debug_show_queries
bool DebugPrintQueries();
void SetDebugPrintQueries(bool enabled);

//! Bumped by the settings that change how the catalog is read: the cached catalogs are read again
uint64_t CatalogGeneration();
void BumpCatalogGeneration();

//! The log type the queries sent to MySQL are written as
constexpr const char *MYSQL_QUERY_LOG_TYPE = "MySQLQueryLog";

//! How the values of MySQL are read
struct MySQLTypeConfig {
	bool bit1_as_boolean = true;
	bool tinyint1_as_boolean = true;
	bool time_as_time = false;
	bool incomplete_dates_as_nulls = false;

	static MySQLTypeConfig FromContext(Context &context);
	bool operator==(const MySQLTypeConfig &other) const {
		return bit1_as_boolean == other.bit1_as_boolean && tinyint1_as_boolean == other.tinyint1_as_boolean &&
		       time_as_time == other.time_as_time && incomplete_dates_as_nulls == other.incomplete_dates_as_nulls;
	}
};

} // namespace mysql_scanner
