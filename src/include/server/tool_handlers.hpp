#pragma once

#include "duckdb.hpp"
#include "duckdb_compat.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"
#include "json_utils.hpp"

namespace duckdb {

//! Check if a query is allowed based on its parsed statement type.
//! Uses conn.Prepare() to get the actual StatementType, then checks against
//! allowed/denied type name lists (e.g., "SELECT", "INSERT", "DROP").
//! Fails closed: unparseable queries are denied.
bool IsQueryAllowedByType(DatabaseInstance &db, const string &query, const vector<string> &allowed_types,
                          const vector<string> &denied_types);

//! Check if a pre-parsed statement type is allowed by the allowlist/denylist.
//! Use this overload when the StatementType is already known to avoid redundant Prepare() calls.
bool IsQueryAllowedByType(StatementType type, const vector<string> &allowed_types, const vector<string> &denied_types);

//! Prepare a connection for running caller-supplied SQL on behalf of the read-only
//! tools (query, describe, export). Two engine-level controls, applied to THIS
//! connection only (the host session and operator-defined tools are untouched):
//!  1. The connection's file system is replaced by one that refuses every access, so
//!     replacement scans, macros, views, quoted or computed function names and
//!     readers missing from the textual denylist cannot reach a file. Skipped when
//!     the operator ran SET enable_external_access=false: DuckDB then enforces
//!     allowed_directories / allowed_paths itself.
//!  2. The connection is marked read-only, so mcp_* functions that change server
//!     state (publish, start, stop, call a remote tool) refuse to run (see
//!     RequireNotReadOnlyTool).
void RestrictConnectionForReadOnlyTool(Connection &conn);

//! True if this context belongs to a read-only tool connection.
bool IsReadOnlyToolContext(ClientContext &context);

//! Throws PermissionException when called from read-only tool SQL. Call it first in
//! every mcp_* function that changes server or registry state.
void RequireNotReadOnlyTool(ClientContext &context, const char *function_name);

//! Parse `sql` and decide whether a read-only tool may run it: exactly one statement,
//! and that statement is a SELECT or a plain EXPLAIN of a SELECT. EXPLAIN ANALYZE runs
//! the statement it wraps, so it is refused. Returns "" if allowed, else the reason
//! (such as "got DELETE"). Throws the parser's exception on a syntax error.
string ValidateReadOnlyToolSQL(Connection &conn, const string &sql);

//! Function policy of the read-only tools (query, describe, export). The name denylist always applies.
//! With `allowlist` set, a function name must also be on the built-in allowlist
//! (src/server/function_allowlist.inc) or in `extra_allowed`.
struct ReadToolFunctionPolicy {
	bool allowlist = false;
	//! Names the operator added with query_allow_functions, lower case.
	unordered_set<string> extra_allowed;
};

//! Walk the parsed statement (a SELECT, or EXPLAIN of one) and return "" if every function name it calls is
//! allowed by `policy`, else the refusal text. Always "" in denylist mode. The walk reads the AST, so quoted
//! names, comments and a schema prefix are already resolved. Call after ValidateReadOnlyToolSQL.
string CheckFunctionAllowlist(Connection &conn, const string &sql, const ReadToolFunctionPolicy &policy);

//! Check if a statement type is read-only (suitable for the query/export/describe tools).
//! Only SELECT and EXPLAIN are considered read-only.
bool IsReadOnlyStatementType(StatementType type);

// Result structure for tool calls
struct CallToolResult {
	bool success = false;
	Value result;
	string error_message;
	//! True when the arguments were bad (unparseable, or a required field missing). That is a
	//! protocol problem and the server answers with a JSON-RPC error. Any other failure ran the
	//! tool and failed, and the server answers with a result that has isError:true.
	bool invalid_input = false;

	static CallToolResult Success(const Value &result) {
		CallToolResult call_result;
		call_result.success = true;
		call_result.result = result;
		return call_result;
	}

	static CallToolResult Error(const string &error) {
		CallToolResult call_result;
		call_result.success = false;
		call_result.error_message = error;
		return call_result;
	}

	static CallToolResult InvalidInput(const string &error) {
		auto call_result = Error(error);
		call_result.invalid_input = true;
		return call_result;
	}
};

// Tool input schema for validation
struct ToolInputSchema {
	string type = "object";
	unordered_map<string, Value> properties;
	vector<string> required_fields;

	bool ValidateInput(const Value &input) const;
	Value ToJSON() const;
};

// Parse properties and required JSON into ToolInputSchema
ToolInputSchema ParseToolInputSchema(const string &properties_json, const string &required_json);

// Interrupts a tool's connection when the current tool call's query_timeout_ms
// passes (#104). Construct one right after the handler's Connection: it covers
// every query run on that connection until it goes out of scope. It does nothing
// when the timeout is 0, outside ToolHandler::Call, or on Emscripten (no threads).
class QueryDeadline {
public:
	explicit QueryDeadline(Connection &conn);
	~QueryDeadline();
	QueryDeadline(const QueryDeadline &) = delete;
	QueryDeadline &operator=(const QueryDeadline &) = delete;

private:
	struct State;
	unique_ptr<State> state;
};

// Marks the calling thread as inside mcp_server_send_request: a tool runs there on the
// thread of the outer query, which can be a DuckDB worker thread. Resizing the thread
// pool from that thread would make the pool join the thread it is running on (#113).
class NestedToolCall {
public:
	NestedToolCall();
	~NestedToolCall();
	NestedToolCall(const NestedToolCall &) = delete;
	NestedToolCall &operator=(const NestedToolCall &) = delete;
	static bool Active();
};

// Abstract base class for tool handlers
class ToolHandler {
public:
	virtual ~ToolHandler() = default;

	// Run Execute() under a query timeout (0 = none). If a QueryDeadline fired
	// during the call, the result is a timeout error naming the setting, rather than
	// DuckDB's bare "Interrupted!".
	CallToolResult Call(const Value &arguments, uint32_t query_timeout_ms);

	// Execute tool with given arguments
	virtual CallToolResult Execute(const Value &arguments) = 0;

	// Tool metadata
	virtual string GetName() const = 0;
	virtual string GetDescription() const = 0;
	virtual ToolInputSchema GetInputSchema() const = 0;
};

// Query tool handler - executes SQL queries
class QueryToolHandler : public ToolHandler {
public:
	QueryToolHandler(DatabaseInstance &db, const vector<string> &allowed_queries = {},
	                 const vector<string> &denied_queries = {}, const string &default_format = "json",
	                 const ReadToolFunctionPolicy &policy = ReadToolFunctionPolicy());

	CallToolResult Execute(const Value &arguments) override;
	string GetName() const override {
		return "query";
	}
	string GetDescription() const override {
		return "Execute a read-only SQL query and return results. "
		       "Supported formats: json (default), jsonl, csv, markdown.";
	}
	ToolInputSchema GetInputSchema() const override;

private:
	DatabaseInstance &db_instance;
	vector<string> allowed_queries;
	vector<string> denied_queries;
	string default_result_format;
	ReadToolFunctionPolicy function_policy;

	string FormatResult(QueryResult &result, const string &format) const;
};

// Describe tool handler - describes tables and queries
class DescribeToolHandler : public ToolHandler {
public:
	DescribeToolHandler(DatabaseInstance &db, const vector<string> &allowed_queries = {},
	                    const vector<string> &denied_queries = {},
	                    const ReadToolFunctionPolicy &policy = ReadToolFunctionPolicy());

	CallToolResult Execute(const Value &arguments) override;
	string GetName() const override {
		return "describe";
	}
	string GetDescription() const override {
		return "Get table or query schema information";
	}
	ToolInputSchema GetInputSchema() const override;

private:
	DatabaseInstance &db_instance;
	vector<string> allowed_queries;
	vector<string> denied_queries;
	ReadToolFunctionPolicy function_policy;

	Value DescribeTable(const string &table_name) const;
	Value DescribeQuery(const string &query) const;
};

// Export tool handler - exports query results to various formats
class ExportToolHandler : public ToolHandler {
public:
	ExportToolHandler(DatabaseInstance &db, const vector<string> &allowed_queries = {},
	                  const vector<string> &denied_queries = {}, bool allow_file_output = false,
	                  const ReadToolFunctionPolicy &policy = ReadToolFunctionPolicy());

	CallToolResult Execute(const Value &arguments) override;
	string GetName() const override {
		return "export";
	}
	string GetDescription() const override;
	ToolInputSchema GetInputSchema() const override;

private:
	DatabaseInstance &db_instance;
	vector<string> allowed_queries;
	vector<string> denied_queries;
	bool allow_file_output;
	ReadToolFunctionPolicy function_policy;

	string ExportToFile(QueryResult &result, const string &format, const string &output_path) const;
	string FormatData(QueryResult &result, const string &format) const;
};

// SQL tool handler - executes predefined SQL templates with parameters
class SQLToolHandler : public ToolHandler {
public:
	SQLToolHandler(const string &name, const string &description, const string &sql_template,
	               const ToolInputSchema &input_schema, DatabaseInstance &db, const string &result_format = "json");

	CallToolResult Execute(const Value &arguments) override;
	string GetName() const override {
		return tool_name;
	}
	string GetDescription() const override {
		return tool_description;
	}
	ToolInputSchema GetInputSchema() const override {
		return input_schema;
	}

	// Accessors for state introspection
	const string &GetSqlTemplate() const {
		return sql_template;
	}
	const string &GetResultFormat() const {
		return result_format;
	}

private:
	string tool_name;
	string tool_description;
	string sql_template;
	ToolInputSchema input_schema;
	DatabaseInstance &db_instance;
	string result_format;

	string SubstituteParameters(const string &template_sql, const JSONArgumentParser &parser) const;
	CompatNamedParamMap<BoundParameterData> BuildNamedParameters(const JSONArgumentParser &parser) const;
};

// Execution SQL tool handler - executes multi-statement SQL templates with prepared binding
class ExecutionSQLToolHandler : public ToolHandler {
public:
	ExecutionSQLToolHandler(const string &name, const string &description, const string &sql_template,
	                        const ToolInputSchema &input_schema, DatabaseInstance &db, const string &bindings_json,
	                        const string &result_format = "json");

	CallToolResult Execute(const Value &arguments) override;
	string GetName() const override {
		return tool_name;
	}
	string GetDescription() const override {
		return tool_description;
	}
	ToolInputSchema GetInputSchema() const override {
		return input_schema;
	}

	// Accessors for state introspection
	const string &GetSqlTemplate() const {
		return sql_template;
	}
	const string &GetResultFormat() const {
		return result_format;
	}

private:
	string tool_name;
	string tool_description;
	string sql_template;
	ToolInputSchema input_schema;
	DatabaseInstance &db_instance;
	string result_format;

	// Parsed at construction time from bindings_json
	bool per_statement_bindings; // true = array form, false = object form
	vector<unordered_map<string, string>> statement_binding_specs;
	// Each inner map: param_name -> json_schema_type

	CompatNamedParamMap<BoundParameterData>
	BuildNamedParameters(const JSONArgumentParser &parser, const unordered_map<string, string> &binding_spec) const;
};

// List tables tool handler - lists all tables (and optionally views) in the database
class ListTablesToolHandler : public ToolHandler {
public:
	ListTablesToolHandler(DatabaseInstance &db);

	CallToolResult Execute(const Value &arguments) override;
	string GetName() const override {
		return "list_tables";
	}
	string GetDescription() const override {
		return "List all tables in the database, optionally including views. "
		       "Returns table names, schemas, row counts, and column counts.";
	}
	ToolInputSchema GetInputSchema() const override;

private:
	DatabaseInstance &db_instance;
};

// Database info tool handler - provides comprehensive database overview
class DatabaseInfoToolHandler : public ToolHandler {
public:
	DatabaseInfoToolHandler(DatabaseInstance &db);

	CallToolResult Execute(const Value &arguments) override;
	string GetName() const override {
		return "database_info";
	}
	string GetDescription() const override {
		return "Get comprehensive database information including attached databases, "
		       "schemas, tables, views, and loaded extensions.";
	}
	ToolInputSchema GetInputSchema() const override;

private:
	DatabaseInstance &db_instance;

	Value GetDatabasesInfo() const;
	Value GetSchemasInfo() const;
	Value GetTablesInfo() const;
	Value GetViewsInfo() const;
	Value GetExtensionsInfo() const;
};

// Execute tool handler - executes DDL/DML statements (INSERT, UPDATE, DELETE, CREATE, etc.)
class ExecuteToolHandler : public ToolHandler {
public:
	ExecuteToolHandler(DatabaseInstance &db, bool allow_ddl = true, bool allow_dml = true, bool allow_load = false,
	                   bool allow_attach = false, bool allow_set = false);

	CallToolResult Execute(const Value &arguments) override;
	string GetName() const override {
		return "execute";
	}
	string GetDescription() const override {
		return "Execute DDL (CREATE, DROP, ALTER) or DML (INSERT, UPDATE, DELETE) statements. "
		       "Returns affected row count for DML, success status for DDL.";
	}
	ToolInputSchema GetInputSchema() const override;

private:
	DatabaseInstance &db_instance;
	bool allow_ddl;
	bool allow_dml;
	bool allow_load;   // LOAD, UPDATE_EXTENSIONS
	bool allow_attach; // ATTACH, DETACH, COPY_DATABASE
	bool allow_set;    // SET, VARIABLE_SET, PRAGMA

	// Uses DuckDB's StatementType enum for robust statement classification
	bool IsSafeDDLStatement(StatementType type) const;
	bool IsLoadStatement(StatementType type) const;
	bool IsAttachStatement(StatementType type) const;
	bool IsSetStatement(StatementType type) const;
	bool IsDMLStatement(StatementType type) const;
	bool IsAllowedStatement(StatementType type) const;
};

} // namespace duckdb
