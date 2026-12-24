#include "server/mcp_server.hpp"
#include "duckdb_compat.hpp"
#include "server/resource_providers.hpp"
#include "server/tool_handlers.hpp"
#ifndef __EMSCRIPTEN__
#include "server/stdio_server_transport.hpp"
#include "server/http_server_transport.hpp"
#else
#include "server/webmcp_transport.hpp"
#endif
#include "duckdb_mcp_extension.hpp"
#include "duckdb_mcp_logging.hpp"
#ifndef __EMSCRIPTEN__
#include "protocol/mcp_transport.hpp"
#endif
#include "duckdb/common/exception.hpp"
#include <cinttypes>
#include "duckdb_mcp_security.hpp"
#include "mcp_instance_state.hpp"
#include "protocol/mcp_template.hpp"
#include "json_utils.hpp"
#include <ctime>

namespace duckdb {

//===--------------------------------------------------------------------===//
// ResourceRegistry Implementation
//===--------------------------------------------------------------------===//

void ResourceRegistry::RegisterResource(const string &uri, shared_ptr<ResourceProvider> provider) {
	lock_guard<mutex> lock(registry_mutex);
	resources[uri] = std::move(provider);
}

void ResourceRegistry::UnregisterResource(const string &uri) {
	lock_guard<mutex> lock(registry_mutex);
	resources.erase(uri);
}

vector<string> ResourceRegistry::ListResources() const {
	lock_guard<mutex> lock(registry_mutex);
	vector<string> uris;
	for (const auto &pair : resources) {
		uris.push_back(pair.first);
	}
	return uris;
}

shared_ptr<ResourceProvider> ResourceRegistry::GetResource(const string &uri) const {
	lock_guard<mutex> lock(registry_mutex);
	auto it = resources.find(uri);
	return it != resources.end() ? it->second : nullptr;
}

bool ResourceRegistry::ResourceExists(const string &uri) const {
	lock_guard<mutex> lock(registry_mutex);
	return resources.find(uri) != resources.end();
}

vector<pair<string, shared_ptr<ResourceProvider>>> ResourceRegistry::GetAllResources() const {
	lock_guard<mutex> lock(registry_mutex);
	vector<pair<string, shared_ptr<ResourceProvider>>> result;
	result.reserve(resources.size());
	for (const auto &pair : resources) {
		result.emplace_back(pair.first, pair.second);
	}
	return result;
}

//===--------------------------------------------------------------------===//
// ToolRegistry Implementation
//===--------------------------------------------------------------------===//

void ToolRegistry::RegisterTool(const string &name, shared_ptr<ToolHandler> handler) {
	lock_guard<mutex> lock(registry_mutex);
	tools[name] = std::move(handler);
}

void ToolRegistry::UnregisterTool(const string &name) {
	lock_guard<mutex> lock(registry_mutex);
	tools.erase(name);
}

vector<string> ToolRegistry::ListTools() const {
	lock_guard<mutex> lock(registry_mutex);
	vector<string> names;
	for (const auto &pair : tools) {
		names.push_back(pair.first);
	}
	return names;
}

shared_ptr<ToolHandler> ToolRegistry::GetTool(const string &name) const {
	lock_guard<mutex> lock(registry_mutex);
	auto it = tools.find(name);
	return it != tools.end() ? it->second : nullptr;
}

bool ToolRegistry::ToolExists(const string &name) const {
	lock_guard<mutex> lock(registry_mutex);
	return tools.find(name) != tools.end();
}

vector<pair<string, shared_ptr<ToolHandler>>> ToolRegistry::GetAllTools() const {
	lock_guard<mutex> lock(registry_mutex);
	vector<pair<string, shared_ptr<ToolHandler>>> result;
	result.reserve(tools.size());
	for (const auto &pair : tools) {
		result.emplace_back(pair.first, pair.second);
	}
	return result;
}

//===--------------------------------------------------------------------===//
// MCPServer Implementation
//===--------------------------------------------------------------------===//

MCPServer::MCPServer(const MCPServerConfig &config)
    : config(config), running(false), active_connections(0), requests_received(0), responses_sent(0),
      errors_returned(0) {
	start_time = time(nullptr);
}

MCPServer::~MCPServer() {
	Stop();
}

bool MCPServer::Start() {
	if (running.load()) {
		return true; // Already running
	}

	if (!config.db_instance) {
		return false; // No database instance provided
	}

	// Check if serving is disabled
	if (MCPInstanceState::Get(*config.db_instance).security.IsServingDisabled()) {
		return false; // Server functionality is disabled
	}

	// Register built-in tools
	RegisterBuiltinTools();

	running = true;
	start_time = time(nullptr);

	// Handle different transport types
	if (config.transport == "memory") {
		// Memory transport: no I/O thread needed
		// Server just stays running and waits for ProcessRequest() calls
		return true;
	}
#ifdef __EMSCRIPTEN__
	else if (config.transport == "webmcp") {
		// WebMCP transport: register tools with navigator.modelContext
		WebMCPConfig wmcp_config;
		wmcp_config.wrap_resources = true;
		wmcp_config.wrap_prompts = true;
		webmcp_transport = make_uniq<WebMCPTransport>(this, wmcp_config);
		if (!webmcp_transport->Activate()) {
			running = false;
			webmcp_transport.reset();
			return false;
		}
		return true;
	}
#endif // __EMSCRIPTEN__
#ifndef __EMSCRIPTEN__
	else if (config.transport == "stdio") {
		// For background mode, start thread. For foreground mode, caller will use RunMainLoop()
		server_thread = make_uniq<std::thread>(&MCPServer::ServerLoop, this);
		return true;
	} else if (config.transport == "http" || config.transport == "https") {
		// HTTP/HTTPS transport (non-blocking background mode)
		return StartHTTPServer(/*blocking=*/false);
	}
#endif // !__EMSCRIPTEN__
	else {
		// Unknown transport
		running = false;
		return false;
	}
}

bool MCPServer::StartForeground() {
	if (running.load()) {
		return true; // Already running
	}

	if (!config.db_instance) {
		return false; // No database instance provided
	}

	// Check if serving is disabled
	if (MCPInstanceState::Get(*config.db_instance).security.IsServingDisabled()) {
		return false; // Server functionality is disabled
	}

	// Register built-in tools
	RegisterBuiltinTools();

	running = true;
	start_time = time(nullptr);

	// For foreground mode, don't start a thread - caller will use RunMainLoop()
	return true;
}

void MCPServer::Stop() {
	if (!running.load()) {
		return;
	}

	running = false;

#ifdef __EMSCRIPTEN__
	// Deactivate WebMCP transport if running
	if (webmcp_transport) {
		webmcp_transport->Deactivate();
		webmcp_transport.reset();
	}
#else
	// Stop HTTP server if running
	if (http_server) {
		http_server->Stop();
		http_server.reset();
	}

	if (server_thread && server_thread->joinable()) {
		server_thread->join();
	}

	server_thread.reset();
#endif
}

string MCPServer::GetStatus() const {
	if (!running.load()) {
		return "STOPPED";
	}

	string status = "RUNNING\n";
	status += "Transport: " + config.transport + "\n";
	status += "Connections: " + std::to_string(active_connections.load()) + "\n";
	status += "Requests Received: " + std::to_string(requests_received.load()) + "\n";
	status += "Responses Sent: " + std::to_string(responses_sent.load()) + "\n";
	status += "Errors Returned: " + std::to_string(errors_returned.load()) + "\n";
	status += "Uptime: " + std::to_string(GetUptime()) + " seconds\n";
	status += "Resources: " + std::to_string(resource_registry.ListResources().size()) + "\n";
	status += "Tools: " + std::to_string(tool_registry.ListTools().size());

	return status;
}

time_t MCPServer::GetUptime() const {
	if (!running.load()) {
		return 0;
	}
	return time(nullptr) - start_time;
}

bool MCPServer::PublishResource(const string &uri, shared_ptr<ResourceProvider> provider) {
	resource_registry.RegisterResource(uri, std::move(provider));
	return true;
}

bool MCPServer::UnpublishResource(const string &uri) {
	resource_registry.UnregisterResource(uri);
	return true;
}

vector<string> MCPServer::ListPublishedResources() const {
	return resource_registry.ListResources();
}

bool MCPServer::RegisterTool(const string &name, shared_ptr<ToolHandler> handler) {
	tool_registry.RegisterTool(name, std::move(handler));
	return true;
}

bool MCPServer::UnregisterTool(const string &name) {
	tool_registry.UnregisterTool(name);
	return true;
}

vector<string> MCPServer::ListRegisteredTools() const {
	return tool_registry.ListTools();
}

const MCPServerConfig &MCPServer::GetConfig() const {
	return config;
}

vector<pair<string, shared_ptr<ToolHandler>>> MCPServer::GetAllRegisteredTools() const {
	return tool_registry.GetAllTools();
}

vector<pair<string, shared_ptr<ResourceProvider>>> MCPServer::GetAllPublishedResources() const {
	return resource_registry.GetAllResources();
}

#ifndef __EMSCRIPTEN__

void MCPServer::RunMainLoop() {
	if (config.transport != "stdio") {
		throw InvalidInputException("RunMainLoop() is only supported for stdio transport");
	}

	if (!running.load()) {
		throw InvalidInputException("Server must be started before calling RunMainLoop()");
	}

	// Create server-side stdio transport using std::cin/std::cout
	auto transport = make_uniq<FdServerTransport>();

	// Connect and handle the connection in main thread (blocks until shutdown/max_requests)
	if (transport->Connect()) {
		HandleConnection(std::move(transport));
	}
}

bool MCPServer::RunHTTPLoop() {
	if (config.transport != "http" && config.transport != "https") {
		throw InvalidInputException("RunHTTPLoop() is only supported for http/https transport");
	}

	if (!running.load()) {
		throw InvalidInputException("Server must be started before calling RunHTTPLoop()");
	}

	// Blocking mode - runs in calling thread until Stop() is called
	return StartHTTPServer(/*blocking=*/true);
}

bool MCPServer::StartHTTPServer(bool blocking) {
	auto http_config = MakeHTTPConfig();
	http_server = make_uniq<HTTPServerTransport>(http_config);
	auto handler = MakeHTTPHandler();

	bool result;
	if (blocking) {
		result = http_server->Run(handler);
		// Blocking call returned - clean up
		http_server.reset();
		running = false;
	} else {
		result = http_server->Start(handler);
		if (!result) {
			running = false;
			http_server.reset();
		}
	}
	return result;
}

HTTPServerConfig MCPServer::MakeHTTPConfig() const {
	HTTPServerConfig http_config;
	http_config.host = config.bind_address;
	http_config.port = config.port;
	http_config.auth_token = config.auth_token;
	http_config.cors_origins = config.cors_origins;
	http_config.origin_policy = config.origin_policy;
	http_config.enable_health_endpoint = config.enable_health_endpoint;
	http_config.auth_health_endpoint = config.auth_health_endpoint;

	if (config.transport == "https") {
		http_config.use_ssl = true;
		http_config.cert_path = config.ssl_cert_path;
		http_config.key_path = config.ssl_key_path;
	}

	return http_config;
}

HTTPServerTransport::RequestHandler MCPServer::MakeHTTPHandler() {
	return [this](const string &request_json) -> string {
		try {
			MCPMessage request = MCPMessage::FromJSON(request_json);
			if (request.IsNotification()) {
				HandleNotification(request);
				// For the HTTP transport, notifications must not return a JSON-RPC response body.
				return "";
			}
			MCPMessage response = ProcessRequest(request);
			return response.ToJSON();
		} catch (const std::exception &e) {
			MCP_LOG_ERROR("HTTP", "Failed to process request: %s", e.what());
			return R"({"jsonrpc":"2.0","error":{"code":-32700,"message":"Parse error"},"id":null})";
		}
	};
}

void MCPServer::ServerLoop() {
	if (config.transport == "stdio") {
		// Create server-side stdio transport using std::cin/std::cout
		auto transport = make_uniq<FdServerTransport>();

		// Connect and handle the connection
		if (transport->Connect()) {
			HandleConnection(std::move(transport));
		}
	}
}

#endif // !__EMSCRIPTEN__

MCPMessage MCPServer::ProcessRequest(const MCPMessage &request) {
	// Public wrapper for HandleRequest - allows direct testing without transport
	if (request.IsNotification()) {
		HandleNotification(request);
		return MCPMessage::CreateResponse(Value(), request.id);
	}
	return HandleRequest(request);
}

void MCPServer::SetTransport(unique_ptr<MCPTransport> transport) {
	test_transport = std::move(transport);
}

bool MCPServer::ProcessOneMessage() {
	if (!test_transport || !test_transport->IsConnected()) {
		return false;
	}

	try {
		auto request = test_transport->Receive();
		requests_received.fetch_add(1);
		if (request.IsNotification()) {
			HandleNotification(request);
		} else {
			auto response = HandleRequest(request);
			test_transport->Send(response);
			responses_sent.fetch_add(1);
			if (response.IsError()) {
				errors_returned.fetch_add(1);
			}
		}
		return true;
	} catch (const std::exception &) {
		return false;
	}
}

void MCPServer::HandleConnection(unique_ptr<MCPTransport> transport) {
	active_connections.fetch_add(1);

	try {
		while (running.load()) {
			try {
				auto request = transport->Receive();
				requests_received.fetch_add(1);
				if (request.IsNotification()) {
					HandleNotification(request);
				} else {
					auto response = HandleRequest(request);
					transport->Send(response);
					responses_sent.fetch_add(1);
					if (response.IsError()) {
						errors_returned.fetch_add(1);
					}

					// If this was a shutdown request, break out of the loop
					if (request.method == MCPMethods::SHUTDOWN) {
						break;
					}
				}

				// Check max_requests limit (0 = unlimited)
				if (config.max_requests > 0 && requests_received.load() >= config.max_requests) {
					running = false;
					break;
				}
			} catch (const std::exception &e) {
				// Log error and continue
				break;
			}
		}
	} catch (...) {
		// Connection error
	}

	active_connections.fetch_sub(1);
}

MCPMessage MCPServer::HandleRequest(const MCPMessage &request) {
	try {
		// Validate authentication if required
		if (config.require_auth && !ValidateAuthentication(request)) {
			return CreateErrorResponse(request.id, -32001, "Authentication required");
		}

		// Route request based on method
		if (request.method == MCPMethods::INITIALIZE) {
			return HandleInitialize(request);
		} else if (request.method == MCPMethods::PING) {
			// MCP requires an empty result object; an empty STRUCT serialises as {}
			// See: https://modelcontextprotocol.io/specification/2024-11-05/basic/utilities/ping
			return MCPMessage::CreateResponse(Value::STRUCT(child_list_t<Value>()), request.id);
		} else if (request.method == MCPMethods::RESOURCES_LIST) {
			return HandleResourcesList(request);
		} else if (request.method == MCPMethods::RESOURCES_READ) {
			return HandleResourcesRead(request);
		} else if (request.method == MCPMethods::TOOLS_LIST) {
			return HandleToolsList(request);
		} else if (request.method == MCPMethods::TOOLS_CALL) {
			return HandleToolsCall(request);
		} else if (request.method == MCPMethods::SHUTDOWN) {
			return HandleShutdown(request);
		} else if (request.method == MCPMethods::PROMPTS_LIST) {
			if (config.db_instance) {
				auto &template_manager = MCPInstanceState::Get(*config.db_instance).template_manager;
				return template_manager.HandlePromptsList(request);
			}
			return CreateErrorResponse(request.id, MCPErrorCodes::INTERNAL_ERROR, "No database instance");
		} else if (request.method == MCPMethods::PROMPTS_GET) {
			if (config.db_instance) {
				auto &template_manager = MCPInstanceState::Get(*config.db_instance).template_manager;
				return template_manager.HandlePromptsGet(request);
			}
			return CreateErrorResponse(request.id, MCPErrorCodes::INTERNAL_ERROR, "No database instance");
		} else {
			return CreateErrorResponse(request.id, MCPErrorCodes::METHOD_NOT_FOUND,
			                           "Method not found: " + request.method);
		}
	} catch (const std::exception &e) {
		MCP_LOG_ERROR("SERVER", "Unhandled exception in request handler: %s", e.what());
		return CreateErrorResponse(request.id, MCPErrorCodes::INTERNAL_ERROR, "Internal error");
	}
}

void MCPServer::HandleNotification(const MCPMessage &notification) {
	// Handle MCP notifications (messages without id that don't expect a response)
	// Per JSON-RPC 2.0 spec, notifications MUST NOT receive a response
	// See: https://modelcontextprotocol.io/specification/2024-11-05/basic/lifecycle

	if (notification.method == MCPMethods::INITIALIZED) {
		// Client acknowledges initialization is complete
		// This signals the client is ready to send requests
		return;
	}

	if (notification.method == MCPMethods::NOTIFICATIONS_CANCELLED) {
		// Client is cancelling an in-progress request
		// We don't currently support request cancellation, but accept it gracefully
		return;
	}

	if (notification.method == MCPMethods::NOTIFICATIONS_PROGRESS) {
		// Progress update from client - typically ignored by servers
		return;
	}

	if (notification.method == MCPMethods::NOTIFICATIONS_MESSAGE) {
		// Log message from client - could be used for debugging
		return;
	}

	// Unknown notifications are silently ignored per MCP spec
	// (notifications don't get error responses)
}

MCPMessage MCPServer::HandleInitialize(const MCPMessage &request) {
	// MCP spec requires capabilities to be objects with specific sub-fields
	// See: https://modelcontextprotocol.io/specification/2024-11-05/basic/lifecycle
	Value resources_cap = Value::STRUCT({
	    {"subscribe", Value::BOOLEAN(false)}, // We don't support resource subscriptions yet
	    {"listChanged", Value::BOOLEAN(true)} // We can notify when resource list changes
	});

	Value tools_cap = Value::STRUCT({
	    {"listChanged", Value::BOOLEAN(true)} // We can notify when tool list changes
	});

	Value prompts_cap = Value::STRUCT({
	    {"listChanged", Value::BOOLEAN(true)} // We can notify when prompt list changes
	});

	Value capabilities = Value::STRUCT({{"resources", resources_cap}, {"tools", tools_cap}, {"prompts", prompts_cap}});

	Value server_info = Value::STRUCT({{"name", Value("DuckDB MCP Server")}, {"version", Value(DUCKDB_MCP_VERSION)}});

	// Version negotiation: echo the requested version if we support it, else answer our latest.
	// See: https://modelcontextprotocol.io/specification/2025-11-25/basic/lifecycle
	string requested;
	if (request.params.type().id() == LogicalTypeId::VARCHAR) {
		yyjson_doc *doc = JSONUtils::Parse(request.params.ToString());
		DocGuard guard {doc};
		requested = JSONUtils::GetString(yyjson_doc_get_root(doc), "protocolVersion");
	} else if (request.params.type().id() == LogicalTypeId::STRUCT) {
		auto &struct_values = StructValue::GetChildren(request.params);
		for (size_t i = 0; i < struct_values.size(); i++) {
			if (CompatStructFieldName(request.params.type(), i) == "protocolVersion") {
				requested = struct_values[i].ToString();
				break;
			}
		}
	}
	string negotiated = MCPProtocolVersions::IsSupported(requested) ? requested : MCPProtocolVersions::LATEST;

	// MCP initialize response requires protocolVersion, serverInfo, and capabilities at top level
	Value result = Value::STRUCT(
	    {{"protocolVersion", Value(negotiated)}, {"serverInfo", server_info}, {"capabilities", capabilities}});

	return MCPMessage::CreateResponse(result, request.id);
}

MCPMessage MCPServer::HandleResourcesList(const MCPMessage &request) {
	auto resource_uris = resource_registry.ListResources();

	vector<Value> resources;
	for (const auto &uri : resource_uris) {
		auto provider = resource_registry.GetResource(uri);
		if (provider) {
			Value resource = Value::STRUCT({{"uri", Value(uri)},
			                                {"name", Value(uri)}, // Use URI as name for now
			                                {"description", Value(provider->GetDescription())},
			                                {"mimeType", Value(provider->GetMimeType())}});
			resources.push_back(resource);
		}
	}

	// Create list with proper child type - use first element's type if non-empty
	Value resources_list;
	if (resources.empty()) {
		resources_list = Value::LIST(LogicalType::STRUCT({}), resources);
	} else {
		resources_list = Value::LIST(resources[0].type(), resources);
	}

	Value result = Value::STRUCT({{"resources", resources_list}});

	return MCPMessage::CreateResponse(result, request.id);
}

MCPMessage MCPServer::HandleResourcesRead(const MCPMessage &request) {
	// Extract URI from parameters
	// Params may be stored as JSON string or as STRUCT depending on source
	string uri;

	if (request.params.type().id() == LogicalTypeId::VARCHAR) {
		// Params stored as JSON string - parse it
		string params_str = request.params.ToString();
		yyjson_doc *doc = JSONUtils::Parse(params_str);
		DocGuard guard {doc};
		yyjson_val *root = yyjson_doc_get_root(doc);
		uri = JSONUtils::GetString(root, "uri");
	} else if (request.params.type().id() == LogicalTypeId::STRUCT) {
		// Params as STRUCT
		auto &struct_values = StructValue::GetChildren(request.params);
		for (size_t i = 0; i < struct_values.size(); i++) {
			auto key = CompatStructFieldName(request.params.type(), i);
			if (key == "uri") {
				uri = struct_values[i].ToString();
				break;
			}
		}
	} else {
		return CreateErrorResponse(request.id, MCPErrorCodes::INVALID_PARAMS, "Invalid parameters format");
	}

	if (uri.empty()) {
		return CreateErrorResponse(request.id, MCPErrorCodes::INVALID_PARAMS, "Missing uri parameter");
	}

	auto provider = resource_registry.GetResource(uri);
	if (!provider) {
		return CreateErrorResponse(request.id, MCPErrorCodes::RESOURCE_NOT_FOUND, "Resource not found: " + uri);
	}

	auto read_result = provider->Read();
	if (!read_result.success) {
		return CreateErrorResponse(request.id, MCPErrorCodes::INTERNAL_ERROR, read_result.error_message);
	}

	// Build contents list with proper struct type
	child_list_t<LogicalType> contents_struct_members;
	contents_struct_members.push_back({"uri", LogicalType::VARCHAR});
	contents_struct_members.push_back({"mimeType", LogicalType::VARCHAR});
	contents_struct_members.push_back({"text", LogicalType::VARCHAR});
	LogicalType contents_struct_type = LogicalType::STRUCT(contents_struct_members);

	Value contents_item = Value::STRUCT(
	    {{"uri", Value(uri)}, {"mimeType", Value(read_result.mime_type)}, {"text", Value(read_result.content)}});

	Value result = Value::STRUCT({{"contents", Value::LIST(contents_struct_type, {contents_item})}});

	return MCPMessage::CreateResponse(result, request.id);
}

MCPMessage MCPServer::HandleToolsList(const MCPMessage &request) {
	auto tool_names = tool_registry.ListTools();

	vector<Value> tools;
	// Define a consistent struct type for all tools using JSON type for variable schema
	child_list_t<LogicalType> tool_struct_members;
	tool_struct_members.push_back({"name", LogicalType::VARCHAR});
	tool_struct_members.push_back({"description", LogicalType::VARCHAR});
	tool_struct_members.push_back({"inputSchema", LogicalType::JSON()});
	LogicalType tool_struct_type = LogicalType::STRUCT(tool_struct_members);

	for (const auto &name : tool_names) {
		auto handler = tool_registry.GetTool(name);
		if (handler) {
			// Serialize inputSchema to JSON string - JSONUtils::ValueToJSON will
			// recognize JSON-typed values and inline them instead of escaping
			Value schema = handler->GetInputSchema().ToJSON();
			yyjson_mut_doc *doc = JSONUtils::CreateDocument();
			yyjson_mut_val *schema_json = JSONUtils::ValueToJSON(doc, schema);
			yyjson_mut_doc_set_root(doc, schema_json);
			string schema_str = JSONUtils::Serialize(doc);
			JSONUtils::FreeDocument(doc);

			// Create JSON-typed value for the schema
			// v2.0 replaced the mutating Reinterpret with WithType, which returns a copy.
			Value schema_json_val = CompatWithType(Value(schema_str), LogicalType::JSON());

			Value tool = Value::STRUCT({{"name", Value(name)},
			                            {"description", Value(handler->GetDescription())},
			                            {"inputSchema", schema_json_val}});
			tools.push_back(tool);
		}
	}

	// Create list with the defined struct type
	Value tools_list = Value::LIST(tool_struct_type, tools);

	Value result = Value::STRUCT({{"tools", tools_list}});

	return MCPMessage::CreateResponse(result, request.id);
}

MCPMessage MCPServer::HandleToolsCall(const MCPMessage &request) {
	// Extract tool name and arguments from parameters
	// Params may be stored as JSON string or as STRUCT depending on source
	string tool_name;
	Value arguments;

	if (request.params.type().id() == LogicalTypeId::VARCHAR) {
		// Params stored as JSON string - parse it
		string params_str = request.params.ToString();
		yyjson_doc *doc = JSONUtils::Parse(params_str);
		DocGuard guard {doc};
		yyjson_val *root = yyjson_doc_get_root(doc);

		tool_name = JSONUtils::GetString(root, "name");
		yyjson_val *args_val = JSONUtils::GetObject(root, "arguments");
		if (args_val) {
			size_t len;
			char *args_json = yyjson_val_write(args_val, 0, &len);
			if (args_json) {
				arguments = Value(string(args_json, len));
				free(args_json);
			}
		}
	} else if (request.params.type().id() == LogicalTypeId::STRUCT) {
		// Params as STRUCT
		auto &struct_values = StructValue::GetChildren(request.params);
		for (size_t i = 0; i < struct_values.size(); i++) {
			auto key = CompatStructFieldName(request.params.type(), i);
			if (key == "name") {
				tool_name = struct_values[i].ToString();
			} else if (key == "arguments") {
				arguments = struct_values[i];
			}
		}
	} else {
		return CreateErrorResponse(request.id, MCPErrorCodes::INVALID_PARAMS, "Invalid parameters format");
	}

	if (tool_name.empty()) {
		return CreateErrorResponse(request.id, MCPErrorCodes::INVALID_PARAMS, "Missing tool name");
	}

	auto handler = tool_registry.GetTool(tool_name);
	if (!handler) {
		return CreateErrorResponse(request.id, MCPErrorCodes::TOOL_NOT_FOUND, "Tool not found: " + tool_name);
	}

	auto call_result = handler->Call(arguments, config.query_timeout_ms);
	// Bad arguments are a protocol problem: a JSON-RPC error. A tool that ran and failed
	// (SQL error, policy denial, execution error) is a normal result with isError:true.
	if (!call_result.success && call_result.invalid_input) {
		return CreateErrorResponse(request.id, MCPErrorCodes::INVALID_TOOL_INPUT, call_result.error_message);
	}

	// Build content list with proper struct type
	child_list_t<LogicalType> content_struct_members;
	content_struct_members.push_back({"type", LogicalType::VARCHAR});
	content_struct_members.push_back({"text", LogicalType::VARCHAR});
	LogicalType content_struct_type = LogicalType::STRUCT(content_struct_members);

	Value content_item =
	    Value::STRUCT({{"type", Value("text")},
	                   {"text", call_result.success ? call_result.result : Value(call_result.error_message)}});

	child_list_t<Value> result_members;
	result_members.push_back({"content", Value::LIST(content_struct_type, {content_item})});
	if (!call_result.success) {
		result_members.push_back({"isError", Value::BOOLEAN(true)});
	}
	Value result = Value::STRUCT(std::move(result_members));

	return MCPMessage::CreateResponse(result, request.id);
}

MCPMessage MCPServer::HandleShutdown(const MCPMessage &request) {
	// Gracefully shut down the server
	running = false;

	Value result = Value::STRUCT({{"status", Value("shutting down")}, {"message", Value("Server shutdown initiated")}});

	return MCPMessage::CreateResponse(result, request.id);
}

void MCPServer::RegisterBuiltinTools() {
	ReadToolFunctionPolicy policy;
	policy.allowlist = config.query_function_policy == "allowlist";
	policy.extra_allowed.insert(config.query_allow_functions.begin(), config.query_allow_functions.end());
	if (config.enable_query_tool) {
		auto query_tool = make_shared_ptr<QueryToolHandler>(*config.db_instance, config.allowed_queries,
		                                                    config.denied_queries, config.default_result_format, policy);
		tool_registry.RegisterTool("query", std::move(query_tool));
	}

	if (config.enable_describe_tool) {
		auto describe_tool =
		    make_shared_ptr<DescribeToolHandler>(*config.db_instance, config.allowed_queries, config.denied_queries, policy);
		tool_registry.RegisterTool("describe", std::move(describe_tool));
	}

	if (config.enable_export_tool) {
		auto export_tool = make_shared_ptr<ExportToolHandler>(*config.db_instance, config.allowed_queries,
		                                                      config.denied_queries, config.export_allow_file_output, policy);
		tool_registry.RegisterTool("export", std::move(export_tool));
	}

	if (config.enable_list_tables_tool) {
		auto list_tables_tool = make_shared_ptr<ListTablesToolHandler>(*config.db_instance);
		tool_registry.RegisterTool("list_tables", std::move(list_tables_tool));
	}

	if (config.enable_database_info_tool) {
		auto database_info_tool = make_shared_ptr<DatabaseInfoToolHandler>(*config.db_instance);
		tool_registry.RegisterTool("database_info", std::move(database_info_tool));
	}

	if (config.enable_execute_tool) {
		auto execute_tool = make_shared_ptr<ExecuteToolHandler>(*config.db_instance, config.execute_allow_ddl,
		                                                        config.execute_allow_dml, config.execute_allow_load,
		                                                        config.execute_allow_attach, config.execute_allow_set);
		tool_registry.RegisterTool("execute", std::move(execute_tool));
	}
}

bool MCPServer::IsQueryAllowed(const string &query) const {
	if (!config.db_instance) {
		return false; // Fail closed if no database instance
	}
	return IsQueryAllowedByType(*config.db_instance, query, config.allowed_queries, config.denied_queries);
}

bool MCPServer::ValidateAuthentication(const MCPMessage &request) const {
	if (!config.require_auth) {
		return true;
	}
	// HTTP transport handles auth at the transport layer (in HTTPServerTransport).
	// For other transports, auth is not yet implemented — fail closed.
	if (config.transport == "http" || config.transport == "https") {
		return true; // Auth enforced by HTTPServerTransport
	}
	return false; // No auth mechanism for this transport — deny by default
}

MCPMessage MCPServer::CreateErrorResponse(const Value &id, int code, const string &message) const {
	return MCPMessage::CreateError(code, message, id);
}

//===--------------------------------------------------------------------===//
// MCPServerManager Implementation
//===--------------------------------------------------------------------===//

MCPServerManager::~MCPServerManager() {
	StopServer();
}

bool MCPServerManager::StartServer(const MCPServerConfig &config, vector<RegistrationFailure> *out_failures) {
	lock_guard<mutex> lock(manager_mutex);

	if (server && server->IsRunning()) {
		return false; // Server already running
	}

	server = make_uniq<MCPServer>(config);
	bool started = server->Start();

	if (started) {
		// Apply any pending registrations. If any of them cannot be applied the
		// start fails: a server that is missing capabilities the operator asked
		// for must not be reported as a clean startup.
		if (!ApplyPendingRegistrations(out_failures)) {
			server->Stop();
			server.reset();
			return false;
		}
	}

	return started;
}

void MCPServerManager::StopServer() {
	lock_guard<mutex> lock(manager_mutex);

	if (server) {
		server->Stop();
		server.reset();
	}
}

bool MCPServerManager::IsServerRunning() const {
	lock_guard<mutex> lock(manager_mutex);
	return server && server->IsRunning();
}

MCPMessage MCPServerManager::SendRequest(const MCPMessage &request) {
	lock_guard<mutex> lock(manager_mutex);

	if (!server) {
		return MCPMessage::CreateError(MCPErrorCodes::INTERNAL_ERROR, "No server running", request.id);
	}

	return server->ProcessRequest(request);
}

bool MCPServerManager::PublishResource(const string &uri, shared_ptr<ResourceProvider> provider) {
	lock_guard<mutex> lock(manager_mutex);
	if (!server || !server->IsRunning()) {
		return false;
	}
	return server->PublishResource(uri, std::move(provider));
}

bool MCPServerManager::RegisterTool(const string &name, shared_ptr<ToolHandler> handler) {
	lock_guard<mutex> lock(manager_mutex);
	if (!server || !server->IsRunning()) {
		return false;
	}
	return server->RegisterTool(name, std::move(handler));
}

bool MCPServerManager::AllowsDirectRequests() const {
	lock_guard<mutex> lock(manager_mutex);
	if (!server || !server->IsRunning()) {
		return false;
	}
	return server->AllowsDirectRequests();
}

MCPServerManager::ServerStats MCPServerManager::GetServerStats() const {
	lock_guard<mutex> lock(manager_mutex);
	ServerStats stats;
	if (server && server->IsRunning()) {
		stats.running = true;
		stats.status = server->GetStatus();
		stats.requests_received = server->GetRequestsReceived();
		stats.responses_sent = server->GetResponsesSent();
		stats.errors_returned = server->GetErrorsReturned();
	}
	return stats;
}

void MCPServerManager::QueueToolRegistration(PendingToolRegistration registration) {
	lock_guard<mutex> lock(manager_mutex);
	// Re-publishing a name replaces the queued entry, matching what happens when
	// the server is running (ToolRegistry keys tools by name). It also means a
	// queued registration that turns out to be unapplyable can be corrected.
	for (auto &existing : pending_tools) {
		if (existing.name == registration.name) {
			existing = std::move(registration);
			return;
		}
	}
	pending_tools.push_back(std::move(registration));
}

void MCPServerManager::QueueResourceRegistration(PendingResourceRegistration registration) {
	lock_guard<mutex> lock(manager_mutex);
	// Same replace-by-key rule as tools; ResourceRegistry keys resources by URI.
	for (auto &existing : pending_resources) {
		if (existing.uri == registration.uri) {
			existing = std::move(registration);
			return;
		}
	}
	pending_resources.push_back(std::move(registration));
}

size_t MCPServerManager::GetPendingToolCount() const {
	lock_guard<mutex> lock(manager_mutex);
	return pending_tools.size();
}

size_t MCPServerManager::GetPendingResourceCount() const {
	lock_guard<mutex> lock(manager_mutex);
	return pending_resources.size();
}

string DescribeRegistrationFailures(const vector<RegistrationFailure> &failures) {
	if (failures.empty()) {
		return "";
	}
	string msg = std::to_string(failures.size()) + " queued registration(s) could not be applied: ";
	for (idx_t i = 0; i < failures.size(); i++) {
		if (i > 0) {
			msg += "; ";
		}
		msg += failures[i].kind + " '" + failures[i].name + "': " + failures[i].error;
	}
	return msg;
}

bool MCPServerManager::ApplyPendingRegistrations(vector<RegistrationFailure> *out_failures) {
	// Note: This is called from StartServer which already holds the lock
	if (!server) {
		return true;
	}
	return ApplyRegistrationsTo(server.get(), out_failures);
}

bool MCPServerManager::ApplyPendingRegistrationsTo(MCPServer *external_server,
                                                   vector<RegistrationFailure> *out_failures) {
	lock_guard<mutex> lock(manager_mutex);
	if (!external_server) {
		return true;
	}
	return ApplyRegistrationsTo(external_server, out_failures);
}

bool MCPServerManager::ApplyRegistrationsTo(MCPServer *target, vector<RegistrationFailure> *out_failures) {
	// Two phases. Everything that can throw -- schema parsing, handler and
	// provider construction -- happens first, into local vectors. Only if every
	// queued registration builds do we touch the target's registries and clear
	// the queue. A failure therefore leaves the server exactly as it was and the
	// queue intact, so the caller can report it and the operator can correct the
	// offending publish and try again.
	vector<RegistrationFailure> failures;

	vector<std::pair<string, shared_ptr<ToolHandler>>> built_tools;
	built_tools.reserve(pending_tools.size());
	for (auto &reg : pending_tools) {
		try {
			ToolInputSchema input_schema = ParseToolInputSchema(reg.properties_json, reg.required_json);
			shared_ptr<ToolHandler> handler;
			if (reg.multi_statement) {
				handler =
				    make_shared_ptr<ExecutionSQLToolHandler>(reg.name, reg.description, reg.sql_template, input_schema,
				                                             *reg.db_instance, reg.bindings_json, reg.format);
			} else {
				handler = make_shared_ptr<SQLToolHandler>(reg.name, reg.description, reg.sql_template, input_schema,
				                                          *reg.db_instance, reg.format);
			}
			built_tools.emplace_back(reg.name, std::move(handler));
		} catch (const std::exception &e) {
			failures.push_back(RegistrationFailure {"tool", reg.name, string(e.what())});
			MCP_LOG_ERROR("SERVER", "Failed to register pending tool '%s': %s", reg.name.c_str(), e.what());
		}
	}

	vector<std::pair<string, shared_ptr<ResourceProvider>>> built_resources;
	built_resources.reserve(pending_resources.size());
	for (auto &reg : pending_resources) {
		try {
			shared_ptr<ResourceProvider> provider;
			if (reg.type == "table") {
				provider = make_shared_ptr<TableResourceProvider>(reg.source, reg.format, *reg.db_instance);
			} else if (reg.type == "query") {
				provider = make_shared_ptr<QueryResourceProvider>(reg.source, reg.format, *reg.db_instance,
				                                                  reg.refresh_seconds);
			} else if (reg.type == "resource") {
				provider = make_shared_ptr<StaticResourceProvider>(reg.source, reg.mime_type, reg.description);
			} else {
				// Previously skipped in silence, which published nothing and said
				// nothing. An unknown type is a failure like any other.
				throw InvalidInputException("Unknown pending resource type '" + reg.type + "'");
			}
			built_resources.emplace_back(reg.uri, std::move(provider));
		} catch (const std::exception &e) {
			failures.push_back(RegistrationFailure {"resource", reg.uri, string(e.what())});
			MCP_LOG_ERROR("SERVER", "Failed to register pending resource '%s': %s", reg.uri.c_str(), e.what());
		}
	}

	if (!failures.empty()) {
		MCP_LOG_WARN("SERVER", "%" PRIu64 " queued registration(s) could not be applied; none were applied",
		             static_cast<uint64_t>(failures.size()));
		if (out_failures) {
			*out_failures = std::move(failures);
		}
		return false;
	}

	for (auto &entry : built_tools) {
		target->RegisterTool(entry.first, std::move(entry.second));
	}
	for (auto &entry : built_resources) {
		target->PublishResource(entry.first, std::move(entry.second));
	}
	pending_tools.clear();
	pending_resources.clear();
	return true;
}

//===--------------------------------------------------------------------===//
// MCPServerManager State Introspection
//===--------------------------------------------------------------------===//

vector<ToolMetadataEntry> MCPServerManager::GetToolSnapshot() const {
	lock_guard<mutex> lock(manager_mutex);
	vector<ToolMetadataEntry> entries;

	if (server && server->IsRunning()) {
		// Server is running — get live tools from registry
		auto all_tools = server->GetAllRegisteredTools();
		entries.reserve(all_tools.size());
		for (auto &tool_pair : all_tools) {
			auto &handler = tool_pair.second;
			ToolMetadataEntry entry;
			entry.name = handler->GetName();
			entry.description = handler->GetDescription();
			entry.status = "active";

			// Try to extract SQL-specific metadata via downcast
			auto *sql_handler = dynamic_cast<SQLToolHandler *>(handler.get());
			auto *exec_handler = dynamic_cast<ExecutionSQLToolHandler *>(handler.get());
			if (sql_handler) {
				entry.sql_template = sql_handler->GetSqlTemplate();
				entry.format = sql_handler->GetResultFormat();
				entry.is_builtin = false;
			} else if (exec_handler) {
				entry.sql_template = exec_handler->GetSqlTemplate();
				entry.format = exec_handler->GetResultFormat();
				entry.is_builtin = false;
			} else {
				// Built-in tool (query, describe, export, etc.)
				entry.is_builtin = true;
			}

			// Serialize input schema properties as JSON
			auto schema = handler->GetInputSchema();
			auto *doc = JSONUtils::CreateDocument();
			auto *props = JSONUtils::CreateObject(doc);
			for (const auto &prop : schema.properties) {
				auto *prop_val = JSONUtils::ValueToJSON(doc, prop.second);
				JSONUtils::AddObject(doc, props, prop.first.c_str(), prop_val);
			}
			yyjson_mut_doc_set_root(doc, props);
			entry.parameters_json = JSONUtils::Serialize(doc);
			JSONUtils::FreeDocument(doc);
			string req = "[";
			for (idx_t i = 0; i < schema.required_fields.size(); i++) {
				if (i > 0) {
					req += ",";
				}
				req += "\"" + schema.required_fields[i] + "\"";
			}
			req += "]";
			entry.required_json = req;

			entries.push_back(std::move(entry));
		}
	} else {
		// Server not running — show pending registrations
		entries.reserve(pending_tools.size());
		for (const auto &reg : pending_tools) {
			ToolMetadataEntry entry;
			entry.name = reg.name;
			entry.description = reg.description;
			entry.sql_template = reg.sql_template;
			entry.parameters_json = reg.properties_json;
			entry.required_json = reg.required_json;
			entry.format = reg.format;
			entry.status = "pending";
			entry.is_builtin = false;
			entries.push_back(std::move(entry));
		}
	}

	return entries;
}

vector<ResourceMetadataEntry> MCPServerManager::GetResourceSnapshot() const {
	lock_guard<mutex> lock(manager_mutex);
	vector<ResourceMetadataEntry> entries;

	if (server && server->IsRunning()) {
		// Server is running — get live resources from registry
		auto all_resources = server->GetAllPublishedResources();
		entries.reserve(all_resources.size());
		for (auto &res_pair : all_resources) {
			ResourceMetadataEntry entry;
			entry.uri = res_pair.first;
			auto &provider = res_pair.second;
			entry.description = provider->GetDescription();
			entry.mime_type = provider->GetMimeType();
			entry.status = "active";

			// Determine type from provider class
			if (dynamic_cast<TableResourceProvider *>(provider.get())) {
				entry.type = "table";
			} else if (dynamic_cast<QueryResourceProvider *>(provider.get())) {
				entry.type = "query";
			} else if (dynamic_cast<StaticResourceProvider *>(provider.get())) {
				entry.type = "resource";
			}

			entries.push_back(std::move(entry));
		}
	} else {
		// Server not running — show pending registrations
		entries.reserve(pending_resources.size());
		for (const auto &reg : pending_resources) {
			ResourceMetadataEntry entry;
			entry.uri = reg.uri;
			entry.type = reg.type;
			entry.description = reg.description;
			entry.mime_type = reg.mime_type;
			entry.source = reg.source;
			entry.format = reg.format;
			entry.status = "pending";
			entries.push_back(std::move(entry));
		}
	}

	return entries;
}

MCPServerConfig MCPServerManager::GetServerConfigSnapshot() const {
	lock_guard<mutex> lock(manager_mutex);
	if (server) {
		return server->GetConfig();
	}
	return MCPServerConfig {};
}

bool MCPServerManager::HasServerConfig() const {
	lock_guard<mutex> lock(manager_mutex);
	return server != nullptr;
}

} // namespace duckdb
