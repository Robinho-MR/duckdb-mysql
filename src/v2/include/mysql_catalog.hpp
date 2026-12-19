//===----------------------------------------------------------------------===//
//                         DuckDB
//
// mysql_catalog.hpp
//
// MySQL databases attached with ATTACH ... (TYPE mysql), as a virtual catalog
// of the stable C++ API.
//===----------------------------------------------------------------------===//

#pragma once

#include "mysql_connection.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>

namespace mysql_scanner {

class MySQLDatabase;
class MySQLSchema;
class MySQLTransaction;

//! A column of a MySQL table, as read from information_schema
struct MySQLColumnInfo {
	std::string name;
	MySQLTypeData type;
	//! The type DuckDB reads the column as
	std::string duckdb_type;
	bool not_null = false;
	bool has_default = false;
	bool generated = false;
	std::string comment;
};

struct MySQLTableInfo {
	std::string schema;
	std::string name;
	bool is_view = false;
	std::string comment;
	std::vector<MySQLColumnInfo> columns;
	//! The columns of the primary key
	std::vector<idx_t> primary_key;
};

class MySQLTransaction final : public VirtualCatalogTransaction, public MySQLStreamOwner {
public:
	MySQLTransaction(MySQLDatabase &database, Context *context);
	~MySQLTransaction() override;

	void Commit(Context &context) override;
	void Rollback(Context &context) override;

	MySQLDatabase &GetDatabase() {
		return database;
	}
	//! The connection of the transaction, in the transaction and not used by a stream, while the lock is held
	std::unique_lock<std::recursive_mutex> LockConnection(Context *context, MySQLConnection *&connection);
	//! The id of the pooled connection, 0 before the first use
	uint64_t GetConnectionId();
	void Execute(Context *context, const std::string &query);
	//! Runs a query: its rows are streamed until the connection is needed for another statement
	std::unique_ptr<MySQLResult> Query(Context &context, const std::string &query,
	                                   const std::vector<Value> &params = {});
	//! Counts the scans a query starts on the transaction: a scan that must stream has to be the only one
	void RegisterScan(Context &context, const void *scan, bool requires_streaming);
	//! The type config the transaction reads values with
	const MySQLTypeConfig &GetTypeConfig() const {
		return type_config;
	}

	std::recursive_mutex &GetStreamLock() override {
		return connection_lock;
	}
	void ReleaseStream(MySQLResult &result) override;
	void CloseStatement(MYSQL_STMT *stmt) override;

	//! The schemas of the database, read once per transaction
	const std::vector<std::string> &GetSchemaNames(Context &context);
	MySQLSchema *GetSchema(Context &context, const std::string &name);
	//! The table or view, read on first use and kept for the transaction
	VirtualCatalogEntry *GetTable(Context &context, MySQLSchema &schema, const std::string &name);
	std::vector<VirtualCatalogEntry *> ListTables(Context &context, MySQLSchema &schema);
	std::vector<std::pair<std::string, std::string>> ListIndexes(Context &context, MySQLSchema &schema);
	VirtualIndexEntry *GetIndex(Context &context, MySQLSchema &schema, const std::string &name);
	//! The table of the default schema of the name, null for another entry
	class MySQLTable *FindTableForPushdown(Context &context, const std::string &schema, const std::string &name);

	//! Forgets what was read of the catalog
	void ClearCache();
	VirtualCatalogEntry &Keep(std::unique_ptr<VirtualCatalogEntry> entry);

private:
	void Activate(MySQLResult &result);
	void MaterializeActiveStream(Context *context);
	//! Closes the statements whose close waited for the connection to stop streaming
	void CloseDeferredStatements();
	std::vector<MySQLTableInfo> LoadTables(Context &context, const std::string &schema, const std::string &table);
	VirtualCatalogEntry &BuildEntry(Context &context, MySQLSchema &schema, MySQLTableInfo info);

private:
	MySQLDatabase &database;
	bool transactions_enabled;
	std::string time_zone;
	MySQLTypeConfig type_config;

	std::recursive_mutex connection_lock;
	MySQLPooledConnection connection;
	bool started = false;
	MySQLResult *active_stream = nullptr;
	//! Statements of finished results, closed when no result streams: closing one sends a command to the server
	std::vector<MYSQL_STMT *> deferred_statements;

	std::mutex scan_lock;
	//! The query whose scans are counted
	std::optional<idx_t> scan_query_id;
	std::set<const void *> query_scans;
	bool query_requires_streaming = false;

	std::recursive_mutex cache_lock;
	uint64_t cache_generation;
	bool schemas_loaded = false;
	std::vector<std::string> schema_names;
	std::map<std::string, MySQLSchema *> schemas;
	std::map<std::string, std::map<std::string, VirtualCatalogEntry *>> tables;
	std::map<std::string, bool> tables_listed;
	std::map<std::string, std::vector<std::pair<std::string, std::string>>> indexes;
	std::map<std::string, std::map<std::string, VirtualIndexEntry *>> index_entries;
	std::vector<std::unique_ptr<VirtualCatalogEntry>> owned_entries;
};

class MySQLSchema final : public VirtualSchemaEntry {
public:
	MySQLSchema(MySQLDatabase &database, const std::string &name);

	const std::string &GetMySQLName() const {
		return mysql_name;
	}

	VirtualCatalogEntry *FindTable(TableFindInput &input) override;
	void ListTables(TableListInput &input) override;
	VirtualTableEntry &CreateTable(TableCreateInput &input) override;
	VirtualViewEntry &CreateView(ViewCreateInput &input) override;
	void DropTable(VirtualTableEntry &table, TableDropInput &input) override;
	void DropView(VirtualViewEntry &view, ViewDropInput &input) override;
	void AlterTable(VirtualTableEntry &table, TableAlterInput &input) override;
	void SetComment(VirtualCatalogEntry &entry, CommentInput &input) override;
	VirtualIndexEntry *FindIndex(IndexFindInput &input) override;
	void ListIndexes(IndexListInput &input) override;
	VirtualIndexEntry *CreateIndex(VirtualTableEntry &table, IndexCreateInput &input) override;
	void DropIndex(VirtualIndexEntry &index, IndexDropInput &input) override;

private:
	std::string mysql_name;
};

class MySQLTable final : public VirtualTableEntry {
public:
	MySQLTable(MySQLSchema &schema, const VirtualTableInfo &info, MySQLTableInfo table_info);

	void BindScan(ScanBindInput &input) override;
	std::unique_ptr<VirtualTableModification> BeginModification(ModifyBeginInput &input) override;

	const MySQLTableInfo &GetInfo() const {
		return table_info;
	}

private:
	MySQLTableInfo table_info;
};

//! A MySQL index, which remembers its table for DROP INDEX
class MySQLIndex final : public VirtualIndexEntry {
public:
	MySQLIndex(MySQLTable &table, const std::string &sql, std::string table_name)
	    : VirtualIndexEntry(table, sql), table_name(std::move(table_name)) {
	}
	const std::string table_name;
};

class MySQLDatabase final : public VirtualDatabase {
public:
	explicit MySQLDatabase(VirtualCatalog::AttachInput &input);
	~MySQLDatabase() override;

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &input) override;
	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override;
	void ListSchemas(SchemaListInput &input) override;
	VirtualSchemaEntry &CreateSchema(SchemaCreateInput &input) override;
	void DropSchema(VirtualSchemaEntry &schema, SchemaDropInput &input) override;
	void OnDetach(Context &context) override;
	uint64_t GetDatabaseSize(DatabaseSizeInput &input) override;
	void PushdownQuery(QueryPushdownInput &input) override;

	const std::string &GetName() const {
		return name;
	}
	const std::string &GetDefaultSchema() const {
		return default_schema;
	}
	const std::vector<std::string> &GetSchemaFilter() const {
		return schema_filter;
	}
	bool IsReadOnly() const {
		return read_only;
	}
	const MySQLVersion &GetVersion() const {
		return version;
	}
	const VirtualScanFunction &GetScanFunction() const {
		return scan_function;
	}
	MySQLConnectionPool &GetPool() {
		return *pool;
	}
	std::shared_ptr<MySQLConnectionPool> GetPoolPtr() {
		return pool;
	}
	//! The schema names read by an earlier transaction, while the catalog generation did not change: like the
	//! original extension, a transaction looking up a name needs no connection for the list of schemas
	bool GetCachedSchemaNames(std::vector<std::string> &result);
	void SetCachedSchemaNames(uint64_t generation, const std::vector<std::string> &names);
	void InvalidateSchemaNames();

	//! The transaction the connection of the context runs on the attached MySQL database of that name
	static MySQLTransaction &GetTransaction(Context &context, const std::string &database_name, bool modifies);
	static MySQLDatabase *Find(Context &context, const std::string &database_name);
	//! The attached MySQL databases of the instance of the context
	static std::vector<MySQLDatabase *> ListAttached(Context &context);

private:
	//! The id of the connection a CONNECT session of the context runs its statements on
	uint64_t GetConnectSessionConnection(Context &context);

private:
	std::string name;
	std::string attach_path;
	std::string connection_string;
	std::string default_schema;
	std::vector<std::string> schema_filter;
	bool read_only;
	bool remote_pushdown;
	MySQLVersion version;
	VirtualScanFunction scan_function;
	std::shared_ptr<MySQLConnectionPool> pool;
	std::mutex schema_names_lock;
	bool schema_names_cached = false;
	uint64_t schema_names_generation = 0;
	std::vector<std::string> schema_names;
};

//! The scan function of the tables, and of mysql_query
TableFunction CreateMySQLScanFunction(Factory &factory);
void RegisterMySQLFunctions(Extension &extension, Factory &factory);

//! Translates a query or modification DuckDB offers for pushdown to MySQL. Returns false, with the reason, when it
//! uses something that cannot be translated faithfully.
bool TranslatePushdownQuery(Context &context, MySQLTransaction &transaction, std::string_view json, std::string &sql,
                            bool &modifies, std::string &reason);

} // namespace mysql_scanner
