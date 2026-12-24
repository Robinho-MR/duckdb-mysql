#include "mysql_scan.hpp"

#include <cmath>
#include <cstring>

namespace mysql_scanner {

namespace {

//===--------------------------------------------------------------------===//
// Scan
//===--------------------------------------------------------------------===//
struct MySQLScanState {
	MySQLDatabase *database = nullptr;
	MySQLTransaction *transaction = nullptr;
	MySQLPooledConnection pinned;
	std::string query;
	std::unique_ptr<MySQLResult> result;
	bool executed = false;
	bool done = false;
	bool stream_results = true;

	MySQLScanState() = default;
	MySQLScanState(MySQLScanState &&) = default;
	~MySQLScanState() {
		result.reset();
		if (pinned) {
			try {
				pinned.PinBack();
			} catch (...) {
				// the connection is closed
			}
		}
	}
};

bool IsDateTime(const MySQLTypeData &type) {
	auto name = mysqlutil::Lower(type.type_name);
	return name == "date" || name == "datetime" || name == "timestamp";
}

//! The condition under which the stored value of a date column is read as NULL
std::string NullDateCondition(const MySQLTypeConfig &config, const MySQLTypeData &type, const std::string &column) {
	if (config.incomplete_dates_as_nulls && mysqlutil::Lower(type.type_name) != "timestamp") {
		return "((MONTH(" + column + ") = 0 OR DAYOFMONTH(" + column + ") = 0) IS TRUE)";
	}
	return "((" + column + " + 0 = 0) IS TRUE)";
}

void BuildScanQuery(const MySQLScanBindData &bind, TableFunction::InitGlobalInput &input, MySQLScanState &state) {
	std::string select = "SELECT ";
	for (idx_t c = 0; c < input.GetColumnCount(); c++) {
		auto column = input.GetColumnIndex(c);
		if (c > 0) {
			select += ", ";
		}
		if (TableFunction::IsVirtualColumn(column) || column >= bind.names.size()) {
			select += "NULL";
		} else {
			select += mysqlutil::WriteIdentifier(bind.names[column]);
		}
	}
	select +=
	    " FROM " + mysqlutil::WriteIdentifier(bind.schema_name) + "." + mysqlutil::WriteIdentifier(bind.table_name);
	if (!bind.conditions.empty()) {
		select += " WHERE ";
		for (idx_t i = 0; i < bind.conditions.size(); i++) {
			select += (i > 0 ? " AND " : "") + bind.conditions[i];
		}
	}
	state.query = std::move(select);
}

MySQLDatabase &FindDatabase(Context &context, const std::string &name) {
	auto database = MySQLDatabase::Find(context, name);
	if (!database) {
		ThrowError(ErrorCode::BINDER, "Failed to find attached database \"" + name + "\"");
	}
	return *database;
}

//! The database a bound scan reads, which may have been detached since it was bound
MySQLDatabase &FindScannedDatabase(Context &context, const std::string &name) {
	auto database = MySQLDatabase::Find(context, name);
	if (!database) {
		ThrowError(ErrorCode::INVALID_INPUT,
		           "Attached MySQL database not found in the specified client session, name: \"" + name + "\"");
	}
	return *database;
}

void MySQLScanInitGlobal(TableFunction::InitGlobalInput &input) {
	auto &bind = input.GetBindData<MySQLScanBindData>();
	auto &context = input.GetContext();
	MySQLScanState state;
	state.database = &FindScannedDatabase(context, bind.database_name);
	if (bind.pinned_connection_id > 0) {
		state.pinned = state.database->GetPool().UnpinConnection(bind.pinned_connection_id);
	} else {
		state.transaction = &MySQLDatabase::GetTransaction(context, bind.database_name, false);
		state.transaction->RegisterScan(context, &bind, false);
	}
	if (!bind.table_name.empty()) {
		BuildScanQuery(bind, input, state);
	} else {
		state.query = bind.sql;
	}
	input.SetMaxThreads(1);
	input.SetGlobalState<MySQLScanState>(std::move(state));
}

void SetRowCount(DataChunk &output, int64_t count) {
	auto vec = output.GetVector(0);
	vec.SetSize(1);
	vec.GetDataMutable<int64_t>()[0] = count;
	vec.GetValidityMutable().SetValid(0);
}

void ClearCatalogCache(MySQLScanState &state) {
	BumpCatalogGeneration();
	if (state.transaction) {
		state.transaction->ClearCache();
	}
}

//! Runs the query: returns false when it produced its row count, which is the whole output
bool Execute(Context &context, const MySQLScanBindData &bind, MySQLScanState &state, DataChunk &output) {
	MySQLConnection *con = nullptr;
	std::unique_lock<std::recursive_mutex> guard;
	if (state.pinned) {
		con = &state.pinned.GetConnection();
	} else {
		guard = state.transaction->LockConnection(&context, con);
	}
	for (auto &query : bind.preliminary_queries) {
		con->Execute(&context, query);
	}
	if (!bind.prepare) {
		con->Execute(&context, state.query);
		if (bind.clear_catalog_cache) {
			ClearCatalogCache(state);
		}
		SetRowCount(output, -1);
		return false;
	}
	auto config = state.transaction ? state.transaction->GetTypeConfig() : bind.type_config;
	if (state.transaction) {
		guard.unlock();
		state.result = state.transaction->Query(context, state.query, bind.params);
	} else {
		state.result = con->Query(context, state.query, bind.params, config);
	}
	if (bind.clear_catalog_cache) {
		ClearCatalogCache(state);
	}
	if (!state.result->HasRows()) {
		SetRowCount(output, state.result->AffectedRows());
		return false;
	}
	if (!state.stream_results) {
		state.result->Materialize(context);
	}
	return true;
}

void MySQLScanExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<MySQLScanBindData>();
	auto &state = input.GetGlobalState<MySQLScanState>();
	auto &context = input.GetContext();
	auto output = input.GetOutputChunk();
	if (state.done) {
		return;
	}
	if (!state.executed) {
		state.executed = true;
		if (!Execute(context, bind, state, output)) {
			state.done = true;
			return;
		}
	}
	auto &chunk = state.result->NextChunk(context);
	auto count = chunk.GetRowCount();
	if (count == 0) {
		state.done = true;
		state.result.reset();
		return;
	}
	auto &factory = context.GetFactory();
	auto &chunk_types = state.result->ChunkTypes();
	for (idx_t c = 0; c < output.GetVectorCount(); c++) {
		auto out = output.GetVector(c);
		auto source = chunk.GetVector(c);
		if (out.GetLogicalType().ToText() == chunk_types[c].ToText()) {
			out.Reference(source);
		} else {
			source.Cast(factory, out);
		}
	}
}

void MySQLScanToString(TableFunction::ToStringInput &input) {
	auto &bind = input.GetBindData<MySQLScanBindData>();
	if (!bind.table_name.empty()) {
		input.Set("Table", bind.table_name);
		std::string pushed;
		for (auto &condition : bind.conditions) {
			pushed += (pushed.empty() ? "" : " AND ") + condition;
		}
		if (!pushed.empty()) {
			input.Set("Filters", pushed);
		}
		return;
	}
	// named as the original extension's plans name it
	input.Set("Function", bind.is_execute ? "MYSQL_EXECUTE" : "MYSQL_QUERY");
	if (!bind.preliminary_queries.empty()) {
		std::string queries;
		for (auto &query : bind.preliminary_queries) {
			queries += (queries.empty() ? "" : "\n") + query;
		}
		input.Set("Preliminary Queries", queries);
	}
	input.Set("SQL", bind.sql);
}

//===--------------------------------------------------------------------===//
// Filter pushdown
//===--------------------------------------------------------------------===//
struct FilterContext {
	const MySQLScanBindData &bind;
	TableFunction::FilterPushdownInput &input;
	std::string binary_collation;
};

struct PushableColumn {
	idx_t index;
	std::string sql;
	std::string duckdb_type;
};

std::optional<PushableColumn> GetPushableColumn(FilterContext &filter, const Expression &expr) {
	if (expr.GetType() != ExpressionType::BOUND_COLUMN_REF) {
		return std::nullopt;
	}
	auto column = filter.input.GetColumnIndex(expr.GetColumnIndex());
	if (TableFunction::IsVirtualColumn(column) || column >= filter.bind.names.size()) {
		return std::nullopt;
	}
	return PushableColumn {column, mysqlutil::WriteIdentifier(filter.bind.names[column]),
	                       filter.bind.duckdb_types[column]};
}

enum class ConstantRange { FINITE, BELOW_ALL_VALUES, ABOVE_ALL_VALUES };

ConstantRange GetConstantRange(const Value &value) {
	if (value.IsNull()) {
		return ConstantRange::FINITE;
	}
	switch (value.GetLogicalType().GetTypeId()) {
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE: {
		auto number = value.Get<double>();
		if (std::isfinite(number)) {
			return ConstantRange::FINITE;
		}
		// DuckDB sorts nan above infinity
		return number < 0 ? ConstantRange::BELOW_ALL_VALUES : ConstantRange::ABOVE_ALL_VALUES;
	}
	case LogicalTypeId::DATE: {
		auto days = value.Get<date_t>().days;
		if (days == std::numeric_limits<int32_t>::max()) {
			return ConstantRange::ABOVE_ALL_VALUES;
		}
		if (days == -std::numeric_limits<int32_t>::max()) {
			return ConstantRange::BELOW_ALL_VALUES;
		}
		return ConstantRange::FINITE;
	}
	case LogicalTypeId::TIMESTAMP: {
		auto micros = value.Get<timestamp_t>().micros;
		if (micros == std::numeric_limits<int64_t>::max()) {
			return ConstantRange::ABOVE_ALL_VALUES;
		}
		if (micros == -std::numeric_limits<int64_t>::max()) {
			return ConstantRange::BELOW_ALL_VALUES;
		}
		return ConstantRange::FINITE;
	}
	default:
		return ConstantRange::FINITE;
	}
}

std::optional<std::string> WriteConstant(FilterContext &filter, const Value &value, const PushableColumn &column) {
	if (value.IsNull()) {
		return std::string("NULL");
	}
	auto id = value.GetLogicalType().GetTypeId();
	switch (id) {
	case LogicalTypeId::BOOLEAN:
		return std::string(value.Get<bool>() ? "1" : "0");
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::DECIMAL:
		return value.ToText();
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE: {
		// MySQL has no FLOAT literals: the exact value, which MySQL compares in DOUBLE precision like DuckDB compares
		// the FLOAT values
		char buffer[64];
		snprintf(buffer, sizeof(buffer), "%.17g", value.Get<double>());
		std::string text = buffer;
		if (text.find_first_of(".eEn") == std::string::npos) {
			text += "e0";
		} else if (text.find_first_of("eE") == std::string::npos) {
			text += "e0";
		}
		return text;
	}
	case LogicalTypeId::VARCHAR: {
		auto text = mysqlutil::WriteLiteral(value.ToText());
		if (!filter.binary_collation.empty()) {
			text += " COLLATE " + mysqlutil::WriteIdentifier(filter.binary_collation);
		}
		return text;
	}
	case LogicalTypeId::BLOB: {
		auto blob = value.Get<blob_t>();
		return mysqlutil::WriteBlob(blob.view());
	}
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIME:
		return mysqlutil::WriteLiteral(value.ToText());
	default:
		(void)column;
		return std::nullopt;
	}
}

const char *ComparisonOperator(ExpressionType type, bool flip) {
	switch (type) {
	case ExpressionType::COMPARE_EQUAL:
		return "=";
	case ExpressionType::COMPARE_NOTEQUAL:
		return "!=";
	case ExpressionType::COMPARE_LESSTHAN:
		return flip ? ">" : "<";
	case ExpressionType::COMPARE_GREATERTHAN:
		return flip ? "<" : ">";
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return flip ? ">=" : "<=";
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return flip ? "<=" : ">=";
	default:
		return nullptr;
	}
}

//! A comparison with a constant above or below every value the column can hold
std::optional<std::string> WriteNonFiniteComparison(const std::string &column, const char *op, ConstantRange range) {
	std::string op_text(op);
	bool always_true;
	if (op_text == "<" || op_text == "<=") {
		always_true = range == ConstantRange::ABOVE_ALL_VALUES;
	} else if (op_text == ">" || op_text == ">=") {
		always_true = range == ConstantRange::BELOW_ALL_VALUES;
	} else if (op_text == "!=") {
		always_true = true;
	} else if (op_text == "=") {
		always_true = false;
	} else {
		return std::nullopt;
	}
	return always_true ? column + " IS NOT NULL" : std::string("FALSE");
}

//! The columns of a filter
void CollectColumns(FilterContext &filter, const Expression &expr, std::vector<PushableColumn> &columns, bool &other) {
	if (expr.GetType() == ExpressionType::BOUND_COLUMN_REF) {
		auto column = GetPushableColumn(filter, expr);
		if (!column) {
			other = true;
			return;
		}
		for (auto &existing : columns) {
			if (existing.index == column->index) {
				return;
			}
		}
		columns.push_back(*column);
		return;
	}
	for (idx_t i = 0; i < expr.GetChildCount(); i++) {
		CollectColumns(filter, expr.GetChild(i), columns, other);
	}
}

//! Writes a filter, with `null_column` written as NULL when it is set
std::optional<std::string> TransformFilter(FilterContext &filter, const Expression &expr, idx_t null_column) {
	auto type = expr.GetType();
	auto column_sql = [&](const PushableColumn &column) {
		return column.index == null_column ? std::string("NULL") : column.sql;
	};
	switch (type) {
	case ExpressionType::CONJUNCTION_AND:
	case ExpressionType::CONJUNCTION_OR: {
		std::string result;
		for (idx_t i = 0; i < expr.GetChildCount(); i++) {
			auto child = TransformFilter(filter, expr.GetChild(i), null_column);
			if (!child) {
				return std::nullopt;
			}
			result += (i == 0 ? "(" : (type == ExpressionType::CONJUNCTION_AND ? " AND " : " OR ")) + *child;
		}
		return result + ")";
	}
	case ExpressionType::OPERATOR_IS_NULL:
	case ExpressionType::OPERATOR_IS_NOT_NULL: {
		auto column = GetPushableColumn(filter, expr.GetChild(0));
		if (!column) {
			return std::nullopt;
		}
		return column_sql(*column) + (type == ExpressionType::OPERATOR_IS_NULL ? " IS NULL" : " IS NOT NULL");
	}
	case ExpressionType::COMPARE_IN: {
		auto column = GetPushableColumn(filter, expr.GetChild(0));
		if (!column) {
			return std::nullopt;
		}
		std::string list;
		for (idx_t i = 1; i < expr.GetChildCount(); i++) {
			auto child = expr.GetChild(i);
			if (child.GetType() != ExpressionType::VALUE_CONSTANT) {
				return std::nullopt;
			}
			auto value = child.GetConstantValue();
			if (GetConstantRange(value) != ConstantRange::FINITE) {
				// the column can never hold a non-finite value
				continue;
			}
			auto constant = WriteConstant(filter, value, *column);
			if (!constant) {
				return std::nullopt;
			}
			list += (list.empty() ? "" : ", ") + *constant;
		}
		if (list.empty()) {
			return std::string("FALSE");
		}
		return column_sql(*column) + " IN (" + list + ")";
	}
	case ExpressionType::COMPARE_DISTINCT_FROM:
	case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
	default:
		break;
	}
	if (expr.GetChildCount() != 2) {
		return std::nullopt;
	}
	bool flip = false;
	auto column = GetPushableColumn(filter, expr.GetChild(0));
	auto constant_expr = expr.GetChild(1);
	if (!column) {
		column = GetPushableColumn(filter, expr.GetChild(1));
		constant_expr = expr.GetChild(0);
		flip = true;
	}
	if (!column || constant_expr.GetType() != ExpressionType::VALUE_CONSTANT) {
		return std::nullopt;
	}
	auto value = constant_expr.GetConstantValue();
	auto constant = WriteConstant(filter, value, *column);
	if (!constant) {
		return std::nullopt;
	}
	auto subject = column_sql(*column);
	if (type == ExpressionType::COMPARE_DISTINCT_FROM) {
		return "NOT (" + subject + " <=> " + *constant + ")";
	}
	if (type == ExpressionType::COMPARE_NOT_DISTINCT_FROM) {
		return subject + " <=> " + *constant;
	}
	auto op = ComparisonOperator(type, flip);
	if (!op) {
		return std::nullopt;
	}
	auto range = GetConstantRange(value);
	if (range != ConstantRange::FINITE) {
		return WriteNonFiniteComparison(subject, op, range);
	}
	return subject + " " + op + " " + *constant;
}

void MySQLScanFilterPushdown(TableFunction::FilterPushdownInput &input) {
	auto &bind = input.GetBindData<MySQLScanBindData>();
	auto &context = input.GetContext();
	if (bind.table_name.empty() || !BooleanSetting(context, "mysql_enable_filter_pushdown", true)) {
		return;
	}
	auto database = MySQLDatabase::Find(context, bind.database_name);
	if (!database) {
		return;
	}
	FilterContext filter {bind, input, database->GetVersion().GetBinaryCollation()};
	auto write = [&](const Expression &expr) -> std::optional<std::string> {
		std::vector<PushableColumn> columns;
		bool other = false;
		CollectColumns(filter, expr, columns, other);
		if (other || columns.size() != 1) {
			return std::nullopt;
		}
		auto &column = columns[0];
		auto condition = TransformFilter(filter, expr, std::numeric_limits<idx_t>::max());
		if (!condition) {
			return std::nullopt;
		}
		auto &mysql_type = bind.mysql_types[column.index];
		if (IsDateTime(mysql_type)) {
			// zero (and, optionally, incomplete) dates are read as NULL, but MySQL compares the stored value
			auto null_condition = TransformFilter(filter, expr, column.index);
			if (!null_condition) {
				return std::nullopt;
			}
			auto null_date = NullDateCondition(bind.type_config, mysql_type, column.sql);
			return "((" + *condition + " AND NOT " + null_date + ") OR (" + null_date + " AND " + *null_condition +
			       "))";
		}
		return condition;
	};
	auto &conditions = bind.conditions;
	for (idx_t i = 0; i < input.GetFilterCount(); i++) {
		auto expr = input.GetFilter(i);
		auto condition = write(expr);
		if (!condition) {
			continue;
		}
		bool duplicate = false;
		for (auto &existing : conditions) {
			duplicate = duplicate || existing == *condition;
		}
		if (!duplicate) {
			conditions.push_back(std::move(*condition));
		}
		input.Accept(i);
	}
}

//===--------------------------------------------------------------------===//
// mysql_query / mysql_execute
//===--------------------------------------------------------------------===//
std::string TextArgument(TableFunction::BindInput &input, idx_t index) {
	auto value = input.GetConstantArgument(index);
	if (value.IsNull()) {
		ThrowError(ErrorCode::BINDER, "Parameters to mysql_query cannot be NULL");
	}
	return value.ToText();
}

std::vector<std::string> ExtractPreliminaryQueries(const Value &value) {
	std::vector<std::string> result;
	if (value.IsNull()) {
		ThrowError(ErrorCode::BINDER, "Specified preliminary queries LIST must be not NULL");
	}
	if (value.GetLogicalType().GetTypeId() != LogicalTypeId::LIST) {
		ThrowError(ErrorCode::BINDER, "Preliminary queries must be specified in a LIST");
	}
	for (idx_t i = 0; i < value.GetChildCount(); i++) {
		auto child = value.GetChild(i);
		if (child.IsNull()) {
			ThrowError(ErrorCode::BINDER, "All preliminary queries must be not NULL");
		}
		if (child.GetLogicalType().GetTypeId() != LogicalTypeId::VARCHAR) {
			ThrowError(ErrorCode::BINDER, "All preliminary queries must be of type VARCHAR");
		}
		result.push_back(child.ToText());
	}
	return result;
}

struct PinnedConnectionGuard {
	MySQLConnectionPool &pool;
	MySQLPooledConnection connection;
	~PinnedConnectionGuard() {
		if (!connection) {
			return;
		}
		try {
			pool.PinConnection(std::move(connection));
		} catch (...) {
			// the pool was shut down
		}
	}
};

void MySQLQueryBind(TableFunction::BindInput &input, bool execute) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	MySQLScanBindData bind;
	bind.database_name = TextArgument(input, 0);
	bind.sql = TextArgument(input, 1);
	bind.is_execute = execute;
	auto database = MySQLDatabase::Find(context, bind.database_name);
	if (!database) {
		ThrowError(ErrorCode::BINDER, "Failed to find attached database \"" + bind.database_name + "\"");
	}
	bool suppress_output = false;
	std::optional<bool> stream_results;
	std::optional<bool> modifies_database;
	bool has_params = false;
	auto flag = [](const Value &value, bool default_value) {
		return value.IsNull() ? default_value : value.Get<bool>();
	};
	auto counts = input.GetArgumentCounts();
	for (auto index = counts.NamedOffset() + counts.named_fixed; index < counts.Total(); index++) {
		auto name = mysqlutil::Lower(input.GetArgName(index));
		auto value = input.GetConstantArgument(index);
		if (name == "params") {
			if (value.IsNull()) {
				ThrowError(ErrorCode::BINDER, "Query parameters cannot be NULL");
			}
			auto type_id = value.GetLogicalType().GetTypeId();
			if (type_id != LogicalTypeId::STRUCT && type_id != LogicalTypeId::TUPLE) {
				ThrowError(ErrorCode::BINDER, "Query parameters must be specified in a STRUCT");
			}
			has_params = true;
			for (idx_t i = 0; i < value.GetChildCount(); i++) {
				bind.params.push_back(value.GetChild(i));
			}
		} else if (name == "stream_results" && !execute) {
			if (!value.IsNull()) {
				stream_results = value.Get<bool>();
			}
		} else if (name == "connection") {
			if (value.IsNull()) {
				ThrowError(ErrorCode::BINDER, "Specified connection must be not null");
			}
			bind.pinned_connection_id = value.Get<uint64_t>();
		} else if (name == "prepare") {
			bind.prepare = flag(value, true);
		} else if (name == "suppress_dml_output" && !execute) {
			suppress_output = flag(value, false);
		} else if (name == "preliminary_queries") {
			bind.preliminary_queries = ExtractPreliminaryQueries(value);
		} else if (name == "clear_catalog_cache") {
			bind.clear_catalog_cache = flag(value, false);
		} else if (name == "modifies_database") {
			if (!value.IsNull()) {
				modifies_database = value.Get<bool>();
			}
		} else {
			ThrowError(ErrorCode::BINDER, "Invalid named parameter \"" + name + "\" for function " +
			                                  (execute ? "mysql_execute" : "mysql_query"));
		}
	}
	bind.type_config = MySQLTypeConfig::FromContext(context);
	if (modifies_database) {
		input.RegisterDatabaseAccess(bind.database_name, !*modifies_database        ? DatabaseAccess::READ
		                                                 : bind.clear_catalog_cache ? DatabaseAccess::ALTER_CATALOG
		                                                                            : DatabaseAccess::MODIFY_DATA);
	}
	auto add_rowcount = [&]() {
		bind.command_only = true;
		input.AddResultColumn("rowcount", factory.ParseType("BIGINT"));
		if (suppress_output) {
			input.SetStatementResult(StatementResult::NOTHING);
		}
	};
	if (!bind.prepare) {
		if (has_params && !bind.params.empty()) {
			ThrowError(ErrorCode::BINDER, "query parameters cannot be used with 'prepare=FALSE'");
		}
		if (stream_results && *stream_results) {
			ThrowError(ErrorCode::BINDER, "Query result streaming cannot be used along with 'prepare=FALSE' option");
		}
		add_rowcount();
		input.SetBindData<MySQLScanBindData>(std::move(bind));
		return;
	}
	bind.stream_results = stream_results;
	try {
		std::unique_ptr<MySQLStatement> statement;
		bool read_only = false;
		if (bind.pinned_connection_id > 0) {
			PinnedConnectionGuard pinned {database->GetPool(),
			                              database->GetPool().UnpinConnection(bind.pinned_connection_id)};
			statement = pinned.connection.GetConnection().Prepare(bind.sql, bind.type_config);
		} else {
			auto &transaction =
			    MySQLDatabase::GetTransaction(context, bind.database_name, modifies_database.value_or(false));
			MySQLConnection *con;
			auto guard = transaction.LockConnection(&context, con);
			statement = con->Prepare(bind.sql, transaction.GetTypeConfig());
			read_only = database->IsReadOnly();
		}
		if (statement->fields.empty()) {
			if (read_only) {
				ThrowError(ErrorCode::PERMISSION,
				           "statements that do not produce result sets cannot be run in a read-only connection");
			}
			add_rowcount();
		} else {
			// the remote result can hold duplicate column names, which a table function cannot have
			std::vector<std::string> names;
			for (auto &field : statement->fields) {
				auto name = field.name;
				for (idx_t suffix = 1;; suffix++) {
					bool duplicate = false;
					for (auto &existing : names) {
						duplicate = duplicate || mysqlutil::CIEquals(existing, name);
					}
					if (!duplicate) {
						break;
					}
					name = field.name + "_" + std::to_string(suffix);
				}
				names.push_back(name);
				input.AddResultColumn(name, factory.ParseType(field.duckdb_type));
			}
		}
	} catch (std::exception &ex) {
		ThrowError(ErrorCode::BINDER, std::string("PREPARE error: ") + ex.what());
	}
	bind.duckdb_types.clear();
	input.SetBindData<MySQLScanBindData>(std::move(bind));
}

void MySQLQueryBindQuery(TableFunction::BindInput &input) {
	MySQLQueryBind(input, false);
}

void MySQLQueryBindExecute(TableFunction::BindInput &input) {
	MySQLQueryBind(input, true);
}

void MySQLQueryInitGlobal(TableFunction::InitGlobalInput &input) {
	auto &bind = input.GetBindData<MySQLScanBindData>();
	auto &context = input.GetContext();
	MySQLScanState state;
	state.stream_results = bind.stream_results.value_or(true);
	state.database = &FindScannedDatabase(context, bind.database_name);
	if (bind.pinned_connection_id > 0) {
		state.pinned = state.database->GetPool().UnpinConnection(bind.pinned_connection_id);
	} else {
		state.transaction = &MySQLDatabase::GetTransaction(context, bind.database_name, false);
		state.transaction->RegisterScan(context, &bind, bind.stream_results.value_or(false));
	}
	state.query = bind.sql;
	input.SetMaxThreads(1);
	input.SetGlobalState<MySQLScanState>(std::move(state));
}

//===--------------------------------------------------------------------===//
// mysql_clear_cache
//===--------------------------------------------------------------------===//
struct DoneState {
	bool done = false;
};

void ClearCacheBind(TableFunction::BindInput &input) {
	input.AddResultColumn("Success", input.GetContext().GetFactory().ParseType("BOOLEAN"));
	input.SetBindData<bool>(true);
}

void DoneInit(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<DoneState>();
}

void ClearCacheExec(TableFunction::ExecInput &input) {
	auto &state = input.GetGlobalState<DoneState>();
	if (state.done) {
		return;
	}
	state.done = true;
	BumpCatalogGeneration();
}

//===--------------------------------------------------------------------===//
// mysql_configure_pool
//===--------------------------------------------------------------------===//
struct ConfigurePoolBindData {
	std::optional<std::string> catalog_name;
	std::optional<std::string> acquire_mode;
	std::optional<uint64_t> max_connections;
	std::optional<uint64_t> wait_timeout_millis;
	std::optional<bool> enable_thread_local_cache;
	std::optional<uint64_t> max_lifetime_millis;
	std::optional<uint64_t> idle_timeout_millis;
	std::optional<bool> enable_reaper_thread;
	std::optional<std::string> health_check_query;
	std::optional<uint64_t> alive_bypass_window_millis;
};

const char *const POOL_COLUMNS[][2] = {{"catalog_name", "VARCHAR"},
                                       {"acquire_mode", "VARCHAR"},
                                       {"available_connections", "UBIGINT"},
                                       {"total_connections", "UBIGINT"},
                                       {"max_connections", "UBIGINT"},
                                       {"wait_timeout_millis", "UBIGINT"},
                                       {"cache_hits", "UBIGINT"},
                                       {"cache_misses", "UBIGINT"},
                                       {"try_failures", "UBIGINT"},
                                       {"thread_local_cache_enabled", "BOOLEAN"},
                                       {"thread_local_cache_hits", "UBIGINT"},
                                       {"thread_local_cache_misses", "UBIGINT"},
                                       {"max_lifetime_millis", "UBIGINT"},
                                       {"idle_timeout_millis", "UBIGINT"},
                                       {"reaper_thread_running", "BOOLEAN"},
                                       {"reaper_thread_period_millis", "UBIGINT"},
                                       {"health_check_query", "VARCHAR"},
                                       {"alive_bypass_window_millis", "UBIGINT"}};

void ConfigurePoolBind(TableFunction::BindInput &input) {
	auto &factory = input.GetContext().GetFactory();
	for (auto &column : POOL_COLUMNS) {
		input.AddResultColumn(column[0], factory.ParseType(column[1]));
	}
	ConfigurePoolBindData bind;
	bool any_option = false;
	auto counts = input.GetArgumentCounts();
	for (auto index = counts.NamedOffset() + counts.named_fixed; index < counts.Total(); index++) {
		auto name = mysqlutil::Lower(input.GetArgName(index));
		auto value = input.GetConstantArgument(index);
		if (value.IsNull()) {
			continue;
		}
		if (name == "catalog_name") {
			bind.catalog_name = value.ToText();
			continue;
		}
		any_option = true;
		if (name == "acquire_mode") {
			auto mode = value.ToText();
			try {
				dbconnector::pool::AcquireModeHelpers::FromString(mode);
			} catch (std::exception &ex) {
				ThrowError(ErrorCode::BINDER, ex.what());
			}
			bind.acquire_mode = mode;
		} else if (name == "max_connections") {
			bind.max_connections = value.Get<uint64_t>();
		} else if (name == "wait_timeout_millis") {
			bind.wait_timeout_millis = value.Get<uint64_t>();
		} else if (name == "enable_thread_local_cache") {
			bind.enable_thread_local_cache = value.Get<bool>();
		} else if (name == "max_lifetime_millis") {
			bind.max_lifetime_millis = value.Get<uint64_t>();
		} else if (name == "idle_timeout_millis") {
			bind.idle_timeout_millis = value.Get<uint64_t>();
		} else if (name == "enable_reaper_thread") {
			bind.enable_reaper_thread = value.Get<bool>();
		} else if (name == "health_check_query") {
			bind.health_check_query = value.ToText();
		} else if (name == "alive_bypass_window_millis") {
			bind.alive_bypass_window_millis = value.Get<uint64_t>();
		}
	}
	if (!bind.catalog_name && any_option) {
		ThrowError(ErrorCode::BINDER, "'catalog_name' argument must be specified to change any option value on the "
		                              "connection pool of this catalog");
	}
	input.SetBindData<ConfigurePoolBindData>(std::move(bind));
}

void ConfigurePoolExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<ConfigurePoolBindData>();
	auto &state = input.GetGlobalState<DoneState>();
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	if (state.done) {
		return;
	}
	state.done = true;
	std::vector<MySQLDatabase *> databases;
	for (auto database : MySQLDatabase::ListAttached(context)) {
		if (!bind.catalog_name || database->GetName() == *bind.catalog_name) {
			databases.push_back(database);
		}
	}
	if (bind.catalog_name && databases.empty()) {
		ThrowError(ErrorCode::INVALID_INPUT, "Catalog not found, name: '" + *bind.catalog_name + "'");
	}
	if (bind.catalog_name) {
		auto &pool = databases[0]->GetPool();
		if (bind.acquire_mode) {
			pool.SetAcquireMode(*bind.acquire_mode);
		}
		if (bind.max_connections) {
			pool.SetMaxConnections(*bind.max_connections);
		}
		if (bind.wait_timeout_millis) {
			pool.SetWaitTimeoutMillis(*bind.wait_timeout_millis);
		}
		if (bind.enable_thread_local_cache) {
			pool.SetThreadLocalCacheEnabled(*bind.enable_thread_local_cache);
		}
		if (bind.max_lifetime_millis) {
			pool.SetMaxLifetimeMillis(*bind.max_lifetime_millis);
		}
		if (bind.idle_timeout_millis) {
			pool.SetIdleTimeoutMillis(*bind.idle_timeout_millis);
		}
		if (bind.enable_reaper_thread) {
			if (*bind.enable_reaper_thread) {
				pool.EnsureReaperRunning();
			} else {
				pool.ShutdownReaper();
			}
		}
		if (bind.health_check_query) {
			pool.SetHealthCheckQuery(*bind.health_check_query);
		}
		if (bind.alive_bypass_window_millis) {
			pool.SetAliveBypassWindowMillis(*bind.alive_bypass_window_millis);
		}
	}
	auto output = input.GetOutputChunk();
	auto rows = databases.size();
	for (idx_t c = 0; c < output.GetVectorCount(); c++) {
		output.GetVector(c).SetSize(rows);
	}
	for (idx_t r = 0; r < rows; r++) {
		auto &pool = databases[r]->GetPool();
		idx_t c = 0;
		auto set = [&](Value value) {
			output.GetVector(c++).SetValue(r, value);
		};
		auto u64 = [&](uint64_t value) {
			set(Value::Create(factory, value));
		};
		set(Value::Create(factory, varchar_t(databases[r]->GetName())));
		set(Value::Create(factory, varchar_t(dbconnector::pool::AcquireModeHelpers::ToString(pool.GetAcquireMode()))));
		u64(pool.GetAvailableConnections());
		u64(pool.GetTotalConnections());
		u64(pool.GetMaxConnections());
		u64(pool.GetWaitTimeoutMillis());
		u64(pool.GetCacheHits());
		u64(pool.GetCacheMisses());
		u64(pool.GetTryFailures());
		set(Value::Create(factory, pool.IsThreadLocalCacheEnabled()));
		u64(pool.GetThreadLocalCacheHits());
		u64(pool.GetThreadLocalCacheMisses());
		u64(pool.GetMaxLifetimeMillis());
		u64(pool.GetIdleTimeoutMillis());
		set(Value::Create(factory, pool.IsReaperRunning()));
		u64(pool.GetReaperPeriodMillis());
		set(Value::Create(factory, varchar_t(pool.GetHealthCheckQuery())));
		u64(pool.GetAliveBypassWindowMillis());
	}
}

//===--------------------------------------------------------------------===//
// mysql_pin_connection / mysql_close_pinned_connection
//===--------------------------------------------------------------------===//
std::string ScalarTextArgument(ScalarFunction::ExecInput &input, idx_t index, const char *error) {
	auto value = input.GetArg(index).GetValue(0);
	if (value.IsNull()) {
		ThrowError(ErrorCode::INVALID_INPUT, error);
	}
	return value.ToText();
}

void PinConnectionExec(ScalarFunction::ExecInput &input) {
	auto name = ScalarTextArgument(input, 0, "Specified attached database name must be not null");
	auto &context = input.GetContext();
	auto &database = FindDatabase(context, name);
	auto &pool = database.GetPool();
	auto id = pool.PinConnection(pool.ForceAcquire());
	auto result = input.GetResult();
	auto count = input.GetRowCount();
	result.SetSize(count);
	for (idx_t r = 0; r < count; r++) {
		result.GetDataMutable<uint64_t>()[r] = id;
	}
}

void ClosePinnedConnectionExec(ScalarFunction::ExecInput &input) {
	auto name = ScalarTextArgument(input, 0, "Specified catalog name must be not null");
	auto id_value = input.GetArg(1).GetValue(0);
	if (id_value.IsNull()) {
		ThrowError(ErrorCode::INVALID_INPUT, "Specified connection ID must be not null");
	}
	auto &context = input.GetContext();
	auto &database = FindDatabase(context, name);
	{ auto connection = database.GetPool().UnpinConnection(id_value.Get<uint64_t>()); }
	auto result = input.GetResult();
	auto count = input.GetRowCount();
	result.SetSize(count);
	for (idx_t r = 0; r < count; r++) {
		result.GetValidityMutable().SetInvalid(r);
	}
}

} // namespace

TableFunction CreateMySQLScanFunction(Factory &factory) {
	auto function = TableFunction::Create(factory);
	function.SetName("mysql_scan")
	    .SetProjectionPushdown(true)
	    .SetInitGlobalCallback(MySQLScanInitGlobal)
	    .SetExecCallback(MySQLScanExec)
	    .SetFilterPushdownCallback(MySQLScanFilterPushdown)
	    .SetToStringCallback(MySQLScanToString);
	return function;
}

void RegisterMySQLFunctions(Extension &extension, Factory &factory) {
	auto varchar = factory.ParseType("VARCHAR");
	auto ubigint = factory.ParseType("UBIGINT");
	auto any = factory.CreateType(LogicalTypeId::ANY);
	for (bool execute : {false, true}) {
		auto function = TableFunction::Create(factory);
		function.SetName(execute ? "mysql_execute" : "mysql_query")
		    .SetBindCallback(execute ? MySQLQueryBindExecute : MySQLQueryBindQuery)
		    .SetInitGlobalCallback(MySQLQueryInitGlobal)
		    .SetExecCallback(MySQLScanExec)
		    .SetToStringCallback(MySQLScanToString);
		function.GetSignature()
		    .AddParameter("database", varchar)
		    .AddParameter("sql", varchar)
		    .AddKwargs("options", any);
		function.GetDocs().SetDescription(execute ? "Runs a statement in an attached MySQL database"
		                                          : "Runs a query in an attached MySQL database");
		extension.Register(function);
	}

	auto clear_cache = TableFunction::Create(factory);
	clear_cache.SetName("mysql_clear_cache")
	    .SetBindCallback(ClearCacheBind)
	    .SetInitGlobalCallback(DoneInit)
	    .SetExecCallback(ClearCacheExec);
	extension.Register(clear_cache);

	auto configure_pool = TableFunction::Create(factory);
	configure_pool.SetName("mysql_configure_pool")
	    .SetBindCallback(ConfigurePoolBind)
	    .SetInitGlobalCallback(DoneInit)
	    .SetExecCallback(ConfigurePoolExec);
	configure_pool.GetSignature().AddKwargs("options", any);
	extension.Register(configure_pool);

	auto pin = ScalarFunction::Create(factory);
	pin.SetName("mysql_pin_connection").SetExecCallback(PinConnectionExec);
	pin.GetSignature().AddParameter(varchar).SetReturnType(ubigint);
	pin.SetNullHandling(FunctionNullHandling::SPECIAL)
	    .SetFallibility(FunctionFallibility::FALLIBLE)
	    .SetStability(FunctionStability::VOLATILE);
	extension.Register(pin);

	auto close_pinned = ScalarFunction::Create(factory);
	close_pinned.SetName("mysql_close_pinned_connection").SetExecCallback(ClosePinnedConnectionExec);
	close_pinned.GetSignature().AddParameter(varchar).AddParameter(ubigint).SetReturnType(factory.ParseType("BOOLEAN"));
	close_pinned.SetNullHandling(FunctionNullHandling::SPECIAL)
	    .SetFallibility(FunctionFallibility::FALLIBLE)
	    .SetStability(FunctionStability::VOLATILE);
	extension.Register(close_pinned);
}

} // namespace mysql_scanner
