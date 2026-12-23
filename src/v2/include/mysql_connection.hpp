//===----------------------------------------------------------------------===//
//                         DuckDB
//
// mysql_connection.hpp
//
// A libmariadb connection: the connection string, statements and results read
// into chunks, streamed or materialized.
//===----------------------------------------------------------------------===//

#pragma once

#include "mysql_types.hpp"

#include "dbconnector/pool.hpp"

#include <memory>
#include <mutex>
#include <set>

namespace mysql_scanner {

enum class MySQLSSLMode { DISABLED, PREFERRED, REQUIRED, VERIFY_CA, VERIFY_IDENTITY };

struct MySQLConnectionParameters {
	std::string host;
	std::string user;
	std::string passwd;
	std::string db;
	uint32_t port = 0;
	std::string unix_socket;
	unsigned long client_flag = CLIENT_COMPRESS | CLIENT_IGNORE_SIGPIPE | CLIENT_MULTI_STATEMENTS;
	MySQLSSLMode ssl_mode = MySQLSSLMode::PREFERRED;
	std::string ssl_ca;
	std::string ssl_ca_path;
	std::string ssl_cert;
	std::string ssl_cipher;
	std::string ssl_crl;
	std::string ssl_crl_path;
	std::string ssl_key;
	uint32_t connect_timeout = 0;
};

//! Parses a key=value connection string, the parameters it set by name
MySQLConnectionParameters ParseConnectionParameters(const std::string &dsn, std::set<std::string> *set_options);
//! Turns a mysql:// URI into a key=value connection string, leaves other strings as they are
void TryConvertURI(std::string &dsn);

enum class MySQLServerType { MYSQL, MARIADB };

struct MySQLVersion {
	MySQLServerType server_type = MySQLServerType::MYSQL;
	idx_t major_version = 0;
	idx_t minor_version = 0;
	idx_t patch_version = 0;

	static MySQLVersion Parse(const std::string &version);
	bool IsAtLeast(idx_t major, idx_t minor, idx_t patch) const;
	bool SupportsWindowFunctions() const;
	//! Common table expressions, recursive ones included: MySQL 8.0 / MariaDB 10.2
	bool SupportsCTEs() const;
	bool SupportsExceptIntersect(bool all) const;
	//! The NO PAD binary collation string comparisons use, empty when there is none
	std::string GetBinaryCollation() const;
};

//! A column of a result, and the buffer it is fetched into
struct MySQLField {
	std::string name;
	enum_field_types mysql_type;
	//! The type DuckDB reads the column as, and the type of the chunk it is fetched into
	std::string duckdb_type;
	LogicalTypeId chunk_type;

	std::vector<char> bind_buffer;
	std::vector<char> varlen_buffer;
	unsigned long bind_length = 0;
	my_bool bind_is_null = 0;
	my_bool bind_error = 0;

	MySQLField(const MYSQL_FIELD &field, std::string duckdb_type, const MySQLTypeConfig &config);
	void ResetBind();
	MYSQL_BIND CreateBindStruct();
};

class MySQLConnection;
class MySQLResult;

//! A prepared statement, and the columns of its result
class MySQLStatement {
public:
	MySQLStatement(std::string query, MYSQL_STMT *stmt, std::vector<MySQLField> fields)
	    : query(std::move(query)), stmt(stmt), fields(std::move(fields)) {
	}
	~MySQLStatement();

	const std::string query;
	MYSQL_STMT *stmt;
	std::vector<MySQLField> fields;
};

class MySQLConnection {
public:
	//! Connects to the server, the error names the attach path (the connection string can hold a password)
	static std::unique_ptr<MySQLConnection> Open(const std::string &dsn, const std::string &attach_path);
	~MySQLConnection();
	MySQLConnection(const MySQLConnection &) = delete;
	MySQLConnection &operator=(const MySQLConnection &) = delete;

	MYSQL *Get() {
		return connection;
	}
	unsigned long GetThreadId() {
		return mysql_thread_id(connection);
	}
	const std::string &GetConnectionString() const {
		return dsn;
	}

	//! Runs statements without parameters (the text protocol), reading and discarding their results
	void Execute(Context *context, const std::string &query);
	//! Prepares a statement, reading the columns of its result
	std::unique_ptr<MySQLStatement> Prepare(const std::string &query, const MySQLTypeConfig &config);
	//! Runs a query with parameters: the result is streamed, until it is materialized
	std::unique_ptr<MySQLResult> Query(Context &context, const std::string &query, const std::vector<Value> &params,
	                                   const MySQLTypeConfig &config);
	//! Runs a statement prepared before
	std::unique_ptr<MySQLResult> QueryPrepared(Context &context, MySQLStatement &statement,
	                                           const std::vector<Value> &params, const MySQLTypeConfig &config);

	bool IsHealthy(const std::string &health_check_query);
	void Reset();
	std::string GetServerInfo();
	//! Sets the session time zone of a connection that was taken from the pool
	void Initialize(Context *context, const std::string &time_zone);

	//! Runs KILL QUERY for a connection on a connection of its own
	static bool TryCancelQuery(const std::string &dsn, unsigned long thread_id);

	static std::string GetErrorMessage(MYSQL *con);
	static std::string GetErrorMessage(MYSQL_STMT *stmt);

private:
	MySQLConnection(MYSQL *connection, std::string dsn) : connection(connection), dsn(std::move(dsn)) {
	}
	void DrainBasicResult(Context *context);
	idx_t ExecuteStatement(Context *context, MYSQL_STMT *stmt, const std::string &query,
	                       const std::vector<Value> &params, bool prepared);

private:
	MYSQL *connection;
	std::string dsn;
};

//! Who owns the connection a result streams from: a transaction, which buffers the result before it runs another
//! statement on the connection
class MySQLStreamOwner {
public:
	virtual ~MySQLStreamOwner() = default;
	virtual std::recursive_mutex &GetStreamLock() = 0;
	virtual void ReleaseStream(MySQLResult &result) = 0;
	//! Closes a statement of the connection, once no other result streams on it. Called with the stream lock held.
	virtual void CloseStatement(MYSQL_STMT *stmt) = 0;
};

//! The rows of a query, read from the server chunk by chunk, or from what was read of them into memory when the
//! connection was needed for something else
class MySQLResult {
public:
	MySQLResult(Context &context, MySQLConnection &connection, MYSQL_STMT *stmt, bool owns_statement,
	            std::vector<MySQLField> fields, idx_t affected_rows, const MySQLTypeConfig &config);
	~MySQLResult();

	const std::vector<MySQLField> &Fields() const {
		return fields;
	}
	bool HasRows() const {
		return !fields.empty();
	}
	int64_t AffectedRows() const;
	//! The types of the chunks the result is read into
	const std::vector<LogicalType> &ChunkTypes() const {
		return chunk_types;
	}
	//! The next chunk of rows, empty at the end
	DataChunk &NextChunk(Context &context);
	//! Reads the rest of the rows from the server into memory, so that the connection can be used for other queries
	void Materialize(Context &context);
	//! Stops reading the result: cancels the query on the server and discards its rows
	void Abandon();
	bool Exhausted() const {
		return exhausted;
	}
	//! The owner of the connection the result streams from
	void SetOwner(MySQLStreamOwner *owner_p) {
		owner = owner_p;
	}

	//! Reads a row-at-a-time result: the row index within the current chunk
	bool Next(Context &context);
	bool IsNull(idx_t column);
	std::string GetString(idx_t column);
	int64_t GetInt64(idx_t column);

private:
	void FetchChunk(Context &context);
	void ScanMaterialized();
	bool FetchRow();
	void HandleTruncatedData();
	void WriteRow(idx_t row);
	void FinishStatement();

private:
	MySQLConnection &connection;
	MYSQL_STMT *stmt;
	bool owns_statement;
	std::vector<MySQLField> fields;
	idx_t affected_rows;
	MySQLTypeConfig config;
	std::vector<LogicalType> chunk_types;
	std::unique_ptr<DataChunk> chunk;
	bool exhausted = false;
	bool statement_done = false;
	MySQLStreamOwner *owner = nullptr;

	std::unique_ptr<ColumnDataCollection> materialized;
	std::unique_ptr<ColumnDataCollection::SharedScanState> scan_state;
	std::unique_ptr<ColumnDataCollection::WorkerScanState> worker_state;
	idx_t row_index = 0;
	bool has_row = false;
};

//===--------------------------------------------------------------------===//
// Pool
//===--------------------------------------------------------------------===//
using MySQLPooledConnection = dbconnector::pool::PooledConnection<MySQLConnection>;

class MySQLConnectionPool : public dbconnector::pool::ConnectionPool<MySQLConnection> {
public:
	MySQLConnectionPool(dbconnector::pool::ConnectionPoolConfig config, std::string connection_string,
	                    std::string attach_path);
	~MySQLConnectionPool() override;

	static dbconnector::pool::ConnectionPoolConfig CreateConfig(Context &context);

protected:
	std::unique_ptr<MySQLConnection> CreateNewConnection() override;
	bool CheckConnectionHealthy(MySQLConnection &conn) override;
	void ResetConnection(MySQLConnection &conn) override;

private:
	const std::string connection_string;
	const std::string attach_path;
};

} // namespace mysql_scanner
