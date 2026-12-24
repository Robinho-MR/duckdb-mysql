#include "mysql_connection.hpp"

#include <cstdlib>
#include <cstring>
#include <map>

namespace mysql_scanner {

//===--------------------------------------------------------------------===//
// Connection string
//===--------------------------------------------------------------------===//
namespace {

bool ParseValue(const std::string &dsn, idx_t &pos, std::string &result) {
	while (pos < dsn.size() && std::isspace(static_cast<unsigned char>(dsn[pos]))) {
		pos++;
	}
	if (pos >= dsn.size()) {
		return false;
	}
	if (dsn[pos] == '"') {
		pos++;
		bool found_quote = false;
		for (; pos < dsn.size(); pos++) {
			if (dsn[pos] == '"') {
				found_quote = true;
				pos++;
				break;
			}
			if (dsn[pos] == '\\') {
				if (pos + 1 >= dsn.size()) {
					ThrowError(ErrorCode::INVALID_INPUT, "Invalid dsn \"" + dsn + "\" - backslash at end of dsn");
				}
				if (dsn[pos + 1] != '\\' && dsn[pos + 1] != '"') {
					ThrowError(ErrorCode::INVALID_INPUT,
					           "Invalid dsn \"" + dsn + "\" - backslash can only escape \\ or \"");
				}
				result += dsn[pos + 1];
				pos++;
			} else {
				result += dsn[pos];
			}
		}
		if (!found_quote) {
			ThrowError(ErrorCode::INVALID_INPUT, "Invalid dsn \"" + dsn + "\" - unterminated quote");
		}
	} else {
		for (; pos < dsn.size(); pos++) {
			if (dsn[pos] == '=' || std::isspace(static_cast<unsigned char>(dsn[pos]))) {
				break;
			}
			result += dsn[pos];
		}
	}
	return true;
}

bool ParseBoolValue(const std::string &value) {
	return value != "0" && !mysqlutil::CIEquals(value, "false");
}

bool ReadOptionFromEnv(const char *env, std::string &result) {
	auto res = std::getenv(env);
	if (!res) {
		return false;
	}
	result = res;
	return true;
}

uint32_t ParsePort(const std::string &value) {
	int port_val;
	try {
		port_val = std::stoi(value);
	} catch (std::exception &) {
		ThrowError(ErrorCode::INVALID_INPUT, "Invalid port \"" + value + "\"");
	}
	if (port_val < 0 || port_val > 65535) {
		ThrowError(ErrorCode::INVALID_INPUT,
		           "Invalid port " + std::to_string(port_val) + " - port must be between 0 and 65535");
	}
	return static_cast<uint32_t>(port_val);
}

uint32_t ParseUnsigned(const std::string &value) {
	try {
		return static_cast<uint32_t>(std::stoul(value));
	} catch (std::exception &) {
		ThrowError(ErrorCode::INVALID_INPUT, "Invalid number \"" + value + "\"");
	}
}

} // namespace

MySQLConnectionParameters ParseConnectionParameters(const std::string &dsn, std::set<std::string> *set_options_p) {
	MySQLConnectionParameters result;
	std::set<std::string> set_options;
	idx_t pos = 0;
	while (pos < dsn.size()) {
		std::string key;
		std::string value;
		if (!ParseValue(dsn, pos, key)) {
			break;
		}
		if (pos >= dsn.size() || dsn[pos] != '=') {
			ThrowError(ErrorCode::INVALID_INPUT,
			           "Invalid dsn \"" + dsn + "\" - expected key=value pairs separated by spaces");
		}
		pos++;
		if (!ParseValue(dsn, pos, value)) {
			ThrowError(ErrorCode::INVALID_INPUT,
			           "Invalid dsn \"" + dsn + "\" - expected key=value pairs separated by spaces");
		}
		key = mysqlutil::Lower(key);
		if (set_options.find(key) != set_options.end()) {
			ThrowError(ErrorCode::INVALID_INPUT, "Duplicate '" + key +
			                                         "' parameter in connection string. Each parameter should only "
			                                         "be specified once.");
		}
		if (key == "host") {
			set_options.insert("host");
			result.host = value;
		} else if (key == "user") {
			set_options.insert("user");
			result.user = value;
		} else if (key == "passwd" || key == "password") {
			set_options.insert("password");
			result.passwd = value;
		} else if (key == "db" || key == "database") {
			set_options.insert("database");
			result.db = value;
		} else if (key == "port") {
			set_options.insert("port");
			result.port = ParsePort(value);
		} else if (key == "socket" || key == "unix_socket") {
			set_options.insert("socket");
			result.unix_socket = value;
		} else if (key == "compress") {
			set_options.insert("compress");
			if (ParseBoolValue(value)) {
				result.client_flag |= CLIENT_COMPRESS;
			} else {
				result.client_flag &= ~static_cast<unsigned long>(CLIENT_COMPRESS);
			}
		} else if (key == "compression") {
			set_options.insert("compress");
			auto val = mysqlutil::Lower(value);
			if (val == "required") {
				result.client_flag |= CLIENT_COMPRESS;
			} else if (val == "disabled") {
				result.client_flag &= ~static_cast<unsigned long>(CLIENT_COMPRESS);
			} else if (val != "preferred") {
				ThrowError(ErrorCode::INVALID_INPUT,
				           "Invalid dsn - compression mode must be either disabled/required/preferred - got " + value);
			}
		} else if (key == "ssl_mode") {
			set_options.insert("ssl_mode");
			auto val = mysqlutil::Lower(value);
			if (val == "disabled") {
				result.ssl_mode = MySQLSSLMode::DISABLED;
			} else if (val == "required") {
				result.ssl_mode = MySQLSSLMode::REQUIRED;
			} else if (val == "verify_ca") {
				result.ssl_mode = MySQLSSLMode::VERIFY_CA;
			} else if (val == "verify_identity") {
				result.ssl_mode = MySQLSSLMode::VERIFY_IDENTITY;
			} else if (val == "preferred") {
				result.ssl_mode = MySQLSSLMode::PREFERRED;
			} else {
				ThrowError(ErrorCode::INVALID_INPUT, "Invalid dsn - ssl mode must be either disabled, required, "
				                                     "verify_ca, verify_identity or preferred - got " +
				                                         value);
			}
		} else if (key == "ssl_ca") {
			set_options.insert("ssl_ca");
			result.ssl_ca = value;
		} else if (key == "ssl_capath") {
			set_options.insert("ssl_capath");
			result.ssl_ca_path = value;
		} else if (key == "ssl_cert") {
			set_options.insert("ssl_cert");
			result.ssl_cert = value;
		} else if (key == "ssl_cipher") {
			set_options.insert("ssl_cipher");
			result.ssl_cipher = value;
		} else if (key == "ssl_crl") {
			set_options.insert("ssl_crl");
			result.ssl_crl = value;
		} else if (key == "ssl_crlpath") {
			set_options.insert("ssl_crlpath");
			result.ssl_crl_path = value;
		} else if (key == "ssl_key") {
			set_options.insert("ssl_key");
			result.ssl_key = value;
		} else if (key == "connect_timeout") {
			set_options.insert("connect_timeout");
			result.connect_timeout = ParseUnsigned(value);
		} else {
			ThrowError(ErrorCode::INVALID_INPUT, "Unrecognized configuration parameter \"" + key +
			                                         "\" - expected options are host, user, passwd, db, port, "
			                                         "socket, connect_timeout");
		}
	}
	// the options that are not set are read from the environment
	if (set_options.find("host") == set_options.end()) {
		ReadOptionFromEnv("MYSQL_HOST", result.host);
	}
	if (set_options.find("password") == set_options.end()) {
		ReadOptionFromEnv("MYSQL_PWD", result.passwd);
	}
	if (set_options.find("user") == set_options.end()) {
		ReadOptionFromEnv("MYSQL_USER", result.user);
	}
	if (set_options.find("database") == set_options.end()) {
		ReadOptionFromEnv("MYSQL_DATABASE", result.db);
	}
	if (set_options.find("socket") == set_options.end()) {
		ReadOptionFromEnv("MYSQL_UNIX_PORT", result.unix_socket);
	}
	if (set_options.find("port") == set_options.end()) {
		std::string port_number;
		if (ReadOptionFromEnv("MYSQL_TCP_PORT", port_number)) {
			result.port = ParsePort(port_number);
		}
	}
	if (set_options.find("compress") == set_options.end()) {
		std::string compress;
		if (ReadOptionFromEnv("MYSQL_COMPRESS", compress)) {
			if (ParseBoolValue(compress)) {
				result.client_flag |= CLIENT_COMPRESS;
			} else {
				result.client_flag &= ~static_cast<unsigned long>(CLIENT_COMPRESS);
			}
		}
	}
	if (set_options.find("connect_timeout") == set_options.end()) {
		std::string connect_timeout;
		if (ReadOptionFromEnv("MYSQL_CONNECT_TIMEOUT", connect_timeout)) {
			result.connect_timeout = ParseUnsigned(connect_timeout);
		}
	}
	if (set_options_p) {
		*set_options_p = std::move(set_options);
	}
	return result;
}

//===--------------------------------------------------------------------===//
// URI
//===--------------------------------------------------------------------===//
namespace {

struct URIToken {
	std::string value;
	char delimiter;
};

std::string EscapeConnectionString(const std::string &input) {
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

std::string UnescapePercentage(const std::string &input, idx_t start, idx_t end) {
	// url escapes encoded as [ESC][RESULT]
	auto url_escapes = "20 3C<3E>23#25%2B+7B{7D}7C|5C\\5E^7E~5B[5D]60`3B;2F/3F?3A:40@3D=26&24$21!2A*27'22\"28(29)2C,";
	std::string result;
	for (idx_t i = start; i < end; i++) {
		if (i + 2 < end && input[i] == '%') {
			char first_char = static_cast<char>(std::toupper(static_cast<unsigned char>(input[i + 1])));
			char second_char = static_cast<char>(std::toupper(static_cast<unsigned char>(input[i + 2])));
			char escape_result = '\0';
			for (idx_t esc_pos = 0; url_escapes[esc_pos]; esc_pos += 3) {
				if (first_char == url_escapes[esc_pos] && second_char == url_escapes[esc_pos + 1]) {
					escape_result = url_escapes[esc_pos + 2];
					break;
				}
			}
			if (escape_result != '\0') {
				result += escape_result;
				i += 2;
				continue;
			}
		}
		result += input[i];
	}
	return result;
}

std::vector<URIToken> ParseURITokens(const std::string &dsn, idx_t start) {
	std::vector<URIToken> result;
	for (idx_t pos = start; pos < dsn.size(); pos++) {
		switch (dsn[pos]) {
		case ':':
		case '@':
		case '/':
		case '?':
		case '=':
		case '&': {
			URIToken token;
			token.value = UnescapePercentage(dsn, start, pos);
			token.delimiter = dsn[pos];
			start = pos + 1;
			result.push_back(std::move(token));
			break;
		}
		default:
			break;
		}
	}
	URIToken token;
	token.value = UnescapePercentage(dsn, start, dsn.size());
	token.delimiter = '\0';
	result.push_back(std::move(token));
	return result;
}

//! The names of the main attributes, empty with the error set when the string is not a URI
std::vector<std::string> GetAttributeNames(const std::vector<URIToken> &tokens, idx_t token_count, std::string &error) {
	// [scheme://][user[:[password]]@]host[:port][/schema][?attribute1=value1&attribute2=value2...
	std::vector<std::string> result;
	if (token_count == 1) {
		result.emplace_back("host");
		return result;
	}
	idx_t current_pos = 0;
	if (tokens[0].delimiter == '@') {
		result.emplace_back("user");
		result.emplace_back("host");
		current_pos = 1;
	} else if (tokens[1].delimiter == '@') {
		if (tokens[0].delimiter != ':') {
			error = "Invalid URI string - expected user:password";
			return result;
		}
		result.emplace_back("user");
		result.emplace_back("passwd");
		result.emplace_back("host");
		current_pos = 2;
	} else {
		result.emplace_back("host");
		current_pos = 0;
	}
	if (current_pos + 1 == token_count) {
		return result;
	}
	if (tokens[current_pos].delimiter == ':') {
		result.emplace_back("port");
		current_pos++;
		if (current_pos + 1 == token_count) {
			return result;
		}
		if (tokens[current_pos].delimiter != '/') {
			error = "Invalid URI string - expected host:port/schema";
		}
		result.emplace_back("db");
		current_pos++;
	} else if (tokens[current_pos].delimiter == '/') {
		result.emplace_back("db");
		current_pos++;
	} else {
		error = "Invalid URI string - expected host:port or host/schema";
	}
	if (current_pos + 1 != token_count) {
		error = "Invalid URI string - expected ? after [user[:[password]]@]host[:port][/schema]";
	}
	return result;
}

bool TryConvertURIInternal(const std::string &dsn, idx_t start_pos, std::string &connection_string,
                           std::string &error) {
	auto tokens = ParseURITokens(dsn, start_pos);
	std::vector<std::pair<std::string, std::string>> values;
	if (tokens.empty() || (tokens.size() == 1 && tokens[0].value.empty() && tokens[0].delimiter == '\0')) {
		return true;
	}
	idx_t attribute_start = tokens.size();
	for (idx_t i = 0; i < tokens.size(); i++) {
		if (tokens[i].delimiter == '?') {
			attribute_start = i + 1;
			break;
		}
	}
	auto names = GetAttributeNames(tokens, attribute_start, error);
	if (!error.empty()) {
		return false;
	}
	for (idx_t i = 0; i < attribute_start; i++) {
		values.emplace_back(names[i], tokens[i].value);
	}
	static const std::map<std::string, std::string> URI_ATTRIBUTES = {{"socket", "socket"},
	                                                                  {"compression", "compression"},
	                                                                  {"ssl-mode", "ssl_mode"},
	                                                                  {"ssl-ca", "ssl_ca"},
	                                                                  {"ssl-capath", "ssl_capath"},
	                                                                  {"ssl-cert", "ssl_cert"},
	                                                                  {"ssl-cipher", "ssl_cipher"},
	                                                                  {"ssl-crl", "ssl_crl"},
	                                                                  {"ssl-crlpath", "ssl_crlpath"},
	                                                                  {"ssl-key", "ssl_key"},
	                                                                  {"connect-timeout", "connect_timeout"}};
	for (idx_t i = attribute_start; i < tokens.size(); i += 2) {
		if (i + 1 >= tokens.size() || tokens[i].delimiter != '=') {
			ThrowError(ErrorCode::PARSER, "Invalid URI string - expected attribute=value pairs after ?");
		}
		if (tokens[i + 1].delimiter != '\0' && tokens[i + 1].delimiter != '&') {
			ThrowError(ErrorCode::PARSER, "Invalid URI string - attribute=value pairs must be separated by &");
		}
		auto entry = URI_ATTRIBUTES.find(tokens[i].value);
		if (entry == URI_ATTRIBUTES.end()) {
			std::string supported_options;
			for (auto &attribute : URI_ATTRIBUTES) {
				supported_options += (supported_options.empty() ? "" : ", ") + attribute.first;
			}
			ThrowError(ErrorCode::PARSER, "Invalid URI string - unsupported attribute \"" + tokens[i].value +
			                                  "\"\nSupported options: " + supported_options);
		}
		values.emplace_back(entry->second, tokens[i + 1].value);
	}
	std::set<std::string> added_params;
	for (auto &value : values) {
		if (added_params.count(value.first) > 0) {
			continue;
		}
		added_params.insert(value.first);
		if (!connection_string.empty()) {
			connection_string += " ";
		}
		connection_string += value.first + "=" + EscapeConnectionString(value.second);
	}
	return true;
}

} // namespace

void TryConvertURI(std::string &dsn) {
	if (dsn.empty()) {
		return;
	}
	idx_t start_pos = 0;
	if (mysqlutil::StartsWith(dsn, "mysql://")) {
		start_pos = 8;
	} else if (mysqlutil::StartsWith(dsn, "mysqlx://")) {
		start_pos = 9;
	}
	std::string connection_string;
	std::string error;
	if (TryConvertURIInternal(dsn, start_pos, connection_string, error)) {
		dsn = std::move(connection_string);
		return;
	}
	if (start_pos > 0) {
		ThrowError(ErrorCode::PARSER, error);
	}
}

//===--------------------------------------------------------------------===//
// Version
//===--------------------------------------------------------------------===//
MySQLVersion MySQLVersion::Parse(const std::string &version_string) {
	MySQLVersion result;
	if (mysqlutil::Contains(mysqlutil::Lower(version_string), "mariadb")) {
		result.server_type = MySQLServerType::MARIADB;
	}
	std::string version = version_string;
	if (result.server_type == MySQLServerType::MARIADB && mysqlutil::StartsWith(version, "5.5.5-")) {
		version = version.substr(6);
	}
	idx_t numbers[3] = {0, 0, 0};
	idx_t number_index = 0;
	for (auto c : version) {
		if (c >= '0' && c <= '9') {
			numbers[number_index] = numbers[number_index] * 10 + static_cast<idx_t>(c - '0');
		} else if (c == '.' && number_index < 2) {
			number_index++;
		} else {
			break;
		}
	}
	result.major_version = numbers[0];
	result.minor_version = numbers[1];
	result.patch_version = numbers[2];
	return result;
}

bool MySQLVersion::IsAtLeast(idx_t major, idx_t minor, idx_t patch) const {
	if (major_version != major) {
		return major_version > major;
	}
	if (minor_version != minor) {
		return minor_version > minor;
	}
	return patch_version >= patch;
}

bool MySQLVersion::SupportsWindowFunctions() const {
	return server_type == MySQLServerType::MARIADB ? IsAtLeast(10, 2, 2) : IsAtLeast(8, 0, 11);
}

bool MySQLVersion::SupportsCTEs() const {
	return SupportsWindowFunctions();
}

bool MySQLVersion::SupportsExceptIntersect(bool all) const {
	if (server_type == MySQLServerType::MARIADB) {
		return all ? IsAtLeast(10, 5, 0) : IsAtLeast(10, 3, 0);
	}
	return IsAtLeast(8, 0, 31);
}

std::string MySQLVersion::GetBinaryCollation() const {
	if (server_type == MySQLServerType::MARIADB) {
		return IsAtLeast(10, 2, 0) ? "utf8mb4_nopad_bin" : std::string();
	}
	return IsAtLeast(8, 0, 17) ? "utf8mb4_0900_bin" : std::string();
}

//===--------------------------------------------------------------------===//
// Connect
//===--------------------------------------------------------------------===//
namespace {

std::mutex &LibraryLock() {
	static auto *lock = new std::mutex();
	return *lock;
}

bool real_connect_succeeded = false;

MYSQL *CallMySQLInit() {
	std::lock_guard<std::mutex> guard(LibraryLock());
	return mysql_init(nullptr);
}

MYSQL *CallMySQLRealConnect(MYSQL *mysql, const char *host, const char *user, const char *passwd, const char *db,
                            unsigned int port, const char *unix_socket, unsigned long client_flag) {
	bool lock_needed;
	{
		std::lock_guard<std::mutex> guard(LibraryLock());
		lock_needed = !real_connect_succeeded;
	}
	if (lock_needed) {
		// libmariadb initializes its plugins on the first connect without a lock
		std::lock_guard<std::mutex> guard(LibraryLock());
		auto result = mysql_real_connect(mysql, host, user, passwd, db, port, unix_socket, client_flag);
		if (result) {
			real_connect_succeeded = true;
		}
		return result;
	}
	return mysql_real_connect(mysql, host, user, passwd, db, port, unix_socket, client_flag);
}

void SetOption(MYSQL *mysql, enum mysql_option option, const std::string &value) {
	if (value.empty()) {
		return;
	}
	if (mysql_options(mysql, option, value.c_str()) != 0) {
		ThrowError(ErrorCode::INTERNAL, "Failed to set MySQL option");
	}
}

MYSQL *InitHandle(const MySQLConnectionParameters &config) {
	auto mysql = CallMySQLInit();
	if (!mysql) {
		ThrowError(ErrorCode::IO, "Failure in mysql_init");
	}
	my_bool my_false = 0;
	my_bool my_true = 1;
	switch (config.ssl_mode) {
	case MySQLSSLMode::DISABLED:
		mysql_optionsv(mysql, MYSQL_OPT_SSL_ENFORCE, reinterpret_cast<void *>(&my_false));
		mysql_optionsv(mysql, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, reinterpret_cast<void *>(&my_false));
		break;
	case MySQLSSLMode::PREFERRED:
		mysql_optionsv(mysql, MYSQL_OPT_SSL_ENFORCE, reinterpret_cast<void *>(&my_true));
		mysql_optionsv(mysql, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, reinterpret_cast<void *>(&my_false));
		break;
	default:
		mysql_optionsv(mysql, MYSQL_OPT_SSL_ENFORCE, reinterpret_cast<void *>(&my_true));
		mysql_optionsv(mysql, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, reinterpret_cast<void *>(&my_true));
		break;
	}
	SetOption(mysql, MYSQL_OPT_SSL_CA, config.ssl_ca);
	SetOption(mysql, MYSQL_OPT_SSL_CAPATH, config.ssl_ca_path);
	SetOption(mysql, MYSQL_OPT_SSL_CERT, config.ssl_cert);
	SetOption(mysql, MYSQL_OPT_SSL_CIPHER, config.ssl_cipher);
	SetOption(mysql, MYSQL_OPT_SSL_CRL, config.ssl_crl);
	SetOption(mysql, MYSQL_OPT_SSL_CRLPATH, config.ssl_crl_path);
	SetOption(mysql, MYSQL_OPT_SSL_KEY, config.ssl_key);
	if (config.connect_timeout > 0) {
		unsigned int timeout = config.connect_timeout;
		mysql_options(mysql, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
	}
	return mysql;
}

MYSQL *Connect(const std::string &dsn, const std::string &attach_path) {
	auto config = ParseConnectionParameters(dsn, nullptr);
	auto mysql = InitHandle(config);
	const char *host = config.host.empty() ? nullptr : config.host.c_str();
	const char *user = config.user.empty() ? nullptr : config.user.c_str();
	const char *passwd = config.passwd.empty() ? nullptr : config.passwd.c_str();
	const char *db = config.db.empty() ? nullptr : config.db.c_str();
	const char *unix_socket = config.unix_socket.empty() ? nullptr : config.unix_socket.c_str();
	auto result = CallMySQLRealConnect(mysql, host, user, passwd, db, config.port, unix_socket, config.client_flag);
	if (!result) {
		std::string original_error = mysql_error(mysql);
		std::string attempted_host = host ? host : "nullptr (default)";
		mysql_close(mysql);
		if (config.host.empty() || config.host == "localhost") {
			// a handle is not reusable after a failed connect: retry with a fresh one, over TCP
			mysql = InitHandle(config);
			result = CallMySQLRealConnect(mysql, "127.0.0.1", user, passwd, db, config.port, unix_socket,
			                              config.client_flag);
			if (!result) {
				std::string second_error = mysql_error(mysql);
				mysql_close(mysql);
				ThrowError(ErrorCode::IO, "Failed to connect to MySQL database with parameters \"" + attach_path +
				                              "\": " + second_error + ". First attempted host: " + attempted_host +
				                              ". Retry with 127.0.0.1 also failed.");
			}
		} else {
			ThrowError(ErrorCode::IO, "Failed to connect to MySQL database with parameters \"" + attach_path +
			                              "\": " + original_error + ". Attempted host: " + attempted_host);
		}
	}
	if (mysql_set_character_set(mysql, "utf8mb4") != 0) {
		mysql_close(mysql);
		ThrowError(ErrorCode::IO, "Failed to set MySQL character set");
	}
	return mysql;
}

//! Removes the excerpt of the SQL from the message of a syntax error, it can contain the literals of the query
std::string StripQueryExcerpt(unsigned int error_code, const char *error_message) {
	static constexpr unsigned int MYSQL_PARSE_ERROR = 1064;
	std::string message = error_message ? error_message : "";
	if (error_code != MYSQL_PARSE_ERROR) {
		return message;
	}
	auto excerpt_start = message.find(" near '");
	auto excerpt_end = message.rfind("' at line ");
	if (excerpt_start == std::string::npos || excerpt_end == std::string::npos || excerpt_end < excerpt_start) {
		return message;
	}
	return message.substr(0, excerpt_start) + message.substr(excerpt_end + 1);
}

void PrintQuery(const std::string &query, bool streaming) {
	if (DebugPrintQueries()) {
		fprintf(stdout, "%s /* streaming=%s */\n", query.c_str(), streaming ? "TRUE" : "FALSE");
		fflush(stdout);
	}
}

} // namespace

std::string MySQLConnection::GetErrorMessage(MYSQL *con) {
	return StripQueryExcerpt(mysql_errno(con), mysql_error(con));
}

std::string MySQLConnection::GetErrorMessage(MYSQL_STMT *stmt) {
	return StripQueryExcerpt(mysql_stmt_errno(stmt), mysql_stmt_error(stmt));
}

std::unique_ptr<MySQLConnection> MySQLConnection::Open(const std::string &dsn, const std::string &attach_path) {
	auto connection = Connect(dsn, attach_path);
	return std::unique_ptr<MySQLConnection>(new MySQLConnection(connection, dsn));
}

MySQLConnection::~MySQLConnection() {
	if (connection) {
		mysql_close(connection);
	}
}

void MySQLConnection::DrainBasicResult(Context *context) {
	while (true) {
		auto result = mysql_use_result(connection);
		if (result) {
			try {
				idx_t row_count = 0;
				while (mysql_fetch_row(result)) {
					row_count++;
					if (context && row_count % 2048 == 0) {
						context->InterruptCheck();
					}
				}
			} catch (...) {
				// the remaining rows are read when the result is freed: cancel the query to not read all of them
				TryCancelQuery(dsn, GetThreadId());
				mysql_free_result(result);
				while (mysql_next_result(connection) == 0) {
					auto next = mysql_store_result(connection);
					if (next) {
						mysql_free_result(next);
					}
				}
				throw;
			}
			mysql_free_result(result);
		}
		if (mysql_errno(connection) != 0) {
			ThrowError(ErrorCode::IO, "Failed to read result of query: " + GetErrorMessage(connection) + "\n");
		}
		auto next = mysql_next_result(connection);
		if (next > 0) {
			ThrowError(ErrorCode::IO, "Failed to run query: " + GetErrorMessage(connection) + "\n");
		}
		if (next != 0) {
			break;
		}
	}
}

void MySQLConnection::Execute(Context *context, const std::string &query) {
	PrintQuery(query, true);
	if (mysql_real_query(connection, query.c_str(), query.size()) != 0) {
		ThrowError(ErrorCode::IO, "Failed to run query: " + GetErrorMessage(connection) + "\n");
	}
	DrainBasicResult(context);
}

void MySQLConnection::Initialize(Context *context, const std::string &time_zone) {
	if (!time_zone.empty()) {
		Execute(context, "SET TIME_ZONE = " + mysqlutil::WriteLiteral(time_zone));
	}
}

namespace {

size_t GetBufferSize(enum_field_types type, size_t max_length) {
	switch (type) {
	case MYSQL_TYPE_TINY:
		return sizeof(int8_t);
	case MYSQL_TYPE_SHORT:
		return sizeof(int16_t);
	case MYSQL_TYPE_LONG:
	case MYSQL_TYPE_INT24:
	case MYSQL_TYPE_YEAR:
		return sizeof(int32_t);
	case MYSQL_TYPE_FLOAT:
		return sizeof(float);
	case MYSQL_TYPE_DOUBLE:
		return sizeof(double);
	case MYSQL_TYPE_LONGLONG:
		return sizeof(int64_t);
	case MYSQL_TYPE_DATE:
	case MYSQL_TYPE_TIME:
	case MYSQL_TYPE_DATETIME:
	case MYSQL_TYPE_TIMESTAMP:
		return sizeof(MYSQL_TIME);
	default:
		return max_length > 0 ? max_length : 64;
	}
}

LogicalTypeId ChunkType(const std::string &duckdb_type, enum_field_types mysql_type, const MySQLTypeConfig &config) {
	static const std::map<std::string, LogicalTypeId> DIRECT = {{"BOOLEAN", LogicalTypeId::BOOLEAN},
	                                                            {"TINYINT", LogicalTypeId::TINYINT},
	                                                            {"UTINYINT", LogicalTypeId::UTINYINT},
	                                                            {"SMALLINT", LogicalTypeId::SMALLINT},
	                                                            {"USMALLINT", LogicalTypeId::USMALLINT},
	                                                            {"INTEGER", LogicalTypeId::INTEGER},
	                                                            {"UINTEGER", LogicalTypeId::UINTEGER},
	                                                            {"BIGINT", LogicalTypeId::BIGINT},
	                                                            {"UBIGINT", LogicalTypeId::UBIGINT},
	                                                            {"FLOAT", LogicalTypeId::FLOAT},
	                                                            {"DATE", LogicalTypeId::DATE},
	                                                            {"TIMESTAMP", LogicalTypeId::TIMESTAMP},
	                                                            {"BLOB", LogicalTypeId::BLOB}};
	auto entry = DIRECT.find(duckdb_type);
	if (entry != DIRECT.end()) {
		return entry->second;
	}
	if (duckdb_type == "DOUBLE") {
		return mysql_type == MYSQL_TYPE_DOUBLE ? LogicalTypeId::DOUBLE : LogicalTypeId::VARCHAR;
	}
	if (duckdb_type == "TIME") {
		return config.time_as_time ? LogicalTypeId::TIME : LogicalTypeId::VARCHAR;
	}
	return LogicalTypeId::VARCHAR;
}

const char *ChunkTypeName(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::BOOLEAN:
		return "BOOLEAN";
	case LogicalTypeId::TINYINT:
		return "TINYINT";
	case LogicalTypeId::UTINYINT:
		return "UTINYINT";
	case LogicalTypeId::SMALLINT:
		return "SMALLINT";
	case LogicalTypeId::USMALLINT:
		return "USMALLINT";
	case LogicalTypeId::INTEGER:
		return "INTEGER";
	case LogicalTypeId::UINTEGER:
		return "UINTEGER";
	case LogicalTypeId::BIGINT:
		return "BIGINT";
	case LogicalTypeId::UBIGINT:
		return "UBIGINT";
	case LogicalTypeId::FLOAT:
		return "FLOAT";
	case LogicalTypeId::DOUBLE:
		return "DOUBLE";
	case LogicalTypeId::DATE:
		return "DATE";
	case LogicalTypeId::TIME:
		return "TIME";
	case LogicalTypeId::TIMESTAMP:
		return "TIMESTAMP";
	case LogicalTypeId::BLOB:
		return "BLOB";
	default:
		return "VARCHAR";
	}
}

std::vector<MySQLField> ReadFields(MYSQL_STMT *stmt, const MySQLTypeConfig &config) {
	std::vector<MySQLField> fields;
	auto field_count = mysql_stmt_field_count(stmt);
	if (field_count == 0) {
		return fields;
	}
	auto metadata = mysql_stmt_result_metadata(stmt);
	if (!metadata) {
		ThrowError(ErrorCode::IO,
		           std::string("Failed to fetch result metadata for MySQL query: ") + mysql_stmt_error(stmt) + "\n");
	}
	auto mfields = mysql_fetch_fields(metadata);
	if (!mfields) {
		mysql_free_result(metadata);
		ThrowError(ErrorCode::IO,
		           std::string("Failed to fetch result fields for MySQL query: ") + mysql_stmt_error(stmt) + "\n");
	}
	for (unsigned int i = 0; i < field_count; i++) {
		fields.emplace_back(mfields[i], MySQLFieldToDuckDB(config, mfields[i]), config);
	}
	mysql_free_result(metadata);
	return fields;
}

//! A parameter of a prepared statement
struct MySQLParameter {
	std::string text;
	enum_field_types buffer_type = MYSQL_TYPE_NULL;
	bool is_unsigned = false;
	bool is_null = false;
	std::vector<char> bind_buffer;
	unsigned long bind_length = 0;

	template <class T>
	void Fill(const T &value) {
		bind_buffer.resize(sizeof(T));
		std::memcpy(bind_buffer.data(), &value, sizeof(T));
	}

	void FillTime(int64_t days, int64_t micros, bool has_date, bool has_time) {
		MYSQL_TIME mt;
		std::memset(&mt, 0, sizeof(MYSQL_TIME));
		if (has_date) {
			int64_t year, month, day;
			mysqlutil::CivilFromDays(days, year, month, day);
			mt.year = static_cast<unsigned int>(std::abs(year));
			mt.month = static_cast<unsigned int>(month);
			mt.day = static_cast<unsigned int>(day);
		}
		if (has_time) {
			mt.hour = static_cast<unsigned int>(micros / 3600000000LL);
			mt.minute = static_cast<unsigned int>((micros / 60000000LL) % 60);
			mt.second = static_cast<unsigned int>((micros / 1000000LL) % 60);
			mt.second_part = static_cast<unsigned long>(micros % 1000000LL);
		}
		Fill(mt);
	}

	explicit MySQLParameter(const Value &value) {
		if (value.IsNull()) {
			is_null = true;
			return;
		}
		switch (value.GetLogicalType().GetTypeId()) {
		case LogicalTypeId::BOOLEAN:
			buffer_type = MYSQL_TYPE_TINY;
			Fill<int8_t>(value.Get<bool>() ? 1 : 0);
			break;
		case LogicalTypeId::TINYINT:
			buffer_type = MYSQL_TYPE_TINY;
			Fill(value.Get<int8_t>());
			break;
		case LogicalTypeId::UTINYINT:
			buffer_type = MYSQL_TYPE_TINY;
			is_unsigned = true;
			Fill(value.Get<uint8_t>());
			break;
		case LogicalTypeId::SMALLINT:
			buffer_type = MYSQL_TYPE_SHORT;
			Fill(value.Get<int16_t>());
			break;
		case LogicalTypeId::USMALLINT:
			buffer_type = MYSQL_TYPE_SHORT;
			is_unsigned = true;
			Fill(value.Get<uint16_t>());
			break;
		case LogicalTypeId::INTEGER:
			buffer_type = MYSQL_TYPE_LONG;
			Fill(value.Get<int32_t>());
			break;
		case LogicalTypeId::UINTEGER:
			buffer_type = MYSQL_TYPE_LONG;
			is_unsigned = true;
			Fill(value.Get<uint32_t>());
			break;
		case LogicalTypeId::BIGINT:
			buffer_type = MYSQL_TYPE_LONGLONG;
			Fill(value.Get<int64_t>());
			break;
		case LogicalTypeId::UBIGINT:
			buffer_type = MYSQL_TYPE_LONGLONG;
			is_unsigned = true;
			Fill(value.Get<uint64_t>());
			break;
		case LogicalTypeId::FLOAT:
			buffer_type = MYSQL_TYPE_FLOAT;
			Fill(value.Get<float>());
			break;
		case LogicalTypeId::DOUBLE:
			buffer_type = MYSQL_TYPE_DOUBLE;
			Fill(value.Get<double>());
			break;
		case LogicalTypeId::DATE:
			buffer_type = MYSQL_TYPE_DATE;
			FillTime(value.Get<date_t>().days, 0, true, false);
			break;
		case LogicalTypeId::TIME:
			buffer_type = MYSQL_TYPE_TIME;
			FillTime(0, value.Get<dtime_t>().micros, false, true);
			break;
		case LogicalTypeId::TIMESTAMP:
		case LogicalTypeId::TIMESTAMP_TZ: {
			buffer_type = value.GetLogicalType().GetTypeId() == LogicalTypeId::TIMESTAMP ? MYSQL_TYPE_DATETIME
			                                                                             : MYSQL_TYPE_TIMESTAMP;
			auto micros = value.GetLogicalType().GetTypeId() == LogicalTypeId::TIMESTAMP
			                  ? value.Get<timestamp_t>().micros
			                  : value.Get<timestamp_tz_t>().micros;
			auto days = micros / 86400000000LL;
			auto time = micros % 86400000000LL;
			if (time < 0) {
				time += 86400000000LL;
				days--;
			}
			FillTime(days, time, true, true);
			break;
		}
		case LogicalTypeId::VARCHAR:
			buffer_type = MYSQL_TYPE_VAR_STRING;
			text = value.ToText();
			break;
		default:
			ThrowError(ErrorCode::IO, "Unsupported parameters type: \"" + value.GetLogicalType().ToText() + "\"");
		}
	}

	MYSQL_BIND CreateBind() {
		MYSQL_BIND bind;
		std::memset(&bind, 0, sizeof(MYSQL_BIND));
		if (is_null) {
			bind.buffer_type = MYSQL_TYPE_NULL;
			bind.length = &bind_length;
		} else if (buffer_type == MYSQL_TYPE_VAR_STRING) {
			bind.buffer_type = MYSQL_TYPE_VAR_STRING;
			bind.buffer = const_cast<char *>(text.data()); // NOLINT
			bind.buffer_length = text.size();
			bind_length = text.size();
			bind.length = &bind_length;
		} else {
			bind.buffer_type = buffer_type;
			bind.is_unsigned = is_unsigned;
			bind.buffer = bind_buffer.data();
			bind.buffer_length = bind_buffer.size();
			bind_length = bind_buffer.size();
			bind.length = &bind_length;
		}
		return bind;
	}
};

} // namespace

MySQLField::MySQLField(const MYSQL_FIELD &field, std::string duckdb_type_p, const MySQLTypeConfig &config)
    : name(field.name ? field.name : ""), mysql_type(field.type), duckdb_type(std::move(duckdb_type_p)),
      chunk_type(ChunkType(duckdb_type, field.type, config)) {
	bind_buffer.resize(GetBufferSize(field.type, field.max_length));
}

void MySQLField::ResetBind() {
	bind_is_null = 0;
	bind_length = 0;
	bind_error = 0;
	varlen_buffer.resize(0);
}

MYSQL_BIND MySQLField::CreateBindStruct() {
	MYSQL_BIND b;
	std::memset(&b, 0, sizeof(MYSQL_BIND));
	b.buffer_type = mysql_type;
	b.buffer = bind_buffer.data();
	b.buffer_length = static_cast<unsigned long>(bind_buffer.size());
	b.is_null = &bind_is_null;
	b.length = &bind_length;
	b.error = &bind_error;
	return b;
}

MySQLStatement::~MySQLStatement() {
	if (stmt) {
		mysql_stmt_close(stmt);
	}
}

std::unique_ptr<MySQLStatement> MySQLConnection::Prepare(const std::string &query, const MySQLTypeConfig &config) {
	auto stmt = mysql_stmt_init(connection);
	if (!stmt) {
		ThrowError(ErrorCode::IO, std::string("Failed to initialize MySQL query: ") + mysql_error(connection) + "\n");
	}
	if (mysql_stmt_prepare(stmt, query.c_str(), query.size()) != 0) {
		auto error = GetErrorMessage(stmt);
		mysql_stmt_close(stmt);
		ThrowError(ErrorCode::IO, "Failed to prepare MySQL query: " + error + "\n");
	}
	try {
		auto fields = ReadFields(stmt, config);
		return std::make_unique<MySQLStatement>(query, stmt, std::move(fields));
	} catch (...) {
		mysql_stmt_close(stmt);
		throw;
	}
}

idx_t MySQLConnection::ExecuteStatement(Context *context, MYSQL_STMT *stmt, const std::string &query,
                                        const std::vector<Value> &params, bool prepared) {
	PrintQuery(query, true);
	if (!prepared && mysql_stmt_prepare(stmt, query.c_str(), query.size()) != 0) {
		ThrowError(ErrorCode::IO, "Failed to prepare MySQL query: " + GetErrorMessage(stmt) + "\n");
	}
	std::vector<MySQLParameter> mysql_params;
	std::vector<MYSQL_BIND> binds;
	if (!params.empty()) {
		auto expected_count = mysql_stmt_param_count(stmt);
		if (expected_count != params.size()) {
			ThrowError(ErrorCode::IO,
			           "Incorrect query parameters count specified, expected: " + std::to_string(expected_count) +
			               ", actual: " + std::to_string(params.size()) + ": " + mysql_stmt_error(stmt) + "\n");
		}
		mysql_params.reserve(params.size());
		for (auto &param : params) {
			mysql_params.emplace_back(param);
		}
		for (auto &param : mysql_params) {
			binds.push_back(param.CreateBind());
		}
		if (mysql_stmt_bind_param(stmt, binds.data()) != 0) {
			ThrowError(ErrorCode::IO, "Failed to bind parameters, count: " + std::to_string(binds.size()) + ": " +
			                              mysql_stmt_error(stmt) + "\n");
		}
	}
	if (mysql_stmt_execute(stmt) != 0) {
		ThrowError(ErrorCode::IO, "Failed to execute MySQL query: " + GetErrorMessage(stmt) + "\n");
	}
	return mysql_stmt_affected_rows(stmt);
}

std::unique_ptr<MySQLResult> MySQLConnection::Query(Context &context, const std::string &query,
                                                    const std::vector<Value> &params, const MySQLTypeConfig &config) {
	auto stmt = mysql_stmt_init(connection);
	if (!stmt) {
		ThrowError(ErrorCode::IO, std::string("Failed to initialize MySQL query: ") + mysql_error(connection) + "\n");
	}
	try {
		auto affected_rows = ExecuteStatement(&context, stmt, query, params, false);
		auto fields = ReadFields(stmt, config);
		return std::make_unique<MySQLResult>(context, *this, stmt, true, std::move(fields), affected_rows, config);
	} catch (...) {
		mysql_stmt_close(stmt);
		throw;
	}
}

std::unique_ptr<MySQLResult> MySQLConnection::QueryPrepared(Context &context, MySQLStatement &statement,
                                                            const std::vector<Value> &params,
                                                            const MySQLTypeConfig &config) {
	auto affected_rows = ExecuteStatement(&context, statement.stmt, statement.query, params, true);
	auto fields = statement.fields;
	return std::make_unique<MySQLResult>(context, *this, statement.stmt, false, std::move(fields), affected_rows,
	                                     config);
}

bool MySQLConnection::TryCancelQuery(const std::string &dsn, unsigned long thread_id) {
	if (dsn.empty()) {
		return false;
	}
	try {
		auto con = Open(dsn, "");
		con->Execute(nullptr, "KILL QUERY " + std::to_string(thread_id));
		return true;
	} catch (std::exception &) {
		return false;
	}
}

bool MySQLConnection::IsHealthy(const std::string &health_check_query) {
	if (!connection) {
		return false;
	}
	if (!health_check_query.empty()) {
		try {
			Execute(nullptr, health_check_query);
			return true;
		} catch (...) {
			return false;
		}
	}
	return mysql_ping(connection) == 0;
}

void MySQLConnection::Reset() {
	if (mysql_reset_connection(connection) != 0) {
		ThrowError(ErrorCode::IO, std::string("Failed to reset MySQL connection: ") + mysql_error(connection));
	}
	if (mysql_query(connection, "SET autocommit=1") != 0) {
		ThrowError(ErrorCode::IO,
		           std::string("Failed to set autocommit after connection reset: ") + mysql_error(connection));
	}
	if (mysql_set_character_set(connection, "utf8mb4") != 0) {
		ThrowError(ErrorCode::IO,
		           std::string("Failed to set character set after connection reset: ") + mysql_error(connection));
	}
	auto charset = mysql_character_set_name(connection);
	if (strcmp(charset, "utf8mb4") != 0) {
		ThrowError(ErrorCode::IO, std::string("Character set verification failed: expected utf8mb4, got ") + charset);
	}
}

std::string MySQLConnection::GetServerInfo() {
	auto server_info = mysql_get_server_info(connection);
	return server_info ? std::string(server_info) : std::string();
}

//===--------------------------------------------------------------------===//
// Result
//===--------------------------------------------------------------------===//
MySQLResult::MySQLResult(Context &context, MySQLConnection &connection, MYSQL_STMT *stmt, bool owns_statement,
                         std::vector<MySQLField> fields_p, idx_t affected_rows, const MySQLTypeConfig &config)
    : connection(connection), stmt(stmt), owns_statement(owns_statement), fields(std::move(fields_p)),
      affected_rows(affected_rows), config(config) {
	if (fields.empty()) {
		exhausted = true;
		statement_done = true;
		if (!owns_statement) {
			mysql_stmt_free_result(stmt);
		}
		return;
	}
	std::vector<MYSQL_BIND> binds;
	for (auto &field : fields) {
		binds.push_back(field.CreateBindStruct());
	}
	if (mysql_stmt_bind_result(stmt, binds.data()) != 0) {
		ThrowError(ErrorCode::IO,
		           std::string("Failed to bind result set for MySQL query: ") + mysql_stmt_error(stmt) + "\n");
	}
	auto &factory = context.GetFactory();
	for (auto &field : fields) {
		chunk_types.push_back(factory.ParseType(ChunkTypeName(field.chunk_type)));
	}
	chunk = std::make_unique<DataChunk>(factory, chunk_types);
}

MySQLResult::~MySQLResult() {
	// the connection may stream another result on another thread: it is only used under the stream lock
	std::unique_lock<std::recursive_mutex> guard;
	if (owner) {
		guard = std::unique_lock<std::recursive_mutex>(owner->GetStreamLock());
		owner->ReleaseStream(*this);
	}
	if (!statement_done) {
		Abandon();
	}
	if (owns_statement && stmt) {
		if (owner) {
			owner->CloseStatement(stmt);
		} else {
			mysql_stmt_close(stmt);
		}
	}
}

int64_t MySQLResult::AffectedRows() const {
	if (affected_rows > static_cast<idx_t>(std::numeric_limits<int64_t>::max())) {
		return -1;
	}
	return static_cast<int64_t>(affected_rows);
}

void MySQLResult::FinishStatement() {
	if (statement_done) {
		return;
	}
	statement_done = true;
	mysql_stmt_free_result(stmt);
}

void MySQLResult::Abandon() {
	if (statement_done) {
		return;
	}
	// the rows of a streamed result are read when it is freed: stop the query first
	MySQLConnection::TryCancelQuery(connection.GetConnectionString(), connection.GetThreadId());
	FinishStatement();
	exhausted = true;
}

void MySQLResult::HandleTruncatedData() {
	for (idx_t i = 0; i < fields.size(); i++) {
		auto &f = fields[i];
		if (!f.bind_error || f.bind_buffer.size() >= f.bind_length) {
			continue;
		}
		size_t full_length = f.bind_length;
		f.ResetBind();
		f.varlen_buffer.resize(full_length);
		std::memcpy(f.varlen_buffer.data(), f.bind_buffer.data(), f.bind_buffer.size());
		auto b = f.CreateBindStruct();
		b.buffer = f.varlen_buffer.data() + f.bind_buffer.size();
		b.buffer_length = static_cast<unsigned long>(f.varlen_buffer.size() - f.bind_buffer.size());
		if (mysql_stmt_fetch_column(stmt, &b, static_cast<unsigned int>(i),
		                            static_cast<unsigned long>(f.bind_buffer.size())) != 0) {
			ThrowError(ErrorCode::IO, "Failed to re-fetch result field \"" + f.name +
			                              "\" for MySQL query: " + mysql_stmt_error(stmt) + "\n");
		}
	}
}

bool MySQLResult::FetchRow() {
	for (auto &f : fields) {
		f.ResetBind();
	}
	auto res = mysql_stmt_fetch(stmt);
	if (res == 1) {
		auto error = mysql_stmt_error(stmt);
		std::string message = error ? error : "";
		if (message.empty()) {
			message = mysql_error(connection.Get());
		}
		ThrowError(ErrorCode::IO, "Failed to fetch result row for MySQL query: " +
		                              (message.empty() ? std::string("<unknown error>") : message) + "\n");
	}
	if (res == MYSQL_NO_DATA) {
		return false;
	}
	HandleTruncatedData();
	return true;
}

namespace {

bool ValidDate(const MYSQL_TIME &mt) {
	static constexpr uint32_t DAYS[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	if (mt.month < 1 || mt.month > 12 || mt.day < 1) {
		return false;
	}
	bool leap = (mt.year % 4 == 0 && mt.year % 100 != 0) || mt.year % 400 == 0;
	return mt.day <= DAYS[mt.month - 1] + (mt.month == 2 && leap ? 1 : 0);
}

int64_t TimeMicros(const MYSQL_TIME &mt) {
	return ((static_cast<int64_t>(mt.hour) * 60 + mt.minute) * 60 + mt.second) * 1000000LL +
	       static_cast<int64_t>(mt.second_part);
}

//! MySQL TIME values range from '-838:59:59' to '838:59:59': read as text by default
std::string TimeText(const MYSQL_TIME &mt) {
	char buffer[64];
	if (mt.second_part > 0) {
		snprintf(buffer, sizeof(buffer), "%s%02u:%02u:%02u.%06lu", mt.neg ? "-" : "", mt.hour, mt.minute, mt.second,
		         static_cast<unsigned long>(mt.second_part));
		// DuckDB writes the fractional part without its trailing zeros
		std::string text(buffer);
		while (text.back() == '0') {
			text.pop_back();
		}
		return text;
	}
	snprintf(buffer, sizeof(buffer), "%s%02u:%02u:%02u", mt.neg ? "-" : "", mt.hour, mt.minute, mt.second);
	return buffer;
}

} // namespace

void MySQLResult::WriteRow(idx_t row) {
	for (idx_t col = 0; col < fields.size(); col++) {
		auto &f = fields[col];
		auto vec = chunk->GetVector(col);
		if (f.bind_is_null) {
			vec.GetValidityMutable().SetInvalid(row);
			continue;
		}
		auto buffer = f.bind_buffer.data();
		switch (f.chunk_type) {
		case LogicalTypeId::BOOLEAN: {
			auto data = vec.GetDataMutable<bool>();
			if (f.mysql_type == MYSQL_TYPE_TINY) {
				data[row] = *reinterpret_cast<int8_t *>(buffer) != 0;
				break;
			}
			if (f.bind_length == 0) {
				ThrowError(ErrorCode::BINDER, "Failed to cast MySQL boolean - expected 1 byte element but got element "
				                              "of size " +
				                                  std::to_string(f.bind_length) +
				                                  "\n* SET mysql_tinyint1_as_boolean=false to disable loading "
				                                  "TINYINT(1) columns as booleans\n* SET mysql_bit1_as_boolean=false "
				                                  "to disable loading BIT(1) columns as booleans");
			}
			// a binary "1" or "0" (BIT(1)), or a number
			char first = buffer[0];
			data[row] = !(first == '\0' || first == '0' || first == '-');
			break;
		}
		case LogicalTypeId::TINYINT:
		case LogicalTypeId::UTINYINT:
			std::memcpy(vec.GetDataMutable<int8_t>() + row, buffer, 1);
			break;
		case LogicalTypeId::SMALLINT:
		case LogicalTypeId::USMALLINT:
			std::memcpy(vec.GetDataMutable<int16_t>() + row, buffer, 2);
			break;
		case LogicalTypeId::INTEGER:
		case LogicalTypeId::UINTEGER:
			if (f.mysql_type == MYSQL_TYPE_YEAR) {
				int16_t year;
				std::memcpy(&year, buffer, 2);
				vec.GetDataMutable<int32_t>()[row] = year;
			} else {
				std::memcpy(vec.GetDataMutable<int32_t>() + row, buffer, 4);
			}
			break;
		case LogicalTypeId::BIGINT:
		case LogicalTypeId::UBIGINT:
			std::memcpy(vec.GetDataMutable<int64_t>() + row, buffer, 8);
			break;
		case LogicalTypeId::FLOAT:
			std::memcpy(vec.GetDataMutable<float>() + row, buffer, 4);
			break;
		case LogicalTypeId::DOUBLE:
			std::memcpy(vec.GetDataMutable<double>() + row, buffer, 8);
			break;
		case LogicalTypeId::DATE:
		case LogicalTypeId::TIME:
		case LogicalTypeId::TIMESTAMP: {
			auto &mt = *reinterpret_cast<MYSQL_TIME *>(buffer);
			bool is_datetime = f.mysql_type == MYSQL_TYPE_DATETIME || f.mysql_type == MYSQL_TYPE_TIMESTAMP;
			bool is_zero_datetime = is_datetime && mt.year == 0 && mt.month == 0 && mt.day == 0 && mt.hour == 0 &&
			                        mt.minute == 0 && mt.second == 0 && mt.second_part == 0;
			bool is_zero_date = f.mysql_type == MYSQL_TYPE_DATE && mt.year == 0 && mt.month == 0 && mt.day == 0;
			bool is_incomplete_date = (f.mysql_type == MYSQL_TYPE_DATE || f.mysql_type == MYSQL_TYPE_DATETIME) &&
			                          config.incomplete_dates_as_nulls && (mt.month == 0 || mt.day == 0);
			if (is_zero_datetime || is_zero_date || is_incomplete_date) {
				vec.GetValidityMutable().SetInvalid(row);
				break;
			}
			if (f.chunk_type != LogicalTypeId::TIME && !ValidDate(mt)) {
				ThrowError(ErrorCode::CONVERSION, "Date out of range: " + std::to_string(mt.year) + "-" +
				                                      std::to_string(mt.month) + "-" + std::to_string(mt.day));
			}
			if (f.chunk_type == LogicalTypeId::DATE) {
				vec.GetDataMutable<int32_t>()[row] =
				    static_cast<int32_t>(mysqlutil::DaysFromCivil(mt.year, mt.month, mt.day));
			} else if (f.chunk_type == LogicalTypeId::TIME) {
				if (mt.hour > 24 || (mt.hour == 24 && (mt.minute > 0 || mt.second > 0 || mt.second_part > 0))) {
					ThrowError(ErrorCode::BINDER,
					           "time field value out of range, hour value: " + std::to_string(mt.hour));
				}
				vec.GetDataMutable<int64_t>()[row] = TimeMicros(mt);
			} else {
				vec.GetDataMutable<int64_t>()[row] =
				    mysqlutil::DaysFromCivil(mt.year, mt.month, mt.day) * 86400000000LL + TimeMicros(mt);
			}
			break;
		}
		default: {
			if (f.mysql_type == MYSQL_TYPE_TIME) {
				vec.AssignString(row, TimeText(*reinterpret_cast<MYSQL_TIME *>(buffer)));
				break;
			}
			std::string_view value = f.varlen_buffer.empty()
			                             ? std::string_view(buffer, f.bind_length)
			                             : std::string_view(f.varlen_buffer.data(), f.varlen_buffer.size());
			vec.AssignString(row, value);
			break;
		}
		}
	}
}

void MySQLResult::FetchChunk(Context &context) {
	context.InterruptCheck();
	chunk->Clear();
	auto capacity = chunk->GetCapacity();
	for (idx_t col = 0; col < fields.size(); col++) {
		auto vec = chunk->GetVector(col);
		vec.SetSize(capacity);
		vec.GetValidityMutable().SetAllValid(capacity);
	}
	idx_t row = 0;
	try {
		for (; row < capacity; row++) {
			if (!FetchRow()) {
				exhausted = true;
				FinishStatement();
				break;
			}
			WriteRow(row);
		}
	} catch (...) {
		Abandon();
		throw;
	}
	for (idx_t col = 0; col < fields.size(); col++) {
		chunk->GetVector(col).SetSize(row);
	}
}

void MySQLResult::Materialize(Context &context) {
	if (materialized || statement_done) {
		if (!materialized && !exhausted) {
			exhausted = true;
		}
		return;
	}
	auto &factory = context.GetFactory();
	auto collection = std::make_unique<ColumnDataCollection>(factory, chunk_types);
	auto append_state = collection->CreateAppendState();
	// the chunk handed out last may still be read: what follows it is fetched into another one
	auto handed_out = std::move(chunk);
	chunk = std::make_unique<DataChunk>(factory, chunk_types);
	while (!exhausted) {
		FetchChunk(context);
		if (chunk->GetRowCount() > 0) {
			collection->Append(append_state, *chunk);
		}
	}
	chunk = std::move(handed_out);
	materialized = std::move(collection);
	scan_state = std::make_unique<ColumnDataCollection::SharedScanState>(materialized->CreateSharedScanState());
	worker_state = std::make_unique<ColumnDataCollection::WorkerScanState>(materialized->CreateWorkerScanState());
	exhausted = materialized->GetRowCount() == 0;
}

void MySQLResult::ScanMaterialized() {
	if (!materialized->Scan(*scan_state, *worker_state, *chunk)) {
		exhausted = true;
	}
}

DataChunk &MySQLResult::NextChunk(Context &context) {
	std::unique_lock<std::recursive_mutex> guard;
	if (owner) {
		guard = std::unique_lock<std::recursive_mutex>(owner->GetStreamLock());
	}
	if (!chunk) {
		ThrowError(ErrorCode::INTERNAL, "MySQLResult::NextChunk called for a result without rows");
	}
	if (materialized) {
		context.InterruptCheck();
		if (exhausted) {
			chunk->Clear();
		} else {
			ScanMaterialized();
		}
		return *chunk;
	}
	if (exhausted) {
		chunk->Clear();
		return *chunk;
	}
	FetchChunk(context);
	return *chunk;
}

bool MySQLResult::Next(Context &context) {
	if (has_row && row_index + 1 < chunk->GetRowCount()) {
		row_index++;
		return true;
	}
	has_row = false;
	if (!chunk) {
		return false;
	}
	auto &next = NextChunk(context);
	if (next.GetRowCount() == 0) {
		return false;
	}
	row_index = 0;
	has_row = true;
	return true;
}

bool MySQLResult::IsNull(idx_t column) {
	auto view = chunk->GetVector(column).GetView();
	return !view.IsValid(row_index);
}

std::string MySQLResult::GetString(idx_t column) {
	auto vec = chunk->GetVector(column);
	auto view = vec.GetView();
	auto element = view.SelAt(row_index);
	switch (fields[column].chunk_type) {
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::BLOB:
		return std::string(view.Data<varchar_t>()[element].view());
	default:
		return vec.GetValue(row_index).ToText();
	}
}

int64_t MySQLResult::GetInt64(idx_t column) {
	auto vec = chunk->GetVector(column);
	auto view = vec.GetView();
	auto element = view.SelAt(row_index);
	switch (fields[column].chunk_type) {
	case LogicalTypeId::TINYINT:
		return view.Data<int8_t>()[element];
	case LogicalTypeId::UTINYINT:
		return view.Data<uint8_t>()[element];
	case LogicalTypeId::SMALLINT:
		return view.Data<int16_t>()[element];
	case LogicalTypeId::USMALLINT:
		return view.Data<uint16_t>()[element];
	case LogicalTypeId::INTEGER:
		return view.Data<int32_t>()[element];
	case LogicalTypeId::UINTEGER:
		return view.Data<uint32_t>()[element];
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UBIGINT:
		return view.Data<int64_t>()[element];
	case LogicalTypeId::DOUBLE:
		return static_cast<int64_t>(view.Data<double>()[element]);
	default:
		return std::atoll(GetString(column).c_str());
	}
}

//===--------------------------------------------------------------------===//
// Pool
//===--------------------------------------------------------------------===//
MySQLConnectionPool::MySQLConnectionPool(dbconnector::pool::ConnectionPoolConfig config,
                                         std::string connection_string_p, std::string attach_path_p)
    : dbconnector::pool::ConnectionPool<MySQLConnection>(std::move(config)),
      connection_string(std::move(connection_string_p)), attach_path(std::move(attach_path_p)) {
}

MySQLConnectionPool::~MySQLConnectionPool() = default;

std::unique_ptr<MySQLConnection> MySQLConnectionPool::CreateNewConnection() {
	return MySQLConnection::Open(connection_string, attach_path);
}

bool MySQLConnectionPool::CheckConnectionHealthy(MySQLConnection &conn) {
	return conn.IsHealthy(GetHealthCheckQuery());
}

void MySQLConnectionPool::ResetConnection(MySQLConnection &conn) {
	conn.Reset();
}

dbconnector::pool::ConnectionPoolConfig MySQLConnectionPool::CreateConfig(Context &context) {
	dbconnector::pool::ConnectionPoolConfig config;
	auto acquire_mode = StringSetting(context, "mysql_pool_acquire_mode");
	if (acquire_mode && !acquire_mode->empty()) {
		config.acquire_mode = dbconnector::pool::AcquireModeHelpers::FromString(*acquire_mode);
	}
	auto unsigned_setting = [&](const char *name, uint64_t default_value) {
		auto value = UnsignedSetting(context, name);
		return value ? *value : default_value;
	};
	config.max_connections = unsigned_setting("mysql_pool_size", config.max_connections);
	config.wait_timeout_millis = unsigned_setting("mysql_pool_wait_timeout_millis", config.wait_timeout_millis);
	config.tl_cache_enabled = BooleanSetting(context, "mysql_pool_enable_thread_local_cache", config.tl_cache_enabled);
	config.max_lifetime_millis =
	    unsigned_setting("mysql_pool_connection_max_lifetime_millis", config.max_lifetime_millis);
	config.idle_timeout_millis =
	    unsigned_setting("mysql_pool_connection_idle_timeout_millis", config.idle_timeout_millis);
	config.start_reaper_thread = BooleanSetting(context, "mysql_pool_enable_reaper_thread", config.start_reaper_thread);
	auto health_check = StringSetting(context, "mysql_pool_health_check_query");
	config.health_check_query = health_check ? *health_check : std::string();
	// a MySQL connection is not checked without a round trip to the server: the bypass is off by default
	config.alive_bypass_window_millis = unsigned_setting("mysql_pool_alive_bypass_window_millis", 0);
	return config;
}

} // namespace mysql_scanner
