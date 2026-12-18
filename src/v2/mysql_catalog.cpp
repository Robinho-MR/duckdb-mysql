#include "mysql_catalog.hpp"

#include "mysql_scan.hpp"

#include <set>

namespace mysql_scanner {

namespace {

std::string QualifiedName(const std::string &schema, const std::string &name) {
	return mysqlutil::WriteIdentifier(schema) + "." + mysqlutil::WriteIdentifier(name);
}

//! DuckDB's SQL with its double-quoted identifiers written with backticks, as MySQL reads them
std::string DuckSQLToMySQL(const std::string &sql) {
	std::string result;
	for (idx_t i = 0; i < sql.size(); i++) {
		auto c = sql[i];
		if (c == '\'') {
			// a string literal: quotes are doubled, backslashes are not escapes in DuckDB
			result += '\'';
			for (i++; i < sql.size(); i++) {
				if (sql[i] == '\'') {
					if (i + 1 < sql.size() && sql[i + 1] == '\'') {
						result += "''";
						i++;
						continue;
					}
					break;
				}
				if (sql[i] == '\\') {
					result += "\\\\";
				} else {
					result += sql[i];
				}
			}
			result += '\'';
			continue;
		}
		if (c == '"') {
			std::string identifier;
			for (i++; i < sql.size(); i++) {
				if (sql[i] == '"') {
					if (i + 1 < sql.size() && sql[i + 1] == '"') {
						identifier += '"';
						i++;
						continue;
					}
					break;
				}
				identifier += sql[i];
			}
			result += mysqlutil::WriteIdentifier(identifier);
			continue;
		}
		result += c;
	}
	return result;
}

bool IsSystemTable(const std::string &schema, const std::string &name) {
	if (schema != "mysql") {
		return false;
	}
	static const char *SYSTEM_TABLES[] = {"audit_log_filter",
	                                      "audit_log_user",
	                                      "columns_priv",
	                                      "component",
	                                      "db",
	                                      "default_roles",
	                                      "engine_cost",
	                                      "event",
	                                      "events",
	                                      "firewall_group_allowlist",
	                                      "firewall_groups",
	                                      "firewall_memebership",
	                                      "firewall_users",
	                                      "firewall_whitelist",
	                                      "func",
	                                      "general_log",
	                                      "global_grants",
	                                      "gtid_executed",
	                                      "help_category",
	                                      "help_keyword",
	                                      "help_relation",
	                                      "help_topic",
	                                      "innodb_index_stats",
	                                      "innodb_table_stats",
	                                      "innodb_dynamic_metadata",
	                                      "ndb_binlog_index",
	                                      "password_history",
	                                      "parameters",
	                                      "plugin",
	                                      "procs_priv",
	                                      "proxies_priv",
	                                      "role_edges",
	                                      "routines",
	                                      "server_cost",
	                                      "servers",
	                                      "slave_master_info",
	                                      "slave_relay_log_info",
	                                      "slave_worker_info",
	                                      "slow_log",
	                                      "tables_priv",
	                                      "time_zone",
	                                      "time_zone_leap_second",
	                                      "time_zone_name",
	                                      "time_zone_transition",
	                                      "time_zone_transition_type",
	                                      "user"};
	for (auto table : SYSTEM_TABLES) {
		if (name == table) {
			return true;
		}
	}
	return false;
}

std::mutex &RegistryLock() {
	static auto *lock = new std::mutex();
	return *lock;
}

std::set<MySQLDatabase *> &Registry() {
	static auto *registry = new std::set<MySQLDatabase *>();
	return *registry;
}

} // namespace

//===--------------------------------------------------------------------===//
// Transaction
//===--------------------------------------------------------------------===//
MySQLTransaction::MySQLTransaction(MySQLDatabase &database, Context *context)
    : database(database), transactions_enabled(true), cache_generation(CatalogGeneration()) {
	if (context) {
		transactions_enabled = BooleanSetting(*context, "mysql_enable_transactions", true);
		auto tz = StringSetting(*context, "mysql_session_time_zone");
		time_zone = tz ? *tz : std::string();
		type_config = MySQLTypeConfig::FromContext(*context);
	}
}

MySQLTransaction::~MySQLTransaction() {
	std::lock_guard<std::recursive_mutex> guard(connection_lock);
	if (active_stream) {
		active_stream->SetOwner(nullptr);
		active_stream = nullptr;
	}
	CloseDeferredStatements();
}

void MySQLTransaction::CloseStatement(MYSQL_STMT *stmt) {
	std::lock_guard<std::recursive_mutex> guard(connection_lock);
	if (active_stream) {
		deferred_statements.push_back(stmt);
		return;
	}
	mysql_stmt_close(stmt);
}

void MySQLTransaction::CloseDeferredStatements() {
	for (auto stmt : deferred_statements) {
		mysql_stmt_close(stmt);
	}
	deferred_statements.clear();
}

void MySQLTransaction::Activate(MySQLResult &result) {
	if (!result.HasRows() || result.Exhausted()) {
		return;
	}
	result.SetOwner(this);
	active_stream = &result;
}

void MySQLTransaction::ReleaseStream(MySQLResult &result) {
	std::lock_guard<std::recursive_mutex> guard(connection_lock);
	if (active_stream == &result) {
		active_stream = nullptr;
	}
}

void MySQLTransaction::MaterializeActiveStream(Context *context) {
	if (!active_stream) {
		return;
	}
	auto stream = active_stream;
	active_stream = nullptr;
	if (context) {
		stream->Materialize(*context);
	} else {
		stream->Abandon();
	}
}

std::unique_lock<std::recursive_mutex> MySQLTransaction::LockConnection(Context *context, MySQLConnection *&result) {
	std::unique_lock<std::recursive_mutex> guard(connection_lock);
	MaterializeActiveStream(context);
	CloseDeferredStatements();
	if (!connection) {
		if (connection.Id() > 0) {
			ThrowError(ErrorCode::IO, "Remote connection, ID: " + std::to_string(connection.Id()) +
			                              ", of this transaction was invalidated");
		}
		connection = database.GetPool().Acquire();
		try {
			connection.GetConnection().Initialize(context, time_zone);
		} catch (...) {
			connection.Invalidate();
			throw;
		}
	}
	if (transactions_enabled && !started) {
		std::string query = "START TRANSACTION";
		if (database.IsReadOnly()) {
			query += " READ ONLY";
		}
		try {
			connection.GetConnection().Execute(context, query);
			started = true;
		} catch (...) {
			connection.Invalidate();
			throw;
		}
	}
	result = &connection.GetConnection();
	return guard;
}

uint64_t MySQLTransaction::GetConnectionId() {
	std::lock_guard<std::recursive_mutex> guard(connection_lock);
	return connection ? connection.Id() : 0;
}

void MySQLTransaction::Execute(Context *context, const std::string &query) {
	MySQLConnection *con;
	auto guard = LockConnection(context, con);
	con->Execute(context, query);
}

std::unique_ptr<MySQLResult> MySQLTransaction::Query(Context &context, const std::string &query,
                                                     const std::vector<Value> &params) {
	MySQLConnection *con;
	auto guard = LockConnection(&context, con);
	auto result = con->Query(context, query, params, type_config);
	Activate(*result);
	return result;
}

void MySQLTransaction::Commit(Context &context) {
	std::lock_guard<std::recursive_mutex> guard(connection_lock);
	if (active_stream) {
		active_stream->Abandon();
		active_stream->SetOwner(nullptr);
		active_stream = nullptr;
	}
	CloseDeferredStatements();
	if (!connection) {
		return;
	}
	if (started) {
		started = false;
		try {
			connection.GetConnection().Execute(&context, "COMMIT");
		} catch (...) {
			// the connection is closed rather than returned to the pool
			connection.Invalidate();
			connection = MySQLPooledConnection();
			throw;
		}
	}
	connection = MySQLPooledConnection();
}

void MySQLTransaction::Rollback(Context &context) {
	std::lock_guard<std::recursive_mutex> guard(connection_lock);
	if (active_stream) {
		active_stream->Abandon();
		active_stream->SetOwner(nullptr);
		active_stream = nullptr;
	}
	CloseDeferredStatements();
	if (!connection) {
		return;
	}
	if (started) {
		started = false;
		try {
			connection.GetConnection().Execute(nullptr, "ROLLBACK");
		} catch (...) {
			// the server rolls the transaction back when the connection is closed
			connection.Invalidate();
			connection = MySQLPooledConnection();
			throw;
		}
	}
	connection = MySQLPooledConnection();
}

VirtualCatalogEntry &MySQLTransaction::Keep(std::unique_ptr<VirtualCatalogEntry> entry) {
	std::lock_guard<std::recursive_mutex> guard(cache_lock);
	owned_entries.push_back(std::move(entry));
	return *owned_entries.back();
}

void MySQLTransaction::ClearCache() {
	std::lock_guard<std::recursive_mutex> guard(cache_lock);
	// the entries stay alive until the transaction ends: DuckDB may still use them
	schemas_loaded = false;
	schema_names.clear();
	tables.clear();
	tables_listed.clear();
	indexes.clear();
	index_entries.clear();
	cache_generation = CatalogGeneration();
}

const std::vector<std::string> &MySQLTransaction::GetSchemaNames(Context &context) {
	std::lock_guard<std::recursive_mutex> guard(cache_lock);
	if (cache_generation != CatalogGeneration()) {
		ClearCache();
	}
	if (schemas_loaded) {
		return schema_names;
	}
	std::string query = "SELECT schema_name FROM information_schema.schemata";
	auto &filter = database.GetSchemaFilter();
	if (!filter.empty()) {
		query += " WHERE schema_name IN (";
		for (idx_t i = 0; i < filter.size(); i++) {
			query += (i > 0 ? ", " : "") + mysqlutil::WriteLiteral(filter[i]);
		}
		query += ")";
	}
	auto result = Query(context, query);
	schema_names.clear();
	while (result->Next(context)) {
		schema_names.push_back(result->GetString(0));
	}
	schemas_loaded = true;
	return schema_names;
}

MySQLSchema *MySQLTransaction::GetSchema(Context &context, const std::string &name) {
	std::lock_guard<std::recursive_mutex> guard(cache_lock);
	auto &names = GetSchemaNames(context);
	std::string found;
	bool has_found = false;
	for (auto &schema_name : names) {
		if (schema_name == name) {
			found = schema_name;
			has_found = true;
			break;
		}
	}
	if (!has_found) {
		for (auto &schema_name : names) {
			if (mysqlutil::CIEquals(schema_name, name)) {
				found = schema_name;
				has_found = true;
				break;
			}
		}
	}
	if (!has_found) {
		return nullptr;
	}
	auto entry = schemas.find(found);
	if (entry != schemas.end()) {
		return entry->second;
	}
	auto &schema = Keep(std::make_unique<MySQLSchema>(database, found)).Cast<MySQLSchema>();
	schemas[found] = &schema;
	return &schema;
}

std::vector<MySQLTableInfo> MySQLTransaction::LoadTables(Context &context, const std::string &schema,
                                                         const std::string &table) {
	std::string query = R"(
SELECT c.table_name, c.column_name, c.data_type, c.column_type, c.column_default, c.is_nullable, c.numeric_precision,
    c.numeric_scale, t.table_comment, c.column_comment, c.extra, t.table_type, c.column_key
FROM information_schema.columns c
LEFT JOIN information_schema.tables t
	ON t.TABLE_CATALOG = c.TABLE_CATALOG
	AND t.TABLE_SCHEMA = c.TABLE_SCHEMA
	AND t.TABLE_NAME = c.TABLE_NAME
WHERE c.table_schema = ${SCHEMA_NAME}${CONDITION}
ORDER BY c.table_name, c.ordinal_position
)";
	query = mysqlutil::Replace(query, "${SCHEMA_NAME}", mysqlutil::WriteLiteral(schema));
	query = mysqlutil::Replace(query, "${CONDITION}",
	                           table.empty() ? std::string() : " AND c.table_name = " + mysqlutil::WriteLiteral(table));
	auto result = Query(context, query);
	bool mariadb = database.GetVersion().server_type == MySQLServerType::MARIADB;
	std::vector<MySQLTableInfo> tables;
	while (result->Next(context)) {
		auto table_name = result->GetString(0);
		if (tables.empty() || tables.back().name != table_name) {
			MySQLTableInfo info;
			info.schema = schema;
			info.name = table_name;
			if (!result->IsNull(8)) {
				info.comment = result->GetString(8);
			}
			if (!result->IsNull(11)) {
				info.is_view = mysqlutil::Contains(mysqlutil::Upper(result->GetString(11)), "VIEW");
			}
			tables.push_back(std::move(info));
		}
		auto &info = tables.back();
		MySQLColumnInfo column;
		column.name = result->GetString(1);
		column.type.type_name = result->GetString(2);
		column.type.column_type = result->GetString(3);
		if (!result->IsNull(4)) {
			// MariaDB reports "NULL" for the columns without a default, string literal defaults are quoted there
			column.has_default = !(mariadb && result->GetString(4) == "NULL");
		}
		column.not_null = result->GetString(5) != "YES";
		column.type.precision = result->IsNull(6) ? -1 : result->GetInt64(6);
		column.type.scale = result->IsNull(7) ? -1 : result->GetInt64(7);
		if (!result->IsNull(9)) {
			column.comment = result->GetString(9);
		}
		if (!result->IsNull(10)) {
			// "VIRTUAL GENERATED" or "STORED GENERATED", "DEFAULT_GENERATED" is used for expression defaults
			auto extra = mysqlutil::Upper(result->GetString(10));
			column.generated =
			    mysqlutil::Contains(extra, "VIRTUAL GENERATED") || mysqlutil::Contains(extra, "STORED GENERATED") ||
			    (mariadb && (mysqlutil::Contains(extra, "VIRTUAL") || mysqlutil::Contains(extra, "PERSISTENT") ||
			                 mysqlutil::Contains(extra, "STORED")));
			if (column.generated) {
				column.has_default = false;
			}
		}
		if (!result->IsNull(12) && result->GetString(12) == "PRI") {
			info.primary_key.push_back(info.columns.size());
		}
		column.duckdb_type = MySQLTypeToDuckDB(type_config, column.type);
		info.columns.push_back(std::move(column));
	}
	return tables;
}

VirtualCatalogEntry &MySQLTransaction::BuildEntry(Context &context, MySQLSchema &schema, MySQLTableInfo table_info) {
	auto &factory = context.GetFactory();
	VirtualTableInfo info(table_info.name);
	for (idx_t i = 0; i < table_info.columns.size(); i++) {
		auto &column = table_info.columns[i];
		info.AddColumn(column.name, factory.ParseType(column.duckdb_type));
		if (column.not_null) {
			info.SetColumnNotNull(i);
		}
		if (column.generated || column.has_default) {
			// MySQL computes a generated column: an INSERT may name it, with NULL, as the original extension allows
			info.SetColumnValue(i, VirtualTableInfo::ColumnValue::REMOTE_DEFAULT);
		}
		if (!column.comment.empty()) {
			info.SetColumnComment(i, column.comment);
		}
	}
	if (!table_info.comment.empty() && !table_info.is_view) {
		info.SetComment(table_info.comment);
	}
	if (!table_info.primary_key.empty() && !table_info.is_view) {
		// UPDATE and DELETE that are not run in MySQL find their rows by the primary key
		info.SetRowIdentity(table_info.primary_key);
	}
	info.SetScanFunction(database.GetScanFunction());
	return Keep(std::make_unique<MySQLTable>(schema, info, std::move(table_info)));
}

VirtualCatalogEntry *MySQLTransaction::GetTable(Context &context, MySQLSchema &schema, const std::string &name) {
	std::lock_guard<std::recursive_mutex> guard(cache_lock);
	if (cache_generation != CatalogGeneration()) {
		ClearCache();
	}
	auto &schema_tables = tables[schema.GetMySQLName()];
	auto entry = schema_tables.find(name);
	if (entry != schema_tables.end()) {
		return entry->second;
	}
	if (tables_listed[schema.GetMySQLName()]) {
		for (auto &table : schema_tables) {
			if (table.second && mysqlutil::CIEquals(table.first, name)) {
				return table.second;
			}
		}
		return nullptr;
	}
	auto infos = LoadTables(context, schema.GetMySQLName(), name);
	if (infos.empty()) {
		// a name that differs in case only
		auto all = LoadTables(context, schema.GetMySQLName(), std::string());
		for (auto &info : all) {
			if (mysqlutil::CIEquals(info.name, name)) {
				infos.push_back(std::move(info));
				break;
			}
		}
		if (infos.empty()) {
			schema_tables[name] = nullptr;
			return nullptr;
		}
	}
	auto table_name = infos[0].name;
	auto &result = BuildEntry(context, schema, std::move(infos[0]));
	schema_tables[table_name] = &result;
	schema_tables[name] = &result;
	return &result;
}

std::vector<VirtualCatalogEntry *> MySQLTransaction::ListTables(Context &context, MySQLSchema &schema) {
	std::lock_guard<std::recursive_mutex> guard(cache_lock);
	if (cache_generation != CatalogGeneration()) {
		ClearCache();
	}
	auto &schema_tables = tables[schema.GetMySQLName()];
	if (!tables_listed[schema.GetMySQLName()]) {
		auto infos = LoadTables(context, schema.GetMySQLName(), std::string());
		std::map<std::string, VirtualCatalogEntry *> loaded;
		for (auto &info : infos) {
			auto existing = schema_tables.find(info.name);
			if (existing != schema_tables.end() && existing->second) {
				loaded[info.name] = existing->second;
				continue;
			}
			auto table_name = info.name;
			loaded[table_name] = &BuildEntry(context, schema, std::move(info));
		}
		schema_tables = std::move(loaded);
		tables_listed[schema.GetMySQLName()] = true;
	}
	std::vector<VirtualCatalogEntry *> result;
	for (auto &entry : schema_tables) {
		if (entry.second && !IsSystemTable(schema.GetMySQLName(), entry.first)) {
			result.push_back(entry.second);
		}
	}
	return result;
}

std::vector<std::pair<std::string, std::string>> MySQLTransaction::ListIndexes(Context &context, MySQLSchema &schema) {
	std::lock_guard<std::recursive_mutex> guard(cache_lock);
	if (cache_generation != CatalogGeneration()) {
		ClearCache();
	}
	auto entry = indexes.find(schema.GetMySQLName());
	if (entry != indexes.end()) {
		return entry->second;
	}
	std::vector<std::pair<std::string, std::string>> result;
	auto rows = Query(context, "SELECT DISTINCT TABLE_NAME, INDEX_NAME FROM INFORMATION_SCHEMA.STATISTICS WHERE "
	                           "TABLE_SCHEMA = " +
	                               mysqlutil::WriteLiteral(schema.GetMySQLName()) + " ORDER BY INDEX_NAME");
	while (rows->Next(context)) {
		result.emplace_back(rows->GetString(0), rows->GetString(1));
	}
	indexes[schema.GetMySQLName()] = result;
	return result;
}

VirtualIndexEntry *MySQLTransaction::GetIndex(Context &context, MySQLSchema &schema, const std::string &name) {
	std::lock_guard<std::recursive_mutex> guard(cache_lock);
	auto &schema_indexes = index_entries[schema.GetMySQLName()];
	auto existing = schema_indexes.find(name);
	if (existing != schema_indexes.end()) {
		return existing->second;
	}
	VirtualIndexEntry *result = nullptr;
	for (auto &index : ListIndexes(context, schema)) {
		if (index.second != name) {
			continue;
		}
		auto table = dynamic_cast<MySQLTable *>(GetTable(context, schema, index.first));
		if (!table || table->GetInfo().columns.empty()) {
			break;
		}
		// the expressions of the index are not read: the index names the first column of the table
		auto sql = "CREATE INDEX " + mysqlutil::DuckIdentifier(name) + " ON " + mysqlutil::DuckIdentifier(index.first) +
		           " (" + mysqlutil::DuckIdentifier(table->GetInfo().columns[0].name) + ")";
		result = &Keep(std::make_unique<MySQLIndex>(*table, sql, index.first)).Cast<VirtualIndexEntry>();
		break;
	}
	schema_indexes[name] = result;
	return result;
}

MySQLTable *MySQLTransaction::FindTableForPushdown(Context &context, const std::string &schema_name,
                                                   const std::string &name) {
	auto schema = GetSchema(context, schema_name);
	if (!schema) {
		return nullptr;
	}
	return dynamic_cast<MySQLTable *>(GetTable(context, *schema, name));
}

//===--------------------------------------------------------------------===//
// Schema
//===--------------------------------------------------------------------===//
MySQLSchema::MySQLSchema(MySQLDatabase &database, const std::string &name)
    : VirtualSchemaEntry(database, name), mysql_name(name) {
}

static MySQLTransaction &GetMySQLTransaction(detail::VirtualCatalogInput &input) {
	return input.GetTransaction().Cast<MySQLTransaction>();
}

VirtualCatalogEntry *MySQLSchema::FindTable(TableFindInput &input) {
	auto &transaction = GetMySQLTransaction(input);
	return transaction.GetTable(input.GetContext(), *this, std::string(input.GetName()));
}

void MySQLSchema::ListTables(TableListInput &input) {
	if (input.GetKind() != TableListInput::Kind::TABLE) {
		return;
	}
	auto &transaction = GetMySQLTransaction(input);
	for (auto entry : transaction.ListTables(input.GetContext(), *this)) {
		input.Add(*entry);
	}
}

static VirtualCatalogEntry &FindCreatedEntry(Context &context, MySQLTransaction &transaction, MySQLSchema &schema,
                                             const std::string &name) {
	transaction.ClearCache();
	auto entry = transaction.GetTable(context, schema, name);
	if (!entry) {
		ThrowError(ErrorCode::CATALOG, "MySQL: the entry \"" + name + "\" was created but cannot be read");
	}
	return *entry;
}

namespace {

//! The columns of a constraint "PRIMARY KEY (a, b)" or "UNIQUE (a)", empty for another constraint
std::vector<std::string> ConstraintColumns(const std::string &constraint, const char *keyword) {
	std::vector<std::string> result;
	auto upper = mysqlutil::Upper(constraint);
	if (!mysqlutil::StartsWith(upper, keyword)) {
		return result;
	}
	auto open = constraint.find('(');
	auto close = constraint.rfind(')');
	if (open == std::string::npos || close == std::string::npos || close < open) {
		return result;
	}
	std::string current;
	bool quoted = false;
	for (idx_t i = open + 1; i < close; i++) {
		auto c = constraint[i];
		if (c == '"') {
			if (quoted && i + 1 < close && constraint[i + 1] == '"') {
				current += '"';
				i++;
				continue;
			}
			quoted = !quoted;
			continue;
		}
		if (c == ',' && !quoted) {
			result.push_back(mysqlutil::Trim(current));
			current.clear();
			continue;
		}
		current += c;
	}
	result.push_back(mysqlutil::Trim(current));
	return result;
}

} // namespace

VirtualTableEntry &MySQLSchema::CreateTable(TableCreateInput &input) {
	auto &transaction = GetMySQLTransaction(input);
	auto &context = input.GetContext();
	auto config = MySQLTypeConfig::FromContext(context);
	auto name = std::string(input.GetName());
	// single-column keys are written with the column, like the original extension
	std::set<std::string> pk_columns;
	std::set<std::string> unique_columns;
	std::vector<std::string> extra_constraints;
	for (idx_t i = 0; i < input.GetConstraintCount(); i++) {
		auto constraint = std::string(input.GetConstraint(i));
		auto pk = ConstraintColumns(constraint, "PRIMARY KEY");
		auto unique = ConstraintColumns(constraint, "UNIQUE");
		if (pk.size() == 1) {
			pk_columns.insert(mysqlutil::Lower(pk[0]));
		} else if (unique.size() == 1) {
			unique_columns.insert(mysqlutil::Lower(unique[0]));
		} else {
			extra_constraints.push_back(DuckSQLToMySQL(constraint));
		}
	}
	std::string sql = "CREATE TABLE " + QualifiedName(mysql_name, name) + "(";
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		if (i > 0) {
			sql += ", ";
		}
		auto column_name = std::string(input.GetColumnName(i));
		sql += mysqlutil::WriteIdentifier(column_name) + " ";
		sql += DuckDBTypeToMySQL(config, input.GetColumnType(i));
		bool is_pk = pk_columns.count(mysqlutil::Lower(column_name)) > 0;
		if (input.IsColumnNotNull(i) && !is_pk) {
			sql += " NOT NULL";
		}
		if (is_pk) {
			sql += " PRIMARY KEY";
		}
		if (unique_columns.count(mysqlutil::Lower(column_name)) > 0) {
			sql += " UNIQUE";
		}
		auto generated = input.GetColumnGenerated(i);
		auto default_value = input.GetColumnDefault(i);
		if (generated) {
			sql += " GENERATED ALWAYS AS(" + DuckSQLToMySQL(std::string(*generated)) + ")";
		} else if (default_value) {
			sql += " DEFAULT(" + DuckSQLToMySQL(std::string(*default_value)) + ")";
		}
	}
	for (auto &constraint : extra_constraints) {
		sql += ", " + constraint;
	}
	sql += ")";
	transaction.Execute(&context, sql);
	auto &entry = FindCreatedEntry(context, transaction, *this, name);
	return entry.Cast<VirtualTableEntry>();
}

VirtualViewEntry &MySQLSchema::CreateView(ViewCreateInput &input) {
	auto &transaction = GetMySQLTransaction(input);
	auto &context = input.GetContext();
	auto name = std::string(input.GetName());
	std::string sql = "CREATE VIEW " + QualifiedName(mysql_name, name) + " ";
	if (input.GetColumnAliasCount() > 0) {
		sql += "(";
		for (idx_t i = 0; i < input.GetColumnAliasCount(); i++) {
			sql += (i > 0 ? ", " : "") + mysqlutil::WriteIdentifier(std::string(input.GetColumnAlias(i)));
		}
		sql += ") ";
	}
	sql += "AS " + DuckSQLToMySQL(std::string(input.GetQuery()));
	transaction.Execute(&context, sql);
	transaction.ClearCache();
	// MySQL views are read as tables: the view DuckDB is given reads the table
	VirtualViewInfo info(name, "SELECT * FROM " +
	                               mysqlutil::DuckIdentifier(GetDatabase().Cast<MySQLDatabase>().GetName()) + "." +
	                               mysqlutil::DuckIdentifier(mysql_name) + "." + mysqlutil::DuckIdentifier(name));
	return transaction.Keep(std::make_unique<VirtualViewEntry>(*this, info)).Cast<VirtualViewEntry>();
}

void MySQLSchema::DropTable(VirtualTableEntry &table, TableDropInput &input) {
	auto &transaction = GetMySQLTransaction(input);
	auto &mysql_table = table.Cast<MySQLTable>();
	std::string sql = std::string(mysql_table.GetInfo().is_view ? "DROP VIEW " : "DROP TABLE ") +
	                  QualifiedName(mysql_name, mysql_table.GetInfo().name);
	if (input.IsCascade()) {
		sql += " CASCADE";
	}
	transaction.Execute(&input.GetContext(), sql);
	transaction.ClearCache();
}

void MySQLSchema::DropView(VirtualViewEntry &view, ViewDropInput &input) {
	auto &transaction = GetMySQLTransaction(input);
	std::string sql = "DROP VIEW " + QualifiedName(mysql_name, std::string(view.GetName()));
	if (input.IsCascade()) {
		sql += " CASCADE";
	}
	transaction.Execute(&input.GetContext(), sql);
	transaction.ClearCache();
}

static std::string MySQLColumnName(const MySQLTable &table, const std::string &name) {
	for (auto &column : table.GetInfo().columns) {
		if (mysqlutil::CIEquals(column.name, name)) {
			return column.name;
		}
	}
	return name;
}

void MySQLSchema::AlterTable(VirtualTableEntry &table, TableAlterInput &input) {
	auto &transaction = GetMySQLTransaction(input);
	auto &mysql_table = table.Cast<MySQLTable>();
	std::string sql = "ALTER TABLE " + QualifiedName(mysql_name, mysql_table.GetInfo().name);
	switch (input.GetKind()) {
	case Alteration::RENAME_TABLE:
		sql += " RENAME TO " + QualifiedName(mysql_name, std::string(input.GetNewName()));
		break;
	case Alteration::RENAME_COLUMN:
		sql += " RENAME COLUMN  " +
		       mysqlutil::WriteIdentifier(MySQLColumnName(mysql_table, std::string(input.GetColumnName())));
		sql += " TO " + mysqlutil::WriteIdentifier(std::string(input.GetNewName()));
		break;
	case Alteration::ADD_COLUMN: {
		sql += " ADD COLUMN  " + mysqlutil::WriteIdentifier(std::string(input.GetNewName())) + " ";
		// the type as DuckDB writes it, like the original extension
		sql += input.GetColumnType().ToText();
		auto default_value = input.GetColumnDefault();
		if (default_value) {
			sql += " DEFAULT " + DuckSQLToMySQL(std::string(*default_value));
		}
		break;
	}
	case Alteration::DROP_COLUMN:
		sql += " DROP COLUMN  " +
		       mysqlutil::WriteIdentifier(MySQLColumnName(mysql_table, std::string(input.GetColumnName())));
		break;
	default:
		ThrowError(ErrorCode::BINDER, "Unsupported ALTER TABLE type - MySQL tables only support RENAME TABLE, "
		                              "RENAME COLUMN, ADD COLUMN and DROP COLUMN");
	}
	transaction.Execute(&input.GetContext(), sql);
	transaction.ClearCache();
}

void MySQLSchema::SetComment(VirtualCatalogEntry &entry, CommentInput &input) {
	auto &transaction = GetMySQLTransaction(input);
	auto &context = input.GetContext();
	auto table = dynamic_cast<MySQLTable *>(&entry);
	if (!table) {
		ThrowError(ErrorCode::NOT_IMPLEMENTED, "MySQL: only the comments of tables and their columns can be set");
	}
	auto comment = input.GetComment();
	auto comment_sql = mysqlutil::WriteLiteral(comment ? std::string(*comment) : std::string());
	auto column = input.GetColumnName();
	std::string sql = "ALTER TABLE " + QualifiedName(mysql_name, table->GetInfo().name);
	if (column) {
		// MySQL sets the comment of a column with its definition
		auto column_name = MySQLColumnName(*table, std::string(*column));
		std::string definition;
		auto result = transaction.Query(
		    context, "SELECT column_type, is_nullable, column_default, extra FROM information_schema.columns WHERE "
		             "table_schema = " +
		                 mysqlutil::WriteLiteral(mysql_name) +
		                 " AND table_name = " + mysqlutil::WriteLiteral(table->GetInfo().name) +
		                 " AND column_name = " + mysqlutil::WriteLiteral(column_name));
		if (!result->Next(context)) {
			ThrowError(ErrorCode::CATALOG, "MySQL: column \"" + column_name + "\" not found");
		}
		definition = result->GetString(0);
		if (result->GetString(1) != "YES") {
			definition += " NOT NULL";
		}
		result.reset();
		sql +=
		    " MODIFY COLUMN " + mysqlutil::WriteIdentifier(column_name) + " " + definition + " COMMENT " + comment_sql;
	} else {
		sql += " COMMENT = " + comment_sql;
	}
	transaction.Execute(&context, sql);
	transaction.ClearCache();
}

VirtualIndexEntry *MySQLSchema::FindIndex(IndexFindInput &input) {
	auto &transaction = GetMySQLTransaction(input);
	return transaction.GetIndex(input.GetContext(), *this, std::string(input.GetName()));
}

void MySQLSchema::ListIndexes(IndexListInput &input) {
	auto &transaction = GetMySQLTransaction(input);
	auto &context = input.GetContext();
	for (auto &index : transaction.ListIndexes(context, *this)) {
		auto entry = transaction.GetIndex(context, *this, index.second);
		if (entry) {
			input.Add(*entry);
		}
	}
}

static bool IsPlainIdentifier(const std::string &expression) {
	if (expression.empty()) {
		return false;
	}
	if (expression.front() == '"' && expression.back() == '"' && expression.size() >= 2) {
		return true;
	}
	for (auto c : expression) {
		if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
			return false;
		}
	}
	return true;
}

VirtualIndexEntry *MySQLSchema::CreateIndex(VirtualTableEntry &table, IndexCreateInput &input) {
	auto &transaction = GetMySQLTransaction(input);
	auto &mysql_table = table.Cast<MySQLTable>();
	std::string sql = "CREATE";
	if (input.IsUnique()) {
		sql += " UNIQUE";
	}
	sql += " INDEX " + mysqlutil::WriteIdentifier(std::string(input.GetName())) + " ON ";
	sql += QualifiedName(mysql_name, mysql_table.GetInfo().name) + "(";
	for (idx_t i = 0; i < input.GetExpressionCount(); i++) {
		auto expression = std::string(input.GetExpression(i));
		// an index on an expression has it in parentheses
		auto written = DuckSQLToMySQL(expression);
		sql += (i > 0 ? ", " : "") + (IsPlainIdentifier(expression) ? written : "(" + written + ")");
	}
	sql += ")";
	transaction.Execute(&input.GetContext(), sql);
	transaction.ClearCache();
	return nullptr;
}

void MySQLSchema::DropIndex(VirtualIndexEntry &index, IndexDropInput &input) {
	auto &transaction = GetMySQLTransaction(input);
	auto &mysql_index = index.Cast<MySQLIndex>();
	std::string sql = "DROP INDEX " + mysqlutil::WriteIdentifier(std::string(index.GetName())) + " ON " +
	                  QualifiedName(mysql_name, mysql_index.table_name);
	transaction.Execute(&input.GetContext(), sql);
	transaction.ClearCache();
}

//===--------------------------------------------------------------------===//
// Table
//===--------------------------------------------------------------------===//
MySQLTable::MySQLTable(MySQLSchema &schema, const VirtualTableInfo &info, MySQLTableInfo table_info_p)
    : VirtualTableEntry(schema, info), table_info(std::move(table_info_p)) {
}

void MySQLTable::BindScan(ScanBindInput &input) {
	auto &context = input.GetContext();
	auto &database = GetSchema().GetDatabase().Cast<MySQLDatabase>();
	MySQLScanBindData bind;
	bind.database_name = database.GetName();
	bind.schema_name = table_info.schema;
	bind.table_name = table_info.name;
	for (auto &column : table_info.columns) {
		bind.names.push_back(column.name);
		bind.mysql_types.push_back(column.type);
		bind.duckdb_types.push_back(column.duckdb_type);
	}
	bind.type_config = MySQLTypeConfig::FromContext(context);
	input.SetBindData<MySQLScanBindData>(std::move(bind));
}

std::string MySQLLiteral(const Value &value) {
	if (value.IsNull()) {
		return "NULL";
	}
	switch (value.GetLogicalType().GetTypeId()) {
	case LogicalTypeId::BOOLEAN:
		return value.Get<bool>() ? "1" : "0";
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
		return value.ToText();
	case LogicalTypeId::BLOB: {
		auto blob = value.Get<blob_t>();
		if (blob.size() == 0) {
			return "''";
		}
		static constexpr const char *HEX = "0123456789ABCDEF";
		std::string result = "0x";
		for (auto c : blob.view()) {
			auto byte = static_cast<unsigned char>(c);
			result += HEX[byte >> 4];
			result += HEX[byte & 0x0F];
		}
		return result;
	}
	case LogicalTypeId::TIMESTAMP_TZ: {
		// the time in UTC, as the original extension writes it
		auto micros = value.Get<timestamp_tz_t>().micros;
		auto days = micros / 86400000000LL;
		auto time = micros % 86400000000LL;
		if (time < 0) {
			time += 86400000000LL;
			days--;
		}
		int64_t year, month, day;
		mysqlutil::CivilFromDays(days, year, month, day);
		char buffer[64];
		snprintf(buffer, sizeof(buffer), "%04lld-%02lld-%02lld %02lld:%02lld:%02lld.%06lld",
		         static_cast<long long>(year), static_cast<long long>(month), static_cast<long long>(day),
		         static_cast<long long>(time / 3600000000LL), static_cast<long long>((time / 60000000LL) % 60),
		         static_cast<long long>((time / 1000000LL) % 60), static_cast<long long>(time % 1000000LL));
		return mysqlutil::WriteLiteral(buffer);
	}
	default:
		return mysqlutil::WriteLiteral(value.ToText());
	}
}

namespace {

void CheckRowCount(const MySQLTableInfo &info, const char *operation, int64_t affected_rows, idx_t row_count) {
	if (affected_rows < 0 || static_cast<idx_t>(affected_rows) <= row_count) {
		return;
	}
	ThrowError(ErrorCode::TRANSACTION, std::string(operation) + " of the MySQL table \"" + info.schema + "\".\"" +
	                                       info.name + "\" changed " + std::to_string(affected_rows) + " rows, while " +
	                                       std::to_string(row_count) + " rows were selected for the statement");
}

class MySQLInsert final : public VirtualTableModification {
public:
	MySQLInsert(MySQLTable &table, std::vector<idx_t> columns) : table(table), columns(std::move(columns)) {
		auto &info = table.GetInfo();
		base_query = "INSERT INTO " + QualifiedName(info.schema, info.name) + " ";
		std::string names;
		for (idx_t i = 0; i < this->columns.size(); i++) {
			auto &column = info.columns[this->columns[i]];
			if (column.generated) {
				continue;
			}
			names += (names.empty() ? "" : ", ") + mysqlutil::WriteIdentifier(column.name);
		}
		if (!names.empty()) {
			base_query += "(" + names + ")";
		}
		base_query += " VALUES ";
	}

	void Sink(SinkInput &input) override {
		static constexpr idx_t INSERT_FLUSH_SIZE = 8000;
		auto &context = input.GetContext();
		auto &transaction = input.GetTransaction().Cast<MySQLTransaction>();
		auto chunk = input.GetChunk();
		auto count = chunk.GetRowCount();
		auto &info = table.GetInfo();
		std::vector<Vector> vectors;
		for (idx_t c = 0; c < columns.size(); c++) {
			vectors.push_back(chunk.GetVector(c));
		}
		for (idx_t r = 0; r < count; r++) {
			if (!values.empty()) {
				values += ", ";
			}
			values += "(";
			bool first = true;
			for (idx_t c = 0; c < columns.size(); c++) {
				auto &column = info.columns[columns[c]];
				auto value = vectors[c].GetValue(r);
				if (column.generated) {
					if (!value.IsNull()) {
						ThrowError(ErrorCode::INVALID_INPUT,
						           "Cannot insert into a generated column \"" + column.name + "\"");
					}
					continue;
				}
				values += first ? "" : ", ";
				first = false;
				if (value.IsNull()) {
					values += column.has_default ? "DEFAULT" : "NULL";
				} else {
					values += MySQLLiteral(value);
				}
			}
			values += ")";
			if (values.size() >= INSERT_FLUSH_SIZE) {
				transaction.Execute(&context, base_query + values);
				values.clear();
			}
		}
	}

	void Finalize(FinalizeInput &input) override {
		if (values.empty()) {
			return;
		}
		auto &transaction = input.GetTransaction().Cast<MySQLTransaction>();
		transaction.Execute(&input.GetContext(), base_query + values);
		values.clear();
	}

private:
	MySQLTable &table;
	std::vector<idx_t> columns;
	std::string base_query;
	std::string values;
};

//! The condition that selects the row of a primary key
std::string KeyCondition(const MySQLTableInfo &info, const std::vector<Vector> &keys, idx_t row) {
	std::string condition;
	for (idx_t k = 0; k < keys.size(); k++) {
		auto value = keys[k].GetValue(row);
		auto &name = info.columns[info.primary_key[k]].name;
		condition += (k > 0 ? " AND " : "") + mysqlutil::WriteIdentifier(name) +
		             (value.IsNull() ? " IS NULL" : " = " + MySQLLiteral(value));
	}
	return condition;
}

class MySQLUpdate final : public VirtualTableModification {
public:
	MySQLUpdate(MySQLTable &table, std::vector<idx_t> columns) : table(table), columns(std::move(columns)) {
	}

	void Sink(SinkInput &input) override {
		auto &context = input.GetContext();
		auto &transaction = input.GetTransaction().Cast<MySQLTransaction>();
		auto chunk = input.GetChunk();
		auto count = chunk.GetRowCount();
		auto &info = table.GetInfo();
		std::vector<Vector> keys;
		for (idx_t k = 0; k < info.primary_key.size(); k++) {
			keys.push_back(chunk.GetVector(columns.size() + k));
		}
		for (idx_t r = 0; r < count; r++) {
			std::string sql = "UPDATE " + QualifiedName(info.schema, info.name) + " SET ";
			for (idx_t c = 0; c < columns.size(); c++) {
				auto value = chunk.GetVector(c).GetValue(r);
				sql += (c > 0 ? ", " : "") + mysqlutil::WriteIdentifier(info.columns[columns[c]].name) + " = " +
				       MySQLLiteral(value);
			}
			sql += " WHERE " + KeyCondition(info, keys, r);
			MySQLConnection *con;
			auto guard = transaction.LockConnection(&context, con);
			con->Execute(&context, sql);
			CheckRowCount(info, "UPDATE", static_cast<int64_t>(mysql_affected_rows(con->Get())), 1);
		}
	}

private:
	MySQLTable &table;
	std::vector<idx_t> columns;
};

class MySQLDelete final : public VirtualTableModification {
public:
	explicit MySQLDelete(MySQLTable &table) : table(table) {
	}

	void Sink(SinkInput &input) override {
		auto &context = input.GetContext();
		auto &transaction = input.GetTransaction().Cast<MySQLTransaction>();
		auto chunk = input.GetChunk();
		auto count = chunk.GetRowCount();
		auto &info = table.GetInfo();
		std::vector<Vector> keys;
		for (idx_t k = 0; k < info.primary_key.size(); k++) {
			keys.push_back(chunk.GetVector(k));
		}
		for (idx_t r = 0; r < count; r++) {
			if (!conditions.empty()) {
				conditions += " OR ";
			}
			conditions += "(" + KeyCondition(info, keys, r) + ")";
			batch_count++;
			if (conditions.size() > 4000) {
				Flush(context, transaction);
			}
		}
	}

	void Finalize(FinalizeInput &input) override {
		Flush(input.GetContext(), input.GetTransaction().Cast<MySQLTransaction>());
	}

private:
	void Flush(Context &context, MySQLTransaction &transaction) {
		if (conditions.empty()) {
			return;
		}
		auto &info = table.GetInfo();
		MySQLConnection *con;
		auto guard = transaction.LockConnection(&context, con);
		con->Execute(&context, "DELETE FROM " + QualifiedName(info.schema, info.name) + " WHERE " + conditions);
		CheckRowCount(info, "DELETE", static_cast<int64_t>(mysql_affected_rows(con->Get())), batch_count);
		conditions.clear();
		batch_count = 0;
	}

	MySQLTable &table;
	std::string conditions;
	idx_t batch_count = 0;
};

} // namespace

std::unique_ptr<VirtualTableModification> MySQLTable::BeginModification(ModifyBeginInput &input) {
	std::vector<idx_t> columns;
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		columns.push_back(input.GetColumnIndex(i));
	}
	switch (input.GetKind()) {
	case Modification::INSERT_ROWS:
		if (input.IsReturning()) {
			ThrowError(ErrorCode::BINDER, "RETURNING clause not yet supported for insertion into MySQL table");
		}
		return std::make_unique<MySQLInsert>(*this, std::move(columns));
	case Modification::UPDATE_ROWS:
		if (table_info.primary_key.empty()) {
			ThrowError(ErrorCode::BINDER, "UPDATE syntax not supported");
		}
		if (input.IsReturning()) {
			ThrowError(ErrorCode::BINDER, "RETURNING clause not yet supported for updates of a MySQL table");
		}
		return std::make_unique<MySQLUpdate>(*this, std::move(columns));
	case Modification::DELETE_ROWS:
		if (table_info.primary_key.empty()) {
			ThrowError(ErrorCode::BINDER, "DELETE syntax not supported");
		}
		if (input.IsReturning()) {
			ThrowError(ErrorCode::BINDER, "RETURNING clause not yet supported for deletion of a MySQL table");
		}
		return std::make_unique<MySQLDelete>(*this);
	default:
		ThrowError(ErrorCode::NOT_IMPLEMENTED, "Unsupported modification of a MySQL table");
	}
}

//===--------------------------------------------------------------------===//
// Database
//===--------------------------------------------------------------------===//
namespace {

std::vector<std::string> ExtractSchemas(const Value &value) {
	if (value.IsNull()) {
		ThrowError(ErrorCode::BINDER, "Value for \"SCHEMA\" option must not be null");
	}
	auto type = value.GetLogicalType();
	std::vector<std::string> result;
	switch (type.GetTypeId()) {
	case LogicalTypeId::VARCHAR: {
		auto name = value.ToText();
		if (name.empty()) {
			ThrowError(ErrorCode::BINDER, "Value \"SCHEMA\" option must be not empty");
		}
		result.push_back(name);
		return result;
	}
	case LogicalTypeId::LIST: {
		if (type.GetListChildType().GetTypeId() != LogicalTypeId::VARCHAR) {
			ThrowError(ErrorCode::BINDER,
			           "Value for \"SCHEMA\" option must be either \"VARCHAR\" or \"VARCHAR[]\", was: \"" +
			               type.ToText() + "\"");
		}
		for (idx_t i = 0; i < value.GetChildCount(); i++) {
			auto child = value.GetChild(i);
			if (child.IsNull()) {
				ThrowError(ErrorCode::BINDER, "Values for \"SCHEMA\" option must not be null");
			}
			auto name = child.ToText();
			if (name.empty()) {
				ThrowError(ErrorCode::BINDER, "Values \"SCHEMA\" option must be not empty");
			}
			result.push_back(name);
		}
		return result;
	}
	default:
		ThrowError(ErrorCode::BINDER, "Value for `SCHEMA` option must be either \"VARCHAR\" or \"VARCHAR[]\", was: \"" +
		                                  type.ToText() + "\"");
	}
}

std::string EscapeConnectionValue(const std::string &input) {
	std::string result = "\"";
	for (auto c : input) {
		if (c == '\\') {
			result += "\\\\";
		} else if (c == '"') {
			result += "\\\"";
		} else {
			result += c;
		}
	}
	return result + "\"";
}

std::string CreateConnectionString(Context &context, const std::string &attach_path, const std::string &secret_name) {
	bool explicit_secret = !secret_name.empty();
	auto secret = context.GetSecretByName(explicit_secret ? secret_name : "__default_mysql");
	std::string connection_string = mysqlutil::Trim(attach_path);
	TryConvertURI(connection_string);
	if (secret && secret->GetType() == "mysql") {
		std::set<std::string> existing_params;
		ParseConnectionParameters(connection_string, &existing_params);
		std::string new_connection_info;
		for (auto name : {"user", "password", "host", "port", "database", "socket", "ssl_mode", "ssl_ca", "ssl_capath",
		                  "ssl_cert", "ssl_cipher", "ssl_crl", "ssl_crlpath", "ssl_key", "connect_timeout"}) {
			if (existing_params.count(name) > 0) {
				continue;
			}
			auto option = secret->GetValue(name);
			if (!option || option->IsNull()) {
				continue;
			}
			new_connection_info += std::string(name) + "=" + EscapeConnectionValue(option->ToText()) + " ";
		}
		if (!new_connection_info.empty()) {
			connection_string =
			    connection_string.empty() ? new_connection_info : new_connection_info + " " + connection_string;
		}
	} else if (explicit_secret) {
		ThrowError(ErrorCode::BINDER, "Secret with name \"" + secret_name + "\" not found");
	}
	return connection_string;
}

} // namespace

MySQLDatabase::MySQLDatabase(VirtualCatalog::AttachInput &input)
    : VirtualDatabase(input), name(input.GetName()), attach_path(input.GetPath()), read_only(input.IsReadOnly()),
      remote_pushdown(true), scan_function(*this, CreateMySQLScanFunction(input.GetContext().GetFactory())) {
	auto &context = input.GetContext();
	if (!BooleanSetting(context, "enable_external_access", true)) {
		ThrowError(ErrorCode::PERMISSION, "Attaching MySQL databases is disabled through configuration");
	}
	std::string secret_name;
	for (auto option : input.GetOptionNames()) {
		auto option_name = mysqlutil::Lower(option);
		if (option_name == "secret") {
			secret_name = input.GetOption(option)->ToText();
		} else if (option_name == "schema") {
			schema_filter = ExtractSchemas(*input.GetOption(option));
		} else {
			ThrowError(ErrorCode::BINDER, "Unrecognized option for MySQL attach: " + std::string(option));
		}
	}
	connection_string = CreateConnectionString(context, attach_path, secret_name);
	auto parameters = ParseConnectionParameters(connection_string, nullptr);
	default_schema = schema_filter.empty() ? parameters.db : schema_filter[0];
	if (!default_schema.empty()) {
		input.SetDefaultSchema(default_schema);
	}
	remote_pushdown = BooleanSetting(context, "mysql_enable_remote_pushdown", true);
	input.EnableStatementPushdown();
	input.EnableConnect();

	pool = std::make_shared<MySQLConnectionPool>(MySQLConnectionPool::CreateConfig(context), connection_string,
	                                             attach_path);
	{
		auto connection = pool->ForceAcquire();
		version = MySQLVersion::Parse(connection.GetConnection().GetServerInfo());
	}
	std::lock_guard<std::mutex> guard(RegistryLock());
	Registry().insert(this);
}

MySQLDatabase::~MySQLDatabase() {
	{
		std::lock_guard<std::mutex> guard(RegistryLock());
		Registry().erase(this);
	}
	if (pool) {
		pool->Shutdown();
	}
}

std::unique_ptr<VirtualCatalogTransaction> MySQLDatabase::BeginTransaction(BeginTransactionInput &input) {
	return std::make_unique<MySQLTransaction>(*this, input.GetContext());
}

VirtualSchemaEntry *MySQLDatabase::FindSchema(SchemaFindInput &input) {
	auto &transaction = input.GetTransaction().Cast<MySQLTransaction>();
	auto &context = input.GetContext();
	auto schema_name = std::string(input.GetName());
	if (schema_name == "main") {
		if (default_schema.empty()) {
			ThrowError(ErrorCode::INVALID_INPUT, "Attempting to fetch the default schema - but no database was "
			                                     "provided in the connection string");
		}
		schema_name = default_schema;
	}
	return transaction.GetSchema(context, schema_name);
}

void MySQLDatabase::ListSchemas(SchemaListInput &input) {
	auto &transaction = input.GetTransaction().Cast<MySQLTransaction>();
	auto &context = input.GetContext();
	auto names = transaction.GetSchemaNames(context);
	for (auto &schema_name : names) {
		auto schema = transaction.GetSchema(context, schema_name);
		if (schema) {
			input.Add(*schema);
		}
	}
}

VirtualSchemaEntry &MySQLDatabase::CreateSchema(SchemaCreateInput &input) {
	auto &transaction = input.GetTransaction().Cast<MySQLTransaction>();
	auto &context = input.GetContext();
	auto schema_name = std::string(input.GetName());
	transaction.Execute(&context, "CREATE SCHEMA " + mysqlutil::WriteIdentifier(schema_name));
	transaction.ClearCache();
	auto schema = transaction.GetSchema(context, schema_name);
	if (!schema) {
		ThrowError(ErrorCode::CATALOG, "MySQL: the schema \"" + schema_name + "\" was created but cannot be read");
	}
	return *schema;
}

void MySQLDatabase::DropSchema(VirtualSchemaEntry &schema, SchemaDropInput &input) {
	auto &transaction = input.GetTransaction().Cast<MySQLTransaction>();
	transaction.Execute(&input.GetContext(),
	                    "DROP SCHEMA " + mysqlutil::WriteIdentifier(schema.Cast<MySQLSchema>().GetMySQLName()));
	transaction.ClearCache();
}

void MySQLDatabase::OnDetach(Context &) {
}

uint64_t MySQLDatabase::GetDatabaseSize(DatabaseSizeInput &input) {
	if (default_schema.empty()) {
		ThrowError(ErrorCode::INVALID_INPUT, "Attempting to fetch the database size - but no database was provided "
		                                     "in the connection string");
	}
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<MySQLTransaction>();
	auto result = transaction.Query(context, "SELECT SUM(data_length + index_length) FROM information_schema.tables "
	                                         "WHERE table_schema = " +
	                                             mysqlutil::WriteLiteral(default_schema));
	if (!result->Next(context) || result->IsNull(0)) {
		return 0;
	}
	return static_cast<uint64_t>(result->GetInt64(0));
}

namespace {

//! The connections the CONNECT sessions of a DuckDB connection run on, pinned in the pools of the databases
struct MySQLConnectState final : public ContextState {
	struct Session {
		std::weak_ptr<MySQLConnectionPool> pool;
		uint64_t connection_id;
	};
	std::mutex lock;
	std::map<std::string, Session> sessions;

	~MySQLConnectState() override {
		for (auto &session : sessions) {
			auto pool = session.second.pool.lock();
			if (!pool) {
				continue;
			}
			try {
				pool->UnpinConnection(session.second.connection_id);
			} catch (...) {
				// the connection was closed already
			}
		}
	}
};

constexpr const char *CONNECT_STATE_KEY = "mysql_connect_session";

} // namespace

uint64_t MySQLDatabase::GetConnectSessionConnection(Context &context) {
	auto &state = context.GetOrCreateState<MySQLConnectState>(
	    CONNECT_STATE_KEY, [](Context &) { return std::unique_ptr<MySQLConnectState>(new MySQLConnectState()); });
	std::lock_guard<std::mutex> guard(state.lock);
	auto entry = state.sessions.find(name);
	if (entry != state.sessions.end() && entry->second.pool.lock() == pool) {
		return entry->second.connection_id;
	}
	// like mysql_pin_connection, the session does not wait for a free slot in the pool
	auto connection = pool->ForceAcquire();
	try {
		auto tz = StringSetting(context, "mysql_session_time_zone");
		connection.GetConnection().Initialize(&context, tz ? *tz : std::string());
		if (read_only) {
			// resetting the connection, when it is returned to the pool, resets this
			connection.GetConnection().Execute(&context, "SET SESSION TRANSACTION READ ONLY");
		}
	} catch (...) {
		connection.Invalidate();
		throw;
	}
	auto id = pool->PinConnection(std::move(connection));
	state.sessions[name] = MySQLConnectState::Session {pool, id};
	return id;
}

void MySQLDatabase::PushdownQuery(QueryPushdownInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	auto kind = input.GetKind();
	// no types are parsed here: a CONNECT statement is offered outside of a transaction
	auto add_common = [&](const std::string &sql) {
		input.SetFunctionName("mysql_query");
		input.AddArgument(Value::Create(factory, varchar_t(name)));
		input.AddArgument(Value::Create(factory, varchar_t(sql)));
		input.AddNamedArgument("suppress_dml_output", Value::Create(factory, true));
	};
	if (kind == QueryPushdownInput::Kind::CONNECT) {
		// the statements of a CONNECT session run on the connection of the session as written, outside of the
		// transaction DuckDB runs them in: the client controls the transactions of the session
		auto sql = std::string(input.GetSQL());
		auto connection_id = GetConnectSessionConnection(context);
		add_common(sql);
		input.AddNamedArgument("connection", Value::Create(factory, static_cast<uint64_t>(connection_id)));
		if (mysqlutil::IsTransactionControl(sql)) {
			// MySQL cannot prepare them: they run with the text protocol
			input.AddNamedArgument("prepare", Value::Create(factory, false));
		}
		return;
	}
	if (kind == QueryPushdownInput::Kind::STATEMENT) {
		// DDL is run through the catalog callbacks
		return;
	}
	auto json = input.GetQuery();
	if (json.empty()) {
		return;
	}
	auto &transaction = input.GetTransaction().Cast<MySQLTransaction>();
	std::string sql;
	std::string reason;
	bool modifies = false;
	if (!TranslatePushdownQuery(context, transaction, json, sql, modifies, reason)) {
		if (DebugPrintQueries()) {
			fprintf(stdout, "Remote pushdown: executing in DuckDB, %s\n", reason.c_str());
			fflush(stdout);
		}
		return;
	}
	if (!modifies) {
		if (!remote_pushdown) {
			return;
		}
		auto collation = StringSetting(context, "default_collation");
		if (collation && !collation->empty()) {
			// DuckDB compares strings with the default collation, while MySQL compares them by their bytes here
			return;
		}
	}
	add_common(sql);
	input.AddNamedArgument("modifies_database", Value::Create(factory, modifies));
}

MySQLDatabase *MySQLDatabase::Find(Context &context, const std::string &database_name) {
	auto database = VirtualCatalog::FindDatabase(context, MYSQL_CATALOG_TYPE, database_name);
	return database ? &database->Cast<MySQLDatabase>() : nullptr;
}

std::vector<MySQLDatabase *> MySQLDatabase::ListAttached(Context &context) {
	std::vector<MySQLDatabase *> candidates;
	{
		std::lock_guard<std::mutex> guard(RegistryLock());
		candidates.assign(Registry().begin(), Registry().end());
	}
	std::vector<MySQLDatabase *> result;
	for (auto database : candidates) {
		if (Find(context, database->GetName()) == database) {
			result.push_back(database);
		}
	}
	return result;
}

MySQLTransaction &MySQLDatabase::GetTransaction(Context &context, const std::string &database_name, bool modifies) {
	auto database = Find(context, database_name);
	if (!database) {
		ThrowError(ErrorCode::BINDER, "Failed to find attached database \"" + database_name + "\"");
	}
	return database->VirtualDatabase::GetTransaction(context, modifies).Cast<MySQLTransaction>();
}

} // namespace mysql_scanner
