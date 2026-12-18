# Limit how long an agent query can run

Use this when a bad query from an agent must not tie up the server.

## Install

```sql
INSTALL duckdb_mcp FROM community;
LOAD duckdb_mcp;
```

## Make the input

```bash
cat > server.sql <<'EOF'
.output /dev/null
LOAD duckdb_mcp;
PRAGMA mcp_server_start('stdio', 'localhost', 0, '{"query_timeout_ms": 1000}');
EOF
cat > requests.jsonl <<'EOF'
{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"t","version":"1"}}}
{"jsonrpc":"2.0","method":"notifications/initialized"}
{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"query","arguments":{"sql":"SELECT max(hash(a.i + b.i)) FROM range(1000000) a(i), range(1000000) b(i)"}}}
{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"query","arguments":{"sql":"SELECT 42 AS still_alive"}}}
EOF
```

## Run the server

```bash
duckdb -init server.sql < requests.jsonl
```

## Output

```text
{"jsonrpc":"2.0","result":{"protocolVersion":"2024-11-05","serverInfo":{"name":"DuckDB MCP Server","version":"2.4.0"},"capabilities":{"resources":{"subscribe":false,"listChanged":true},"tools":{"listChanged":true},"prompts":{"listChanged":true}}},"id":1}
{"jsonrpc":"2.0","result":{"content":[{"type":"text","text":"Query cancelled: it ran longer than query_timeout_ms (1000 ms)"}],"isError":true},"id":2}
{"jsonrpc":"2.0","result":{"content":[{"type":"text","text":"[{\"still_alive\":42}]"}]},"id":3}
```

## Notes and limits

- `query_timeout_ms` is `0` (no limit) by default.
- A cancelled call returns an error that names the setting. The server keeps running.
- It covers `query`, `describe`, `export`, `execute` and published SQL tools. It does not cover `list_tables` or `database_info` (from the reference docs, not tested here).
- A time limit does not limit memory or threads. Set DuckDB's `memory_limit` and `threads` in `server.sql` for that (not tested here).

Combines with: [Serve a folder of files, read-only](serve-a-folder-of-files-read-only.md).

Tested on DuckDB 2.0.1, duckdb_mcp 2.4.0.
