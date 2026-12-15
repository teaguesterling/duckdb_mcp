# Security Guide

This guide covers security best practices for the DuckDB MCP extension in both client and server modes.

## Overview

The MCP extension has different security considerations depending on whether DuckDB is acting as:

- **MCP Client**: Connecting to external MCP servers
- **MCP Server**: Exposing your database to external clients

## Server Security

When running DuckDB as an MCP server, you're exposing database access to external clients.

### Disable the Execute Tool

The `execute` tool allows DDL/DML operations (CREATE, INSERT, UPDATE, DELETE). It's **disabled by default** for good reason.

```sql
-- Default: execute is disabled
PRAGMA mcp_server_start('stdio');

-- Only enable if you trust your clients
PRAGMA mcp_server_start('stdio', '{
    "enable_execute_tool": true
}');
```

!!! danger
    Only enable `execute` when:

    - You fully trust the MCP client
    - You need write operations
    - You've considered the implications

### Fine-Grained Execute Permissions

If you need the execute tool, restrict it to only the statement types you need:

```sql
PRAGMA mcp_server_start('stdio', '{
    "enable_execute_tool": true,
    "execute_allow_ddl": true,
    "execute_allow_dml": true,
    "execute_allow_load": false,
    "execute_allow_attach": false,
    "execute_allow_set": false
}');
```

`execute_allow_load`, `execute_allow_attach`, and `execute_allow_set` default to **false** even when the execute tool is enabled — they can load arbitrary shared libraries, attach external databases, or change security settings.

### Use Read-Only Databases

For purely analytical use cases, open the database in read-only mode:

```bash
duckdb -readonly mydata.duckdb -init init-server.sql
```

Or in the init script:

```sql
ATTACH 'mydata.duckdb' AS main (READ_ONLY);
```

### Limit Exposed Tools

Only enable the tools you need:

```sql
PRAGMA mcp_server_start('stdio', '{
    "enable_query_tool": true,
    "enable_describe_tool": true,
    "enable_list_tables_tool": true,
    "enable_database_info_tool": false,
    "enable_export_tool": false,
    "enable_execute_tool": false
}');
```

### Create Custom Read-Only Tools

Instead of exposing the general `query` tool, create specific tools:

```sql
-- Publish specific, safe tools before starting the server
PRAGMA mcp_publish_tool(
    'get_public_stats',
    'Get aggregated public statistics',
    'SELECT category, COUNT(*) as count, AVG(price) as avg_price
     FROM products
     GROUP BY category',
    '{}',
    '[]'
);

-- Start the server with every built-in tool suppressed, so `get_public_stats`
-- is the entire published surface.
PRAGMA mcp_server_start('stdio', 'localhost', 0, '{
    "builtin_tools": false
}');
```

!!! warning "Disable the whole set, not just `query`"
    Turning off `enable_query_tool` alone still leaves `export` — which also
    takes an arbitrary SQL `query` argument — and `describe`, `list_tables` and
    `database_info`, which disclose schema. `builtin_tools: false` closes all of
    them in one key. If you do want to keep one, name it explicitly; the
    specific flag overrides the blanket one:

    ```sql
    PRAGMA mcp_server_start('stdio', 'localhost', 0,
        '{"builtin_tools": false, "enable_describe_tool": true}');
    ```

### Validate and Sanitize Inputs

While parameters are safely substituted (not concatenated), add SQL-level validation:

```sql
PRAGMA mcp_publish_tool(
    'safe_lookup',
    'Lookup item by numeric ID only',
    'SELECT * FROM items WHERE id = CAST($id AS INTEGER) LIMIT 1',
    '{"id": {"type": "string"}}',
    '["id"]'
);
```

### Limit Result Sizes

Prevent large data exfiltration:

```sql
PRAGMA mcp_publish_tool(
    'list_items',
    'List items (max 100)',
    'SELECT * FROM items LIMIT LEAST($limit, 100)',
    '{"limit": {"type": "integer"}}',
    '[]'
);
```

### Configure CORS

CORS is **disabled by default**. If you need browser-based clients, configure specific origins:

```sql
PRAGMA mcp_server_start('http', 'localhost', 8080, '{
    "cors_origins": "https://app.example.com,https://admin.example.com"
}');
```

!!! warning
    Avoid `"cors_origins": "*"` in production. Wildcard CORS combined with bearer token auth allows any webpage to make cross-origin requests to your server.

Since v2.4.0 the server also **validates the `Origin` header** on every HTTP
request, before authentication: an origin that is not in `cors_origins` gets
`403 Forbidden` by default. This stops a web page, including one reached
through DNS rebinding, from calling a server bound to localhost. Keep the
default `"origin_policy": "reject"` unless you need a local browser client
(`"loopback"`); `"allow"` restores the pre-v2.4.0 behaviour.

### Bound query time

Set `query_timeout_ms` so that a slow or abandoned tool call cannot hold a
connection and CPU indefinitely; the call is interrupted at the deadline:

```sql
PRAGMA mcp_server_start('http', 'localhost', 8080, '{
    "auth_token": "secret",
    "query_timeout_ms": 30000
}');
```

### Files and the Read-Only Tools

The `query`, `describe` and `export` tools run caller-supplied SQL. They cannot read files: every file access from these tools fails with a permission error, whatever the SQL names it (`read_csv`, a quoted path, a view or macro over a reader, `read_duckdb`, Parquet metadata functions). They accept one `SELECT`, or a plain `EXPLAIN` of a `SELECT`. `EXPLAIN ANALYZE` is refused, because it runs the statement it wraps. They also cannot call `mcp_*` functions that change server state (`mcp_publish_*`, `mcp_server_start`, `mcp_server_stop`, `mcp_server_send_request`, `mcp_call_tool`, ...).

Tools you publish with `mcp_publish_tool` and `mcp_publish_table` are yours: they run your SQL with your access and can read files.

To let the read-only tools read chosen files (for example a view over a Parquet directory), use DuckDB's own controls before you start the server:

```sql
SET allowed_directories = ['/srv/data/'];
SET enable_external_access = false;
```

DuckDB then enforces the list for every connection, the tools included. `enable_external_access = false` also stops extensions that open files themselves.

### Secure the Health Endpoint

The `/health` endpoint is enabled by default and unauthenticated. It answers `{"status":"ok"}` and returns no data, so a load balancer can use it. In security-sensitive environments, either require auth or disable it:

```sql
PRAGMA mcp_server_start('http', 'localhost', 8080, '{
    "auth_token": "secret",
    "auth_health_endpoint": true
}');
```

Or disable entirely:

```sql
PRAGMA mcp_server_start('http', 'localhost', 8080, '{
    "enable_health_endpoint": false
}');
```

### HTTP Authentication

For HTTP transport, always configure an auth token in production:

```sql
PRAGMA mcp_server_start('http', 'localhost', 8080, '{
    "auth_token": "your-secret-token",
    "require_auth": true
}');
```

`require_auth: true` needs an `auth_token`. The server refuses to start without one. A bind address that is not a literal loopback IPv4 address (127.0.0.0/8), `localhost` or `::1` needs an `auth_token` too; a host name that only starts with `127.` does not count as loopback.

When `require_auth` is `true`, the `mcp_server_send_request()` SQL function is **automatically disabled** to prevent auth bypass via direct SQL access.

## Client Security

When DuckDB acts as an MCP client, connecting to external servers.

### Command Allowlist

By default, no commands are allowed until you explicitly configure an allowlist. Once `allowed_mcp_commands` is set, only exact matches are permitted:

```sql
-- Enable strict validation
SET allowed_mcp_commands = '/usr/bin/python3:/opt/venv/bin/python';

-- Now only allowed commands work
ATTACH 'python3' AS server (TYPE mcp, ARGS '["server.py"]');
-- Error: python3 is not in allowed_mcp_commands

ATTACH '/usr/bin/python3' AS server (TYPE mcp, ARGS '["server.py"]');
-- Success: exact path is allowed
```

### URL Allowlists

> **Not currently enforced.** `allowed_mcp_urls` is parsed and stored, but there is no
> reachable outbound-HTTP client path today (client `ATTACH` supports only the `stdio`
> transport), so this setting does **not** currently restrict anything. Do not rely on it
> as a security control until an outbound transport wires it in.

Intended usage (once enforced) — restrict which URLs can be accessed:

```sql
-- Only allow specific domains
SET allowed_mcp_urls = 'https://api.company.com https://data.company.com';
```

### Lock Configuration

Prevent runtime changes to server configuration:

```sql
-- Configure servers
SET mcp_server_file = '/etc/mcp/servers.json';

-- Lock - no more changes allowed
SET mcp_lock_servers = true;
```

### Client-Only Mode

If you only need client functionality, disable serving entirely:

```sql
SET mcp_disable_serving = true;

-- Now mcp_server_start() will fail
PRAGMA mcp_server_start('stdio');
-- Error: MCP serving is disabled
```

## Configuration Security

### Secure Init Scripts

Don't hardcode secrets in init scripts. Use environment variables:

```sql
-- init-server.sql
LOAD duckdb_mcp;

-- Get API key from environment
CREATE OR REPLACE MACRO get_env(name) AS (
    SELECT value FROM duckdb_settings() WHERE name = 'env_' || name
);

-- Use in queries
PRAGMA mcp_publish_tool(
    'call_api',
    'Call external API',
    'SELECT http_get(''https://api.example.com?key='' || get_env(''API_KEY''))',
    '{}',
    '[]'
);
```

Run with:

```bash
API_KEY=secret123 duckdb -init init-server.sql
```

### Secure Configuration Files

Protect your MCP configuration files:

```bash
# Restrict permissions
chmod 600 /etc/mcp/servers.json
chown duckdb:duckdb /etc/mcp/servers.json
```

### Use Separate Database Files

For sensitive data, use a separate read-only database:

```sql
-- Main database for writes
CREATE TABLE audit_log (...);

-- Read-only copy for MCP access
COPY (SELECT * FROM sensitive_data) TO 'public_data.parquet';
```

## Network Security

### Prefer stdio Transport

The `stdio` transport is most secure for local use:

- No network exposure
- Communication through process pipes
- Easy to run in sandboxed environments

### HTTP/HTTPS Considerations

If using HTTP or HTTPS transport:

```sql
-- Bind to localhost only
PRAGMA mcp_server_start('http', '127.0.0.1', 8080, '{}');

-- NOT: '0.0.0.0' which exposes to all interfaces
```

Use a reverse proxy (nginx, traefik) for:

- TLS termination
- Authentication
- Rate limiting
- Access logging

### Containerization

Run MCP servers in containers for isolation:

```dockerfile
FROM ubuntu:22.04

RUN apt-get update && apt-get install -y duckdb

COPY init-server.sql /app/
COPY data.duckdb /app/

USER nobody
WORKDIR /app

CMD ["duckdb", "-init", "init-server.sql"]
```

## Audit and Monitoring

### Server Statistics

Monitor server activity:

```sql
SELECT mcp_server_status();
```

Track:

- `requests_received`: Total requests
- `responses_sent`: Total responses
- `errors_returned`: Error count

### Logging

Enable DuckDB logging for audit trails:

```sql
SET enable_logging = true;
SET logging_level = 'info';
```

### Alerting on Errors

High error rates may indicate:

- Attempted SQL injection
- Malformed requests
- Client bugs

## Security Checklist

### For MCP Servers

- [ ] Disable `execute` tool unless required
- [ ] If using execute, restrict with `execute_allow_load/attach/set = false`
- [ ] Use read-only database when possible
- [ ] Create specific tools rather than exposing `query`
- [ ] Limit result sizes in all tools
- [ ] Validate inputs at SQL level
- [ ] Configure `auth_token` and `require_auth` for HTTP transport
- [ ] Set specific `cors_origins` (not `"*"`) for HTTP transport
- [ ] Keep `origin_policy` at `"reject"` (the default) unless a local browser client needs `"loopback"`
- [ ] Set `query_timeout_ms` to bound how long a tool call's SQL can run
- [ ] Bind to localhost, not `0.0.0.0`
- [ ] Use containers for isolation
- [ ] Monitor server statistics
- [ ] Keep DuckDB and extension updated

### For MCP Clients

- [ ] Set `allowed_mcp_commands` (spawning is deny-all by default; do NOT set `mcp_allow_all_commands=true` in production)
- [ ] Do not expose the query/export tools' file-access surface; keep the default file-function denylist in place
- [ ] Lock server configuration after setup
- [ ] Don't hardcode secrets in SQL
- [ ] Review server code before trusting
- [ ] Use `mcp_disable_serving` if not needed

## Reporting Security Issues

If you discover a security vulnerability:

1. **Do not** open a public GitHub issue
2. Email security details to the maintainers
3. Allow time for a fix before disclosure

See the project's SECURITY.md for contact information.
