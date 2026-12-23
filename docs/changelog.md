# Changelog

All notable changes to the DuckDB MCP Extension.

---

## v2.5.0

### Security

- **The `query`, `describe` and `export` tools are read-only in fact.** Their connections cannot open files (use `SET allowed_directories` with `SET enable_external_access = false` to allow chosen paths), cannot run `EXPLAIN ANALYZE`, and cannot call the `mcp_*` functions that change server state or act on an attached MCP server (see below). **Behaviour change:** a view or macro over a file reader no longer works through these tools by default.
- **`require_auth: true` without an `auth_token` refuses to start** (HTTP and HTTPS).
- **A host name that starts with `127.` is no longer treated as loopback.** Only a literal 127.0.0.0/8 address is.
- **The stdio server no longer logs request or response bodies at DEBUG.** Bodies are redacted as on the client side; `DUCKDB_MCP_LOG_UNSAFE_BODIES=1` opts back in.
- **The `query`, `describe` and `export` tools run in a read-only transaction.** A data-modifying CTE is refused. **Behaviour change:** `nextval`, `setval` and `force_checkpoint` are refused; use the `execute` tool, which is off by default.
- **More names are refused in `query`, `describe` and `export`.** **Behaviour change:** these tools refuse `getenv`, `query()`, `json_execute_serialized_sql`, `mcp_server_status`, any `U&"..."` identifier, and functions that change engine or process state, such as `enable_logging` and `checkpoint`.
- **The `query`, `describe` and `export` tools refuse the functions that act on an attached MCP server** (#130). Up to v2.4.0 a read-only session could call an attached server through these tools. v2.5.0 refuses it. **Behaviour change:** these ten names are refused: `mcp_call_tool`, `mcp_get_resource`, `mcp_get_prompt`, `mcp_list_resources`, `mcp_list_prompts`, `mcp_reconnect_server`, `mcp_server_health`, `mcp_get_diagnostics`, `mcp_publish_execution_tool` and `mcp_list_tools`. The zero-argument table `mcp_list_tools()` is refused too. `mcp_tools()` stays allowed.
- **`extension_repository_url` is refused by `query`, `describe` and `export`** (#129), because it sends a network request to a host the query names (DuckDB next). `duckdb_grammar_changes` stays allowed.
- **The shell's history and last result are out of reach of `query`, `describe` and `export`.** `shell_history` and the CLI's `_` table are refused.
- **An `auth_token` made only of white space counts as no token.**
- Known limit: a table, view or CTE named `_` is refused by `query`, `describe` and `export` at some spellings, such as `FROM _`; rename it.

### Changed

- **A failed tool call is a result with `isError: true`, not a JSON-RPC error** (#124).
  A SQL error, a policy denial or an execution error used to answer with error
  code -32003. It now answers with a normal result whose `content` holds the same
  message and which carries `"isError": true`, as the MCP spec says. Protocol
  problems stay JSON-RPC errors: unknown tool (-32002), missing tool name, and bad
  arguments (unparseable, or a required field missing; -32003). Clients that
  matched on -32003 for SQL errors must read `isError`. `mcp_call_tool` returns
  `MCP_ERROR: <text>` for an `isError: true` result (all text items joined with
  newlines; the whole result JSON when there is no text item), as it does for a JSON-RPC
  error; this also applies to results from other vendors' servers, which came back
  as raw JSON before. Other results are returned unchanged.
- **A thread-count change from inside `mcp_server_send_request` is refused** (#113).
  There, the `execute` tool refuses `SET`, `RESET` and `PRAGMA` on `threads`,
  `worker_threads` and `external_threads`, and the thread count stays as it was. On
  `windows_amd64_mingw` the statement failed with "No such process". Other `SET`
  statements still work. The stdio and HTTP transports are unchanged.
- **NaN and Infinity in JSON and JSONL output are the strings `"NaN"`, `"Infinity"`
  and `"-Infinity"`** (#124), not `null`, so they differ from SQL NULL. A DOUBLE or
  FLOAT column can now hold a string in JSON output. Only top-level DOUBLE and
  FLOAT values changed; NaN and Infinity inside a LIST, STRUCT or MAP are unchanged.
- **Resource paths carry the extension of their mimeType** (#100). Readers
  recognise a file by its extension, so `read_markdown('mcp://srv/note://readme')`
  failed with "File is not a markdown file" although mcpfs could read it.
  A wildcard `mcp://` glob now hands back each match with the extension of its
  declared mimeType — `.md` for `text/markdown`, `.json` for `application/json`,
  `.html` for `text/html` — and mcpfs opens such a name: the exact URI first,
  then the URI without the extension, provided the server declares the matching
  mimeType for it. Other types, resources without a mimeType, and names that
  already end in the extension are unchanged. A resource whose extended name
  would collide with another listed resource keeps its bare name.

  **Breaking:** the default URI of `mcp_publish_table` gains the format's
  extension — `data://tables/<table>.json` for `json`, `.md` for `markdown`.
  `csv`, `jsonl` and `text` keep the bare default. Clients that requested the
  old default URI must add the extension.

## v2.4.0

Ships against **DuckDB v2.0.0**, the community registry's default since
duckdb/community-extensions#3154. v1.5.6 is still built and tested as the
registry's variant. Read **Changed** before upgrading an HTTP deployment
that serves browser clients.

### Added

- **`query_timeout_ms` server option** (#104). MCP clients time out on their
  side, but the server used to run an abandoned query to completion, so slow
  queries piled up and slowed every other request. With `query_timeout_ms` set,
  a tool call's SQL is interrupted at the deadline (`Connection::Interrupt()`)
  and the call returns `Query cancelled: it ran longer than query_timeout_ms
  (N ms)`. The default, 0, keeps the old behaviour.

### Changed

- **The server negotiates the protocol version, and HTTP enforces the
  Streamable HTTP rules** (#107). `initialize` used to answer `2024-11-05`
  whatever the client asked. It now echoes `2024-11-05`, `2025-06-18` or
  `2025-11-25`, and answers `2025-11-25` to anything else. `2025-03-26` is not
  offered: it requires JSON-RPC batches, which the server rejects.
  - HTTP: a present but unsupported `MCP-Protocol-Version` header gets 400. A
    missing one is accepted.
  - HTTP, **breaking**: a request whose `Origin` header is not in
    `cors_origins` now gets 403, on every route and before authentication. The
    new `origin_policy` option (`reject` default, `loopback`, `allow`) sets what
    an unlisted Origin gets. Requests without an `Origin` header are unaffected.
- **DuckDB v2.0.0 is the shipped line** (#109). The submodule is pinned to the
  v2.0.0 tag; CI builds v2.0.0 (all platforms), the v1.5.6 variant, and the
  v2.0-cyanoptera tip as the next line.

### Fixed

- **`ping` answers with an empty result** (#106) instead of `-32601 Method not
  found`, on every transport.
- **HTTP: `GET` and `DELETE` on `/` and `/mcp` return 405** with `Allow: POST`
  (#105), not 404. Streamable HTTP clients read 405 as "no SSE stream offered".
- **Error responses are valid JSON** (#114). `mcp_server_test` and
  `mcp_server_send_request` spliced DuckDB's JSON-formatted exception text into
  hand-built JSON; responses also now always carry `"id"`, as `null` when the
  request's id is unknown.
- **`serverInfo.version` reports the release.** It had said `2.0.0` since v2.1.

## v2.3.2 and earlier

These notes sat under "Unreleased" when v2.2.0 – v2.3.2 were tagged; the fixes
below first shipped in v2.3.2.

### Fixed

- **A failed registration no longer reports a successful server start** (#84).
  `ApplyRegistrationsTo()` returned `void`, `StartServer()` ignored what happened
  inside it, and the pending queue was cleared either way. A queued tool or
  resource that threw when it was applied — malformed `properties_json`, for
  instance, which is only parsed at that point — was logged and then forgotten:
  `mcp_server_start()` reported success, the server came up, and the tool simply
  was not there. The operator saw a clean startup, the client saw a missing tool,
  and nothing anywhere said it had failed to register.

  Registrations are now built before any of them is applied, so the outcome is
  all-or-nothing. If any of them cannot be built, none are registered, the queue
  is left intact, the server is stopped again and the status struct comes back
  with `success`/`running` false and a message naming each failure. Publishing a
  name that is already queued now replaces that entry rather than appending a
  duplicate, matching what happens against a running server and giving a way to
  correct a bad queued registration. An unknown pending resource type, previously
  skipped in silence, is reported like any other failure.

- **`mcp://` globs are globs, span every page, and raise on error** (#84).
  `MCPFileSystem::Glob()` called `resources/list` once and never followed
  `nextCursor`, so only the first page of a paginated server was ever considered;
  it matched with `StringUtil::Contains()` rather than glob semantics, so `*.csv`
  matched nothing at all while a wildcard-free pattern naming no resource could
  match plenty; and the whole body sat inside `catch (...) {}`, so a missing
  attachment, a dead transport or a JSON-RPC error came back as an empty match
  list. Three ways to get a short or wrong file list, none of which raised.

  Matching now uses DuckDB's glob semantics over every page of `resources/list`,
  a wildcard-free pattern names exactly one resource, and errors propagate.
  `MCPConnection` gained `ListResourcesPage()` and `ListAllResources()`; the
  existing `ListResources()` still returns a single page.

- **Markdown cells can no longer add rows or columns** (#84).
  `EscapeMarkdownCell()` escaped only `|`. A cell holding a newline split one
  result row into several rendered table rows, and a backslash immediately before
  a pipe produced `\\|` — an escaped backslash followed by a live pipe — which
  split the row into extra cells. Anything parsing the markdown back, which is
  the point of formatting it, saw rows and columns that were never in the result
  set, and row counts changed silently. Backslashes are now escaped, and CR, LF
  and CRLF become a single `<br>` inside the cell.

- **stdio transport: stdout now carries nothing but JSON-RPC** (#74). JSON-RPC over
  stdio requires file descriptor 1 to hold framed protocol messages and nothing else,
  but several writers reach it without going through the transport. The DuckDB CLI
  installs its own log storage globally and prints every `DUCKDB_LOG_WARNING` to
  stdout wrapped in ANSI colour codes, so a warning raised *inside* a query the client
  triggered via `tools/call` — a deprecated `->` lambda, an extension warning on an
  unreadable file — landed mid-stream and its trailing `\033[00m` reset prefixed the
  next response line. A strict client then dropped a *successful* response, silently.
  `SET logging_storage='stdout'`, the terminal progress bar and any third-party
  `printf` did the same.

  Rather than filter an open-ended set of writers, the stdio transport now takes the
  descriptor away from them: on connect it duplicates stdout to a private handle that
  only the transport writes to, and points fd 1 at stderr for the duration of the
  session. Stray output is diverted, not suppressed — it still reaches stderr, which
  is the channel a supervisor collects. stdout is restored when the session ends.

- MCP console logging (`SET mcp_console_logging = true`) now writes every level to
  stderr. Non-error levels went to stdout, which corrupted the protocol stream of a
  running stdio server. The option has always been documented as
  "Enable MCP logging to console/stderr".

### Documentation

- Server usage guide: document stdout ownership under the stdio transport, and how to
  silence the CLI's per-statement `Success` rendering during the init-script setup
  phase, which happens before the server starts and is outside the transport's reach.

---

## v2.1.2

### Fixed

- `mcp_publish_tool`: a schema property the SQL template never references no longer
  breaks every call to the tool. The prepared-statement path bound all declared
  properties, so DuckDB rejected the excess with
  `Invalid Input Error: Parameter argument/count mismatch, identifiers of the excess
  parameters: <name>`. Parameters are now filtered to those the statement expects,
  matching `mcp_publish_execution_tool`, which already did this. Regression since
  v2.0.0, when prepared binding replaced string interpolation.

### Documentation

- Custom tools guide: document `$param` in table function arguments (positional and
  named), and the `COALESCE($param, default)` idiom for optional parameters that feed
  a table function argument.

---

## v2.0.0

### Security (15 bugs fixed from security audit)

- Fixed SQL injection in `DescribeTable`, `DescribeQuery`, `ListTables`, `ExportToolHandler`, and `SQLToolHandler` parameter substitution
- Fixed arbitrary file write via `ExportToolHandler` (path escaping + query allowlist enforcement)
- Fixed broken `ValidateAuthentication` stub (was always returning true)
- Fixed LD_PRELOAD injection: replaced `execvp` with `execve` + sanitized environment, blocked dangerous env vars
- Fixed command allowlist basename shortcut allowing PATH hijacking (removed entirely, exact match only)
- Fixed permissive mode default: `SetAllowedCommands` now locks on any call (deny-all by default)
- Fixed arbitrary config file read via `from_config_file` (validated against configured `mcp_server_file`)
- Fixed pipe FD leaks to child process (`O_CLOEXEC`)
- Fixed zombie processes from non-blocking `waitpid` (SIGTERM -> wait -> SIGKILL escalation)
- Fixed timing attack on HTTP auth token (constant-time comparison)
- Fixed unescaped data in JSON construction (`EscapeJsonString` helper)
- Fixed exception messages reflected to HTTP clients (generic error message)

### Security - Controllable Behaviors (6 items hardened)

- Query allowlist/denylist now uses statement type classification, not substring matching
- Execute tool DDL permissions split into fine-grained categories (`allow_ddl`, `allow_dml`, `allow_load`, `allow_attach`, `allow_set`)
- CORS defaults to disabled; configurable via `cors_origins` (empty/wildcard/comma-separated)
- URL prefix matching now enforces component boundary (prevents subdomain confusion)
- `/health` endpoint configurable: `enable_health_endpoint`, `auth_health_endpoint`
- `mcp_server_send_request` auto-disabled when `require_auth=true` (prevents auth bypass)

### Architecture

- **Per-instance state (`MCPInstanceState`)**: Replaced global singletons with per-`DatabaseInstance` state via `ObjectCache`. Multiple DuckDB instances no longer share server/config/connection state. (closes #38)
- **Thread-safe server access**: `MCPServerManager` now provides locked accessor methods (`PublishResource`, `RegisterTool`, `AllowsDirectRequests`, `GetServerStats`) eliminating TOCTOU races from raw `GetServer()` pointer access
- **Atomic `process_pid`**: `StdioTransport` `process_pid` changed to `std::atomic<int>` to fix data race between `IsProcessRunning` and `StopProcess`

### New Features

- **Prepared statement binding for `mcp_publish_tool`**: Tool parameters are now bound using DuckDB's prepared statement API with proper type conversion (`string` → VARCHAR, `integer` → BIGINT, `number` → DOUBLE, `boolean` → BOOLEAN). Falls back to string interpolation for non-preparable templates (e.g., macros). Safer and more efficient than string interpolation alone.
- **Multi-statement execution tools (`mcp_publish_execution_tool`)**: New function for publishing tools that execute multiple semicolon-separated SQL statements. Supports global or per-statement parameter binding specs. Returns the result of the last statement.
- **Type-aware JSON serialization**: JSON and JSONL output formats now emit numbers unquoted and booleans as `true`/`false` instead of quoting all values as strings. Produces spec-compliant JSON that clients can parse without type coercion. NaN and Infinity values are serialized as `null`.
- **Prompts capability**: Server now advertises `prompts` capability with `listChanged: true`. `prompts/list` and `prompts/get` MCP methods are fully implemented, backed by the template manager.
- **Text output format**: New `text` format for query results (plain text, tab-separated)
- **JSONL output format**: New `jsonl` format (one JSON object per line)
- **Markdown pipe escaping**: Pipe characters in cell values properly escaped in markdown output (closes #54)
- **Configurable CORS**: `cors_origins` server config option
- **Configurable health endpoint**: `enable_health_endpoint` and `auth_health_endpoint` options
- **Direct request gating**: `allow_direct_requests` and `allow_direct_requests_explicit` config options

### Bug Fixes

- Fixed double query execution in `ExportToolHandler` (#51)
- Fixed constant-time token comparison still leaking token length (#50, #39)
- Fixed JSON output format not escaping double quotes (#52)
- Fixed non-string JSON values silently dropped in config parsing (#47)
- Fixed CORS disabled test to include Origin header (#42)
- Fixed format fallback failure (#43)
- Fixed CSV output to use RFC 4180 quoting (#29)
- Fixed use-after-free in registry pointer access (#24)
- Fixed partial write handling in `WriteToProcess` (pipe I/O)
- Fixed double connection registration in `MCPStorageAttach`
- Server capability parsing from initialize response (#44)
- Deduplicated HTTP server setup (`StartHTTPServer` helper, #40)
- Error leak fixes, client stubs, registration failure surfacing (#28)

### Breaking Changes

- **Type-aware JSON output**: JSON and JSONL formats now emit numeric values unquoted (`{"id":1}` instead of `{"id":"1"}`) and booleans as `true`/`false`. Clients that rely on string comparison of JSON output or expect all values to be strings will need updating.
- Per-instance state means global state is no longer shared across database instances
- Command allowlist behavior changed: empty allowlist now means "deny all" (was "allow all")
- Basename shortcuts removed from command allowlist (exact match only)

---

## v1.5.2

### New Features

**PRAGMA Functions**

- All server management and publishing functions now have `PRAGMA` versions that produce no output
- `PRAGMA mcp_server_start('transport')`, `PRAGMA mcp_server_stop`, etc.
- `PRAGMA mcp_publish_tool(...)`, `PRAGMA mcp_publish_table(...)`, `PRAGMA mcp_publish_query(...)`, `PRAGMA mcp_publish_resource(...)`, `PRAGMA mcp_register_prompt_template(...)`
- PRAGMA versions support the same queuing behavior as SELECT versions (publish before server starts)
- Recommended for init scripts where return values are not needed

**Config Mode**

- `PRAGMA mcp_config_begin` / `PRAGMA mcp_config_end` to suppress output from SELECT versions of MCP functions
- Useful for backward compatibility with existing `SELECT`-based init scripts
- Side effects still execute; only the result output is suppressed

**COMMAND Option in ATTACH**

- New `COMMAND` option for the `ATTACH` statement: `ATTACH '' AS srv (TYPE mcp, COMMAND 'python3', ARGS '["server.py"]')`
- Provides an explicit alternative to overloading the ATTACH path slot
- When both `COMMAND` and a path are provided, `COMMAND` takes priority

### Internal Changes

- Refactored server functions to extract `*Core()` implementations (taking `ClientContext &`) from scalar wrappers
- PRAGMA wrappers and scalar wrappers both delegate to the same core functions
- Config mode flag stored in `MCPConfiguration` struct, accessed via `MCPConfigManager::IsConfigMode()`

---

## v1.4.0

### New Features

**HTTP/HTTPS Transport**

- New `http` and `https` transport types for the MCP server
- Enables browser-based clients and HTTP-compatible tools to connect
- Built on cpp-httplib (bundled with DuckDB)

**HTTP Authentication**

- Bearer token authentication support
- Configurable via `auth_token` in server config
- Proper HTTP status codes:
    - `401 Unauthorized` when no credentials provided
    - `403 Forbidden` when invalid credentials provided
- `WWW-Authenticate: Bearer` header for authentication challenges

**HTTP Endpoints**

- `/health` - Health check endpoint returning `{"status":"ok"}`
- `/` and `/mcp` - MCP JSON-RPC endpoints (POST)
- Full CORS support for browser clients

**HTTPS Support**

- SSL/TLS support when OpenSSL is available
- Configure with `ssl_cert_path` and `ssl_key_path`

### Configuration

New config options for HTTP transport:

```sql
SELECT mcp_server_start('http', 'localhost', 8080, '{
    "auth_token": "your-secret-token",
    "ssl_cert_path": "/path/to/cert.pem",
    "ssl_key_path": "/path/to/key.pem"
}');
```

### Testing

- Added HTTP transport test suite (`test/http/test_http_transport.sh`)
- Tests cover health endpoint, authentication, MCP protocol, and CORS

---

## v1.3.2

### New Features

**`mcp_publish_resource` Function**

- New SQL function for publishing static content as MCP resources
- Parameters: `(uri, content, mime_type, description)`
- Useful for configuration files, documentation, or any static data

**Publish Before Server Starts (Queuing)**

- All publish functions (`mcp_publish_tool`, `mcp_publish_table`, `mcp_publish_query`, `mcp_publish_resource`) can now be called before the server starts
- Registrations are queued and automatically applied when the server starts
- Enables cleaner initialization scripts

**Improved Parameter Handling**

- SQL tool parameters now correctly handle all JSON types (integer, boolean, string)
- Previously, integer parameters like `{"id": 1}` were not substituted correctly

### Bug Fixes

- Fixed SQL parameter substitution for non-string JSON values in custom tools

---

## v1.3.1

### Bug Fixes

- **MCP notifications no longer cause "Method not found" errors** (Issue #9)
    - Server now properly handles JSON-RPC notifications (messages without `id` field)
    - `notifications/initialized`, `notifications/cancelled`, `notifications/progress` are now silently accepted
    - Unknown notifications are ignored per MCP spec (no error response sent)

---

## v1.3.0

### New Features

**Memory Transport for Testing**

- Added `mcp_server_start('memory')` transport for in-process testing
- New `mcp_server_send_request()` function for sending JSON-RPC requests directly to a running server
- Enables comprehensive unit testing without external processes

**Markdown Output Format**

- Query tool now supports `format` parameter with options: `json` (default), `markdown`, `csv`
- Markdown format is more token-efficient for LLM contexts - column names appear once in headers rather than repeated per row
- Server configuration option `default_result_format` to set default format

**Server Configuration Options**

- New JSON config parameter for `mcp_server_start()`:
    - `enable_query_tool`, `enable_describe_tool`, `enable_list_tables_tool`
    - `enable_database_info_tool`, `enable_export_tool`, `enable_execute_tool`
    - `default_result_format`: "json" | "markdown" | "csv"
- Fine-grained control over which tools are exposed to MCP clients

**`mcp_publish_tool` Function**

- New SQL function for publishing custom parameterized tools
- 5-param version: `(name, description, sql_template, properties_json, required_json)`
- 6-param version: adds optional format (json, csv, markdown)
- Parameters in SQL template use `$name` syntax

**Server Statistics**

- `mcp_server_status()` now reports `requests_received`, `responses_sent`, and `errors_returned` counters

**Shared `ResultFormatter` Utility**

- Consolidated JSON/CSV/Markdown formatting code used by both tool handlers and resource providers

### Bug Fixes

- **MCP protocol compliance for Claude Code compatibility** (critical)
    - Initialize response now includes `protocolVersion` and `serverInfo` at top level
    - Capabilities changed from booleans to objects with `listChanged`/`subscribe` sub-fields per MCP spec
    - `tools/list` inputSchema is now a nested object instead of escaped string
    - `tools/list` properties follow JSON Schema compliance (object with property names as keys)
    - JSON-typed values are now parsed and inlined instead of escaped as strings

- **Format validation returns errors instead of silent fallback** (Issue #8)
    - Unsupported formats (jsonl, table, box, parquet for inline) now return clear error messages
    - Previously would silently fall back to confusing tab-separated output

- **Fixed describe tool for query schema inspection**
    - The describe tool's `query` argument was broken (used `PREPARE` + `DESCRIBE stmt` which DuckDB doesn't support)
    - Changed to use `DESCRIBE ()` syntax

- **Examples work without icu extension**
    - Replaced `CURRENT_DATE` with `NOW()::TIMESTAMP::DATE` in all examples

### Examples & Documentation

- Simplified examples (01-10) to use direct DuckDB invocation instead of wrapper scripts
- Added specialized agent examples (07-devops, 08-web-api, 09-docs, 10-developer)
- Added Claude Code agent definitions for IDE integration
- Updated README with server tools documentation
- Improved `05-custom-tools` example with macro tables, `mcp_publish_tool` usage, and JSON-RPC examples

### Testing

- Added comprehensive memory transport tests (`mcp_memory_transport.test`)
- Added server configuration tests (`mcp_server_config.test`)
- Added resource publishing tests (`mcp_resource_publishing.test`)
- Added MCP spec compliance tests for initialize and tools/list responses
- Test coverage increased from ~223 to 324+ assertions

### Internal Changes

- Centralized version constant (`DUCKDB_MCP_VERSION`)
- Standardized on JSON for MCP protocol internally
- Simplified stdio transport by extracting common server logic
- Refactored `tool_handlers.cpp` and `resource_providers.cpp` to use shared `ResultFormatter`

---

## v1.2.0

Initial stable release with core MCP functionality.

### Features

- MCP client support with `ATTACH` statement
- MCP server support with `mcp_server_start()`
- Resource listing and reading (`mcp_list_resources`, `mcp_get_resource`)
- Tool listing and execution (`mcp_list_tools`, `mcp_call_tool`)
- Prompt support (`mcp_list_prompts`, `mcp_get_prompt`)
- Local prompt templates
- Table and query publishing (`mcp_publish_table`, `mcp_publish_query`)
- Cursor-based pagination for large result sets
- Multiple transport support (stdio, TCP, WebSocket)
- Built-in server tools (query, describe, list_tables, database_info, export, execute)

---

## v1.0.0

Initial release.
