#include "duckdb_cpp_extension.hpp"

#include "mysql_catalog.hpp"
#include "mysql_common.hpp"
#include "mysql_connection.hpp"

#include "dbconnector/pool/acquire_mode.hpp"
#include "dbconnector/pool/connection_pool_config.hpp"

#include <mysql.h>

using namespace duckdb::cxx;
using namespace mysql_scanner;

namespace {

const char *const SECRET_OPTION_NAMES[] = {"host",       "port",     "password",    "user",       "database",
                                           "socket",     "ssl_mode", "ssl_ca",      "ssl_capath", "ssl_cert",
                                           "ssl_cipher", "ssl_crl",  "ssl_crlpath", "ssl_key"};

void CreateMySQLSecret(SecretFunction::CreateInput &input) {
	auto &statement = input.GetInput();
	auto &output = input.GetOutput();
	auto &factory = input.GetContext().GetFactory();
	for (auto &key : statement.GetKeys()) {
		auto value = statement.GetValue(key);
		if (!value) {
			continue;
		}
		auto name = mysqlutil::Lower(key);
		bool known = false;
		for (auto option : SECRET_OPTION_NAMES) {
			known = known || name == option;
		}
		if (!known) {
			ThrowError(ErrorCode::INTERNAL, "Unknown named parameter passed to CreateMySQLSecretFunction: " + name);
		}
		output.SetValue(name, Value::Create(factory, varchar_t(value->ToText())));
	}
	output.AddRedactedKey("password");
}

void AddOption(Extension &extension, Factory &factory, const char *name, const char *type, const Value &value,
               const char *description, CustomOption::UpdateCallback update = nullptr, bool global = false) {
	auto option = CustomOption::Create(factory);
	option.SetName(name).SetType(factory.ParseType(type)).SetDefaultValue(value).SetDescription(description);
	if (global) {
		option.SetDefaultScope(SettingScope::GLOBAL);
	}
	if (update) {
		option.SetUpdateCallback(update);
	}
	extension.Register(option);
}

void SetDebugShowQueries(CustomOption::UpdateInput &input) {
	auto value = input.GetValue();
	SetDebugPrintQueries(!value.IsNull() && value.Get<bool>());
}

void ClearCacheOnSetting(CustomOption::UpdateInput &) {
	BumpCatalogGeneration();
}

void ValidatePoolSize(CustomOption::UpdateInput &input) {
	auto value = input.GetValue();
	if (value.IsNull() || value.Get<uint64_t>() != 0) {
		return;
	}
	auto mode = StringSetting(input.GetContext(), "mysql_pool_acquire_mode");
	if (mode && mysqlutil::Lower(*mode) != "force") {
		ThrowError(ErrorCode::INVALID_INPUT,
		           "mysql_pool_size=0 (pooling disabled) requires mysql_pool_acquire_mode='force'");
	}
}

void ValidatePoolAcquireMode(CustomOption::UpdateInput &input) {
	auto value = input.GetValue();
	auto mode = value.IsNull() ? std::string() : mysqlutil::Lower(value.ToText());
	if (mode != "force" && mode != "wait" && mode != "try") {
		ThrowError(ErrorCode::INVALID_INPUT, "mysql_pool_acquire_mode must be 'force', 'wait', or 'try'");
	}
	if (mode != "force") {
		auto pool_size = UnsignedSetting(input.GetContext(), "mysql_pool_size");
		if (pool_size && *pool_size == 0) {
			ThrowError(ErrorCode::INVALID_INPUT,
			           "mysql_pool_acquire_mode='" + mode + "' requires mysql_pool_size > 0 (pooling enabled)");
		}
	}
}

} // namespace

DUCKDB_CPP_EXTENSION_ENTRYPOINT(Extension &extension, Context &context) {
	auto &factory = context.GetFactory();
	mysql_library_init(0, nullptr, nullptr);

	RegisterMySQLFunctions(extension, factory);

	auto log_type = LogType::Create(factory);
	log_type.SetName(MYSQL_QUERY_LOG_TYPE)
	    .SetLevel(LogLevel::LOG_DEBUG)
	    .SetMessageType(factory.ParseType("STRUCT(query VARCHAR, duration_ms BIGINT)"));
	extension.Register(log_type);

	auto varchar = factory.ParseType("VARCHAR");
	auto secret = SecretFunction::Create(factory);
	secret.SetType("mysql").SetProvider("config").SetDefault();
	for (auto name : SECRET_OPTION_NAMES) {
		secret.AddNamedParameter(name, varchar);
	}
	secret.SetCreateCallback(CreateMySQLSecret);
	extension.Register(secret);

	dbconnector::pool::ConnectionPoolConfig pool_config;
	auto boolean = [&](bool value) {
		return Value::Create(factory, value);
	};
	auto u64 = [&](uint64_t value) {
		return Value::Create(factory, value);
	};
	auto text = [&](const std::string &value) {
		return Value::Create(factory, varchar_t(value));
	};
	AddOption(extension, factory, "mysql_enable_filter_pushdown", "BOOLEAN", boolean(true),
	          "Whether or not to use filter pushdown");
	AddOption(extension, factory, "mysql_enable_remote_pushdown", "BOOLEAN", boolean(true),
	          "Whether or not to use remote pushdown ");
	AddOption(extension, factory, "mysql_debug_show_queries", "BOOLEAN", boolean(false),
	          "DEBUG SETTING: print all queries sent to MySQL to stdout", SetDebugShowQueries);
	AddOption(extension, factory, "mysql_tinyint1_as_boolean", "BOOLEAN", boolean(true),
	          "Whether or not to convert TINYINT(1) columns to BOOLEAN", ClearCacheOnSetting);
	AddOption(extension, factory, "mysql_bit1_as_boolean", "BOOLEAN", boolean(true),
	          "Whether or not to convert BIT(1) columns to BOOLEAN", ClearCacheOnSetting);
	AddOption(extension, factory, "mysql_session_time_zone", "VARCHAR", text(""),
	          "Value to use as a session time zone for newly opened connections to MySQL server", ClearCacheOnSetting);
	AddOption(extension, factory, "mysql_time_as_time", "BOOLEAN", boolean(false),
	          "Whether or not to convert MySQL's TIME columns to DuckDB's TIME", ClearCacheOnSetting);
	AddOption(extension, factory, "mysql_incomplete_dates_as_nulls", "BOOLEAN", boolean(false),
	          "Whether to return DATEs with zero month or day as NULLs", ClearCacheOnSetting);
	AddOption(extension, factory, "mysql_enable_transactions", "BOOLEAN", boolean(true),
	          "Whether to run 'START TRANSACTION'/'COMMIT'/'ROLLBACK' on MySQL connections", ClearCacheOnSetting);
	AddOption(extension, factory, "mysql_pool_size", "UBIGINT", u64(pool_config.max_connections),
	          "Maximum number of connections per MySQL catalog (default: min(cpu_count, 4 <= cpu_count * 1.5 <= 32))",
	          ValidatePoolSize, true);
	AddOption(extension, factory, "mysql_pool_wait_timeout_millis", "UBIGINT", u64(pool_config.wait_timeout_millis),
	          "Timeout in milliseconds when waiting for a connection from the pool (default: 30000)", nullptr, true);
	AddOption(extension, factory, "mysql_pool_connection_max_lifetime_millis", "UBIGINT",
	          u64(pool_config.max_lifetime_millis),
	          "Maximum age in milliseconds of a pooled connection since it was first opened. When exceeded, the "
	          "connection is closed instead of being returned to the cache (default: 0 - disabled)",
	          nullptr, true);
	AddOption(extension, factory, "mysql_pool_connection_idle_timeout_millis", "UBIGINT",
	          u64(pool_config.idle_timeout_millis),
	          "Maximum time in milliseconds a connection can sit idle in the cache before being closed (default: "
	          "60000 - disabled)",
	          nullptr, true);
	AddOption(extension, factory, "mysql_pool_enable_reaper_thread", "BOOLEAN",
	          boolean(pool_config.start_reaper_thread),
	          "Whether to run a dedicated thread that periodically scans the pool and removes expired connections "
	          "(default: true)",
	          nullptr, true);
	AddOption(extension, factory, "mysql_pool_acquire_mode", "VARCHAR",
	          text(dbconnector::pool::AcquireModeHelpers::ToString(pool_config.acquire_mode)),
	          "How to acquire connections from the pool: 'force' (always connect, ignore pool limit), 'wait' (block "
	          "until available), 'try' (fail immediately if unavailable) (default: force)",
	          ValidatePoolAcquireMode, true);
	AddOption(extension, factory, "mysql_pool_enable_thread_local_cache", "BOOLEAN",
	          boolean(pool_config.tl_cache_enabled),
	          "Enable thread-local connection caching for faster same-thread connection reuse (default: false)",
	          nullptr, true);
	AddOption(extension, factory, "mysql_pool_health_check_query", "VARCHAR", text(""),
	          "The query that is used to check that the connection is healthy. 'mysql_ping()' is used instead of  "
	          "query if this parameter is empty (default)",
	          nullptr, true);
	AddOption(extension, factory, "mysql_pool_alive_bypass_window_millis", "UBIGINT", u64(0),
	          "Number of milliseconds after returning the connection to the pool, during which the connection is "
	          "considered to be alive and the health check ('mysql_pool_health_check_query' option) is not run when "
	          "the connection is taken from the pool. The connections closed by the server within this window are not "
	          "detected and are returned from the pool. Setting this option to 0 disables the bypass, so the health "
	          "check is run every time the connection is taken from the pool (default: 0)",
	          nullptr, true);

	auto catalog = VirtualCatalog::Create<MySQLDatabase>(factory, MYSQL_CATALOG_TYPE);
	// ALTER TABLE reaches MySQL unchecked, which reports its own errors, as the original extension's ALTER does
	catalog.SetValidatesAlterations(true);
	// DROP and CREATE OR REPLACE of a table or view reach MySQL with the kind the statement names, as in the original
	catalog.SetValidatesDropKinds(true);
	// INSERT runs as MYSQL_INSERT and CREATE TABLE AS as MYSQL_CREATE_TABLE_AS, as in the original
	catalog.SetOperatorPrefix("MYSQL");
	extension.Register(catalog);
}
