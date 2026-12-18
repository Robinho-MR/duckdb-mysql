#include "mysql_common.hpp"

#include <atomic>
#include <cctype>
#include <unordered_set>

namespace mysql_scanner {

void ThrowError(ErrorCode code, const std::string &message) {
	throw duckdb::cxx::Exception(static_cast<int>(code), message, message);
}

namespace mysqlutil {

std::string Lower(std::string_view text) {
	std::string result(text);
	for (auto &c : result) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	return result;
}

std::string Upper(std::string_view text) {
	std::string result(text);
	for (auto &c : result) {
		c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
	}
	return result;
}

bool CIEquals(std::string_view a, std::string_view b) {
	if (a.size() != b.size()) {
		return false;
	}
	for (idx_t i = 0; i < a.size(); i++) {
		if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
			return false;
		}
	}
	return true;
}

bool StartsWith(std::string_view text, std::string_view prefix) {
	return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

bool Contains(std::string_view text, std::string_view needle) {
	return text.find(needle) != std::string_view::npos;
}

std::string Replace(std::string text, std::string_view from, std::string_view to) {
	if (from.empty()) {
		return text;
	}
	size_t pos = 0;
	while ((pos = text.find(from, pos)) != std::string::npos) {
		text.replace(pos, from.size(), to);
		pos += to.size();
	}
	return text;
}

std::string Trim(const std::string &text) {
	idx_t start = 0;
	idx_t end = text.size();
	while (start < end && std::isspace(static_cast<unsigned char>(text[start]))) {
		start++;
	}
	while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
		end--;
	}
	return text.substr(start, end - start);
}

//! Quotes with backslash escapes, as the original extension does
static std::string QuoteBackslash(const std::string &text, char quote) {
	std::string result;
	result.reserve(text.size() + 2);
	result.push_back(quote);
	for (auto c : text) {
		if (c == quote) {
			result.push_back('\\');
			result.push_back(quote);
		} else if (c == '\\') {
			result += "\\\\";
		} else {
			result.push_back(c);
		}
	}
	result.push_back(quote);
	return result;
}

std::string WriteIdentifier(const std::string &identifier) {
	return QuoteBackslash(identifier, '`');
}

std::string WriteLiteral(const std::string &literal) {
	return QuoteBackslash(literal, '\'');
}

std::string WriteBlob(std::string_view blob) {
	static constexpr const char *HEX = "0123456789ABCDEF";
	std::string result = "x'";
	for (auto c : blob) {
		auto byte = static_cast<uint8_t>(c);
		result += HEX[(byte >> 4) & 0xf];
		result += HEX[byte & 0xf];
	}
	return result + "'";
}

static std::string QuoteDoubling(const std::string &text, char quote) {
	std::string result(1, quote);
	for (auto c : text) {
		if (c == quote) {
			result += quote;
		}
		result += c;
	}
	return result + quote;
}

std::string DuckIdentifier(const std::string &identifier) {
	return QuoteDoubling(identifier, '"');
}

std::string DuckLiteral(const std::string &text) {
	return QuoteDoubling(text, '\'');
}

std::string FirstKeyword(const std::string &sql) {
	idx_t pos = 0;
	while (pos < sql.size()) {
		char c = sql[pos];
		if (std::isspace(static_cast<unsigned char>(c))) {
			pos++;
		} else if (c == '#' || (c == '-' && pos + 2 < sql.size() && sql[pos + 1] == '-' &&
		                        std::isspace(static_cast<unsigned char>(sql[pos + 2])))) {
			auto end = sql.find('\n', pos);
			pos = end == std::string::npos ? sql.size() : end + 1;
		} else if (c == '/' && pos + 1 < sql.size() && sql[pos + 1] == '*') {
			auto end = sql.find("*/", pos + 2);
			pos = end == std::string::npos ? sql.size() : end + 2;
		} else {
			break;
		}
	}
	idx_t start = pos;
	while (pos < sql.size() && std::isalpha(static_cast<unsigned char>(sql[pos]))) {
		pos++;
	}
	return Upper(sql.substr(start, pos - start));
}

bool IsTransactionControl(const std::string &sql) {
	static constexpr const char *KEYWORDS[] = {"BEGIN",   "START", "COMMIT", "ROLLBACK", "SAVEPOINT",
	                                           "RELEASE", "LOCK",  "UNLOCK", "XA"};
	auto keyword = FirstKeyword(sql);
	for (auto candidate : KEYWORDS) {
		if (keyword == candidate) {
			return true;
		}
	}
	return false;
}

int64_t DaysFromCivil(int64_t year, int64_t month, int64_t day) {
	year -= month <= 2 ? 1 : 0;
	const int64_t era = (year >= 0 ? year : year - 399) / 400;
	const int64_t yoe = year - era * 400;
	const int64_t doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
	const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

void CivilFromDays(int64_t days, int64_t &year, int64_t &month, int64_t &day) {
	days += 719468;
	const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
	const int64_t doe = days - era * 146097;
	const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const int64_t mp = (5 * doy + 2) / 153;
	day = doy - (153 * mp + 2) / 5 + 1;
	month = mp + (mp < 10 ? 3 : -9);
	year = yoe + era * 400 + (month <= 2 ? 1 : 0);
}

} // namespace mysqlutil

std::optional<Value> GetSetting(Context &context, const char *name) {
	auto option = context.GetConfig().TryGetOption(name);
	if (!option || option->value.IsNull()) {
		return std::nullopt;
	}
	return std::move(option->value);
}

bool BooleanSetting(Context &context, const char *name, bool default_value) {
	auto value = GetSetting(context, name);
	if (!value) {
		return default_value;
	}
	return value->Get<bool>();
}

std::optional<uint64_t> UnsignedSetting(Context &context, const char *name) {
	auto value = GetSetting(context, name);
	if (!value) {
		return std::nullopt;
	}
	return value->Cast(context.GetFactory(), context.GetFactory().ParseType("UBIGINT")).Get<uint64_t>();
}

std::optional<std::string> StringSetting(Context &context, const char *name) {
	auto value = GetSetting(context, name);
	if (!value) {
		return std::nullopt;
	}
	return value->ToText();
}

CollationScope DefaultCollationScope(Context &context) {
	auto option = context.GetConfig().TryGetOption("default_collation");
	if (!option || option->value.IsNull() || option->value.ToText().empty()) {
		return CollationScope::NONE;
	}
	return option->scope == SettingScope::SESSION ? CollationScope::SESSION : CollationScope::GLOBAL;
}

void CheckSessionCollation(Context &context) {
	if (DefaultCollationScope(context) != CollationScope::SESSION) {
		return;
	}
	ThrowError(ErrorCode::BINDER,
	           "The query cannot be executed in MySQL when the default_collation setting is set only "
	           "in the session, set it globally (SET GLOBAL default_collation = ...) to execute "
	           "the query in DuckDB, or ATTACH the database with mysql_enable_remote_pushdown "
	           "disabled");
}

static std::atomic<bool> debug_print_queries {false};

bool DebugPrintQueries() {
	return debug_print_queries.load();
}

void SetDebugPrintQueries(bool enabled) {
	debug_print_queries = enabled;
}

static std::atomic<uint64_t> catalog_generation {1};

uint64_t CatalogGeneration() {
	return catalog_generation.load();
}

void BumpCatalogGeneration() {
	catalog_generation++;
}

MySQLTypeConfig MySQLTypeConfig::FromContext(Context &context) {
	MySQLTypeConfig config;
	config.bit1_as_boolean = BooleanSetting(context, "mysql_bit1_as_boolean", true);
	config.tinyint1_as_boolean = BooleanSetting(context, "mysql_tinyint1_as_boolean", true);
	config.time_as_time = BooleanSetting(context, "mysql_time_as_time", false);
	config.incomplete_dates_as_nulls = BooleanSetting(context, "mysql_incomplete_dates_as_nulls", false);
	return config;
}

} // namespace mysql_scanner
