#include "mysql_catalog.hpp"
#include "mysql_common.hpp"
#include "mysql_connection.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <set>

namespace mysql_scanner {

using duckdb::cxx::Context;

//===--------------------------------------------------------------------===//
// JSON
//===--------------------------------------------------------------------===//
struct JSONValue {
	enum class Kind : uint8_t { NUL, BOOLEAN, NUMBER, STRING, ARRAY, OBJECT };

	Kind kind = Kind::NUL;
	bool boolean = false;
	//! The text of a string, or of a number as written
	std::string text;
	std::vector<JSONValue> items;
	std::vector<std::pair<std::string, JSONValue>> members;

	//! The member of an object, null when there is none
	const JSONValue *Get(std::string_view key) const;
	//! The text of a string member, empty when there is none
	std::string GetString(std::string_view key) const;
	//! The items of an array member, empty when there is none
	const std::vector<JSONValue> &GetItems(std::string_view key) const;

	static JSONValue Parse(std::string_view json);
};

namespace {

class JSONParser {
public:
	explicit JSONParser(std::string_view json) : json(json) {
	}

	JSONValue ParseDocument() {
		auto result = ParseValue(0);
		SkipWhitespace();
		if (pos != json.size()) {
			Fail();
		}
		return result;
	}

private:
	[[noreturn]] void Fail() const {
		ThrowError(ErrorCode::INTERNAL, "Malformed JSON at offset " + std::to_string(pos));
	}

	void SkipWhitespace() {
		while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\n' || json[pos] == '\r' || json[pos] == '\t')) {
			pos++;
		}
	}

	bool Consume(char c) {
		SkipWhitespace();
		if (pos < json.size() && json[pos] == c) {
			pos++;
			return true;
		}
		return false;
	}

	void Expect(char c) {
		if (!Consume(c)) {
			Fail();
		}
	}

	bool ConsumeWord(const char *word) {
		auto length = std::strlen(word);
		if (json.substr(pos, length) == word) {
			pos += length;
			return true;
		}
		return false;
	}

	static void AppendUTF8(std::string &result, uint32_t code) {
		if (code < 0x80) {
			result += static_cast<char>(code);
		} else if (code < 0x800) {
			result += static_cast<char>(0xC0 | (code >> 6));
			result += static_cast<char>(0x80 | (code & 0x3F));
		} else if (code < 0x10000) {
			result += static_cast<char>(0xE0 | (code >> 12));
			result += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
			result += static_cast<char>(0x80 | (code & 0x3F));
		} else {
			result += static_cast<char>(0xF0 | (code >> 18));
			result += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
			result += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
			result += static_cast<char>(0x80 | (code & 0x3F));
		}
	}

	uint32_t ParseHex4() {
		if (pos + 4 > json.size()) {
			Fail();
		}
		uint32_t code = 0;
		for (idx_t i = 0; i < 4; i++) {
			auto c = json[pos++];
			code <<= 4;
			if (c >= '0' && c <= '9') {
				code |= static_cast<uint32_t>(c - '0');
			} else if (c >= 'a' && c <= 'f') {
				code |= static_cast<uint32_t>(c - 'a' + 10);
			} else if (c >= 'A' && c <= 'F') {
				code |= static_cast<uint32_t>(c - 'A' + 10);
			} else {
				Fail();
			}
		}
		return code;
	}

	std::string ParseString() {
		Expect('"');
		std::string result;
		while (true) {
			if (pos >= json.size()) {
				Fail();
			}
			auto c = json[pos++];
			if (c == '"') {
				return result;
			}
			if (c != '\\') {
				result += c;
				continue;
			}
			if (pos >= json.size()) {
				Fail();
			}
			c = json[pos++];
			switch (c) {
			case '"':
			case '\\':
			case '/':
				result += c;
				break;
			case 'b':
				result += '\b';
				break;
			case 'f':
				result += '\f';
				break;
			case 'n':
				result += '\n';
				break;
			case 'r':
				result += '\r';
				break;
			case 't':
				result += '\t';
				break;
			case 'u': {
				auto code = ParseHex4();
				if (code >= 0xD800 && code < 0xDC00 && json.substr(pos, 2) == "\\u") {
					pos += 2;
					auto low = ParseHex4();
					code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
				}
				AppendUTF8(result, code);
				break;
			}
			default:
				Fail();
			}
		}
	}

	JSONValue ParseValue(idx_t depth) {
		if (depth > 1000) {
			ThrowError(ErrorCode::INVALID_INPUT, "The query is nested too deeply to push it down");
		}
		SkipWhitespace();
		if (pos >= json.size()) {
			Fail();
		}
		JSONValue result;
		auto c = json[pos];
		if (c == '{') {
			pos++;
			result.kind = JSONValue::Kind::OBJECT;
			if (Consume('}')) {
				return result;
			}
			do {
				SkipWhitespace();
				auto key = ParseString();
				Expect(':');
				result.members.emplace_back(std::move(key), ParseValue(depth + 1));
			} while (Consume(','));
			Expect('}');
		} else if (c == '[') {
			pos++;
			result.kind = JSONValue::Kind::ARRAY;
			if (Consume(']')) {
				return result;
			}
			do {
				result.items.push_back(ParseValue(depth + 1));
			} while (Consume(','));
			Expect(']');
		} else if (c == '"') {
			result.kind = JSONValue::Kind::STRING;
			result.text = ParseString();
		} else if (ConsumeWord("true")) {
			result.kind = JSONValue::Kind::BOOLEAN;
			result.boolean = true;
		} else if (ConsumeWord("false")) {
			result.kind = JSONValue::Kind::BOOLEAN;
		} else if (ConsumeWord("null")) {
			result.kind = JSONValue::Kind::NUL;
		} else {
			auto start = pos;
			while (pos < json.size() &&
			       (std::isdigit(static_cast<unsigned char>(json[pos])) || json[pos] == '-' || json[pos] == '+' ||
			        json[pos] == '.' || json[pos] == 'e' || json[pos] == 'E')) {
				pos++;
			}
			if (start == pos) {
				Fail();
			}
			result.kind = JSONValue::Kind::NUMBER;
			result.text = std::string(json.substr(start, pos - start));
		}
		return result;
	}

private:
	std::string_view json;
	idx_t pos = 0;
};

const std::vector<JSONValue> &EmptyItems() {
	static const std::vector<JSONValue> empty;
	return empty;
}

} // namespace

const JSONValue *JSONValue::Get(std::string_view key) const {
	for (auto &member : members) {
		if (member.first == key) {
			return &member.second;
		}
	}
	return nullptr;
}

std::string JSONValue::GetString(std::string_view key) const {
	auto value = Get(key);
	return value && value->kind == Kind::STRING ? value->text : std::string();
}

const std::vector<JSONValue> &JSONValue::GetItems(std::string_view key) const {
	auto value = Get(key);
	return value && value->kind == Kind::ARRAY ? value->items : EmptyItems();
}

JSONValue JSONValue::Parse(std::string_view json) {
	return JSONParser(json).ParseDocument();
}

//===--------------------------------------------------------------------===//
// Writer
//===--------------------------------------------------------------------===//
namespace {

//! Thrown for a construct the writer cannot translate faithfully: the query is left to DuckDB
struct NotPushable {
	std::string reason;
};

[[noreturn]] void Decline(const std::string &reason) {
	throw NotPushable {reason};
}

//! What the writer knows of the type of an expression. Only expressions of these classes are written.
//! OTHER is a value of a type MySQL compares differently: only written in modifications, which run in MySQL anyway.
//! FLOAT values only compare with FLOAT columns, or with constants written as FLOAT.
enum class TypeClass : uint8_t {
	NUL,
	BOOLEAN,
	INTEGER,
	UNSIGNED,
	DECIMAL,
	DOUBLE,
	FLOAT,
	TEXT,
	DATE,
	TIMESTAMP,
	OTHER
};

bool IsNumeric(TypeClass type) {
	return type == TypeClass::INTEGER || type == TypeClass::UNSIGNED || type == TypeClass::DECIMAL ||
	       type == TypeClass::DOUBLE;
}

bool IsTemporal(TypeClass type) {
	return type == TypeClass::DATE || type == TypeClass::TIMESTAMP;
}

//! Whether values of the two classes compare the same way in MySQL as in DuckDB
bool Comparable(TypeClass a, TypeClass b) {
	if (a == TypeClass::NUL || b == TypeClass::NUL || a == b || a == TypeClass::OTHER || b == TypeClass::OTHER) {
		return true;
	}
	return (IsNumeric(a) && IsNumeric(b)) || (IsTemporal(a) && IsTemporal(b));
}

//! The class of a result combining the two, e.g. of the branches of a CASE
TypeClass Combine(TypeClass a, TypeClass b, const char *construct) {
	if (a == TypeClass::NUL) {
		return b;
	}
	if (b == TypeClass::NUL || a == b) {
		return a;
	}
	if (a == TypeClass::OTHER || b == TypeClass::OTHER) {
		return TypeClass::OTHER;
	}
	if (IsNumeric(a) && IsNumeric(b)) {
		if (a == TypeClass::DOUBLE || b == TypeClass::DOUBLE) {
			return TypeClass::DOUBLE;
		}
		if (a == TypeClass::DECIMAL || b == TypeClass::DECIMAL) {
			return TypeClass::DECIMAL;
		}
		return TypeClass::INTEGER;
	}
	Decline(std::string(construct) + " combines values of different types");
}

struct Written {
	std::string sql;
	TypeClass type;
	bool aggregate = false;
};

struct Relation {
	//! The name the relation is referred to by: its alias, or the name of the table
	std::string binding;
	//! What its columns are qualified with in the SQL
	std::string prefix;
	const MySQLTableInfo *info;
};

struct SelectItem {
	Written written;
	//! The alias the query gives the column, empty when it has none
	std::string alias;
};

class PushdownWriter {
public:
	PushdownWriter(Context &context, MySQLTransaction &transaction, bool modification = false)
	    : context(context), transaction(transaction), version(transaction.GetDatabase().GetVersion()),
	      type_config(transaction.GetTypeConfig()), collation(version.GetBinaryCollation()),
	      modification(modification) {
	}

	std::string WriteQuery(const JSONValue &node) {
		if (IsPlainScan(node)) {
			Decline("a plain scan of a table, which the table scan reads with its filters");
		}
		std::vector<TypeClass> types;
		return WriteQueryNode(node, types);
	}

	std::string WriteDelete(const JSONValue &node) {
		auto table = node.Get("table");
		if (!table) {
			Decline("a DELETE without table");
		}
		auto target = AddModifiedTable(*table).prefix;
		auto condition = node.Get("condition");
		std::string sql = "DELETE FROM " + target;
		auto &using_clauses = node.GetItems("using_clauses");
		if (!using_clauses.empty()) {
			// MySQL's multi-table DELETE lists the deleted table among the tables it reads
			sql += " USING " + target;
			for (auto &clause : using_clauses) {
				sql += ", " + WriteTableRef(clause);
			}
		}
		if (condition) {
			sql += " WHERE " + WriteCondition(*condition, Scope::WHERE);
		}
		return sql;
	}

	std::string WriteUpdate(const JSONValue &node) {
		auto table = node.Get("table");
		auto set_info = node.Get("set_info");
		if (!table || !set_info) {
			Decline("an UPDATE without table");
		}
		auto relation = AddModifiedTable(*table);
		auto &columns = set_info->GetItems("columns");
		auto &expressions = set_info->GetItems("expressions");
		if (columns.empty() || columns.size() != expressions.size()) {
			Decline("an UPDATE without assignments");
		}
		std::string sql = "UPDATE " + relation.prefix;
		std::string target_prefix;
		auto from_table = node.Get("from_table");
		if (from_table) {
			// MySQL's multi-table UPDATE: the other tables are listed after the updated one
			sql += ", " + WriteTableRef(*from_table);
			target_prefix = relation.prefix + ".";
		}
		sql += " SET ";
		std::set<std::string> assigned;
		for (idx_t i = 0; i < columns.size(); i++) {
			auto column_name = columns[i].kind == JSONValue::Kind::STRING ? columns[i].text : std::string();
			const MySQLColumnInfo *column = nullptr;
			for (auto &candidate : relation.info->columns) {
				if (mysqlutil::CIEquals(candidate.name, column_name)) {
					column = &candidate;
				}
			}
			if (!column) {
				Decline("the assignment of an unknown column");
			}
			auto target = ColumnClass(*column);
			std::string value;
			if (expressions[i].GetString("class") == "DEFAULT") {
				value = "DEFAULT";
			} else {
				referenced.clear();
				auto written = WriteExpression(expressions[i], Scope::WHERE);
				for (auto &name : referenced) {
					if (assigned.count(name) > 0) {
						// MySQL reads the value the column was assigned before in the statement
						Decline("an assignment reading a column assigned before");
					}
				}
				if (!modification && !Assignable(target, written.type)) {
					Decline("an assignment of a value of another type");
				}
				value = written.sql;
			}
			assigned.insert(mysqlutil::Lower(column->name));
			sql += (i > 0 ? ", " : "") + target_prefix + mysqlutil::WriteIdentifier(column->name) + " = " + value;
		}
		auto condition = set_info->Get("condition");
		if (condition) {
			sql += " WHERE " + WriteCondition(*condition, Scope::WHERE);
		}
		return sql;
	}

	//! Whether the query only reads columns of one table, which DuckDB's table scan does with filter pushdown
	static bool IsPlainScan(const JSONValue &node) {
		if (node.GetString("type") != "SELECT_NODE" || node.Get("group_expressions") || node.Get("having")) {
			return false;
		}
		auto from_table = node.Get("from_table");
		if (!from_table || from_table->GetString("type") != "BASE_TABLE") {
			return false;
		}
		for (auto &modifier : node.GetItems("modifiers")) {
			if (modifier.GetString("type") != "LIMIT_MODIFIER" || modifier.Get("offset")) {
				return false;
			}
		}
		for (auto &expr : node.GetItems("select_list")) {
			auto expression_class = expr.GetString("class");
			if (expression_class != "COLUMN_REF" && expression_class != "STAR") {
				return false;
			}
		}
		return true;
	}

private:
	static bool Assignable(TypeClass target, TypeClass value) {
		if (value == TypeClass::NUL || target == value) {
			return true;
		}
		switch (target) {
		case TypeClass::INTEGER:
		case TypeClass::UNSIGNED:
			return value == TypeClass::INTEGER || value == TypeClass::UNSIGNED;
		case TypeClass::DECIMAL:
			return value == TypeClass::INTEGER || value == TypeClass::UNSIGNED;
		case TypeClass::DOUBLE:
			return IsNumeric(value);
		case TypeClass::TIMESTAMP:
			return value == TypeClass::DATE;
		default:
			return false;
		}
	}

	//===--------------------------------------------------------------------===//
	// Query nodes
	//===--------------------------------------------------------------------===//
	std::string WriteQueryNode(const JSONValue &node, std::vector<TypeClass> &types) {
		auto type = node.GetString("type");
		auto cte_map = node.Get("cte_map");
		if (cte_map && (!cte_map->items.empty() || !cte_map->members.empty())) {
			Decline("common table expressions");
		}
		if (type == "SELECT_NODE") {
			return WriteSelectNode(node, types);
		}
		if (type == "SET_OPERATION_NODE") {
			return WriteSetOperationNode(node, types);
		}
		Decline("a query of type " + type);
	}

	std::string WriteSetOperationNode(const JSONValue &node, std::vector<TypeClass> &types) {
		auto setop_type = node.GetString("setop_type");
		// the serializer omits setop_all when it holds its default, true
		auto all_value = node.Get("setop_all");
		bool all = !all_value || all_value->boolean;
		std::string op;
		if (setop_type == "UNION") {
			op = all ? " UNION ALL " : " UNION ";
		} else if ((setop_type == "EXCEPT" || setop_type == "INTERSECT") && version.SupportsExceptIntersect(all)) {
			op = " " + setop_type + (all ? " ALL " : " ");
		} else {
			Decline("the set operation " + setop_type + (all ? " ALL" : ""));
		}
		std::string sql;
		auto &children = node.GetItems("children");
		if (children.size() < 2) {
			Decline("a set operation without two inputs");
		}
		for (idx_t i = 0; i < children.size(); i++) {
			auto &child = children[i];
			if (child.GetString("type") != "SELECT_NODE" || !child.GetItems("modifiers").empty()) {
				Decline("a set operation of queries that are not plain SELECTs");
			}
			std::vector<TypeClass> child_types;
			auto child_sql = WriteSelectNode(child, child_types, true);
			if (i == 0) {
				types = child_types;
			} else {
				if (child_types.size() != types.size()) {
					Decline("a set operation of queries with different numbers of columns");
				}
				for (idx_t c = 0; c < types.size(); c++) {
					types[c] = Combine(types[c], child_types[c], "a set operation");
				}
				sql += op;
			}
			sql += "(" + child_sql + ")";
		}
		std::string orders;
		std::string limit;
		for (auto &modifier : node.GetItems("modifiers")) {
			auto modifier_type = modifier.GetString("type");
			if (modifier_type == "ORDER_MODIFIER") {
				for (auto &order : modifier.GetItems("orders")) {
					auto expression = order.Get("expression");
					int64_t position;
					if (!expression || !IntegerConstant(*expression, position) || position < 1 ||
					    position > static_cast<int64_t>(types.size())) {
						Decline("a set operation ordered by something else than column positions");
					}
					Written key {"`__u`." + mysqlutil::WriteIdentifier("c" + std::to_string(position - 1)),
					             types[position - 1]};
					orders += (orders.empty() ? "" : ", ") + OrderTerm(key, order);
				}
			} else if (modifier_type == "LIMIT_MODIFIER") {
				limit = WriteLimit(modifier);
			} else {
				Decline("the modifier " + modifier_type + " of a set operation");
			}
		}
		if (orders.empty() && limit.empty()) {
			return sql;
		}
		std::string result = "SELECT * FROM (" + sql + ") AS `__u`";
		if (!orders.empty()) {
			result += " ORDER BY " + orders;
		}
		return result + limit;
	}

	std::string WriteSelectNode(const JSONValue &node, std::vector<TypeClass> &types,
	                            bool set_operation_input = false) {
		static const char *KNOWN[] = {
		    "type",         "modifiers",         "cte_map",    "select_list",        "from_table",
		    "where_clause", "group_expressions", "group_sets", "aggregate_handling", "having"};
		for (auto &member : node.members) {
			bool known = false;
			for (auto key : KNOWN) {
				known = known || member.first == key;
			}
			if (!known) {
				Decline("the clause " + member.first);
			}
		}
		auto aggregate_handling = node.GetString("aggregate_handling");
		if (!aggregate_handling.empty() && aggregate_handling != "STANDARD_HANDLING") {
			Decline("GROUP BY ALL");
		}
		relations.clear();
		select_items.clear();
		auto from_table = node.Get("from_table");
		std::string from;
		if (from_table && from_table->GetString("type") != "EMPTY_FROM") {
			from = WriteTableRef(*from_table);
		}
		bool distinct = false;
		const JSONValue *order_modifier = nullptr;
		const JSONValue *limit_modifier = nullptr;
		for (auto &modifier : node.GetItems("modifiers")) {
			auto modifier_type = modifier.GetString("type");
			if (modifier_type == "DISTINCT_MODIFIER" && modifier.GetItems("distinct_on_targets").empty()) {
				distinct = true;
			} else if (modifier_type == "ORDER_MODIFIER" && !order_modifier) {
				order_modifier = &modifier;
			} else if (modifier_type == "LIMIT_MODIFIER" && !limit_modifier) {
				limit_modifier = &modifier;
			} else {
				Decline("the modifier " + modifier_type);
			}
		}
		auto &groups = node.GetItems("group_expressions");
		bool grouped = !groups.empty();
		// the select list first: the other clauses can refer to its aliases
		for (auto &expr : node.GetItems("select_list")) {
			if (expr.GetString("class") == "STAR") {
				ExpandStar(expr);
				continue;
			}
			SelectItem item;
			item.written = WriteExpression(expr, Scope::SELECT_LIST);
			item.alias = expr.GetString("alias");
			select_items.push_back(std::move(item));
		}
		if (select_items.empty()) {
			Decline("a query without columns");
		}
		// the strings of the groups and of distinct rows are compared by their bytes
		bool binary_items = distinct || set_operation_input || grouped;
		std::string sql = distinct ? "SELECT DISTINCT " : "SELECT ";
		for (idx_t i = 0; i < select_items.size(); i++) {
			auto &item = select_items[i];
			types.push_back(item.written.type);
			auto item_sql = binary_items ? Binary(item.written) : item.written.sql;
			if (grouped && !item.written.aggregate && version.server_type == MySQLServerType::MYSQL) {
				// the column depends on the groups, which ONLY_FULL_GROUP_BY does not always see
				item_sql = "ANY_VALUE(" + item_sql + ")";
			}
			sql += i > 0 ? ", " : "";
			sql += item_sql + " AS " + mysqlutil::WriteIdentifier("c" + std::to_string(i));
		}
		if (!from.empty()) {
			sql += " FROM " + from;
		}
		auto where = node.Get("where_clause");
		if (where) {
			sql += " WHERE " + WriteCondition(*where, Scope::WHERE);
		}
		if (grouped) {
			auto &sets = node.GetItems("group_sets");
			if (sets.size() != 1 || sets[0].items.size() != groups.size()) {
				Decline("GROUPING SETS, ROLLUP or CUBE");
			}
			std::string keys;
			for (auto &group : groups) {
				int64_t position;
				Written key;
				if (IntegerConstant(group, position)) {
					if (position < 1 || position > static_cast<int64_t>(select_items.size())) {
						Decline("a GROUP BY position out of range");
					}
					key = select_items[position - 1].written;
				} else {
					key = WriteExpression(group, Scope::WHERE);
				}
				if (key.aggregate) {
					Decline("an aggregate in GROUP BY");
				}
				keys += (keys.empty() ? "" : ", ") + Binary(key);
			}
			sql += " GROUP BY " + keys;
		}
		auto having = node.Get("having");
		if (having) {
			sql += " HAVING " + WriteCondition(*having, Scope::HAVING);
		}
		if (order_modifier) {
			std::string orders;
			for (auto &order : order_modifier->GetItems("orders")) {
				auto expression = order.Get("expression");
				if (!expression) {
					Decline("an ORDER BY without expression");
				}
				int64_t position;
				Written key;
				if (IntegerConstant(*expression, position)) {
					if (position < 1 || position > static_cast<int64_t>(select_items.size())) {
						Decline("an ORDER BY position out of range");
					}
					key = select_items[position - 1].written;
				} else {
					key = WriteExpression(*expression, Scope::ORDER);
				}
				if (grouped && !key.aggregate && version.server_type == MySQLServerType::MYSQL) {
					Decline("an ORDER BY of a grouped query");
				}
				orders += (orders.empty() ? "" : ", ") + OrderTerm(key, order);
			}
			sql += " ORDER BY " + orders;
		}
		if (limit_modifier) {
			sql += WriteLimit(*limit_modifier);
		}
		return sql;
	}

	std::string WriteLimit(const JSONValue &modifier) {
		std::string sql;
		auto limit = modifier.Get("limit");
		auto offset = modifier.Get("offset");
		int64_t value;
		if (limit) {
			if (!IntegerConstant(*limit, value) || value < 0) {
				Decline("a LIMIT that is not a constant row count");
			}
			sql += " LIMIT " + std::to_string(value);
		} else {
			sql += " LIMIT 18446744073709551615";
		}
		if (offset) {
			if (!IntegerConstant(*offset, value) || value < 0) {
				Decline("an OFFSET that is not a constant row count");
			}
			sql += " OFFSET " + std::to_string(value);
		}
		auto limit_type = modifier.GetString("limit_type");
		if (!limit_type.empty() && limit_type != "ROW_COUNT") {
			Decline("a LIMIT of type " + limit_type);
		}
		return sql;
	}

	//! A term of ORDER BY: MySQL sorts NULLs first ascending, DuckDB as the query or its settings say
	std::string OrderTerm(const Written &key, const JSONValue &order) {
		if (key.type == TypeClass::BOOLEAN && key.aggregate) {
			Decline("an ORDER BY of a boolean aggregate");
		}
		auto type = order.GetString("type");
		bool descending;
		if (type == "ASCENDING") {
			descending = false;
		} else if (type == "DESCENDING") {
			descending = true;
		} else if (type == "ORDER_DEFAULT") {
			auto setting = SettingText("default_order");
			if (setting.empty() || setting == "asc" || setting == "ascending") {
				descending = false;
			} else if (setting == "desc" || setting == "descending") {
				descending = true;
			} else {
				Decline("default_order " + setting);
			}
		} else {
			Decline("the order " + type);
		}
		auto null_order = order.GetString("null_order");
		bool nulls_first;
		if (null_order == "NULLS FIRST" || null_order == "NULLS_FIRST") {
			nulls_first = true;
		} else if (null_order == "NULLS LAST" || null_order == "NULLS_LAST") {
			nulls_first = false;
		} else if (null_order == "ORDER_DEFAULT" || null_order.empty()) {
			auto setting = SettingText("default_null_order");
			if (setting.empty() || setting == "nulls_last" || setting == "nulls last") {
				nulls_first = false;
			} else if (setting == "nulls_first" || setting == "nulls first") {
				nulls_first = true;
			} else if (setting == "nulls_first_on_asc_last_on_desc" || setting == "sqlite" || setting == "mysql") {
				nulls_first = !descending;
			} else if (setting == "nulls_last_on_asc_first_on_desc" || setting == "postgres") {
				nulls_first = descending;
			} else {
				Decline("default_null_order " + setting);
			}
		} else {
			Decline("the null order " + null_order);
		}
		auto sql = Binary(key);
		std::string direction = descending ? " DESC" : " ASC";
		return "(" + sql + " IS NULL)" + (nulls_first ? " DESC" : " ASC") + ", " + sql + direction;
	}

	std::string SettingText(const char *name) {
		auto setting = StringSetting(context, name);
		return setting ? mysqlutil::Lower(*setting) : std::string();
	}

	//===--------------------------------------------------------------------===//
	// Table references
	//===--------------------------------------------------------------------===//
	const MySQLTable &FindTable(const JSONValue &ref) {
		auto schema = ref.GetString("schema_name");
		if (!ref.GetString("catalog_name").empty()) {
			Decline("a table of another catalog");
		}
		auto &database = transaction.GetDatabase();
		if (schema.empty() || schema == "main") {
			schema = database.GetDefaultSchema();
			if (schema.empty()) {
				Decline("a table without schema");
			}
		}
		auto qualified = ref.Get("qualified_name");
		if (qualified && qualified->GetItems("path").size() > 3) {
			Decline("a table of a nested schema");
		}
		auto table_name = ref.GetString("table_name");
		auto table = transaction.FindTableForPushdown(context, schema, table_name);
		if (!table) {
			Decline("the unknown table " + table_name);
		}
		return *table;
	}

	const Relation &AddModifiedTable(const JSONValue &ref) {
		if (ref.GetString("type") != "BASE_TABLE" || ref.Get("sample")) {
			Decline("a modification of something else than a table");
		}
		auto &table = FindTable(ref);
		auto &info = table.GetInfo();
		modified_table = &info;
		auto alias = ref.GetString("alias");
		Relation relation;
		relation.binding = alias.empty() ? info.name : alias;
		relation.prefix = mysqlutil::WriteIdentifier(info.schema) + "." + mysqlutil::WriteIdentifier(info.name);
		relation.info = &info;
		relations.clear();
		relations.push_back(relation);
		return relations.back();
	}

	std::string WriteTableRef(const JSONValue &ref) {
		auto type = ref.GetString("type");
		if (ref.Get("sample") || !ref.GetItems("column_name_alias").empty()) {
			Decline("a table reference with a sample or column aliases");
		}
		if (type == "BASE_TABLE") {
			return WriteBaseTable(ref);
		}
		if (type == "JOIN") {
			auto left = ref.Get("left");
			auto right = ref.Get("right");
			if (!left || !right || !ref.GetItems("using_columns").empty()) {
				Decline("a join with USING");
			}
			auto join_type = ref.GetString("join_type");
			auto ref_type = ref.GetString("ref_type");
			auto left_sql = WriteTableRef(*left);
			auto right_sql = WriteTableRef(*right);
			if (ref_type == "CROSS") {
				return "(" + left_sql + " CROSS JOIN " + right_sql + ")";
			}
			if (ref_type != "REGULAR") {
				Decline("a join of type " + ref_type);
			}
			const char *keyword;
			if (join_type == "INNER") {
				keyword = " JOIN ";
			} else if (join_type == "LEFT") {
				keyword = " LEFT JOIN ";
			} else if (join_type == "RIGHT") {
				keyword = " RIGHT JOIN ";
			} else {
				Decline("a join of type " + join_type);
			}
			auto condition = ref.Get("condition");
			if (!condition) {
				Decline("a join without condition");
			}
			return "(" + left_sql + keyword + right_sql + " ON " + WriteCondition(*condition, Scope::WHERE) + ")";
		}
		Decline("a table reference of type " + type);
	}

	std::string WriteBaseTable(const JSONValue &ref) {
		auto &table = FindTable(ref);
		auto &info = table.GetInfo();
		auto alias = ref.GetString("alias");
		Relation relation;
		relation.binding = alias.empty() ? info.name : alias;
		relation.prefix = mysqlutil::WriteIdentifier(relation.binding);
		relation.info = &info;
		for (auto &existing : relations) {
			if (mysqlutil::CIEquals(existing.binding, relation.binding)) {
				Decline("two tables named " + relation.binding);
			}
		}
		relations.push_back(relation);
		return mysqlutil::WriteIdentifier(info.schema) + "." + mysqlutil::WriteIdentifier(info.name) + " AS " +
		       relation.prefix;
	}

	void ExpandStar(const JSONValue &star) {
		for (auto &member : star.members) {
			if (member.first != "class" && member.first != "type" && member.first != "relation_name" &&
			    member.first != "columns" && member.first != "alias") {
				Decline("a * with " + member.first);
			}
		}
		auto columns = star.Get("columns");
		if (columns && columns->boolean) {
			Decline("COLUMNS(*)");
		}
		auto relation_name = star.GetString("relation_name");
		bool found = false;
		for (auto &relation : relations) {
			if (!relation_name.empty() && !mysqlutil::CIEquals(relation.binding, relation_name)) {
				continue;
			}
			found = true;
			for (auto &column : relation.info->columns) {
				SelectItem item;
				item.written = WriteColumn(relation, column);
				item.alias = column.name;
				select_items.push_back(std::move(item));
			}
		}
		if (!found) {
			Decline("a * of an unknown table");
		}
	}

	//===--------------------------------------------------------------------===//
	// Expressions
	//===--------------------------------------------------------------------===//
	//! Where an expression is: decides how a name that is not a column is resolved
	enum class Scope : uint8_t { SELECT_LIST, WHERE, HAVING, ORDER };

	static bool IntegerConstant(const JSONValue &expr, int64_t &result) {
		if (expr.GetString("class") != "CONSTANT") {
			return false;
		}
		auto literal = expr.Get("literal");
		if (!literal || literal->GetString("kind") != "INTEGER") {
			return false;
		}
		return ParseInteger(literal->GetString("text"), result);
	}

	static bool ParseInteger(const std::string &text, int64_t &result) {
		std::string digits;
		for (auto c : text) {
			if (c != '_') {
				digits += c;
			}
		}
		if (digits.empty() || digits.size() > 20) {
			return false;
		}
		errno = 0;
		char *end = nullptr;
		auto value = std::strtoll(digits.c_str(), &end, 10);
		if (errno != 0 || *end != '\0') {
			return false;
		}
		result = value;
		return true;
	}

	//! The SQL of a string compared by its bytes, as DuckDB compares strings
	std::string Binary(const Written &written) {
		if (written.type != TypeClass::TEXT) {
			return written.sql;
		}
		if (collation.empty()) {
			Decline("a comparison of strings on a server without NO PAD binary collation");
		}
		return "(CONVERT(" + written.sql + " USING utf8mb4) COLLATE " + collation + ")";
	}

	TypeClass ColumnClass(const MySQLColumnInfo &column) {
		auto &type = column.duckdb_type;
		auto mysql_type = mysqlutil::Lower(column.type.type_name);
		if (type == "BOOLEAN") {
			return TypeClass::BOOLEAN;
		}
		if (type == "TINYINT" || type == "SMALLINT" || type == "INTEGER" || type == "BIGINT") {
			return TypeClass::INTEGER;
		}
		if (type == "UTINYINT" || type == "USMALLINT" || type == "UINTEGER" || type == "UBIGINT") {
			return TypeClass::UNSIGNED;
		}
		if (type == "DOUBLE" && mysql_type == "double") {
			return TypeClass::DOUBLE;
		}
		if (type == "FLOAT" && mysql_type == "float") {
			return TypeClass::FLOAT;
		}
		if (mysqlutil::StartsWith(type, "DECIMAL")) {
			return TypeClass::DECIMAL;
		}
		if (type == "VARCHAR" && (mysql_type == "char" || mysql_type == "varchar" || mysql_type == "text" ||
		                          mysql_type == "tinytext" || mysql_type == "mediumtext" || mysql_type == "longtext")) {
			return TypeClass::TEXT;
		}
		if (type == "DATE" && mysql_type == "date") {
			return TypeClass::DATE;
		}
		if (type == "TIMESTAMP" && (mysql_type == "datetime" || mysql_type == "timestamp")) {
			return TypeClass::TIMESTAMP;
		}
		// floats, enums, sets, JSON, times, blobs and bits compare differently in MySQL
		if (modification) {
			return TypeClass::OTHER;
		}
		Decline("the column " + column.name + " of type " + column.type.column_type);
	}

	Written WriteColumn(const Relation &relation, const MySQLColumnInfo &column) {
		auto sql = relation.prefix + "." + mysqlutil::WriteIdentifier(column.name);
		if (relation.info == modified_table) {
			referenced.insert(mysqlutil::Lower(column.name));
		}
		auto type = ColumnClass(column);
		switch (type) {
		case TypeClass::BOOLEAN:
			return {"(" + sql + " <> 0)", type};
		case TypeClass::DATE:
		case TypeClass::TIMESTAMP: {
			// zero (and, optionally, incomplete) dates are read as NULL
			std::string null_date;
			if (type_config.incomplete_dates_as_nulls && mysqlutil::Lower(column.type.type_name) != "timestamp") {
				null_date = "(MONTH(" + sql + ") = 0 OR DAYOFMONTH(" + sql + ") = 0)";
			} else {
				null_date = "(" + sql + " + 0 = 0)";
			}
			return {"IF(" + null_date + ", NULL, " + sql + ")", type};
		}
		default:
			return {sql, type};
		}
	}

	Written WriteColumnRef(const JSONValue &expr, Scope scope) {
		auto &names = expr.GetItems("column_names");
		if (names.size() == 2) {
			for (auto &relation : relations) {
				if (!mysqlutil::CIEquals(relation.binding, names[0].text)) {
					continue;
				}
				for (auto &column : relation.info->columns) {
					if (mysqlutil::CIEquals(column.name, names[1].text)) {
						return WriteColumn(relation, column);
					}
				}
			}
			Decline("the column " + names[0].text + "." + names[1].text);
		}
		if (names.size() != 1) {
			Decline("a qualified column reference");
		}
		auto &name = names[0].text;
		if (scope == Scope::ORDER) {
			// ORDER BY refers to the columns of the result first
			auto alias = FindAlias(name);
			if (alias) {
				return *alias;
			}
		}
		const Relation *found_relation = nullptr;
		const MySQLColumnInfo *found_column = nullptr;
		for (auto &relation : relations) {
			for (auto &column : relation.info->columns) {
				if (mysqlutil::CIEquals(column.name, name)) {
					if (found_column) {
						Decline("the ambiguous column " + name);
					}
					found_relation = &relation;
					found_column = &column;
				}
			}
		}
		if (found_column) {
			return WriteColumn(*found_relation, *found_column);
		}
		if (scope != Scope::SELECT_LIST) {
			auto alias = FindAlias(name);
			if (alias) {
				return *alias;
			}
		}
		Decline("the column " + name);
	}

	//! A column of the result the query names `name`: written as the expression it stands for
	std::optional<Written> FindAlias(const std::string &name) {
		std::optional<Written> result;
		for (auto &item : select_items) {
			if (mysqlutil::CIEquals(item.alias, name)) {
				if (result) {
					Decline("the ambiguous alias " + name);
				}
				result = item.written;
			}
		}
		if (result) {
			result->sql = "(" + result->sql + ")";
		}
		return result;
	}

	std::string WriteCondition(const JSONValue &expr, Scope scope) {
		auto written = WriteExpression(expr, scope);
		if (written.type != TypeClass::BOOLEAN && written.type != TypeClass::NUL) {
			Decline("a condition that is not a boolean");
		}
		return written.sql;
	}

	static bool IsDate(const std::string &text) {
		if (text.size() != 10 || text[4] != '-' || text[7] != '-') {
			return false;
		}
		for (idx_t i = 0; i < text.size(); i++) {
			if (i != 4 && i != 7 && !std::isdigit(static_cast<unsigned char>(text[i]))) {
				return false;
			}
		}
		auto month = std::stoi(text.substr(5, 2));
		auto day = std::stoi(text.substr(8, 2));
		return month >= 1 && month <= 12 && day >= 1 && day <= 31;
	}

	static bool IsTimestamp(const std::string &text) {
		if (text.size() < 19 || !IsDate(text.substr(0, 10)) || (text[10] != ' ' && text[10] != 'T') ||
		    text[13] != ':' || text[16] != ':') {
			return false;
		}
		for (idx_t i = 11; i < text.size(); i++) {
			if (i == 13 || i == 16 || (i == 19 && text[i] == '.')) {
				continue;
			}
			if (!std::isdigit(static_cast<unsigned char>(text[i]))) {
				return false;
			}
		}
		return text.size() == 19 || (text[19] == '.' && text.size() > 20 && text.size() <= 26);
	}

	//! MySQL has no literals with a time zone: like the original extension, a TIMESTAMP WITH TIME ZONE literal is
	//! written as the timestamp in DuckDB's session time zone, as DuckDB casts it to compare it with or assign it to a
	//! DATETIME or TIMESTAMP column
	Written WriteTimestampTzLiteral(const std::string &text) {
		auto &factory = context.GetFactory();
		std::string local;
		try {
			auto value = Value::Create(factory, varchar_t(text))
			                 .Cast(factory, factory.CreateType(LogicalTypeId::TIMESTAMP_TZ))
			                 .Cast(factory, factory.CreateType(LogicalTypeId::TIMESTAMP));
			local = value.ToText();
		} catch (std::exception &) {
			Decline("a TIMESTAMP WITH TIME ZONE literal DuckDB cannot convert");
		}
		if (!IsTimestamp(local)) {
			Decline("a TIMESTAMP WITH TIME ZONE literal out of the range of MySQL");
		}
		return {"TIMESTAMP " + mysqlutil::WriteLiteral(local), TypeClass::TIMESTAMP};
	}

	Written WriteCast(const JSONValue &expr, Scope scope) {
		auto child = expr.Get("child");
		auto try_cast = expr.Get("try_cast");
		if (!child || (try_cast && try_cast->boolean)) {
			Decline("a TRY_CAST");
		}
		std::string target;
		auto cast_type = expr.Get("cast_type");
		auto type_expr = expr.Get("type_expr");
		if (cast_type && !cast_type->GetString("id").empty() && !cast_type->Get("type_info")) {
			target = cast_type->GetString("id");
		} else if (type_expr && type_expr->GetString("catalog").empty() && type_expr->GetString("schema").empty() &&
		           type_expr->GetItems("children").empty()) {
			target = mysqlutil::Upper(type_expr->GetString("type_name"));
		}
		if (target.empty()) {
			Decline("a cast to a type with parameters");
		}
		if (target == "TIMESTAMP_US") {
			// the name DuckDB writes for TIMESTAMP when it folds a constant
			target = "TIMESTAMP";
		}
		if (child->GetString("class") == "CONSTANT") {
			auto literal = child->Get("literal");
			if (literal && literal->GetString("kind") == "STRING") {
				auto text = literal->GetString("text");
				if (target == "DATE" && IsDate(text)) {
					return {"DATE " + mysqlutil::WriteLiteral(text), TypeClass::DATE};
				}
				if (target == "TIMESTAMP" && IsTimestamp(text)) {
					return {"TIMESTAMP " + mysqlutil::WriteLiteral(text), TypeClass::TIMESTAMP};
				}
				if (target == "TIMESTAMPTZ" || target == "TIMESTAMP_TZ" || target == "TIMESTAMP WITH TIME ZONE") {
					return WriteTimestampTzLiteral(text);
				}
				if (target == "TIME" && modification && text.find('\0') == std::string::npos) {
					return {"TIME " + mysqlutil::WriteLiteral(text), TypeClass::OTHER};
				}
			}
		}
		auto written = WriteExpression(*child, scope);
		if (target == "DOUBLE" && IsNumeric(written.type)) {
			return {"(" + written.sql + " * 1e0)", TypeClass::DOUBLE, written.aggregate};
		}
		if (target == "TIMESTAMP" && written.type == TypeClass::DATE) {
			return {"CAST(" + written.sql + " AS DATETIME)", TypeClass::TIMESTAMP, written.aggregate};
		}
		Decline("a cast to " + target);
	}

	Written WriteConstant(const JSONValue &expr) {
		auto literal = expr.Get("literal");
		if (!literal) {
			Decline("a constant without literal");
		}
		auto kind = literal->GetString("kind");
		auto text = literal->GetString("text");
		if (kind == "NULL_LITERAL") {
			return {"NULL", TypeClass::NUL};
		}
		if (kind == "BOOLEAN") {
			return {text == "true" ? "TRUE" : "FALSE", TypeClass::BOOLEAN};
		}
		if (kind == "INTEGER") {
			int64_t value;
			if (!ParseInteger(text, value)) {
				Decline("the integer constant " + text);
			}
			return {std::to_string(value), TypeClass::INTEGER};
		}
		if (kind == "NUMERIC") {
			idx_t digits = 0;
			for (auto c : text) {
				if (std::isdigit(static_cast<unsigned char>(c))) {
					digits++;
				} else if (c != '.' && c != '-') {
					Decline("the number " + text);
				}
			}
			if (digits > 38) {
				Decline("the number " + text);
			}
			return {text, TypeClass::DECIMAL};
		}
		if (kind == "STRING") {
			if (text.find('\0') != std::string::npos) {
				Decline("a string with a NUL byte");
			}
			return {mysqlutil::WriteLiteral(text), TypeClass::TEXT};
		}
		Decline("a constant of kind " + kind);
	}

	//! A numeric constant as MySQL compares it with a FLOAT column: the double of the float, cast to FLOAT
	static std::optional<std::string> FloatLiteral(const JSONValue &expr) {
		auto constant = &expr;
		if (expr.GetString("class") == "CAST") {
			// only a constant DuckDB reads as a FLOAT compares as one
			auto cast_type = expr.Get("cast_type");
			auto type_expr = expr.Get("type_expr");
			auto target = mysqlutil::Upper(cast_type   ? cast_type->GetString("id")
			                               : type_expr ? type_expr->GetString("type_name")
			                                           : std::string());
			constant = expr.Get("child");
			if (!constant || (target != "FLOAT" && target != "REAL" && target != "FLOAT4")) {
				return std::nullopt;
			}
		}
		if (constant->GetString("class") != "CONSTANT") {
			return std::nullopt;
		}
		auto literal = constant->Get("literal");
		auto kind = literal ? literal->GetString("kind") : std::string();
		if (kind != "INTEGER" && kind != "NUMERIC") {
			return std::nullopt;
		}
		std::string digits;
		for (auto c : literal->GetString("text")) {
			if (c != '_') {
				digits += c;
			}
		}
		errno = 0;
		char *end = nullptr;
		auto value = std::strtof(digits.c_str(), &end);
		if (digits.empty() || errno != 0 || *end != '\0' || !std::isfinite(value)) {
			return std::nullopt;
		}
		char buffer[64];
		snprintf(buffer, sizeof(buffer), "%.17g", static_cast<double>(value));
		std::string text(buffer);
		// a double literal: MySQL reads a literal without an exponent as a DECIMAL
		if (text.find('e') == std::string::npos) {
			text += "e0";
		}
		return "CAST(" + text + " AS FLOAT)";
	}

	//! The side of a comparison with a FLOAT on the other side
	Written WriteFloatOperand(const JSONValue &expr, const Written &other, Scope scope) {
		if (other.type == TypeClass::FLOAT) {
			auto literal = FloatLiteral(expr);
			if (literal) {
				return {*literal, TypeClass::FLOAT};
			}
		}
		return WriteExpression(expr, scope);
	}

	Written WriteComparison(const std::string &op, const JSONValue &left_expr, const JSONValue &right_expr,
	                        Scope scope) {
		auto left = WriteExpression(left_expr, scope);
		auto right = WriteFloatOperand(right_expr, left, scope);
		if (right.type == TypeClass::FLOAT && left.type != TypeClass::FLOAT) {
			left = WriteFloatOperand(left_expr, right, scope);
		}
		bool mixed = !Comparable(left.type, right.type);
		if (mixed && !modification) {
			Decline("a comparison of values of different types");
		}
		if (left.type == TypeClass::NUL && right.type == TypeClass::NUL) {
			Decline("a comparison of NULLs");
		}
		bool aggregate = left.aggregate || right.aggregate;
		// values of different types are compared as MySQL converts them
		auto left_sql = mixed ? left.sql : Binary(left);
		auto right_sql = mixed ? right.sql : Binary(right);
		if (op == "DISTINCT") {
			return {"(NOT (" + left_sql + " <=> " + right_sql + "))", TypeClass::BOOLEAN, aggregate};
		}
		if (op == "NOT DISTINCT") {
			return {"(" + left_sql + " <=> " + right_sql + ")", TypeClass::BOOLEAN, aggregate};
		}
		return {"(" + left_sql + " " + op + " " + right_sql + ")", TypeClass::BOOLEAN, aggregate};
	}

	std::vector<const JSONValue *> Children(const JSONValue &expr) {
		std::vector<const JSONValue *> result;
		for (auto &child : expr.GetItems("children")) {
			result.push_back(&child);
		}
		return result;
	}

	Written WriteExpression(const JSONValue &expr, Scope scope) {
		auto expression_class = expr.GetString("class");
		auto type = expr.GetString("type");
		if (expression_class == "COLUMN_REF") {
			return WriteColumnRef(expr, scope);
		}
		if (expression_class == "CONSTANT") {
			return WriteConstant(expr);
		}
		if (expression_class == "CAST") {
			return WriteCast(expr, scope);
		}
		if (expression_class == "COMPARISON") {
			static const std::map<std::string, const char *> OPERATORS = {
			    {"COMPARE_EQUAL", "="},
			    {"COMPARE_NOTEQUAL", "<>"},
			    {"COMPARE_LESSTHAN", "<"},
			    {"COMPARE_GREATERTHAN", ">"},
			    {"COMPARE_LESSTHANOREQUALTO", "<="},
			    {"COMPARE_GREATERTHANOREQUALTO", ">="},
			    {"COMPARE_DISTINCT_FROM", "DISTINCT"},
			    {"COMPARE_NOT_DISTINCT_FROM", "NOT DISTINCT"}};
			auto op = OPERATORS.find(type);
			auto left = expr.Get("left");
			auto right = expr.Get("right");
			if (op == OPERATORS.end() || !left || !right) {
				Decline("the comparison " + type);
			}
			return WriteComparison(op->second, *left, *right, scope);
		}
		if (expression_class == "CONJUNCTION") {
			const char *op = type == "CONJUNCTION_AND" ? " AND " : type == "CONJUNCTION_OR" ? " OR " : nullptr;
			auto children = Children(expr);
			if (!op || children.empty()) {
				Decline("the conjunction " + type);
			}
			std::string sql;
			bool aggregate = false;
			for (auto child : children) {
				auto written = WriteExpression(*child, scope);
				if (written.type != TypeClass::BOOLEAN && written.type != TypeClass::NUL) {
					Decline("a condition that is not a boolean");
				}
				aggregate = aggregate || written.aggregate;
				sql += (sql.empty() ? "" : op) + written.sql;
			}
			return {"(" + sql + ")", TypeClass::BOOLEAN, aggregate};
		}
		if (expression_class == "BETWEEN") {
			auto input = expr.Get("input");
			auto lower = expr.Get("lower");
			auto upper = expr.Get("upper");
			if (!input || !lower || !upper) {
				Decline("a BETWEEN without bounds");
			}
			auto low = WriteComparison(">=", *input, *lower, scope);
			auto high = WriteComparison("<=", *input, *upper, scope);
			return {"(" + low.sql + " AND " + high.sql + ")", TypeClass::BOOLEAN, low.aggregate || high.aggregate};
		}
		if (expression_class == "OPERATOR") {
			return WriteOperator(expr, type, scope);
		}
		if (expression_class == "CASE") {
			return WriteCase(expr, scope);
		}
		if (expression_class == "FUNCTION") {
			return WriteFunction(expr, scope);
		}
		if (expression_class == "SUBQUERY" && modification) {
			return WriteSubquery(expr, scope);
		}
		Decline("an expression of class " + expression_class);
	}

	//! An uncorrelated subquery of a modification, written by a writer of its own
	Written WriteSubquery(const JSONValue &expr, Scope scope) {
		auto statement = expr.Get("subquery");
		auto node = statement ? statement->Get("node") : nullptr;
		if (!node) {
			Decline("a subquery without query");
		}
		PushdownWriter writer(context, transaction);
		std::vector<TypeClass> types;
		auto sql = "(" + writer.WriteQueryNode(*node, types) + ")";
		auto subquery_type = expr.GetString("subquery_type");
		if (subquery_type == "EXISTS") {
			return {"(EXISTS " + sql + ")", TypeClass::BOOLEAN};
		}
		if (subquery_type == "NOT_EXISTS") {
			return {"(NOT EXISTS " + sql + ")", TypeClass::BOOLEAN};
		}
		if (types.size() != 1) {
			Decline("a subquery of more than one column");
		}
		if (subquery_type == "SCALAR") {
			return {sql, types[0]};
		}
		auto child = expr.Get("child");
		if (subquery_type != "ANY" || !child || expr.GetString("comparison_type") != "COMPARE_EQUAL") {
			Decline("a subquery of type " + subquery_type);
		}
		auto input = WriteExpression(*child, scope);
		auto input_sql = Comparable(input.type, types[0]) ? Binary(input) : input.sql;
		return {"(" + input_sql + " IN " + sql + ")", TypeClass::BOOLEAN, input.aggregate};
	}

	Written WriteOperator(const JSONValue &expr, const std::string &type, Scope scope) {
		auto children = Children(expr);
		if (children.empty()) {
			Decline("the operator " + type);
		}
		if (type == "OPERATOR_NOT" && children.size() == 1) {
			auto child = WriteExpression(*children[0], scope);
			if (child.type != TypeClass::BOOLEAN && child.type != TypeClass::NUL) {
				Decline("NOT of a value that is not a boolean");
			}
			return {"(NOT " + child.sql + ")", TypeClass::BOOLEAN, child.aggregate};
		}
		if ((type == "OPERATOR_IS_NULL" || type == "OPERATOR_IS_NOT_NULL") && children.size() == 1) {
			auto child = WriteExpression(*children[0], scope);
			return {"(" + child.sql + (type == "OPERATOR_IS_NULL" ? " IS NULL)" : " IS NOT NULL)"), TypeClass::BOOLEAN,
			        child.aggregate};
		}
		if ((type == "COMPARE_IN" || type == "COMPARE_NOT_IN") && children.size() >= 2) {
			auto input = WriteExpression(*children[0], scope);
			std::string list;
			bool aggregate = input.aggregate;
			for (idx_t i = 1; i < children.size(); i++) {
				auto element = WriteFloatOperand(*children[i], input, scope);
				if (!Comparable(input.type, element.type) && !modification) {
					Decline("IN with values of different types");
				}
				aggregate = aggregate || element.aggregate;
				list += (i > 1 ? ", " : "") + Binary(element);
			}
			return {"(" + Binary(input) + (type == "COMPARE_IN" ? " IN (" : " NOT IN (") + list + "))",
			        TypeClass::BOOLEAN, aggregate};
		}
		if (type == "OPERATOR_COALESCE" && children.size() >= 2) {
			std::string sql;
			auto result_type = TypeClass::NUL;
			bool aggregate = false;
			for (auto child : children) {
				auto written = WriteExpression(*child, scope);
				result_type = Combine(result_type, written.type, "COALESCE");
				aggregate = aggregate || written.aggregate;
				sql += (sql.empty() ? "" : ", ") + written.sql;
			}
			return {"COALESCE(" + sql + ")", result_type, aggregate};
		}
		Decline("the operator " + type);
	}

	Written WriteCase(const JSONValue &expr, Scope scope) {
		std::string sql = "(CASE";
		auto result_type = TypeClass::NUL;
		bool aggregate = false;
		for (auto &check : expr.GetItems("case_checks")) {
			auto when = check.Get("when_expr");
			auto then = check.Get("then_expr");
			if (!when || !then) {
				Decline("a CASE without WHEN or THEN");
			}
			auto condition = WriteExpression(*when, scope);
			if (condition.type != TypeClass::BOOLEAN && condition.type != TypeClass::NUL) {
				Decline("a CASE condition that is not a boolean");
			}
			sql += " WHEN " + condition.sql;
			auto written = WriteExpression(*then, scope);
			result_type = Combine(result_type, written.type, "CASE");
			aggregate = aggregate || condition.aggregate || written.aggregate;
			sql += " THEN " + written.sql;
		}
		auto else_expr = expr.Get("else_expr");
		if (else_expr) {
			auto written = WriteExpression(*else_expr, scope);
			result_type = Combine(result_type, written.type, "CASE");
			aggregate = aggregate || written.aggregate;
			sql += " ELSE " + written.sql;
		}
		if (result_type == TypeClass::BOOLEAN) {
			// MySQL has no booleans: the value is an integer, which DuckDB casts back
			Decline("a CASE of booleans");
		}
		return {sql + " END)", result_type, aggregate};
	}

	std::vector<const JSONValue *> Arguments(const JSONValue &expr) {
		std::vector<const JSONValue *> result;
		for (auto &argument : expr.GetItems("arguments")) {
			auto expression = argument.Get("expression");
			if (!expression || argument.Get("name")) {
				Decline("a function with named arguments");
			}
			result.push_back(expression);
		}
		for (auto &child : expr.GetItems("children")) {
			result.push_back(&child);
		}
		return result;
	}

	Written WriteFunction(const JSONValue &expr, Scope scope) {
		auto qualified = expr.Get("qualified_name");
		if (qualified && qualified->GetItems("path").size() > 1) {
			Decline("a qualified function");
		}
		auto name = mysqlutil::Lower(expr.GetString("function_name"));
		auto distinct_value = expr.Get("distinct");
		bool distinct = distinct_value && distinct_value->boolean;
		auto order_bys = expr.Get("order_bys");
		auto export_state = expr.Get("export_state");
		if ((order_bys && !order_bys->GetItems("orders").empty()) || (export_state && export_state->boolean)) {
			Decline("a function with ORDER BY or EXPORT_STATE");
		}
		auto filter = expr.Get("filter");
		auto arguments = Arguments(expr);
		bool aggregate = name == "count_star" || name == "count" || name == "sum" || name == "avg" || name == "mean" ||
		                 name == "min" || name == "max";
		if (!aggregate && (distinct || filter)) {
			Decline("DISTINCT or FILTER of a function that is not an aggregate");
		}
		if (aggregate) {
			if (scope == Scope::WHERE || in_aggregate) {
				Decline("an aggregate in a WHERE clause or in another aggregate");
			}
			if (filter) {
				Decline("an aggregate with FILTER");
			}
			in_aggregate = true;
			auto result = WriteAggregate(name, arguments, distinct, scope);
			in_aggregate = false;
			result.aggregate = true;
			return result;
		}
		std::vector<Written> args;
		bool has_aggregate = false;
		for (auto argument : arguments) {
			args.push_back(WriteExpression(*argument, scope));
			has_aggregate = has_aggregate || args.back().aggregate;
		}
		auto result = WriteScalarFunction(name, args);
		result.aggregate = has_aggregate;
		return result;
	}

	Written WriteScalarFunction(const std::string &name, std::vector<Written> &args) {
		if ((name == "+" || name == "-" || name == "*") && args.size() == 2) {
			auto a = args[0].type;
			auto b = args[1].type;
			bool numeric = (a == TypeClass::INTEGER || a == TypeClass::DECIMAL || a == TypeClass::DOUBLE) &&
			               (b == TypeClass::INTEGER || b == TypeClass::DECIMAL || b == TypeClass::DOUBLE);
			if (!numeric) {
				// unsigned values, dates and the other types overflow or convert differently
				Decline("arithmetic on values that are not signed numbers");
			}
			return {"(" + args[0].sql + " " + name + " " + args[1].sql + ")", Combine(a, b, "arithmetic")};
		}
		if (name == "-" && args.size() == 1 &&
		    (args[0].type == TypeClass::INTEGER || args[0].type == TypeClass::DECIMAL ||
		     args[0].type == TypeClass::DOUBLE)) {
			return {"(-" + args[0].sql + ")", args[0].type};
		}
		if (name == "abs" && args.size() == 1 &&
		    (args[0].type == TypeClass::INTEGER || args[0].type == TypeClass::DECIMAL ||
		     args[0].type == TypeClass::DOUBLE)) {
			return {"ABS(" + args[0].sql + ")", args[0].type};
		}
		auto all_text = [&]() {
			for (auto &arg : args) {
				if (arg.type != TypeClass::TEXT && arg.type != TypeClass::NUL) {
					return false;
				}
			}
			return !args.empty();
		};
		if (name == "||" && args.size() == 2 && all_text()) {
			return {"CONCAT(" + args[0].sql + ", " + args[1].sql + ")", TypeClass::TEXT};
		}
		if (name == "concat" && all_text()) {
			// DuckDB's concat skips NULLs, as concat_ws does
			std::string sql = "CONCAT_WS(''";
			for (auto &arg : args) {
				sql += ", " + arg.sql;
			}
			return {sql + ")", TypeClass::TEXT};
		}
		if ((name == "length" || name == "len" || name == "char_length" || name == "character_length") &&
		    args.size() == 1 && all_text()) {
			return {"CHAR_LENGTH(" + args[0].sql + ")", TypeClass::INTEGER};
		}
		if ((name == "~~" || name == "!~~" || name == "like" || name == "not_like") && args.size() == 2 && all_text()) {
			bool negated = name == "!~~" || name == "not_like";
			if (collation.empty()) {
				Decline("LIKE on a server without NO PAD binary collation");
			}
			// DuckDB's LIKE is case-sensitive and has no escape character
			return {std::string(negated ? "(NOT (" : "((") + Binary(args[0]) + " LIKE " + args[1].sql + " ESCAPE ''))",
			        TypeClass::BOOLEAN};
		}
		Decline("the function " + name);
	}

	Written WriteAggregate(const std::string &name, const std::vector<const JSONValue *> &arguments, bool distinct,
	                       Scope scope) {
		std::string distinct_sql = distinct ? "DISTINCT " : "";
		if (name == "count_star" && arguments.empty() && !distinct) {
			return {"COUNT(*)", TypeClass::INTEGER};
		}
		if (arguments.size() != 1) {
			Decline("the aggregate " + name + " with " + std::to_string(arguments.size()) + " arguments");
		}
		auto arg = WriteExpression(*arguments[0], scope);
		if (name == "count") {
			return {"COUNT(" + distinct_sql + (distinct ? Binary(arg) : arg.sql) + ")", TypeClass::INTEGER};
		}
		if (name == "min" || name == "max") {
			if (arg.type == TypeClass::NUL || arg.type == TypeClass::BOOLEAN) {
				Decline(name + " of a boolean");
			}
			return {mysqlutil::Upper(name) + "(" + distinct_sql + Binary(arg) + ")", arg.type};
		}
		if (!IsNumeric(arg.type)) {
			Decline(name + " of a value that is not a number");
		}
		if (name == "sum") {
			auto type = arg.type == TypeClass::UNSIGNED ? TypeClass::INTEGER : arg.type;
			return {"SUM(" + distinct_sql + arg.sql + ")", type};
		}
		// MySQL averages integers and decimals as decimals of four more digits
		return {"AVG(" + distinct_sql + "(" + arg.sql + " * 1e0))", TypeClass::DOUBLE};
	}

private:
	Context &context;
	MySQLTransaction &transaction;
	const MySQLVersion &version;
	MySQLTypeConfig type_config;
	std::string collation;
	//! Whether a modification is written: MySQL runs those even when it evaluates some expressions differently
	bool modification;
	std::vector<Relation> relations;
	std::vector<SelectItem> select_items;
	bool in_aggregate = false;
	const MySQLTableInfo *modified_table = nullptr;
	//! The columns of the modified table an expression read
	std::set<std::string> referenced;
};

} // namespace

bool TranslatePushdownQuery(Context &context, MySQLTransaction &transaction, std::string_view json, std::string &sql,
                            bool &modifies, std::string &reason) {
	auto node = JSONValue::Parse(json);
	auto type = node.GetString("type");
	modifies = false;
	if (type == "DELETE_QUERY_NODE" || type == "UPDATE_QUERY_NODE") {
		modifies = true;
		bool is_delete = type == "DELETE_QUERY_NODE";
		const char *error = is_delete ? "DELETE syntax not supported" : "UPDATE syntax not supported";
		// RETURNING is not run in MySQL, like the original extension
		if (!node.GetItems("returning_list").empty()) {
			ThrowError(ErrorCode::BINDER, error);
		}
		PushdownWriter writer(context, transaction, true);
		try {
			if (DefaultCollationScope(context) == CollationScope::GLOBAL) {
				// DuckDB compares strings with the default collation, while MySQL compares them by their bytes here
				Decline("a default collation");
			}
			sql = is_delete ? writer.WriteDelete(node) : writer.WriteUpdate(node);
		} catch (NotPushable &ex) {
			// like the original extension, an UPDATE or DELETE that MySQL cannot run as one statement is refused:
			// DuckDB would read the rows and write them back by key, which is not what MySQL's own statement does
			// under concurrent writes, and finds no row whose key it cannot read back exactly
			if (DebugPrintQueries()) {
				fprintf(stdout, "Remote pushdown: refusing the modification, %s\n", ex.reason.c_str());
				fflush(stdout);
			}
			ThrowError(ErrorCode::BINDER, error);
		}
		CheckSessionCollation(context);
		return true;
	}
	if (type != "SELECT_NODE" && type != "SET_OPERATION_NODE") {
		reason = "a query of type " + type;
		return false;
	}
	try {
		PushdownWriter writer(context, transaction);
		sql = writer.WriteQuery(node);
		return true;
	} catch (NotPushable &ex) {
		reason = ex.reason;
		return false;
	}
}

} // namespace mysql_scanner
