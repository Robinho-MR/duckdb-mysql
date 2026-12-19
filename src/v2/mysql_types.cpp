#include "mysql_types.hpp"

namespace mysql_scanner {

//! Number of the "binary" character set (identical in MySQL and MariaDB)
static constexpr unsigned int MYSQL_BINARY_CHARSET_NUMBER = 63;

std::string MySQLTypeToDuckDB(const MySQLTypeConfig &config, const MySQLTypeData &type) {
	auto &name = type.type_name;
	bool is_unsigned = mysqlutil::Contains(type.column_type, "unsigned");
	if (name == "tinyint") {
		if (type.column_type == "tinyint(1)" && config.tinyint1_as_boolean) {
			return "BOOLEAN";
		}
		return is_unsigned ? "UTINYINT" : "TINYINT";
	}
	if (name == "smallint") {
		return is_unsigned ? "USMALLINT" : "SMALLINT";
	}
	if (name == "mediumint" || name == "int") {
		return is_unsigned ? "UINTEGER" : "INTEGER";
	}
	if (name == "bigint") {
		return is_unsigned ? "UBIGINT" : "BIGINT";
	}
	if (name == "float") {
		return "FLOAT";
	}
	if (name == "double") {
		return "DOUBLE";
	}
	if (name == "date") {
		return "DATE";
	}
	if (name == "time") {
		// TIME in MySQL is more like an interval, from -838:59:59 to 838:59:59
		return config.time_as_time ? "TIME" : "VARCHAR";
	}
	if (name == "timestamp" || name == "datetime") {
		// TIMESTAMP values arrive in the session time zone, without the offset: read as local timestamps
		return "TIMESTAMP";
	}
	if (name == "year") {
		return "INTEGER";
	}
	if (name == "decimal") {
		if (type.precision > 0 && type.precision <= 38) {
			return "DECIMAL(" + std::to_string(type.precision) + "," + std::to_string(type.scale < 0 ? 0 : type.scale) +
			       ")";
		}
		return "DOUBLE";
	}
	if (name == "bit") {
		if (type.column_type == "bit(1)" && config.bit1_as_boolean) {
			return "BOOLEAN";
		}
		return "BLOB";
	}
	if (name == "blob" || name == "tinyblob" || name == "mediumblob" || name == "longblob" || name == "binary" ||
	    name == "varbinary" || name == "geometry" || name == "point" || name == "linestring" || name == "polygon" ||
	    name == "multipoint" || name == "multilinestring" || name == "multipolygon" || name == "geomcollection" ||
	    name == "geometrycollection") {
		return "BLOB";
	}
	// json, enum, set, the text types and unknown types
	return "VARCHAR";
}

std::string MySQLFieldToDuckDB(const MySQLTypeConfig &config, const MYSQL_FIELD &field) {
	MySQLTypeData type;
	switch (field.type) {
	case MYSQL_TYPE_TINY:
		type.type_name = "tinyint";
		break;
	case MYSQL_TYPE_SHORT:
		type.type_name = "smallint";
		break;
	case MYSQL_TYPE_INT24:
		type.type_name = "mediumint";
		break;
	case MYSQL_TYPE_LONG:
		type.type_name = "int";
		break;
	case MYSQL_TYPE_LONGLONG:
		type.type_name = "bigint";
		break;
	case MYSQL_TYPE_FLOAT:
		type.type_name = "float";
		break;
	case MYSQL_TYPE_DOUBLE:
		type.type_name = "double";
		break;
	case MYSQL_TYPE_DECIMAL:
	case MYSQL_TYPE_NEWDECIMAL:
		// the display length includes the dot only when scale > 0 and the minus sign only for signed types
		type.precision = static_cast<int64_t>(field.length);
		if (field.decimals > 0) {
			type.precision--;
		}
		if (!(field.flags & UNSIGNED_FLAG)) {
			type.precision--;
		}
		type.scale = field.decimals;
		type.type_name = "decimal";
		break;
	case MYSQL_TYPE_TIMESTAMP:
		type.type_name = "timestamp";
		break;
	case MYSQL_TYPE_DATE:
		type.type_name = "date";
		break;
	case MYSQL_TYPE_TIME:
		type.type_name = "time";
		break;
	case MYSQL_TYPE_DATETIME:
		type.type_name = "datetime";
		break;
	case MYSQL_TYPE_YEAR:
		type.type_name = "year";
		break;
	case MYSQL_TYPE_BIT:
		type.type_name = "bit";
		if (config.bit1_as_boolean && field.length == 1) {
			type.column_type = "bit(1)";
		}
		break;
	case MYSQL_TYPE_GEOMETRY:
		type.type_name = "geometry";
		break;
	case MYSQL_TYPE_NULL:
		type.type_name = "null";
		break;
	case MYSQL_TYPE_SET:
		type.type_name = "set";
		break;
	case MYSQL_TYPE_ENUM:
		type.type_name = "enum";
		break;
	case MYSQL_TYPE_BLOB:
	case MYSQL_TYPE_STRING:
	case MYSQL_TYPE_VAR_STRING:
		// BINARY_FLAG is also set for text in a binary collation: only the binary character set marks binary strings
		type.type_name = field.charsetnr == MYSQL_BINARY_CHARSET_NUMBER ? "blob" : "varchar";
		break;
	default:
		type.type_name = "__unknown_type";
		break;
	}
	if (type.column_type.empty()) {
		type.column_type = type.type_name;
		if (field.length != 0) {
			type.column_type += "(" + std::to_string(field.length) + ")";
		}
	}
	if ((field.flags & UNSIGNED_FLAG) && (field.flags & NUM_FLAG)) {
		type.column_type += " unsigned";
	}
	return MySQLTypeToDuckDB(config, type);
}

std::string DuckDBTypeToMySQL(const MySQLTypeConfig &config, const LogicalType &type) {
	switch (type.GetTypeId()) {
	case LogicalTypeId::BOOLEAN:
		return "BOOLEAN";
	case LogicalTypeId::TINYINT:
		return "TINYINT";
	case LogicalTypeId::SMALLINT:
		return "SMALLINT";
	case LogicalTypeId::INTEGER:
		return "INTEGER";
	case LogicalTypeId::BIGINT:
		return "BIGINT";
	case LogicalTypeId::UTINYINT:
		return "TINYINT UNSIGNED";
	case LogicalTypeId::USMALLINT:
		return "SMALLINT UNSIGNED";
	case LogicalTypeId::UINTEGER:
		return "INTEGER UNSIGNED";
	case LogicalTypeId::UBIGINT:
		return "BIGINT UNSIGNED";
	case LogicalTypeId::FLOAT:
		return "FLOAT";
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::HUGEINT:
		return "DOUBLE";
	case LogicalTypeId::BLOB:
		return "BLOB";
	case LogicalTypeId::DATE:
		return "DATE";
	case LogicalTypeId::DECIMAL:
		return "DECIMAL(" + std::to_string(type.GetDecimalWidth()) + "," + std::to_string(type.GetDecimalScale()) + ")";
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ:
		// without an explicit precision MySQL uses DATETIME(0) and rounds fractional seconds
		return "DATETIME(6)";
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
		return config.time_as_time ? "TIME" : "TEXT";
	case LogicalTypeId::ARRAY:
	case LogicalTypeId::LIST:
		ThrowError(ErrorCode::NOT_IMPLEMENTED,
		           "MySQL does not support arrays - unsupported type \"" + type.ToText() + "\"");
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::MAP:
	case LogicalTypeId::UNION:
		ThrowError(ErrorCode::NOT_IMPLEMENTED,
		           "MySQL does not support composite types - unsupported type \"" + type.ToText() + "\"");
	default:
		return "TEXT";
	}
}

} // namespace mysql_scanner
