// src/duckdb_mcp_extension.cpp
#include "duckdb_mcp_extension.hpp"
#include "duckdb_mcp_config.hpp"
#include "duckdb_mcp_security.hpp"
#include "duckdb_mcp_logging.hpp"
#include "duckdb_compat.hpp"
#include "mcp_instance_state.hpp"
#include "json_utils.hpp"
#include "yyjson.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>

using namespace duckdb_yyjson;
#include "mcpfs/mcp_path.hpp"
#ifndef __EMSCRIPTEN__
#include "mcpfs/mcp_file_system.hpp"
#include "client/mcp_storage_extension.hpp"
#include "protocol/mcp_connection.hpp"
#else
#include "server/webmcp_transport.hpp"
#endif
#include "protocol/mcp_message.hpp"
#include "protocol/mcp_template.hpp"
#include "protocol/mcp_pagination.hpp"
#include "server/mcp_server.hpp"
#include "server/resource_providers.hpp"
#include "server/tool_handlers.hpp"
#include "result_formatter.hpp"
#include "server/memory_transport.hpp"
#include "server/mcp_state_table_functions.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/common/enums/set_scope.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/pragma_function.hpp"
#include "duckdb/function/function_set.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/config.hpp"

// Detect DuckDB v1.5+ (storage_extensions moved to StorageExtension::Register)
#if __has_include("duckdb/common/column_index_map.hpp")
#define DUCKDB_V15
#endif

namespace duckdb {

#ifndef __EMSCRIPTEN__

//! A token of only white space gives no protection: treat it as no token (F8).
static bool TokenIsBlank(const string &token) {
	return std::all_of(token.begin(), token.end(), [](unsigned char c) { return std::isspace(c) != 0; });
}

// Get MCP resource content
static void MCPGetResourceFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &server_vector = args.data[0];
	auto &resource_vector = args.data[1];

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);
	auto &result_validity = CompatGetValidityMutable(result);
	auto &registry = MCPInstanceState::Get(state.GetContext()).connection_registry;

	for (idx_t i = 0; i < args.size(); i++) {
		if (server_vector.GetValue(i).IsNull() || resource_vector.GetValue(i).IsNull()) {
			result_validity.SetInvalid(i);
			continue;
		}

		string server_name = server_vector.GetValue(i).ToString();
		string resource_uri = resource_vector.GetValue(i).ToString();

		try {
			// Get connection from registry
			auto connection = registry.GetConnection(server_name);
			if (!connection) {
				throw InvalidInputException("MCP server not attached: " + server_name);
			}

			if (!connection->IsInitialized()) {
				if (!connection->Initialize()) {
					throw IOException("Failed to initialize MCP connection: " + connection->GetLastError());
				}
			}

			// Get raw MCP response
			Value params = Value::STRUCT({{"uri", Value(resource_uri)}});
			auto response = connection->SendRequest(MCPMethods::RESOURCES_READ, params);

			if (response.IsError()) {
				result_data[i] = StringVector::AddString(result, "MCP_ERROR: " + response.error.message);
				continue;
			}

			// Return raw JSON response
			result_data[i] = StringVector::AddString(result, response.result.ToString());
		} catch (const std::exception &e) {
			// For debugging, return the error message instead of NULL
			result_data[i] = StringVector::AddString(result, "ERROR: " + string(e.what()));
		}
	}
}

// List MCP resources
static void MCPListResourcesFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &server_vector = args.data[0];

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);
	auto &result_validity = CompatGetValidityMutable(result);
	auto &registry = MCPInstanceState::Get(state.GetContext()).connection_registry;

	for (idx_t i = 0; i < args.size(); i++) {
		if (server_vector.GetValue(i).IsNull()) {
			result_validity.SetInvalid(i);
			continue;
		}

		string server_name = server_vector.GetValue(i).ToString();

		try {
			// Get connection from registry
			auto connection = registry.GetConnection(server_name);
			if (!connection) {
				throw InvalidInputException("MCP server not attached: " + server_name);
			}

			if (!connection->IsInitialized()) {
				if (!connection->Initialize()) {
					throw IOException("Failed to initialize MCP connection: " + connection->GetLastError());
				}
			}

			// Get raw MCP response
			auto response = connection->SendRequest(MCPMethods::RESOURCES_LIST, Value::STRUCT({}));

			if (response.IsError()) {
				result_data[i] = StringVector::AddString(result, "MCP_ERROR: " + response.error.message);
				continue;
			}

			// Return the actual JSON response from MCP server
			result_data[i] = StringVector::AddString(result, response.result.ToString());
		} catch (const std::exception &e) {
			// For debugging, return the error message instead of NULL
			result_data[i] = StringVector::AddString(result, "ERROR: " + string(e.what()));
		}
	}
}

//! True when a tools/call result is {"isError": true, ...}.
//! `text` gets all text content items joined with newlines.
static bool ToolResultError(const Value &result, string &text) {
	if (result.IsNull() || result.type().id() != LogicalTypeId::VARCHAR) {
		return false;
	}
	auto json = result.ToString();
	auto doc = yyjson_read(json.c_str(), json.length(), 0); // not Parse(): that throws
	if (!doc) {
		return false;
	}
	bool is_error = false;
	auto root = yyjson_doc_get_root(doc);
	auto flag = yyjson_is_obj(root) ? yyjson_obj_get(root, "isError") : nullptr;
	if (flag && yyjson_is_true(flag)) {
		is_error = true;
		auto content = yyjson_obj_get(root, "content");
		text.clear();
		size_t idx, max;
		yyjson_val *item;
		if (content && yyjson_is_arr(content)) {
			yyjson_arr_foreach(content, idx, max, item) {
				if (!yyjson_is_obj(item)) {
					continue;
				}
				auto item_text = JSONUtils::GetString(item, "text");
				if (item_text.empty()) {
					continue;
				}
				if (!text.empty()) {
					text += "\n";
				}
				text += item_text;
			}
		}
		if (text.empty()) {
			text = json;
		}
	}
	yyjson_doc_free(doc);
	return is_error;
}

// Call MCP tool
static void MCPCallToolFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RequireNotReadOnlyTool(state.GetContext(), "mcp_call_tool");
	auto &server_vector = args.data[0];
	auto &tool_vector = args.data[1];
	auto &params_vector = args.data[2];

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);
	auto &result_validity = CompatGetValidityMutable(result);
	auto &registry = MCPInstanceState::Get(state.GetContext()).connection_registry;

	for (idx_t i = 0; i < args.size(); i++) {
		if (server_vector.GetValue(i).IsNull() || tool_vector.GetValue(i).IsNull()) {
			result_validity.SetInvalid(i);
			continue;
		}

		string server_name = server_vector.GetValue(i).ToString();
		string tool_name = tool_vector.GetValue(i).ToString();
		string params_json = params_vector.GetValue(i).IsNull() ? "{}" : params_vector.GetValue(i).ToString();

		try {
			// Get connection from registry
			auto connection = registry.GetConnection(server_name);
			if (!connection) {
				throw InvalidInputException("MCP server not attached: " + server_name);
			}

			if (!connection->IsInitialized()) {
				if (!connection->Initialize()) {
					throw IOException("Failed to initialize MCP connection: " + connection->GetLastError());
				}
			}

			// Create MCP tool call params
			// Note: For now, we pass the JSON string directly as arguments
			// A more sophisticated implementation would parse the JSON into a proper Value
			Value call_params = Value::STRUCT({
			    {"name", Value(tool_name)}, {"arguments", Value(params_json)} // Pass raw JSON string
			});

			// Get raw MCP response
			auto response = connection->SendRequest(MCPMethods::TOOLS_CALL, call_params);

			if (response.IsError()) {
				result_data[i] = StringVector::AddString(result, "MCP_ERROR: " + response.error.message);
				continue;
			}

			// A tool that ran and failed answers with a result that has isError:true. Report it
			// like a JSON-RPC error. Any other result is returned as it came.
			string tool_error;
			if (ToolResultError(response.result, tool_error)) {
				result_data[i] = StringVector::AddString(result, "MCP_ERROR: " + tool_error);
				continue;
			}

			// Return raw JSON response
			result_data[i] = StringVector::AddString(result, response.result.ToString());
		} catch (const std::exception &e) {
			// For debugging, return the error message instead of NULL
			result_data[i] = StringVector::AddString(result, "ERROR: " + string(e.what()));
		}
	}
}

// List MCP tools
static void MCPListToolsFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &server_vector = args.data[0];

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);
	auto &result_validity = CompatGetValidityMutable(result);
	auto &registry = MCPInstanceState::Get(state.GetContext()).connection_registry;

	for (idx_t i = 0; i < args.size(); i++) {
		if (server_vector.GetValue(i).IsNull()) {
			result_validity.SetInvalid(i);
			continue;
		}

		string server_name = server_vector.GetValue(i).ToString();

		try {
			// Get connection from registry
			auto connection = registry.GetConnection(server_name);
			if (!connection) {
				throw InvalidInputException("MCP server not attached: " + server_name);
			}

			if (!connection->IsInitialized()) {
				if (!connection->Initialize()) {
					throw IOException("Failed to initialize MCP connection: " + connection->GetLastError());
				}
			}

			// Get raw MCP response
			auto response = connection->SendRequest(MCPMethods::TOOLS_LIST, Value::STRUCT({}));

			if (response.IsError()) {
				result_data[i] = StringVector::AddString(result, "MCP_ERROR: " + response.error.message);
				continue;
			}

			// Return the actual JSON response from MCP server
			result_data[i] = StringVector::AddString(result, response.result.ToString());
		} catch (const std::exception &e) {
			// For debugging, return the error message instead of NULL
			result_data[i] = StringVector::AddString(result, "ERROR: " + string(e.what()));
		}
	}
}

// List MCP prompts
static void MCPListPromptsFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &server_vector = args.data[0];

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);
	auto &result_validity = CompatGetValidityMutable(result);
	auto &registry = MCPInstanceState::Get(state.GetContext()).connection_registry;

	for (idx_t i = 0; i < args.size(); i++) {
		if (server_vector.GetValue(i).IsNull()) {
			result_validity.SetInvalid(i);
			continue;
		}

		string server_name = server_vector.GetValue(i).ToString();

		try {
			// Get connection from registry
			auto connection = registry.GetConnection(server_name);
			if (!connection) {
				throw InvalidInputException("MCP server not attached: " + server_name);
			}

			if (!connection->IsInitialized()) {
				if (!connection->Initialize()) {
					throw IOException("Failed to initialize MCP connection: " + connection->GetLastError());
				}
			}

			// Get raw MCP response
			auto response = connection->SendRequest(MCPMethods::PROMPTS_LIST, Value::STRUCT({}));

			if (response.IsError()) {
				result_data[i] = StringVector::AddString(result, "MCP_ERROR: " + response.error.message);
				continue;
			}

			// Return the actual JSON response from MCP server
			result_data[i] = StringVector::AddString(result, response.result.ToString());
		} catch (const std::exception &e) {
			// For debugging, return the error message instead of NULL
			result_data[i] = StringVector::AddString(result, "ERROR: " + string(e.what()));
		}
	}
}

// Get MCP prompt content
static void MCPGetPromptFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &server_vector = args.data[0];
	auto &prompt_vector = args.data[1];
	auto &params_vector = args.data[2];

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);
	auto &result_validity = CompatGetValidityMutable(result);
	auto &registry = MCPInstanceState::Get(state.GetContext()).connection_registry;

	for (idx_t i = 0; i < args.size(); i++) {
		if (server_vector.GetValue(i).IsNull() || prompt_vector.GetValue(i).IsNull()) {
			result_validity.SetInvalid(i);
			continue;
		}

		string server_name = server_vector.GetValue(i).ToString();
		string prompt_name = prompt_vector.GetValue(i).ToString();
		string params_json = params_vector.GetValue(i).IsNull() ? "{}" : params_vector.GetValue(i).ToString();

		try {
			// Get connection from registry
			auto connection = registry.GetConnection(server_name);
			if (!connection) {
				throw InvalidInputException("MCP server not attached: " + server_name);
			}

			if (!connection->IsInitialized()) {
				if (!connection->Initialize()) {
					throw IOException("Failed to initialize MCP connection: " + connection->GetLastError());
				}
			}

			// Create MCP prompt get params
			Value call_params = Value::STRUCT({
			    {"name", Value(prompt_name)},
			    {"arguments", Value(params_json)} // Pass raw JSON string for prompt arguments
			});

			// Get raw MCP response
			auto response = connection->SendRequest(MCPMethods::PROMPTS_GET, call_params);

			if (response.IsError()) {
				result_data[i] = StringVector::AddString(result, "MCP_ERROR: " + response.error.message);
				continue;
			}

			// Return raw JSON response
			result_data[i] = StringVector::AddString(result, response.result.ToString());
		} catch (const std::exception &e) {
			// For debugging, return the error message instead of NULL
			result_data[i] = StringVector::AddString(result, "ERROR: " + string(e.what()));
		}
	}
}

// Reconnect to an MCP server
static void MCPReconnectServerFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RequireNotReadOnlyTool(state.GetContext(), "mcp_reconnect_server");
	auto &server_vector = args.data[0];

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);
	auto &result_validity = CompatGetValidityMutable(result);
	auto &registry = MCPInstanceState::Get(state.GetContext()).connection_registry;

	for (idx_t i = 0; i < args.size(); i++) {
		if (server_vector.GetValue(i).IsNull()) {
			result_data[i] = StringVector::AddString(result, "ERROR: server_name is null");
			continue;
		}

		string server_name = server_vector.GetValue(i).ToString();

		try {
			// Get connection from registry
			auto connection = registry.GetConnection(server_name);
			if (!connection) {
				result_data[i] = StringVector::AddString(result, "ERROR: MCP server not found: " + server_name);
				continue;
			}

			// Force disconnect and reconnect
			connection->Disconnect();

			bool connected = connection->Connect();
			if (!connected) {
				result_data[i] = StringVector::AddString(result, "ERROR: Failed to reconnect to server: " +
				                                                     connection->GetLastError());
				continue;
			}

			// Re-initialize the connection
			bool initialized = connection->Initialize();
			if (!initialized) {
				result_data[i] = StringVector::AddString(result, "ERROR: Failed to re-initialize server: " +
				                                                     connection->GetLastError());
				continue;
			}

			// Return success message with connection info
			result_data[i] =
			    StringVector::AddString(result, "SUCCESS: Reconnected to " + connection->GetConnectionInfo());

		} catch (const std::exception &e) {
			result_data[i] = StringVector::AddString(result, "ERROR: " + string(e.what()));
		}
	}
}

// Get MCP server connection health status
static void MCPServerHealthFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &server_vector = args.data[0];

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);
	auto &result_validity = CompatGetValidityMutable(result);
	auto &registry = MCPInstanceState::Get(state.GetContext()).connection_registry;

	for (idx_t i = 0; i < args.size(); i++) {
		if (server_vector.GetValue(i).IsNull()) {
			result_data[i] = StringVector::AddString(result, "ERROR: server_name is null");
			continue;
		}

		string server_name = server_vector.GetValue(i).ToString();

		try {
			// Get connection from registry
			auto connection = registry.GetConnection(server_name);
			if (!connection) {
				result_data[i] = StringVector::AddString(result, "ERROR: MCP server not found: " + server_name);
				continue;
			}

			// Get detailed health information
			string health_info = "Server: " + server_name + "\n";

			// Connection state
			auto state = connection->GetState();
			switch (state) {
			case MCPConnectionState::DISCONNECTED:
				health_info += "State: DISCONNECTED\n";
				break;
			case MCPConnectionState::CONNECTING:
				health_info += "State: CONNECTING\n";
				break;
			case MCPConnectionState::CONNECTED:
				health_info += "State: CONNECTED\n";
				break;
			case MCPConnectionState::INITIALIZED:
				health_info += "State: INITIALIZED\n";
				break;
			case MCPConnectionState::ERROR:
				health_info += "State: ERROR\n";
				break;
			}

			// Health status
			health_info += "Healthy: " + string(connection->IsHealthy() ? "true" : "false") + "\n";

			// Error information
			string last_error = connection->GetLastError();
			if (!last_error.empty()) {
				health_info += "Last Error: " + last_error + "\n";
				health_info += "Recoverable: " + string(connection->HasRecoverableError() ? "true" : "false") + "\n";
			}

			// Connection statistics
			health_info += "Consecutive Failures: " + std::to_string(connection->GetConsecutiveFailures()) + "\n";
			health_info += "Last Activity: " + std::to_string(connection->GetLastActivityTime()) + "\n";
			health_info += "Connection Info: " + connection->GetConnectionInfo();

			result_data[i] = StringVector::AddString(result, health_info);

		} catch (const std::exception &e) {
			result_data[i] = StringVector::AddString(result, "ERROR: " + string(e.what()));
		}
	}
}

#endif // !__EMSCRIPTEN__

// MCPStatus struct type definition
static LogicalType GetMCPStatusType() {
	child_list_t<LogicalType> members;
	members.push_back({"success", LogicalType::BOOLEAN});
	members.push_back({"running", LogicalType::BOOLEAN});
	members.push_back({"message", LogicalType::VARCHAR});
	members.push_back({"transport", LogicalType::VARCHAR});
	members.push_back({"listen", LogicalType::VARCHAR});
	members.push_back({"port", LogicalType::INTEGER});
	members.push_back({"background", LogicalType::BOOLEAN});
	members.push_back({"requests_received", LogicalType::UBIGINT});
	members.push_back({"responses_sent", LogicalType::UBIGINT});
	members.push_back({"errors_returned", LogicalType::UBIGINT});
	return LogicalType::STRUCT(members);
}

// Helper to create MCPStatus struct value
static Value CreateMCPStatus(bool success, bool running, const string &message, const string &transport = "",
                             const string &listen = "", int port = 0, bool background = false,
                             uint64_t requests_received = 0, uint64_t responses_sent = 0,
                             uint64_t errors_returned = 0) {
	child_list_t<Value> values;
	values.push_back({"success", Value::BOOLEAN(success)});
	values.push_back({"running", Value::BOOLEAN(running)});
	values.push_back({"message", Value(message)});
	values.push_back({"transport", Value(transport)});
	values.push_back({"listen", Value(listen)});
	values.push_back({"port", Value::INTEGER(port)});
	values.push_back({"background", Value::BOOLEAN(background)});
	values.push_back({"requests_received", Value::UBIGINT(requests_received)});
	values.push_back({"responses_sent", Value::UBIGINT(responses_sent)});
	values.push_back({"errors_returned", Value::UBIGINT(errors_returned)});
	return Value::STRUCT(values);
}

// Message for a StartServer() that returned false. A queued tool or resource
// that could not be applied is named here rather than logged and forgotten --
// otherwise the caller sees a start that simply did not happen, with no reason.
static string StartFailureMessage(const vector<RegistrationFailure> &failures) {
	string detail = DescribeRegistrationFailures(failures);
	if (detail.empty()) {
		return "Failed to start MCP server";
	}
	return "MCP server not started: " + detail;
}

// Core implementation for starting MCP server - returns MCPStatus struct
//! True only for a literal IPv4 address in 127.0.0.0/8. A name that merely starts with
//! "127." (such as 127.example.com) can resolve to any address, so it is not loopback.
static bool IsLoopbackIPv4(const string &addr) {
	auto parts = StringUtil::Split(addr, '.');
	if (parts.size() != 4 || std::count(addr.begin(), addr.end(), '.') != 3) {
		return false;
	}
	for (idx_t i = 0; i < parts.size(); i++) {
		const auto &part = parts[i];
		if (part.empty() || part.size() > 3 ||
		    !std::all_of(part.begin(), part.end(), [](char c) { return c >= '0' && c <= '9'; })) {
			return false;
		}
		if (std::stoi(part) > 255) {
			return false;
		}
	}
	return std::stoi(parts[0]) == 127;
}

static Value MCPServerStartCore(ClientContext &context, const string &transport, const string &bind_address, int port,
                                const string &config_json) {
	RequireNotReadOnlyTool(context, "mcp_server_start");
	try {
		auto &db_instance = DatabaseInstance::GetDatabase(context);

		// Check if serving is disabled
		auto &security = MCPInstanceState::Get(db_instance).security;
		if (security.IsServingDisabled()) {
			return CreateMCPStatus(false, false, "MCP server functionality is disabled (mcp_disable_serving=true)");
		}

		// Check if server is already running
		auto &server_manager = MCPInstanceState::Get(db_instance).server_manager;
		if (server_manager.IsServerRunning()) {
			return CreateMCPStatus(false, true, "MCP server is already running. Stop it first with mcp_server_stop()",
			                       transport, bind_address, port, true);
		}

		// Create server configuration
		MCPServerConfig server_config;
		server_config.transport = transport;
		server_config.bind_address = bind_address;
		server_config.port = port;
		server_config.db_instance = &db_instance;

		// Parse config_json for additional settings
		if (!config_json.empty() && config_json != "{}") {
			yyjson_doc *doc = JSONUtils::Parse(config_json);
			DocGuard doc_guard {doc};
			yyjson_val *root = yyjson_doc_get_root(doc);
			if (root && yyjson_is_obj(root)) {
				// Parse max_requests
				server_config.max_requests = static_cast<uint32_t>(JSONUtils::GetInt(root, "max_requests", 0));

				// Parse query_timeout_ms (#104). Validated rather than defaulted: a
				// mistyped value silently becoming 0 would mean "no limit".
				yyjson_val *timeout_val = yyjson_obj_get(root, "query_timeout_ms");
				if (timeout_val) {
					if (!yyjson_is_uint(timeout_val) || yyjson_get_uint(timeout_val) > UINT32_MAX) {
						throw InvalidInputException("query_timeout_ms must be a non-negative integer (milliseconds)");
					}
					server_config.query_timeout_ms = static_cast<uint32_t>(yyjson_get_uint(timeout_val));
				}

				// Blanket built-in tool switch (issue #75). This is an alias over the
				// individual enable_*_tool flags below, for the common "publish a
				// curated tool and nothing else" case.
				//
				//   false -> every built-in tool off
				//   true  -> the DEFAULT built-in set, which deliberately does NOT
				//            include `execute`: it runs DDL/DML and stays opt-in, so
				//            a convenience flag must never switch it on.
				//
				// Applied BEFORE the individual flags so that an explicitly written
				// enable_*_tool key always wins over the blanket one, regardless of
				// where the two sit in the JSON object. Order-independence matters:
				// JSON object key order is not meaningful and must not change config.
				yyjson_val *builtin_tools_val = yyjson_obj_get(root, "builtin_tools");
				if (builtin_tools_val && yyjson_is_bool(builtin_tools_val)) {
					const bool builtin_tools = yyjson_get_bool(builtin_tools_val);
					server_config.enable_query_tool = builtin_tools;
					server_config.enable_describe_tool = builtin_tools;
					server_config.enable_export_tool = builtin_tools;
					server_config.enable_list_tables_tool = builtin_tools;
					server_config.enable_database_info_tool = builtin_tools;
					// Not `builtin_tools`: `execute` is not part of the default set.
					server_config.enable_execute_tool = false;
				}

				// Parse tool enable/disable flags
				yyjson_val *val = yyjson_obj_get(root, "enable_query_tool");
				if (val && yyjson_is_bool(val)) {
					server_config.enable_query_tool = yyjson_get_bool(val);
				}
				val = yyjson_obj_get(root, "enable_describe_tool");
				if (val && yyjson_is_bool(val)) {
					server_config.enable_describe_tool = yyjson_get_bool(val);
				}
				val = yyjson_obj_get(root, "enable_export_tool");
				if (val && yyjson_is_bool(val)) {
					server_config.enable_export_tool = yyjson_get_bool(val);
				}
				val = yyjson_obj_get(root, "export_allow_file_output");
				if (val && yyjson_is_bool(val)) {
					server_config.export_allow_file_output = yyjson_get_bool(val);
				}
				val = yyjson_obj_get(root, "enable_list_tables_tool");
				if (val && yyjson_is_bool(val)) {
					server_config.enable_list_tables_tool = yyjson_get_bool(val);
				}
				val = yyjson_obj_get(root, "enable_database_info_tool");
				if (val && yyjson_is_bool(val)) {
					server_config.enable_database_info_tool = yyjson_get_bool(val);
				}
				val = yyjson_obj_get(root, "enable_execute_tool");
				if (val && yyjson_is_bool(val)) {
					server_config.enable_execute_tool = yyjson_get_bool(val);
				}
				// Execute tool granular DDL subcategory flags
				val = yyjson_obj_get(root, "execute_allow_ddl");
				if (val && yyjson_is_bool(val)) {
					server_config.execute_allow_ddl = yyjson_get_bool(val);
				}
				val = yyjson_obj_get(root, "execute_allow_dml");
				if (val && yyjson_is_bool(val)) {
					server_config.execute_allow_dml = yyjson_get_bool(val);
				}
				val = yyjson_obj_get(root, "execute_allow_load");
				if (val && yyjson_is_bool(val)) {
					server_config.execute_allow_load = yyjson_get_bool(val);
				}
				val = yyjson_obj_get(root, "execute_allow_attach");
				if (val && yyjson_is_bool(val)) {
					server_config.execute_allow_attach = yyjson_get_bool(val);
				}
				val = yyjson_obj_get(root, "execute_allow_set");
				if (val && yyjson_is_bool(val)) {
					server_config.execute_allow_set = yyjson_get_bool(val);
				}
				val = yyjson_obj_get(root, "background");
				if (val && yyjson_is_bool(val)) {
					server_config.background = yyjson_get_bool(val);
				}

				// Parse authentication configuration
				val = yyjson_obj_get(root, "require_auth");
				if (val && yyjson_is_bool(val)) {
					server_config.require_auth = yyjson_get_bool(val);
				}

				// Parse direct request gating
				val = yyjson_obj_get(root, "allow_direct_requests");
				if (val && yyjson_is_bool(val)) {
					server_config.allow_direct_requests = yyjson_get_bool(val);
					server_config.allow_direct_requests_explicit = true;
				}

				// Parse CORS configuration
				server_config.cors_origins = JSONUtils::GetString(root, "cors_origins", "");
				// Fail closed: a typo must not silently become a weaker policy
				server_config.origin_policy = JSONUtils::GetString(root, "origin_policy", "reject");
				if (server_config.origin_policy != "reject" && server_config.origin_policy != "loopback" &&
				    server_config.origin_policy != "allow") {
					throw InvalidInputException("origin_policy must be 'reject', 'loopback' or 'allow', got '%s'",
					                            server_config.origin_policy);
				}

				// Parse health endpoint configuration
				val = yyjson_obj_get(root, "enable_health_endpoint");
				if (val && yyjson_is_bool(val)) {
					server_config.enable_health_endpoint = yyjson_get_bool(val);
				}
				val = yyjson_obj_get(root, "auth_health_endpoint");
				if (val && yyjson_is_bool(val)) {
					server_config.auth_health_endpoint = yyjson_get_bool(val);
				}

				// Parse HTTP-specific configuration
				server_config.auth_token = JSONUtils::GetString(root, "auth_token", "");
				// "Bearer " prefix (7 bytes) + token must fit in the 256-byte
				// constant-time comparison buffer used by ConstantTimeEquals.
				if (server_config.auth_token.size() > 249) {
					throw InvalidInputException("auth_token exceeds maximum length of 249 characters");
				}
				server_config.ssl_cert_path = JSONUtils::GetString(root, "ssl_cert_path", "");
				server_config.ssl_key_path = JSONUtils::GetString(root, "ssl_key_path", "");

				// Parse query allowlist/denylist (JSON arrays of strings)
				val = yyjson_obj_get(root, "allowed_queries");
				if (val && yyjson_is_arr(val)) {
					size_t arr_idx, arr_max;
					yyjson_val *arr_val;
					yyjson_arr_foreach(val, arr_idx, arr_max, arr_val) {
						if (yyjson_is_str(arr_val)) {
							server_config.allowed_queries.push_back(yyjson_get_str(arr_val));
						}
					}
				}
				val = yyjson_obj_get(root, "denied_queries");
				if (val && yyjson_is_arr(val)) {
					size_t arr_idx, arr_max;
					yyjson_val *arr_val;
					yyjson_arr_foreach(val, arr_idx, arr_max, arr_val) {
						if (yyjson_is_str(arr_val)) {
							server_config.denied_queries.push_back(yyjson_get_str(arr_val));
						}
					}
				}

				// Function policy of the query, describe and export tools. Fail closed: a typo must not
				// silently become the weaker policy, and a malformed list must not become an empty one.
				server_config.query_function_policy = JSONUtils::GetString(root, "query_function_policy", "denylist");
				if (server_config.query_function_policy != "denylist" &&
				    server_config.query_function_policy != "allowlist") {
					throw InvalidInputException("query_function_policy must be 'denylist' or 'allowlist', got '%s'",
					                            server_config.query_function_policy);
				}
				val = yyjson_obj_get(root, "query_allow_functions");
				if (val) {
					if (!yyjson_is_arr(val)) {
						throw InvalidInputException("query_allow_functions must be an array of function names");
					}
					size_t fn_idx, fn_max;
					yyjson_val *fn_val;
					yyjson_arr_foreach(val, fn_idx, fn_max, fn_val) {
						if (!yyjson_is_str(fn_val)) {
							throw InvalidInputException("query_allow_functions must be an array of function names");
						}
						server_config.query_allow_functions.push_back(StringUtil::Lower(yyjson_get_str(fn_val)));
					}
				}

				// Parse default result format
				server_config.default_result_format = JSONUtils::GetString(root, "default_result_format", "json");
			}
		}

		// Handle different transport types
		if (transport == "memory") {
			// Memory transport is always background mode (for testing with mcp_server_send_request)
			// The server doesn't do I/O - it just waits for requests via ProcessRequest()
			server_config.background = true;
			vector<RegistrationFailure> reg_failures;
			if (server_manager.StartServer(server_config, &reg_failures)) {
				return CreateMCPStatus(true, true, "MCP server started on memory transport (background mode)",
				                       transport, bind_address, port, true);
			} else {
				return CreateMCPStatus(false, false, StartFailureMessage(reg_failures), transport, bind_address, port,
				                       true);
			}
		}
#ifdef __EMSCRIPTEN__
		else if (transport == "webmcp") {
			// WebMCP transport: register tools with navigator.modelContext (WASM only)
			server_config.background = true;
			vector<RegistrationFailure> reg_failures;
			if (server_manager.StartServer(server_config, &reg_failures)) {
				return CreateMCPStatus(true, true,
				                       "MCP server started on WebMCP transport (browser navigator.modelContext)",
				                       transport, bind_address, port, true);
			} else if (!reg_failures.empty()) {
				return CreateMCPStatus(false, false, StartFailureMessage(reg_failures), transport, bind_address, port,
				                       true);
			} else {
				return CreateMCPStatus(false, false,
				                       "Failed to start MCP server on WebMCP transport. "
				                       "Is navigator.modelContext available?",
				                       transport, bind_address, port, true);
			}
		}
#endif // __EMSCRIPTEN__
#ifndef __EMSCRIPTEN__
		else if (transport == "stdio") {
			if (server_config.background) {
				// Background mode: use server manager (non-blocking, starts thread)
				vector<RegistrationFailure> reg_failures;
				if (server_manager.StartServer(server_config, &reg_failures)) {
					return CreateMCPStatus(true, true, "MCP server started on stdio (background mode)", transport,
					                       bind_address, port, true);
				} else {
					return CreateMCPStatus(false, false, StartFailureMessage(reg_failures), transport, bind_address,
					                       port, true);
				}
			} else {
				// Foreground mode (default): handle connection directly without background thread
				MCPServer server(server_config);
				if (!server.StartForeground()) {
					return CreateMCPStatus(false, false, "Failed to initialize MCP server", transport, bind_address,
					                       port, false);
				}
				// Apply any pending tool/resource registrations from server_manager
				vector<RegistrationFailure> reg_failures;
				if (!server_manager.ApplyPendingRegistrationsTo(&server, &reg_failures)) {
					server.Stop();
					return CreateMCPStatus(false, false, StartFailureMessage(reg_failures), transport, bind_address,
					                       port, false);
				}
				try {
					server.RunMainLoop(); // Blocks until max_requests or shutdown
					return CreateMCPStatus(true, false, "MCP server completed", transport, bind_address, port, false,
					                       server.GetRequestsReceived(), server.GetResponsesSent(),
					                       server.GetErrorsReturned());
				} catch (const std::exception &e) {
					return CreateMCPStatus(false, false, string(e.what()), transport, bind_address, port, false,
					                       server.GetRequestsReceived(), server.GetResponsesSent(),
					                       server.GetErrorsReturned());
				}
			}
		} else if (transport == "http" || transport == "https") {
			// Fail-closed: refuse to expose the tool surface on a non-loopback interface
			// unless an auth token is configured. This prevents an accidental
			// bind_address='0.0.0.0' from serving the tool surface to the network with
			// no authentication. Loopback binds (localhost/127.x/::1) remain allowed.
			{
				string addr = StringUtil::Lower(bind_address);
				bool is_loopback = (addr == "localhost" || addr == "::1" || addr == "[::1]" || IsLoopbackIPv4(addr));
				if (!is_loopback && TokenIsBlank(server_config.auth_token)) {
					return CreateMCPStatus(false, false,
					                       "Refusing to start MCP server: bind_address '" + bind_address +
					                           "' is not loopback and no auth_token is set. Set an auth_token (and "
					                           "require_auth) or bind to localhost.",
					                       transport, bind_address, port, false);
				}
			}
			// require_auth is enforced by comparing the request's bearer token with
			// auth_token (HTTPServerTransport). With no token that comparison never runs,
			// so the flag would promise a gate that does not exist: refuse to start.
			if (server_config.require_auth && TokenIsBlank(server_config.auth_token)) {
				return CreateMCPStatus(false, false,
				                       "Refusing to start MCP server: require_auth is true but no auth_token is set. "
				                       "Set an auth_token, or leave require_auth off for a loopback-only server.",
				                       transport, bind_address, port, false);
			}
			// HTTP/HTTPS transport
			if (server_config.background) {
				// Background mode: use server manager (non-blocking, starts thread)
				vector<RegistrationFailure> reg_failures;
				if (server_manager.StartServer(server_config, &reg_failures)) {
					return CreateMCPStatus(true, true, "MCP server started on " + transport + " (background mode)",
					                       transport, bind_address, port, true);
				} else {
					return CreateMCPStatus(false, false, StartFailureMessage(reg_failures), transport, bind_address,
					                       port, true);
				}
			} else {
				// Foreground mode: handle HTTP in calling thread (blocking)
				MCPServer server(server_config);
				if (!server.StartForeground()) {
					return CreateMCPStatus(false, false, "Failed to initialize MCP server", transport, bind_address,
					                       port, false);
				}
				// Apply any pending tool/resource registrations from server_manager
				vector<RegistrationFailure> reg_failures;
				if (!server_manager.ApplyPendingRegistrationsTo(&server, &reg_failures)) {
					server.Stop();
					return CreateMCPStatus(false, false, StartFailureMessage(reg_failures), transport, bind_address,
					                       port, false);
				}
				try {
					server.RunHTTPLoop(); // Blocks until Stop() is called or server shuts down
					return CreateMCPStatus(true, false, "MCP server completed", transport, bind_address, port, false,
					                       server.GetRequestsReceived(), server.GetResponsesSent(),
					                       server.GetErrorsReturned());
				} catch (const std::exception &e) {
					return CreateMCPStatus(false, false, string(e.what()), transport, bind_address, port, false,
					                       server.GetRequestsReceived(), server.GetResponsesSent(),
					                       server.GetErrorsReturned());
				}
			}
		}
#endif // !__EMSCRIPTEN__
		else {
			// Unknown transport (or non-memory transport in WASM)
#ifdef __EMSCRIPTEN__
			return CreateMCPStatus(false, false, "Only 'memory' and 'webmcp' transports are available in WASM",
			                       transport, bind_address, port, false);
#else
			// For other transports (TCP/WebSocket), use background thread
			vector<RegistrationFailure> reg_failures;
			if (server_manager.StartServer(server_config, &reg_failures)) {
				return CreateMCPStatus(true, true, "MCP server started on " + transport, transport, bind_address, port,
				                       true);
			} else {
				return CreateMCPStatus(false, false, StartFailureMessage(reg_failures), transport, bind_address, port,
				                       true);
			}
#endif
		}

	} catch (const std::exception &e) {
		return CreateMCPStatus(false, false, string(e.what()), transport, bind_address, port, false);
	}
}

// Helper: create a minimal MCPStatus struct for config mode (suppressed output)
static Value CreateConfigModeStatus() {
	return CreateMCPStatus(true, false, "");
}

// Start MCP server with just transport (simplest form for stdio)
static void MCPServerStartSimpleFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &transport_vector = args.data[0];
	auto &context = state.GetContext();
	bool suppress = MCPInstanceState::Get(DatabaseInstance::GetDatabase(context)).config.config_mode;

	for (idx_t i = 0; i < args.size(); i++) {
		string transport = transport_vector.GetValue(i).IsNull() ? "stdio" : transport_vector.GetValue(i).ToString();
		Value status = MCPServerStartCore(context, transport, "localhost", 0, "{}");
		result.SetValue(i, suppress ? CreateConfigModeStatus() : status);
	}
}

// Start MCP server with transport and config JSON
static void MCPServerStartConfigFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &transport_vector = args.data[0];
	auto &config_json_vector = args.data[1];
	auto &context = state.GetContext();
	bool suppress = MCPInstanceState::Get(DatabaseInstance::GetDatabase(context)).config.config_mode;

	for (idx_t i = 0; i < args.size(); i++) {
		string transport = transport_vector.GetValue(i).IsNull() ? "stdio" : transport_vector.GetValue(i).ToString();
		string config_json = config_json_vector.GetValue(i).IsNull() ? "{}" : config_json_vector.GetValue(i).ToString();
		Value status = MCPServerStartCore(context, transport, "localhost", 0, config_json);
		result.SetValue(i, suppress ? CreateConfigModeStatus() : status);
	}
}

// Start MCP server with full configuration (transport, bind_address, port, config_json)
static void MCPServerStartFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &transport_vector = args.data[0];
	auto &bind_address_vector = args.data[1];
	auto &port_vector = args.data[2];
	auto &config_json_vector = args.data[3];
	auto &context = state.GetContext();
	bool suppress = MCPInstanceState::Get(DatabaseInstance::GetDatabase(context)).config.config_mode;

	for (idx_t i = 0; i < args.size(); i++) {
		string transport = transport_vector.GetValue(i).IsNull() ? "stdio" : transport_vector.GetValue(i).ToString();
		string bind_address =
		    bind_address_vector.GetValue(i).IsNull() ? "localhost" : bind_address_vector.GetValue(i).ToString();
		int port = port_vector.GetValue(i).IsNull() ? 8080 : port_vector.GetValue(i).GetValue<int32_t>();
		string config_json = config_json_vector.GetValue(i).IsNull() ? "{}" : config_json_vector.GetValue(i).ToString();
		Value status = MCPServerStartCore(context, transport, bind_address, port, config_json);
		result.SetValue(i, suppress ? CreateConfigModeStatus() : status);
	}
}

// Core implementation for stopping MCP server
static Value MCPServerStopCore(DatabaseInstance &db, bool force) {
	try {
		auto &server_manager = MCPInstanceState::Get(db).server_manager;

		bool was_running = server_manager.IsServerRunning();
		if (was_running) {
			server_manager.StopServer();
		}

		if (force) {
			return CreateMCPStatus(true, false, "MCP server state cleared (forced)");
		} else {
			if (was_running) {
				return CreateMCPStatus(true, false, "MCP server stopped");
			} else {
				return CreateMCPStatus(false, false, "MCP server is not running");
			}
		}
	} catch (const std::exception &e) {
		return CreateMCPStatus(false, false, string(e.what()));
	}
}

// Stop MCP server (no parameters - returns error if not running)
static void MCPServerStopFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RequireNotReadOnlyTool(state.GetContext(), "mcp_server_stop");
	auto &db = DatabaseInstance::GetDatabase(state.GetContext());
	bool suppress = MCPInstanceState::Get(db).config.config_mode;
	for (idx_t i = 0; i < args.size(); i++) {
		Value status = MCPServerStopCore(db, false);
		result.SetValue(i, suppress ? CreateConfigModeStatus() : status);
	}
}

// Stop MCP server with force option - always succeeds, ensures clean state
static void MCPServerStopForceFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RequireNotReadOnlyTool(state.GetContext(), "mcp_server_stop");
	auto &force_vector = args.data[0];
	auto &db = DatabaseInstance::GetDatabase(state.GetContext());
	bool suppress = MCPInstanceState::Get(db).config.config_mode;

	for (idx_t i = 0; i < args.size(); i++) {
		bool force = force_vector.GetValue(i).IsNull() ? false : force_vector.GetValue(i).GetValue<bool>();
		Value status = MCPServerStopCore(db, force);
		result.SetValue(i, suppress ? CreateConfigModeStatus() : status);
	}
}

// Get MCP server status
static void MCPServerStatusFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	// Called from tool SQL on the memory transport it takes manager_mutex a second time (the
	// request already holds it) and never returns. Refuse it in the read-only tools.
	RequireNotReadOnlyTool(state.GetContext(), "mcp_server_status");
	auto &server_manager = MCPInstanceState::Get(state.GetContext()).server_manager;

	for (idx_t i = 0; i < args.size(); i++) {
		try {
			auto stats = server_manager.GetServerStats();
			if (!stats.running) {
				result.SetValue(i, CreateMCPStatus(true, false, "Server is stopped"));
				continue;
			}

			result.SetValue(i, CreateMCPStatus(true, true, stats.status, "", "", 0, true, stats.requests_received,
			                                   stats.responses_sent, stats.errors_returned));

		} catch (const std::exception &e) {
			result.SetValue(i, CreateMCPStatus(false, false, string(e.what())));
		}
	}
}

// Test MCP server protocol handling (for unit testing)
// Takes a JSON-RPC request string, processes it through the MCP server, returns response JSON
// A -32603 JSON-RPC error carrying the exception's plain reason (#114). Built through
// MCPMessage so the reason is escaped: DuckDB's what() is itself JSON, and splicing it
// into a hand-written string produced invalid JSON.
static string InternalErrorJSON(const string &prefix, const std::exception &e) {
	try {
		return MCPMessage::CreateError(MCPErrorCodes::INTERNAL_ERROR, prefix + ErrorData(e).RawMessage(), Value())
		    .ToJSON();
	} catch (...) {
		return R"({"jsonrpc":"2.0","error":{"code":-32603,"message":"Internal error"},"id":null})";
	}
}

static void MCPServerTestFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RequireNotReadOnlyTool(state.GetContext(), "mcp_server_test");
	auto &request_vector = args.data[0];

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);

	for (idx_t i = 0; i < args.size(); i++) {
		try {
			// Get database instance from state
			auto &context = state.GetContext();
			auto &db_instance = DatabaseInstance::GetDatabase(context);

			// Parse the JSON-RPC request
			string request_json = request_vector.GetValue(i).ToString();
			MCPMessage request = MCPMessage::FromJSON(request_json);

			// Create a server with default config
			MCPServerConfig server_config;
			server_config.transport = "stdio";
			server_config.db_instance = &db_instance;

			MCPServer server(server_config);
			if (!server.StartForeground()) {
				result_data[i] = StringVector::AddString(
				    result,
				    R"({"jsonrpc":"2.0","error":{"code":-32603,"message":"Failed to initialize server"},"id":null})");
				continue;
			}

			// Process the request directly (no transport needed)
			MCPMessage response = server.ProcessRequest(request);

			// Return the response as JSON
			try {
				string json_response = response.ToJSON();
				result_data[i] = StringVector::AddString(result, json_response);
			} catch (const std::exception &e) {
				result_data[i] = StringVector::AddString(result, InternalErrorJSON("ToJSON failed: ", e));
			}

		} catch (const std::exception &e) {
			// Return a JSON-RPC error response
			result_data[i] = StringVector::AddString(result, InternalErrorJSON("", e));
		}
	}
}

// Send MCP request to running server
// mcp_server_send_request(request_json) - requires a server to be running via mcp_server_start
static void MCPServerSendRequestFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RequireNotReadOnlyTool(state.GetContext(), "mcp_server_send_request");
	auto &request_vector = args.data[0];

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);
	auto &server_manager = MCPInstanceState::Get(state.GetContext()).server_manager;

	for (idx_t i = 0; i < args.size(); i++) {
		try {
			// Check if a server is running
			if (!server_manager.IsServerRunning()) {
				result_data[i] = StringVector::AddString(
				    result,
				    R"json({"jsonrpc":"2.0","error":{"code":-32603,"message":"No MCP server running. Start one with mcp_server_start('memory')"},"id":null})json");
				continue;
			}

			// Check if direct requests are allowed (auto-disabled when require_auth=true)
			if (!server_manager.AllowsDirectRequests()) {
				result_data[i] = StringVector::AddString(
				    result,
				    R"json({"jsonrpc":"2.0","error":{"code":-32001,"message":"Direct requests are disabled. When require_auth is enabled, mcp_server_send_request is auto-disabled to prevent auth bypass. Set allow_direct_requests=true to override."},"id":null})json");
				continue;
			}

			// Parse the JSON-RPC request
			string request_json = request_vector.GetValue(i).ToString();
			MCPMessage request = MCPMessage::FromJSON(request_json);

			// Route to running server
			NestedToolCall nested_call; // thread-pool changes are refused in here (#113)
			MCPMessage response = server_manager.SendRequest(request);
			try {
				string json_response = response.ToJSON();
				result_data[i] = StringVector::AddString(result, json_response);
			} catch (const std::exception &e) {
				result_data[i] = StringVector::AddString(result, InternalErrorJSON("ToJSON failed: ", e));
			}

		} catch (const std::exception &e) {
			result_data[i] = StringVector::AddString(result, InternalErrorJSON("", e));
		}
	}
}

// Core implementation for publishing table as MCP resource
static string MCPPublishTableCore(ClientContext &context, const string &table_name, const string &resource_uri_in,
                                  const string &format_in) {
	string format = format_in.empty() ? "json" : format_in;
	// The default URI carries the extension of the published format (issue #100).
	string resource_uri = resource_uri_in.empty() ? MCPPathParser::WithExtension("data://tables/" + table_name,
	                                                                             ResultFormatter::GetMimeType(format))
	                                              : resource_uri_in;

	if (!ResultFormatter::IsFormatSupported(format)) {
		return "ERROR: Unsupported format '" + format +
		       "'. Supported formats: " + ResultFormatter::GetSupportedFormatsList();
	}

	auto &db_instance = DatabaseInstance::GetDatabase(context);

	// Validate table exists before publishing
	try {
		Connection conn(db_instance);
		string quoted_table = KeywordHelper::WriteOptionallyQuoted(table_name);
		auto check_result = conn.Query("SELECT 1 FROM " + quoted_table + " LIMIT 0");
		if (check_result->HasError()) {
			return "ERROR: Table '" + table_name + "' not found";
		}
	} catch (const std::exception &) {
		return "ERROR: Table '" + table_name + "' not found";
	}

	auto &server_manager = MCPInstanceState::Get(db_instance).server_manager;

	if (!server_manager.IsServerRunning()) {
		PendingResourceRegistration reg;
		reg.uri = resource_uri;
		reg.type = "table";
		reg.source = table_name;
		reg.format = format;
		reg.mime_type = "";
		reg.description = "";
		reg.refresh_seconds = 0;
		reg.db_instance = &db_instance;
		server_manager.QueueResourceRegistration(std::move(reg));
		return "QUEUED: Table '" + table_name + "' will be published as resource '" + resource_uri +
		       "' when server starts";
	}

	auto provider = make_shared_ptr<TableResourceProvider>(table_name, format, db_instance);
	if (server_manager.PublishResource(resource_uri, std::move(provider))) {
		return "SUCCESS: Published table '" + table_name + "' as resource '" + resource_uri + "' in " + format +
		       " format";
	} else {
		return "ERROR: Failed to publish table";
	}
}

// Publish table as MCP resource
static void MCPPublishTableFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RequireNotReadOnlyTool(state.GetContext(), "mcp_publish_table");
	auto &table_vector = args.data[0];
	auto &uri_vector = args.data[1];
	auto &format_vector = args.data[2];
	bool suppress = MCPInstanceState::Get(state.GetContext()).config.config_mode;

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);

	for (idx_t i = 0; i < args.size(); i++) {
		try {
			string table_name = table_vector.GetValue(i).ToString();
			string resource_uri = uri_vector.GetValue(i).IsNull() ? "" : uri_vector.GetValue(i).ToString();
			string format = format_vector.GetValue(i).IsNull() ? "" : format_vector.GetValue(i).ToString();
			string msg = MCPPublishTableCore(state.GetContext(), table_name, resource_uri, format);
			result_data[i] = StringVector::AddString(result, suppress ? "" : msg);
		} catch (const std::exception &e) {
			result_data[i] = StringVector::AddString(result, suppress ? "" : "ERROR: " + string(e.what()));
		}
	}
}

// Core implementation for publishing query as MCP resource
static string MCPPublishQueryCore(ClientContext &context, const string &query, const string &resource_uri,
                                  const string &format_in, uint32_t refresh_seconds) {
	string format = format_in.empty() ? "json" : format_in;

	if (!ResultFormatter::IsFormatSupported(format)) {
		return "ERROR: Unsupported format '" + format +
		       "'. Supported formats: " + ResultFormatter::GetSupportedFormatsList();
	}

	auto &db_instance = DatabaseInstance::GetDatabase(context);
	auto &server_manager = MCPInstanceState::Get(db_instance).server_manager;

	if (!server_manager.IsServerRunning()) {
		PendingResourceRegistration reg;
		reg.uri = resource_uri;
		reg.type = "query";
		reg.source = query;
		reg.format = format;
		reg.mime_type = "";
		reg.description = "";
		reg.refresh_seconds = refresh_seconds;
		reg.db_instance = &db_instance;
		server_manager.QueueResourceRegistration(std::move(reg));
		string refresh_info = refresh_seconds > 0 ? " (refresh every " + std::to_string(refresh_seconds) + "s)" : "";
		return "QUEUED: Query will be published as resource '" + resource_uri + "' when server starts" + refresh_info;
	}

	auto provider = make_shared_ptr<QueryResourceProvider>(query, format, db_instance, refresh_seconds);
	if (server_manager.PublishResource(resource_uri, std::move(provider))) {
		string refresh_info =
		    refresh_seconds > 0 ? " (refresh every " + std::to_string(refresh_seconds) + "s)" : " (no refresh)";
		return "SUCCESS: Published query as resource '" + resource_uri + "' in " + format + " format" + refresh_info;
	} else {
		return "ERROR: Failed to publish query";
	}
}

// Publish query as MCP resource
static void MCPPublishQueryFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RequireNotReadOnlyTool(state.GetContext(), "mcp_publish_query");
	auto &query_vector = args.data[0];
	auto &uri_vector = args.data[1];
	auto &format_vector = args.data[2];
	auto &refresh_vector = args.data[3];
	bool suppress = MCPInstanceState::Get(state.GetContext()).config.config_mode;

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);

	for (idx_t i = 0; i < args.size(); i++) {
		try {
			string query = query_vector.GetValue(i).ToString();
			string resource_uri = uri_vector.GetValue(i).ToString();
			string format = format_vector.GetValue(i).IsNull() ? "" : format_vector.GetValue(i).ToString();
			uint32_t refresh_seconds =
			    refresh_vector.GetValue(i).IsNull() ? 0 : refresh_vector.GetValue(i).GetValue<uint32_t>();
			string msg = MCPPublishQueryCore(state.GetContext(), query, resource_uri, format, refresh_seconds);
			result_data[i] = StringVector::AddString(result, suppress ? "" : msg);
		} catch (const std::exception &e) {
			result_data[i] = StringVector::AddString(result, suppress ? "" : "ERROR: " + string(e.what()));
		}
	}
}

// Core implementation for publishing static content as MCP resource
static string MCPPublishResourceCore(DatabaseInstance &db, const string &resource_uri, const string &content,
                                     const string &mime_type_in, const string &description) {
	string mime_type = mime_type_in.empty() ? "text/plain" : mime_type_in;

	auto &server_manager = MCPInstanceState::Get(db).server_manager;

	if (!server_manager.IsServerRunning()) {
		PendingResourceRegistration reg;
		reg.uri = resource_uri;
		reg.type = "resource";
		reg.source = content;
		reg.format = "";
		reg.mime_type = mime_type;
		reg.description = description;
		reg.refresh_seconds = 0;
		reg.db_instance = nullptr;
		server_manager.QueueResourceRegistration(std::move(reg));
		return "QUEUED: Resource '" + resource_uri + "' will be published when server starts";
	}

	auto provider = make_shared_ptr<StaticResourceProvider>(content, mime_type, description);
	if (server_manager.PublishResource(resource_uri, std::move(provider))) {
		return "SUCCESS: Published resource '" + resource_uri + "' (" + mime_type + ")";
	} else {
		return "ERROR: Failed to publish resource";
	}
}

// Publish static content as MCP resource
// mcp_publish_resource(uri, content, mime_type, description)
static void MCPPublishResourceFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RequireNotReadOnlyTool(state.GetContext(), "mcp_publish_resource");
	auto &uri_vector = args.data[0];
	auto &content_vector = args.data[1];
	auto &mime_type_vector = args.data[2];
	auto &description_vector = args.data[3];
	auto &db = DatabaseInstance::GetDatabase(state.GetContext());
	bool suppress = MCPInstanceState::Get(db).config.config_mode;

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);

	for (idx_t i = 0; i < args.size(); i++) {
		try {
			string resource_uri = uri_vector.GetValue(i).ToString();
			string content = content_vector.GetValue(i).ToString();
			string mime_type = mime_type_vector.GetValue(i).IsNull() ? "" : mime_type_vector.GetValue(i).ToString();
			string description =
			    description_vector.GetValue(i).IsNull() ? "" : description_vector.GetValue(i).ToString();
			string msg = MCPPublishResourceCore(db, resource_uri, content, mime_type, description);
			result_data[i] = StringVector::AddString(result, suppress ? "" : msg);
		} catch (const std::exception &e) {
			result_data[i] = StringVector::AddString(result, suppress ? "" : "ERROR: " + string(e.what()));
		}
	}
}

// Core implementation for publishing a tool
static string MCPPublishToolCore(ClientContext &context, const string &tool_name, const string &description,
                                 const string &sql_template, const string &properties_json_in,
                                 const string &required_json_in, const string &format_in) {
	string properties_json = properties_json_in.empty() ? "{}" : properties_json_in;
	string required_json = required_json_in.empty() ? "[]" : required_json_in;
	string format = format_in.empty() ? "json" : format_in;

	if (!ResultFormatter::IsFormatSupported(format)) {
		return "ERROR: Unsupported format '" + format +
		       "'. Supported formats: " + ResultFormatter::GetSupportedFormatsList();
	}

	auto &db_instance = DatabaseInstance::GetDatabase(context);
	auto &server_manager = MCPInstanceState::Get(db_instance).server_manager;

	if (!server_manager.IsServerRunning()) {
		PendingToolRegistration reg;
		reg.name = tool_name;
		reg.description = description;
		reg.sql_template = sql_template;
		reg.properties_json = properties_json;
		reg.required_json = required_json;
		reg.format = format;
		reg.db_instance = &db_instance;
		server_manager.QueueToolRegistration(std::move(reg));
		return "QUEUED: Tool '" + tool_name + "' will be registered when server starts";
	}

	ToolInputSchema input_schema = ParseToolInputSchema(properties_json, required_json);
	auto handler =
	    make_shared_ptr<SQLToolHandler>(tool_name, description, sql_template, input_schema, db_instance, format);
	if (server_manager.RegisterTool(tool_name, std::move(handler))) {
		if (format != "json") {
			return "SUCCESS: Published tool '" + tool_name + "' with " + format + " output format";
		}
		return "SUCCESS: Published tool '" + tool_name + "'";
	} else {
		return "ERROR: Failed to publish tool";
	}
}

// Publish tool with 5 parameters (format defaults to json)
static void MCPPublishToolFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RequireNotReadOnlyTool(state.GetContext(), "mcp_publish_tool");
	auto &name_vector = args.data[0];
	auto &desc_vector = args.data[1];
	auto &sql_vector = args.data[2];
	auto &props_vector = args.data[3];
	auto &required_vector = args.data[4];
	bool suppress = MCPInstanceState::Get(state.GetContext()).config.config_mode;

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);

	for (idx_t i = 0; i < args.size(); i++) {
		try {
			string tool_name = name_vector.GetValue(i).ToString();
			string description = desc_vector.GetValue(i).ToString();
			string sql_template = sql_vector.GetValue(i).ToString();
			string properties_json = props_vector.GetValue(i).IsNull() ? "" : props_vector.GetValue(i).ToString();
			string required_json = required_vector.GetValue(i).IsNull() ? "" : required_vector.GetValue(i).ToString();
			string msg = MCPPublishToolCore(state.GetContext(), tool_name, description, sql_template, properties_json,
			                                required_json, "");
			result_data[i] = StringVector::AddString(result, suppress ? "" : msg);
		} catch (const std::exception &e) {
			result_data[i] = StringVector::AddString(result, suppress ? "" : "ERROR: " + string(e.what()));
		}
	}
}

// Publish tool with 6 parameters (includes format option)
static void MCPPublishToolWithFormatFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RequireNotReadOnlyTool(state.GetContext(), "mcp_publish_tool");
	auto &name_vector = args.data[0];
	auto &desc_vector = args.data[1];
	auto &sql_vector = args.data[2];
	auto &props_vector = args.data[3];
	auto &required_vector = args.data[4];
	auto &format_vector = args.data[5];
	bool suppress = MCPInstanceState::Get(state.GetContext()).config.config_mode;

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);

	for (idx_t i = 0; i < args.size(); i++) {
		try {
			string tool_name = name_vector.GetValue(i).ToString();
			string description = desc_vector.GetValue(i).ToString();
			string sql_template = sql_vector.GetValue(i).ToString();
			string properties_json = props_vector.GetValue(i).IsNull() ? "" : props_vector.GetValue(i).ToString();
			string required_json = required_vector.GetValue(i).IsNull() ? "" : required_vector.GetValue(i).ToString();
			string format = format_vector.GetValue(i).IsNull() ? "" : format_vector.GetValue(i).ToString();
			string msg = MCPPublishToolCore(state.GetContext(), tool_name, description, sql_template, properties_json,
			                                required_json, format);
			result_data[i] = StringVector::AddString(result, suppress ? "" : msg);
		} catch (const std::exception &e) {
			result_data[i] = StringVector::AddString(result, suppress ? "" : "ERROR: " + string(e.what()));
		}
	}
}

// Core implementation for publishing an execution tool (multi-statement)
static string MCPPublishExecutionToolCore(ClientContext &context, const string &tool_name, const string &description,
                                          const string &sql_template, const string &properties_json_in,
                                          const string &required_json_in, const string &bindings_json_in,
                                          const string &format_in) {
	string properties_json = properties_json_in.empty() ? "{}" : properties_json_in;
	string required_json = required_json_in.empty() ? "[]" : required_json_in;
	string bindings_json = bindings_json_in.empty() ? "{}" : bindings_json_in;
	string format = format_in.empty() ? "json" : format_in;

	if (!ResultFormatter::IsFormatSupported(format)) {
		return "ERROR: Unsupported format '" + format +
		       "'. Supported formats: " + ResultFormatter::GetSupportedFormatsList();
	}

	auto &db_instance = DatabaseInstance::GetDatabase(context);
	auto &server_manager = MCPInstanceState::Get(db_instance).server_manager;

	if (!server_manager.IsServerRunning()) {
		PendingToolRegistration reg;
		reg.name = tool_name;
		reg.description = description;
		reg.sql_template = sql_template;
		reg.properties_json = properties_json;
		reg.required_json = required_json;
		reg.format = format;
		reg.db_instance = &db_instance;
		reg.multi_statement = true;
		reg.bindings_json = bindings_json;
		server_manager.QueueToolRegistration(std::move(reg));
		return "QUEUED: Execution tool '" + tool_name + "' will be registered when server starts";
	}

	ToolInputSchema input_schema = ParseToolInputSchema(properties_json, required_json);
	auto handler = make_shared_ptr<ExecutionSQLToolHandler>(tool_name, description, sql_template, input_schema,
	                                                        db_instance, bindings_json, format);
	if (server_manager.RegisterTool(tool_name, std::move(handler))) {
		if (format != "json") {
			return "SUCCESS: Published execution tool '" + tool_name + "' with " + format + " output format";
		}
		return "SUCCESS: Published execution tool '" + tool_name + "'";
	} else {
		return "ERROR: Failed to publish execution tool";
	}
}

// Publish execution tool with 6 parameters (format defaults to json)
static void MCPPublishExecutionToolFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RequireNotReadOnlyTool(state.GetContext(), "mcp_publish_execution_tool");
	auto &name_vector = args.data[0];
	auto &desc_vector = args.data[1];
	auto &sql_vector = args.data[2];
	auto &props_vector = args.data[3];
	auto &required_vector = args.data[4];
	auto &bindings_vector = args.data[5];
	bool suppress = MCPInstanceState::Get(state.GetContext()).config.config_mode;

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);

	for (idx_t i = 0; i < args.size(); i++) {
		try {
			string tool_name = name_vector.GetValue(i).ToString();
			string description = desc_vector.GetValue(i).ToString();
			string sql_template = sql_vector.GetValue(i).ToString();
			string properties_json = props_vector.GetValue(i).IsNull() ? "" : props_vector.GetValue(i).ToString();
			string required_json = required_vector.GetValue(i).IsNull() ? "" : required_vector.GetValue(i).ToString();
			string bindings_json = bindings_vector.GetValue(i).IsNull() ? "" : bindings_vector.GetValue(i).ToString();
			string msg = MCPPublishExecutionToolCore(state.GetContext(), tool_name, description, sql_template,
			                                         properties_json, required_json, bindings_json, "");
			result_data[i] = StringVector::AddString(result, suppress ? "" : msg);
		} catch (const std::exception &e) {
			result_data[i] = StringVector::AddString(result, suppress ? "" : "ERROR: " + string(e.what()));
		}
	}
}

// Publish execution tool with 7 parameters (includes format option)
static void MCPPublishExecutionToolWithFormatFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RequireNotReadOnlyTool(state.GetContext(), "mcp_publish_execution_tool");
	auto &name_vector = args.data[0];
	auto &desc_vector = args.data[1];
	auto &sql_vector = args.data[2];
	auto &props_vector = args.data[3];
	auto &required_vector = args.data[4];
	auto &bindings_vector = args.data[5];
	auto &format_vector = args.data[6];
	bool suppress = MCPInstanceState::Get(state.GetContext()).config.config_mode;

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);

	for (idx_t i = 0; i < args.size(); i++) {
		try {
			string tool_name = name_vector.GetValue(i).ToString();
			string description = desc_vector.GetValue(i).ToString();
			string sql_template = sql_vector.GetValue(i).ToString();
			string properties_json = props_vector.GetValue(i).IsNull() ? "" : props_vector.GetValue(i).ToString();
			string required_json = required_vector.GetValue(i).IsNull() ? "" : required_vector.GetValue(i).ToString();
			string bindings_json = bindings_vector.GetValue(i).IsNull() ? "" : bindings_vector.GetValue(i).ToString();
			string format = format_vector.GetValue(i).IsNull() ? "" : format_vector.GetValue(i).ToString();
			string msg = MCPPublishExecutionToolCore(state.GetContext(), tool_name, description, sql_template,
			                                         properties_json, required_json, bindings_json, format);
			result_data[i] = StringVector::AddString(result, suppress ? "" : msg);
		} catch (const std::exception &e) {
			result_data[i] = StringVector::AddString(result, suppress ? "" : "ERROR: " + string(e.what()));
		}
	}
}

// MCP diagnostics function
static void MCPGetDiagnosticsFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);
	auto &result_validity = CompatGetValidityMutable(result);

	try {
		auto &logger = MCPLogger::GetInstance();

		// Create diagnostics JSON
		yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
		yyjson_mut_val *root = yyjson_mut_obj(doc);
		yyjson_mut_doc_set_root(doc, root);

		// Log level
		string level_str;
		switch (logger.GetLogLevel()) {
		case MCPLogLevel::TRACE:
			level_str = "trace";
			break;
		case MCPLogLevel::DEBUG:
			level_str = "debug";
			break;
		case MCPLogLevel::INFO:
			level_str = "info";
			break;
		case MCPLogLevel::WARN:
			level_str = "warn";
			break;
		case MCPLogLevel::ERROR:
			level_str = "error";
			break;
		case MCPLogLevel::OFF:
			level_str = "off";
			break;
		default:
			level_str = "unknown";
			break;
		}

		yyjson_mut_obj_add_str(doc, root, "log_level", level_str.c_str());
		yyjson_mut_obj_add_str(doc, root, "extension_version", DUCKDB_MCP_VERSION);
		yyjson_mut_obj_add_bool(doc, root, "logging_available", true);

		// Convert to string
		const char *json_str = yyjson_mut_write(doc, 0, nullptr);
		string json_result(json_str);
		free((void *)json_str);
		yyjson_mut_doc_free(doc);

		result_data[0] = StringVector::AddString(result, json_result);

	} catch (const std::exception &e) {
		result_data[0] = StringVector::AddString(
		    result, StringUtil::Format("{\"error\": \"Failed to get diagnostics: %s\"}", e.what()));
	}
}

// Callback functions for MCP configuration settings
#ifndef __EMSCRIPTEN__
static void SetAllowedMCPCommands(ClientContext &context, SetScope scope, Value &parameter) {
	MCPInstanceState::Get(context).security.SetAllowedCommands(parameter.ToString());
}

static void SetMCPAllowAllCommands(ClientContext &context, SetScope scope, Value &parameter) {
	MCPInstanceState::Get(context).security.SetAllowPermissive(parameter.GetValue<bool>());
}
#endif

static void SetMCPLogLevel(ClientContext &context, SetScope scope, Value &parameter) {
	auto level_str = parameter.ToString();
	MCPLogLevel level = MCPLogLevel::WARN; // default

	if (level_str == "trace" || level_str == "TRACE")
		level = MCPLogLevel::TRACE;
	else if (level_str == "debug" || level_str == "DEBUG")
		level = MCPLogLevel::DEBUG;
	else if (level_str == "info" || level_str == "INFO")
		level = MCPLogLevel::INFO;
	else if (level_str == "warn" || level_str == "WARN")
		level = MCPLogLevel::WARN;
	else if (level_str == "error" || level_str == "ERROR")
		level = MCPLogLevel::ERROR;
	else if (level_str == "off" || level_str == "OFF")
		level = MCPLogLevel::OFF;

	MCPLogger::GetInstance().SetLogLevel(level);
}

#ifndef __EMSCRIPTEN__
static void SetMCPLogFile(ClientContext &context, SetScope scope, Value &parameter) {
	MCPLogger::GetInstance().SetLogFile(parameter.ToString());
}
#endif

static void SetMCPConsoleLogging(ClientContext &context, SetScope scope, Value &parameter) {
	MCPLogger::GetInstance().EnableConsoleLogging(parameter.GetValue<bool>());
}

#ifndef __EMSCRIPTEN__
static void SetAllowedMCPUrls(ClientContext &context, SetScope scope, Value &parameter) {
	MCPInstanceState::Get(context).security.SetAllowedUrls(parameter.ToString());
}

static void SetMCPServerFile(ClientContext &context, SetScope scope, Value &parameter) {
	MCPInstanceState::Get(context).security.SetServerFile(parameter.ToString());
}

static void SetMCPLockServers(ClientContext &context, SetScope scope, Value &parameter) {
	MCPInstanceState::Get(context).security.LockServers(parameter.GetValue<bool>());
}
#endif

static void SetMCPDisableServing(ClientContext &context, SetScope scope, Value &parameter) {
	MCPInstanceState::Get(context).security.SetServingDisabled(parameter.GetValue<bool>());
}

#ifndef __EMSCRIPTEN__

// MCP-Compliant Pagination Functions

//! Shared body for the cursor-aware `mcp_list_*` overloads.
//!
//! MCP paginates `resources/list`, `tools/list` and `prompts/list` with an
//! opaque `cursor` parameter on the list method itself. These overloads used to
//! send `tools/call` for an invented tool name (`list_resources_paginated` and
//! friends) instead. No MCP server exposes those tools, so every call came back
//! a JSON-RPC error, which the catch below turned into a `{"error": ...}` value
//! -- a NULL to the `json_extract_string` in the documented paging recipe, with
//! no exception anywhere. See test/sql/mcp_list_cursor.test.
static void MCPListWithCursorFunction(DataChunk &args, ExpressionState &state, Vector &result, const char *list_method,
                                      const char *what) {
	auto &server_vector = args.data[0];
	auto &cursor_vector = args.data[1];

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);
	auto &registry = MCPInstanceState::Get(state.GetContext()).connection_registry;

	for (idx_t i = 0; i < args.size(); i++) {
		if (server_vector.GetValue(i).IsNull()) {
			result_data[i] = StringVector::AddString(result, "null");
			continue;
		}

		string server_name = server_vector.GetValue(i).ToString();
		string cursor = cursor_vector.GetValue(i).IsNull() ? "" : cursor_vector.GetValue(i).ToString();

		try {
			auto connection = registry.GetConnection(server_name);
			if (!connection) {
				throw InvalidInputException("MCP server not attached: " + server_name);
			}

			if (!connection->IsInitialized()) {
				if (!connection->Initialize()) {
					throw IOException("Failed to initialize MCP connection: " + connection->GetLastError());
				}
			}

			// An empty cursor means "give me the first page". Send no cursor at
			// all in that case -- an empty cursor is not a valid opaque token and
			// servers are entitled to reject it.
			Value params;
			if (cursor.empty()) {
				params = Value::STRUCT({});
			} else {
				params = Value("{\"cursor\": \"" + ResultFormatter::EscapeJsonString(cursor) + "\"}");
			}

			auto response = connection->SendRequest(list_method, params);

			if (response.IsError()) {
				throw IOException("MCP list " + string(what) + " failed: " + response.error.message);
			}

			// Return the raw JSON result, `nextCursor` included, so the caller can
			// feed it straight back in for the next page.
			result_data[i] = StringVector::AddString(result, response.result.ToString());

		} catch (const std::exception &e) {
			// Escaped: an error message containing a quote or a backslash would
			// otherwise emit a malformed value into a JSON-typed column.
			result_data[i] =
			    StringVector::AddString(result, "{\"error\": \"" + ResultFormatter::EscapeJsonString(e.what()) + "\"}");
		}
	}
}

// List resources with optional cursor (MCP-compliant)
static void MCPListResourcesWithCursorFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	MCPListWithCursorFunction(args, state, result, MCPMethods::RESOURCES_LIST, "resources");
}

// List tools with optional cursor (MCP-compliant)
static void MCPListToolsWithCursorFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	MCPListWithCursorFunction(args, state, result, MCPMethods::TOOLS_LIST, "tools");
}

// List prompts with optional cursor (MCP-compliant)
static void MCPListPromptsWithCursorFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	MCPListWithCursorFunction(args, state, result, MCPMethods::PROMPTS_LIST, "prompts");
}

#endif // !__EMSCRIPTEN__

// MCP Template Functions

// Core implementation for registering a prompt template
static string MCPRegisterPromptTemplateCore(DatabaseInstance &db, const string &name, const string &description,
                                            const string &template_content) {
	MCPTemplate template_def(name, description, template_content);
	auto &manager = MCPInstanceState::Get(db).template_manager;
	manager.RegisterTemplate(template_def);
	return "Template registered: " + name;
}

static void MCPRegisterPromptTemplateFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RequireNotReadOnlyTool(state.GetContext(), "mcp_register_prompt_template");
	auto &name_vector = args.data[0];
	auto &description_vector = args.data[1];
	auto &template_vector = args.data[2];
	auto &db = DatabaseInstance::GetDatabase(state.GetContext());
	bool suppress = MCPInstanceState::Get(db).config.config_mode;

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);
	auto &result_validity = CompatGetValidityMutable(result);

	for (idx_t i = 0; i < args.size(); i++) {
		if (name_vector.GetValue(i).IsNull() || description_vector.GetValue(i).IsNull() ||
		    template_vector.GetValue(i).IsNull()) {
			result_validity.SetInvalid(i);
			continue;
		}

		try {
			string msg = MCPRegisterPromptTemplateCore(db, name_vector.GetValue(i).ToString(),
			                                           description_vector.GetValue(i).ToString(),
			                                           template_vector.GetValue(i).ToString());
			result_data[i] = StringVector::AddString(result, suppress ? "" : msg);
		} catch (const std::exception &e) {
			result_data[i] = StringVector::AddString(result, suppress ? "" : "Error: " + string(e.what()));
		}
	}
}

static void MCPListPromptTemplatesFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);
	auto &result_validity = CompatGetValidityMutable(result);

	try {
		auto &manager = MCPInstanceState::Get(state.GetContext()).template_manager;
		auto templates = manager.ListTemplates();

		// Create JSON array of templates
		yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
		yyjson_mut_val *root = yyjson_mut_arr(doc);
		yyjson_mut_doc_set_root(doc, root);

		for (const auto &template_def : templates) {
			yyjson_mut_val *template_obj = yyjson_mut_obj(doc);
			yyjson_mut_obj_add_str(doc, template_obj, "name", template_def.name.c_str());
			yyjson_mut_obj_add_str(doc, template_obj, "description", template_def.description.c_str());

			// Add arguments array
			yyjson_mut_val *args_arr = yyjson_mut_arr(doc);
			for (const auto &arg : template_def.arguments) {
				yyjson_mut_val *arg_obj = yyjson_mut_obj(doc);
				yyjson_mut_obj_add_str(doc, arg_obj, "name", arg.name.c_str());
				yyjson_mut_obj_add_str(doc, arg_obj, "description", arg.description.c_str());
				yyjson_mut_obj_add_bool(doc, arg_obj, "required", arg.required);
				yyjson_mut_arr_append(args_arr, arg_obj);
			}
			yyjson_mut_obj_add_val(doc, template_obj, "arguments", args_arr);

			yyjson_mut_arr_append(root, template_obj);
		}

		const char *json = yyjson_mut_write(doc, 0, nullptr);
		result_data[0] = StringVector::AddString(result, json ? json : "[]");
		free((void *)json);

		yyjson_mut_doc_free(doc);

	} catch (const std::exception &e) {
		result_data[0] = StringVector::AddString(result, "Error: " + string(e.what()));
	}
}

static void MCPRenderPromptTemplateFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &name_vector = args.data[0];
	auto &args_vector = args.data[1];

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);
	auto &result_validity = CompatGetValidityMutable(result);
	auto &template_manager = MCPInstanceState::Get(state.GetContext()).template_manager;

	for (idx_t i = 0; i < args.size(); i++) {
		if (name_vector.GetValue(i).IsNull()) {
			result_validity.SetInvalid(i);
			continue;
		}

		string name = name_vector.GetValue(i).ToString();
		unordered_map<string, string> template_args;

		// Parse arguments JSON if provided
		if (!args_vector.GetValue(i).IsNull()) {
			string args_json = args_vector.GetValue(i).ToString();

			yyjson_doc *doc = yyjson_read(args_json.c_str(), args_json.length(), 0);
			if (doc) {
				yyjson_val *root = yyjson_doc_get_root(doc);
				if (yyjson_is_obj(root)) {
					yyjson_obj_iter iter = yyjson_obj_iter_with(root);
					yyjson_val *key, *val;
					while ((key = yyjson_obj_iter_next(&iter))) {
						val = yyjson_obj_iter_get_val(key);
						// Numbers and booleans are legitimate argument values;
						// skipping them left the variable unbound and Render()
						// substituted an optional one with the empty string.
						string arg_str;
						if (JSONUtils::ScalarAsString(val, arg_str)) {
							template_args[yyjson_get_str(key)] = arg_str;
						}
					}
				}
				yyjson_doc_free(doc);
			}
		}

		try {
			string rendered = template_manager.RenderTemplate(name, template_args);
			result_data[i] = StringVector::AddString(result, rendered);

		} catch (const std::exception &e) {
			result_data[i] = StringVector::AddString(result, "Error: " + string(e.what()));
		}
	}
}

#ifdef __EMSCRIPTEN__

// Sync WebMCP tool registrations with navigator.modelContext
// Call after publishing new tools/resources to update the browser
static void MCPWebMCPSyncFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RequireNotReadOnlyTool(state.GetContext(), "mcp_webmcp_sync");
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);
	auto &server_manager = MCPInstanceState::Get(state.GetContext()).server_manager;

	for (idx_t i = 0; i < args.size(); i++) {
		try {
			if (!server_manager.IsServerRunning()) {
				result_data[i] = StringVector::AddString(result, "ERROR: No MCP server running");
				continue;
			}

			auto *transport = GetActiveWebMCPTransport();
			if (!transport || !transport->IsActive()) {
				result_data[i] = StringVector::AddString(
				    result, "ERROR: No active WebMCP transport. Start server with mcp_server_start('webmcp')");
				continue;
			}

			transport->SyncTools();
			result_data[i] =
			    StringVector::AddString(result, "SUCCESS: WebMCP tools synced with navigator.modelContext");

		} catch (const std::exception &e) {
			result_data[i] = StringVector::AddString(result, "ERROR: " + string(e.what()));
		}
	}
}

// List WebMCP tools registered by other scripts on the page
// Requires webmcp_client.js interceptor to be loaded
static void WebMCPListPageToolsFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = CompatGetDataMutable<string_t>(result);

	for (idx_t i = 0; i < args.size(); i++) {
		try {
			string tools_json = WebMCPTransport::ListPageTools();
			result_data[i] = StringVector::AddString(result, tools_json);
		} catch (const std::exception &e) {
			result_data[i] = StringVector::AddString(result, "[]");
		}
	}
}

#endif // __EMSCRIPTEN__

// ============================================================================
// PRAGMA Function Wrappers
// These call the same Core functions as the scalar wrappers but with
// void return (PRAGMA functions produce no result set output).
// ============================================================================

// PRAGMA mcp_server_start('transport')
static void PragmaMCPServerStartSimple(ClientContext &context, const FunctionParameters &params) {
	MCPServerStartCore(context, params.values[0].ToString(), "localhost", 0, "{}");
}

// PRAGMA mcp_server_start('transport', 'config_json')
static void PragmaMCPServerStartConfig(ClientContext &context, const FunctionParameters &params) {
	MCPServerStartCore(context, params.values[0].ToString(), "localhost", 0, params.values[1].ToString());
}

// PRAGMA mcp_server_start('transport', 'bind_address', port, 'config_json')
static void PragmaMCPServerStartFull(ClientContext &context, const FunctionParameters &params) {
	MCPServerStartCore(context, params.values[0].ToString(), params.values[1].ToString(),
	                   params.values[2].GetValue<int32_t>(), params.values[3].ToString());
}

// PRAGMA mcp_server_stop()
static void PragmaMCPServerStop(ClientContext &context, const FunctionParameters &params) {
	MCPServerStopCore(DatabaseInstance::GetDatabase(context), false);
}

// PRAGMA mcp_server_stop(force)
static void PragmaMCPServerStopForce(ClientContext &context, const FunctionParameters &params) {
	MCPServerStopCore(DatabaseInstance::GetDatabase(context), params.values[0].GetValue<bool>());
}

// PRAGMA mcp_publish_tool(name, description, sql_template, properties_json, required_json)
static void PragmaMCPPublishTool(ClientContext &context, const FunctionParameters &params) {
	MCPPublishToolCore(context, params.values[0].ToString(), params.values[1].ToString(), params.values[2].ToString(),
	                   params.values[3].ToString(), params.values[4].ToString(), "");
}

// PRAGMA mcp_publish_tool(name, description, sql_template, properties_json, required_json, format)
static void PragmaMCPPublishToolWithFormat(ClientContext &context, const FunctionParameters &params) {
	MCPPublishToolCore(context, params.values[0].ToString(), params.values[1].ToString(), params.values[2].ToString(),
	                   params.values[3].ToString(), params.values[4].ToString(), params.values[5].ToString());
}

// PRAGMA mcp_publish_execution_tool(name, description, sql_template, properties_json, required_json, bindings_json)
static void PragmaMCPPublishExecutionTool(ClientContext &context, const FunctionParameters &params) {
	MCPPublishExecutionToolCore(context, params.values[0].ToString(), params.values[1].ToString(),
	                            params.values[2].ToString(), params.values[3].ToString(), params.values[4].ToString(),
	                            params.values[5].ToString(), "");
}

// PRAGMA mcp_publish_execution_tool(name, description, sql_template, properties_json, required_json, bindings_json,
// format)
static void PragmaMCPPublishExecutionToolWithFormat(ClientContext &context, const FunctionParameters &params) {
	MCPPublishExecutionToolCore(context, params.values[0].ToString(), params.values[1].ToString(),
	                            params.values[2].ToString(), params.values[3].ToString(), params.values[4].ToString(),
	                            params.values[5].ToString(), params.values[6].ToString());
}

// PRAGMA mcp_publish_table('table_name')
static void PragmaMCPPublishTableSimple(ClientContext &context, const FunctionParameters &params) {
	MCPPublishTableCore(context, params.values[0].ToString(), "", "");
}

// PRAGMA mcp_publish_table('table_name', 'uri', 'format')
static void PragmaMCPPublishTableFull(ClientContext &context, const FunctionParameters &params) {
	MCPPublishTableCore(context, params.values[0].ToString(), params.values[1].ToString(), params.values[2].ToString());
}

// PRAGMA mcp_publish_query('query', 'uri')
static void PragmaMCPPublishQuerySimple(ClientContext &context, const FunctionParameters &params) {
	MCPPublishQueryCore(context, params.values[0].ToString(), params.values[1].ToString(), "", 0);
}

// PRAGMA mcp_publish_query('query', 'uri', 'format', refresh_seconds)
static void PragmaMCPPublishQueryFull(ClientContext &context, const FunctionParameters &params) {
	MCPPublishQueryCore(context, params.values[0].ToString(), params.values[1].ToString(), params.values[2].ToString(),
	                    params.values[3].GetValue<uint32_t>());
}

// PRAGMA mcp_publish_resource('uri', 'content', 'mime_type', 'description')
static void PragmaMCPPublishResource(ClientContext &context, const FunctionParameters &params) {
	auto &db = DatabaseInstance::GetDatabase(context);
	MCPPublishResourceCore(db, params.values[0].ToString(), params.values[1].ToString(), params.values[2].ToString(),
	                       params.values[3].ToString());
}

// PRAGMA mcp_register_prompt_template('name', 'description', 'template')
static void PragmaMCPRegisterPromptTemplate(ClientContext &context, const FunctionParameters &params) {
	auto &db = DatabaseInstance::GetDatabase(context);
	MCPRegisterPromptTemplateCore(db, params.values[0].ToString(), params.values[1].ToString(),
	                              params.values[2].ToString());
}

// PRAGMA mcp_config_begin — suppress output from MCP scalar functions
static void PragmaMCPConfigBegin(ClientContext &context, const FunctionParameters &params) {
	auto &db = DatabaseInstance::GetDatabase(context);
	MCPInstanceState::Get(db).config.config_mode = true;
}

// PRAGMA mcp_config_end — re-enable output from MCP scalar functions
static void PragmaMCPConfigEnd(ClientContext &context, const FunctionParameters &params) {
	auto &db = DatabaseInstance::GetDatabase(context);
	MCPInstanceState::Get(db).config.config_mode = false;
}

//===--------------------------------------------------------------------===//
// Scalar registration gate (DuckDB v2.0 change class 13)
//===--------------------------------------------------------------------===//
//
// DuckDB v2.0 requires a scalar function that lets an EXECUTION error escape to
// declare itself fallible. One that does not gets its error rewritten:
//
//   INTERNAL Error: Scalar function "f" threw an execution error, but the
//   function is not marked as fallible - the function must call SetFallible().
//
// There is no compile signal and nothing in the API to grep for, so the only
// protection is that the decision gets made deliberately, once per function.
// That is what this gate is for: every ScalarFunction in this extension is
// registered through RegisterScalar, and RegisterScalar cannot be called without
// stating a verdict, so a new scalar function cannot be added without walking
// past the audit below.
//
// WHAT COUNTS AS AN "EXECUTION ERROR" IS NARROWER THAN IT SOUNDS, and being
// wrong about that in the conservative direction is what produced this file's
// previous blanket marking of all 32. Enforcement runs through
// Exception::IsExecutionError (duckdb/src/common/exception.cpp), which returns
// true for exactly three types:
//
//     ExceptionType::INVALID_INPUT     (InvalidInputException)
//     ExceptionType::OUT_OF_RANGE      (OutOfRangeException)
//     ExceptionType::CONVERSION        (ConversionException)
//
// Everything else -- BinderException, IOException, InternalException,
// OutOfMemoryException, std::bad_alloc -- makes ThrowNonFallibleFunctionError
// take its `throw;` branch (duckdb/src/function/scalar_function.cpp:8-16) and
// propagate UNCHANGED. Those types do not require SetFallible, and marking for
// them is pure pessimisation: FunctionErrors is optimizer-visible on the pinned
// v1.5 too (it feeds Expression::CanThrow(), which gates conjunct reordering,
// filter pushdown and dictionary-expression caching), so an untrue CAN_THROW
// makes the shipped planner needlessly conservative around that function.
//
// AUDIT RESULT FOR THIS EXTENSION: all 32 scalar functions are SWALLOWS_ALL, and
// that is a property of how they are written rather than an accident. Each one
// wraps its DuckDB-calling and MCP-calling work in `catch (const std::exception
// &e)` and converts the failure into a value in the result vector ("ERROR: ...",
// or a JSON-RPC error object) instead of throwing. That is deliberate -- see the
// "return the error message instead of NULL" comments on the handlers -- and
// test/sql/mcp_scalar_error_contract.test pins it so the property cannot be
// dropped silently.
//
// The only exceptions that can escape one of these bodies come from the hoisted
// preamble, and none of the three execution types is among them:
//
//   ExpressionState::GetContext()                    -> BinderException
//   Vector::GetValue on an unimplemented vector type -> InternalException
//   allocation inside a catch handler                -> OutOfMemoryException
//
// The GetValue<int32_t>() / GetValue<bool>() reads in mcp_server_start and
// mcp_server_stop are the only value CONVERSIONS sitting outside a try, and they
// are identity casts today because those arguments are registered as exactly
// INTEGER and BOOLEAN. Widening either declared type would make them genuinely
// fallible -- precisely the sort of change this gate exists to stop sliding past
// unnoticed.
enum class ScalarErrors : uint8_t {
	//! Audited: no INVALID_INPUT / OUT_OF_RANGE / CONVERSION exception can leave
	//! this function's body -- it converts failures into result values instead.
	SWALLOWS_ALL,
	//! An execution-class exception can escape. Must be declared, or v2.0
	//! rewrites it as an InternalException naming SetFallible().
	CAN_THROW
};

//! Register a scalar function, having stated whether it can raise an execution
//! error. Use this rather than loader.RegisterFunction for every ScalarFunction.
static void RegisterScalar(ExtensionLoader &loader, ScalarFunction function, ScalarErrors errors,
                           const vector<string> &param_names = {}, const string &desc_str = "",
                           const string &example_str = "") {
	if (errors == ScalarErrors::CAN_THROW) {
		CompatSetFallible(function);
	}
	CreateScalarFunctionInfo info(std::move(function));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	if (!desc_str.empty()) {
		FunctionDescription desc;
		desc.parameter_names = param_names;
		desc.description = desc_str;
		if (!example_str.empty()) {
			desc.examples = {example_str};
		}
		desc.categories = {"mcp"};
		info.descriptions.push_back(desc);
	}
	loader.RegisterFunction(std::move(info));
}

static void RegisterScalarSet(ExtensionLoader &loader, ScalarFunctionSet function_set, ScalarErrors errors,
                              const vector<string> &param_names = {}, const string &desc_str = "",
                              const string &example_str = "") {
	if (errors == ScalarErrors::CAN_THROW) {
		CompatSetFallible(function_set);
	}
	CreateScalarFunctionInfo info(std::move(function_set));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	if (!desc_str.empty()) {
		FunctionDescription desc;
		desc.parameter_names = param_names;
		desc.description = desc_str;
		if (!example_str.empty()) {
			desc.examples = {example_str};
		}
		desc.categories = {"mcp"};
		info.descriptions.push_back(desc);
	}
	loader.RegisterFunction(std::move(info));
}

static void LoadInternal(ExtensionLoader &loader) {
	auto &db = loader.GetDatabaseInstance();
	auto &config = DBConfig::GetConfig(db);

#ifndef __EMSCRIPTEN__
	// Register MCPFS file system
	auto &fs = FileSystem::GetFileSystem(db);
	fs.RegisterSubSystem(make_uniq<MCPFileSystem>(db));

	// Register MCP storage extension for ATTACH support
#ifdef DUCKDB_V15
	StorageExtension::Register(config, "mcp", MCPStorageExtension::Create());
#else
	config.storage_extensions["mcp"] = MCPStorageExtension::Create();
#endif

	// Register native-only MCP configuration options
	config.AddExtensionOption("allowed_mcp_commands",
	                          "Colon-delimited list of executable paths allowed for MCP servers (security: executable "
	                          "paths only, no arguments)",
	                          LogicalType::VARCHAR, Value(""), SetAllowedMCPCommands);

	config.AddExtensionOption("allowed_mcp_urls", "Space-delimited list of URL prefixes allowed for MCP servers",
	                          LogicalType::VARCHAR, Value(""), SetAllowedMCPUrls);

	config.AddExtensionOption(
	    "mcp_allow_all_commands",
	    "INSECURE opt-in: when true, allow spawning ANY command if no allowed_mcp_commands allowlist is "
	    "set. Default false = deny-all (fail-closed). Prefer setting allowed_mcp_commands instead.",
	    LogicalType::BOOLEAN, Value(false), SetMCPAllowAllCommands);

	config.AddExtensionOption("mcp_server_file", "Path to MCP server configuration file", LogicalType::VARCHAR,
	                          Value("./.mcp.json"), SetMCPServerFile);

	config.AddExtensionOption("mcp_lock_servers",
	                          "Lock MCP server configuration to prevent runtime changes (security feature)",
	                          LogicalType::BOOLEAN, Value(false), SetMCPLockServers);

	config.AddExtensionOption("mcp_log_file", "Path to MCP log file (empty for no file logging)", LogicalType::VARCHAR,
	                          Value(""), SetMCPLogFile);

	// Initialize default security settings only if not already configured.
	auto &security = MCPInstanceState::Get(db).security;
	if (!security.AreCommandsLocked()) {
		security.SetAllowedUrls("");
		security.SetServerFile("./.mcp.json");
		security.LockServers(false);
	}
#endif // !__EMSCRIPTEN__

	// Configuration options available on all platforms (including WASM)
	config.AddExtensionOption("mcp_disable_serving", "Disable MCP server functionality entirely (client-only mode)",
	                          LogicalType::BOOLEAN, Value(false), SetMCPDisableServing);

	config.AddExtensionOption("mcp_log_level", "MCP logging level (trace, debug, info, warn, error, off)",
	                          LogicalType::VARCHAR, Value("warn"), SetMCPLogLevel);

	config.AddExtensionOption("mcp_console_logging", "Enable MCP logging to console/stderr", LogicalType::BOOLEAN,
	                          Value(false), SetMCPConsoleLogging);

#ifndef __EMSCRIPTEN__
	// Every scalar function below goes through RegisterScalar, which requires a
	// v2.0 change-class-13 verdict at the call site. See the audit above
	// RegisterScalar for why all of them are SWALLOWS_ALL.
	// Register client-side MCP functions (require MCPConnectionRegistry)
	auto get_resource_func = ScalarFunction("mcp_get_resource", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                                        LogicalType::JSON(), MCPGetResourceFunction);
	RegisterScalar(loader, get_resource_func, ScalarErrors::SWALLOWS_ALL, {"server_name", "resource_uri"},
	               "Get content of a resource from an attached MCP server.",
	               "mcp_get_resource('server', 'resource://uri')");

	ScalarFunctionSet list_resources_set("mcp_list_resources");
	list_resources_set.AddFunction(
	    ScalarFunction({LogicalType::VARCHAR}, LogicalType::JSON(), MCPListResourcesFunction));
	list_resources_set.AddFunction(ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::JSON(),
	                                              MCPListResourcesWithCursorFunction));
	RegisterScalarSet(loader, list_resources_set, ScalarErrors::SWALLOWS_ALL, {"server_name", "cursor"},
	                  "List available resources from an attached MCP server.", "mcp_list_resources('server')");

	auto call_tool_func =
	    ScalarFunction("mcp_call_tool", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                   LogicalType::JSON(), MCPCallToolFunction);
	RegisterScalar(loader, call_tool_func, ScalarErrors::SWALLOWS_ALL, {"server_name", "tool_name", "params_json"},
	               "Call a tool provided by an attached MCP server.",
	               "mcp_call_tool('server', 'tool_name', '{\"arg\": 1}')");

	ScalarFunctionSet list_tools_set("mcp_list_tools");
	list_tools_set.AddFunction(ScalarFunction({LogicalType::VARCHAR}, LogicalType::JSON(), MCPListToolsFunction));
	list_tools_set.AddFunction(ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::JSON(),
	                                          MCPListToolsWithCursorFunction));
	RegisterScalarSet(loader, list_tools_set, ScalarErrors::SWALLOWS_ALL, {"server_name", "cursor"},
	                  "List available tools from an attached MCP server.", "mcp_list_tools('server')");

	ScalarFunctionSet list_prompts_set("mcp_list_prompts");
	list_prompts_set.AddFunction(ScalarFunction({LogicalType::VARCHAR}, LogicalType::JSON(), MCPListPromptsFunction));
	list_prompts_set.AddFunction(ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::JSON(),
	                                            MCPListPromptsWithCursorFunction));
	RegisterScalarSet(loader, list_prompts_set, ScalarErrors::SWALLOWS_ALL, {"server_name", "cursor"},
	                  "List available prompt templates from an attached MCP server.", "mcp_list_prompts('server')");

	auto get_prompt_func =
	    ScalarFunction("mcp_get_prompt", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                   LogicalType::JSON(), MCPGetPromptFunction);
	RegisterScalar(loader, get_prompt_func, ScalarErrors::SWALLOWS_ALL, {"server_name", "prompt_name", "params_json"},
	               "Get a rendered prompt template from an attached MCP server.",
	               "mcp_get_prompt('server', 'prompt_name', '{\"arg\": 1}')");

	auto reconnect_func = ScalarFunction("mcp_reconnect_server", {LogicalType::VARCHAR}, LogicalType::VARCHAR,
	                                     MCPReconnectServerFunction);
	RegisterScalar(loader, reconnect_func, ScalarErrors::SWALLOWS_ALL, {"server_name"},
	               "Reconnect to an attached MCP server.", "mcp_reconnect_server('server')");

	auto health_func =
	    ScalarFunction("mcp_server_health", {LogicalType::VARCHAR}, LogicalType::VARCHAR, MCPServerHealthFunction);
	RegisterScalar(loader, health_func, ScalarErrors::SWALLOWS_ALL, {"server_name"},
	               "Check the health and connection status of an attached MCP server.", "mcp_server_health('server')");
#endif // !__EMSCRIPTEN__

	// Server-side functions (work via memory transport in WASM)
	LogicalType mcp_status_type = GetMCPStatusType();

	// mcp_server_start
	ScalarFunctionSet server_start_set("mcp_server_start");
	auto server_start_simple_func =
	    ScalarFunction({LogicalType::VARCHAR}, mcp_status_type, MCPServerStartSimpleFunction);
	PreventStructConstantFolding(server_start_simple_func);
	server_start_set.AddFunction(server_start_simple_func);

	auto server_start_config_func =
	    ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR}, mcp_status_type, MCPServerStartConfigFunction);
	PreventStructConstantFolding(server_start_config_func);
	server_start_set.AddFunction(server_start_config_func);

	auto server_start_func =
	    ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR},
	                   mcp_status_type, MCPServerStartFunction);
	PreventStructConstantFolding(server_start_func);
	server_start_set.AddFunction(server_start_func);

	RegisterScalarSet(loader, server_start_set, ScalarErrors::SWALLOWS_ALL,
	                  {"transport", "bind_address", "port", "config_json"}, "Start the embedded MCP server.",
	                  "mcp_server_start('stdio')");

	// mcp_server_stop
	ScalarFunctionSet server_stop_set("mcp_server_stop");
	auto server_stop_func = ScalarFunction({}, mcp_status_type, MCPServerStopFunction);
	PreventStructConstantFolding(server_stop_func);
	server_stop_set.AddFunction(server_stop_func);

	auto server_stop_force_func = ScalarFunction({LogicalType::BOOLEAN}, mcp_status_type, MCPServerStopForceFunction);
	PreventStructConstantFolding(server_stop_force_func);
	server_stop_set.AddFunction(server_stop_force_func);

	RegisterScalarSet(loader, server_stop_set, ScalarErrors::SWALLOWS_ALL, {"force"}, "Stop the embedded MCP server.",
	                  "mcp_server_stop()");

	auto server_status_func = ScalarFunction("mcp_server_status", {}, mcp_status_type, MCPServerStatusFunction);
	PreventStructConstantFolding(server_status_func);
	RegisterScalar(loader, server_status_func, ScalarErrors::SWALLOWS_ALL, {},
	               "Get the current running status and statistics of the embedded MCP server.", "mcp_server_status()");

	// Register MCP server test function (for unit testing protocol handling)
	auto server_test_func =
	    ScalarFunction("mcp_server_test", {LogicalType::VARCHAR}, LogicalType::VARCHAR, MCPServerTestFunction);
	RegisterScalar(loader, server_test_func, ScalarErrors::SWALLOWS_ALL, {"request_json"},
	               "Test MCP server protocol handling with a raw JSON-RPC request.",
	               "mcp_server_test('{\"jsonrpc\": \"2.0\", \"method\": \"ping\", \"id\": 1}')");

	// Register MCP server send request function - sends request to running server
	// mcp_server_send_request(request_json) - requires server to be started first
	auto send_request_func = ScalarFunction("mcp_server_send_request", {LogicalType::VARCHAR}, LogicalType::VARCHAR,
	                                        MCPServerSendRequestFunction);
	RegisterScalar(loader, send_request_func, ScalarErrors::SWALLOWS_ALL, {"request_json"},
	               "Send a JSON-RPC request to the running embedded MCP server.",
	               "mcp_server_send_request('{\"jsonrpc\": \"2.0\", \"method\": \"tools/list\", \"id\": 1}')");

	// Register resource publishing functions
	// Note: We use SPECIAL_HANDLING to allow NULL uri/format parameters (which have defaults)
	auto publish_table_func =
	    ScalarFunction("mcp_publish_table", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                   LogicalType::VARCHAR, MCPPublishTableFunction);
	SetScalarFunctionNullHandling(publish_table_func, FunctionNullHandling::SPECIAL_HANDLING);
	RegisterScalar(loader, publish_table_func, ScalarErrors::SWALLOWS_ALL, {"table_name", "uri", "description"},
	               "Publish a DuckDB table or view as an MCP resource.",
	               "mcp_publish_table('my_table', 'resource://my_table', 'My data table')");

	auto publish_query_func = ScalarFunction(
	    "mcp_publish_query", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER},
	    LogicalType::VARCHAR, MCPPublishQueryFunction);
	SetScalarFunctionNullHandling(publish_query_func, FunctionNullHandling::SPECIAL_HANDLING);
	RegisterScalar(loader, publish_query_func, ScalarErrors::SWALLOWS_ALL,
	               {"name", "query", "description", "ttl_seconds"}, "Publish a DuckDB SQL query as an MCP resource.",
	               "mcp_publish_query('top_users', 'SELECT * FROM users LIMIT 10', 'Top 10 users', 300)");

	// mcp_publish_resource(uri, content, mime_type, description)
	auto publish_resource_func =
	    ScalarFunction("mcp_publish_resource",
	                   {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                   LogicalType::VARCHAR, MCPPublishResourceFunction);
	SetScalarFunctionNullHandling(publish_resource_func, FunctionNullHandling::SPECIAL_HANDLING);
	RegisterScalar(loader, publish_resource_func, ScalarErrors::SWALLOWS_ALL,
	               {"uri", "content", "mime_type", "description"},
	               "Publish static text or JSON content as an MCP resource.",
	               "mcp_publish_resource('resource://docs', 'Documentation text', 'text/plain', 'Doc resource')");

	// Register tool publishing functions
	ScalarFunctionSet publish_tool_set("mcp_publish_tool");
	auto publish_tool_func = ScalarFunction(
	    {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	    LogicalType::VARCHAR, MCPPublishToolFunction);
	SetScalarFunctionNullHandling(publish_tool_func, FunctionNullHandling::SPECIAL_HANDLING);
	publish_tool_set.AddFunction(publish_tool_func);

	auto publish_tool_format_func = ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                                                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                                               LogicalType::VARCHAR, MCPPublishToolWithFormatFunction);
	SetScalarFunctionNullHandling(publish_tool_format_func, FunctionNullHandling::SPECIAL_HANDLING);
	publish_tool_set.AddFunction(publish_tool_format_func);

	RegisterScalarSet(loader, publish_tool_set, ScalarErrors::SWALLOWS_ALL,
	                  {"name", "description", "sql_template", "properties_json", "required_json", "format"},
	                  "Publish a parameterized SQL query as an MCP tool.",
	                  "mcp_publish_tool('get_user', 'Get user by ID', 'SELECT * FROM users WHERE id = $id', '{\"id\": "
	                  "{\"type\": \"integer\"}}', '[\"id\"]')");

	// Register execution tool publishing functions
	ScalarFunctionSet publish_exec_tool_set("mcp_publish_execution_tool");
	auto publish_exec_tool_func = ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                                              LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                                             LogicalType::VARCHAR, MCPPublishExecutionToolFunction);
	SetScalarFunctionNullHandling(publish_exec_tool_func, FunctionNullHandling::SPECIAL_HANDLING);
	publish_exec_tool_set.AddFunction(publish_exec_tool_func);

	auto publish_exec_tool_format_func =
	    ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                    LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                   LogicalType::VARCHAR, MCPPublishExecutionToolWithFormatFunction);
	SetScalarFunctionNullHandling(publish_exec_tool_format_func, FunctionNullHandling::SPECIAL_HANDLING);
	publish_exec_tool_set.AddFunction(publish_exec_tool_format_func);

	RegisterScalarSet(
	    loader, publish_exec_tool_set, ScalarErrors::SWALLOWS_ALL,
	    {"name", "description", "sql_template", "properties_json", "required_json", "bindings_json", "format"},
	    "Publish an execution tool that runs SQL queries against DuckDB with parameter bindings.",
	    "mcp_publish_execution_tool('exec_query', 'Execute parameterized query', 'SELECT $val', '{\"val\": {\"type\": "
	    "\"string\"}}', '[\"val\"]', '{\"val\": \"VARCHAR\"}')");

	// Register MCP template functions
	auto register_prompt_template_func = ScalarFunction(
	    "mcp_register_prompt_template", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	    LogicalType::VARCHAR, MCPRegisterPromptTemplateFunction);
	RegisterScalar(loader, register_prompt_template_func, ScalarErrors::SWALLOWS_ALL,
	               {"name", "description", "template"},
	               "Register a prompt template with parameters for the MCP server.",
	               "mcp_register_prompt_template('greeting', 'Greeting prompt', 'Hello {{name}}!')");

	auto list_prompt_templates_func =
	    ScalarFunction("mcp_list_prompt_templates", {}, LogicalType::JSON(), MCPListPromptTemplatesFunction);
	RegisterScalar(loader, list_prompt_templates_func, ScalarErrors::SWALLOWS_ALL, {},
	               "List all registered prompt templates.", "mcp_list_prompt_templates()");

	auto render_prompt_template_func =
	    ScalarFunction("mcp_render_prompt_template", {LogicalType::VARCHAR, LogicalType::JSON()}, LogicalType::VARCHAR,
	                   MCPRenderPromptTemplateFunction);
	RegisterScalar(loader, render_prompt_template_func, ScalarErrors::SWALLOWS_ALL, {"name", "arguments_json"},
	               "Render a registered prompt template with arguments.",
	               "mcp_render_prompt_template('greeting', '{\"name\": \"Alice\"}')");

	// Register MCP diagnostics functions
	auto diagnostics_func = ScalarFunction("mcp_get_diagnostics", {}, LogicalType::JSON(), MCPGetDiagnosticsFunction);
	RegisterScalar(loader, diagnostics_func, ScalarErrors::SWALLOWS_ALL, {},
	               "Get internal diagnostics and connection states for the MCP extension.", "mcp_get_diagnostics()");

	// ========================================================================
	// Register PRAGMA functions (side-effectful functions that produce no output)
	// ========================================================================

	// PRAGMA mcp_server_start - 3 overloads
	PragmaFunctionSet pragma_start("mcp_server_start");
	pragma_start.AddFunction(
	    PragmaFunction::PragmaCall("mcp_server_start", PragmaMCPServerStartSimple, {LogicalType::VARCHAR}));
	pragma_start.AddFunction(PragmaFunction::PragmaCall("mcp_server_start", PragmaMCPServerStartConfig,
	                                                    {LogicalType::VARCHAR, LogicalType::VARCHAR}));
	pragma_start.AddFunction(PragmaFunction::PragmaCall(
	    "mcp_server_start", PragmaMCPServerStartFull,
	    {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR}));
	loader.RegisterFunction(std::move(pragma_start));

	// PRAGMA mcp_server_stop - 2 overloads (no args, or force bool)
	PragmaFunctionSet pragma_stop("mcp_server_stop");
	pragma_stop.AddFunction(PragmaFunction::PragmaStatement("mcp_server_stop", PragmaMCPServerStop));
	pragma_stop.AddFunction(
	    PragmaFunction::PragmaCall("mcp_server_stop", PragmaMCPServerStopForce, {LogicalType::BOOLEAN}));
	loader.RegisterFunction(std::move(pragma_stop));

	// PRAGMA mcp_publish_tool - 2 overloads (5 args, 6 args with format)
	PragmaFunctionSet pragma_publish_tool("mcp_publish_tool");
	pragma_publish_tool.AddFunction(
	    PragmaFunction::PragmaCall("mcp_publish_tool", PragmaMCPPublishTool,
	                               {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                                LogicalType::VARCHAR, LogicalType::VARCHAR}));
	pragma_publish_tool.AddFunction(
	    PragmaFunction::PragmaCall("mcp_publish_tool", PragmaMCPPublishToolWithFormat,
	                               {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}));
	loader.RegisterFunction(std::move(pragma_publish_tool));

	// PRAGMA mcp_publish_execution_tool - 2 overloads (6 args, 7 args with format)
	PragmaFunctionSet pragma_publish_exec_tool("mcp_publish_execution_tool");
	pragma_publish_exec_tool.AddFunction(
	    PragmaFunction::PragmaCall("mcp_publish_execution_tool", PragmaMCPPublishExecutionTool,
	                               {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}));
	pragma_publish_exec_tool.AddFunction(PragmaFunction::PragmaCall(
	    "mcp_publish_execution_tool", PragmaMCPPublishExecutionToolWithFormat,
	    {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	     LogicalType::VARCHAR, LogicalType::VARCHAR}));
	loader.RegisterFunction(std::move(pragma_publish_exec_tool));

	// PRAGMA mcp_publish_table - 2 overloads (1 arg, 3 args)
	PragmaFunctionSet pragma_publish_table("mcp_publish_table");
	pragma_publish_table.AddFunction(
	    PragmaFunction::PragmaCall("mcp_publish_table", PragmaMCPPublishTableSimple, {LogicalType::VARCHAR}));
	pragma_publish_table.AddFunction(
	    PragmaFunction::PragmaCall("mcp_publish_table", PragmaMCPPublishTableFull,
	                               {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}));
	loader.RegisterFunction(std::move(pragma_publish_table));

	// PRAGMA mcp_publish_query - 2 overloads (2 args, 4 args)
	PragmaFunctionSet pragma_publish_query("mcp_publish_query");
	pragma_publish_query.AddFunction(PragmaFunction::PragmaCall("mcp_publish_query", PragmaMCPPublishQuerySimple,
	                                                            {LogicalType::VARCHAR, LogicalType::VARCHAR}));
	pragma_publish_query.AddFunction(PragmaFunction::PragmaCall(
	    "mcp_publish_query", PragmaMCPPublishQueryFull,
	    {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER}));
	loader.RegisterFunction(std::move(pragma_publish_query));

	// PRAGMA mcp_publish_resource(uri, content, mime_type, description)
	loader.RegisterFunction(PragmaFunction::PragmaCall(
	    "mcp_publish_resource", PragmaMCPPublishResource,
	    {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}));

	// PRAGMA mcp_register_prompt_template(name, description, template)
	loader.RegisterFunction(
	    PragmaFunction::PragmaCall("mcp_register_prompt_template", PragmaMCPRegisterPromptTemplate,
	                               {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}));

	// PRAGMA mcp_config_begin / mcp_config_end — suppress scalar function output during config
	loader.RegisterFunction(PragmaFunction::PragmaStatement("mcp_config_begin", PragmaMCPConfigBegin));
	loader.RegisterFunction(PragmaFunction::PragmaStatement("mcp_config_end", PragmaMCPConfigEnd));

	// State introspection table functions
	RegisterMCPStateTableFunctions(loader);

#ifdef __EMSCRIPTEN__
	// Register WebMCP-specific functions (WASM only)

	// mcp_webmcp_sync() - re-sync tools with navigator.modelContext after publishing new tools/resources
	auto webmcp_sync_func = ScalarFunction("mcp_webmcp_sync", {}, LogicalType::VARCHAR, MCPWebMCPSyncFunction);
	RegisterScalar(loader, webmcp_sync_func, ScalarErrors::SWALLOWS_ALL, {},
	               "Re-sync tools with navigator.modelContext in WebAssembly environment.", "mcp_webmcp_sync()");

	// webmcp_list_page_tools() - list tools registered by other page scripts
	auto webmcp_list_page_tools_func =
	    ScalarFunction("webmcp_list_page_tools", {}, LogicalType::JSON(), WebMCPListPageToolsFunction);
	RegisterScalar(loader, webmcp_list_page_tools_func, ScalarErrors::SWALLOWS_ALL, {},
	               "List tools registered by other page scripts in WebAssembly environment.",
	               "webmcp_list_page_tools()");
#endif // __EMSCRIPTEN__
}

void DuckdbMcpExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(duckdb_mcp, loader) {
	duckdb::LoadInternal(loader);
}

DUCKDB_EXTENSION_API const char *duckdb_mcp_version() {
	return duckdb::DUCKDB_MCP_VERSION;
}
}

} // namespace duckdb
