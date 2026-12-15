# Give an agent only the tools that you choose

Use this when an agent must answer fixed questions and must not run its own SQL.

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
CREATE TABLE orders AS SELECT * FROM (VALUES (1,'ana',20.0),(2,'ben',35.5)) t(id,customer,total);
PRAGMA mcp_publish_tool(
  'orders_for', 'Orders of one customer',
  'SELECT id, total FROM orders WHERE customer = $customer ORDER BY id',
  '{"customer": {"type": "string"}}', '["customer"]');
PRAGMA mcp_server_start('stdio', 'localhost', 0, '{"builtin_tools": false}');
EOF
cat > requests.jsonl <<'EOF'
{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"t","version":"1"}}}
{"jsonrpc":"2.0","method":"notifications/initialized"}
{"jsonrpc":"2.0","id":2,"method":"tools/list"}
{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"orders_for","arguments":{"customer":"ana"}}}
{"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"query","arguments":{"sql":"SELECT 1"}}}
EOF
```

## Run the server

```bash
duckdb -init server.sql < requests.jsonl
```

An MCP client starts `duckdb -init server.sql` itself. `requests.jsonl` takes the place of the client here.

## Output

```text
{"jsonrpc":"2.0","result":{"protocolVersion":"2024-11-05","serverInfo":{"name":"DuckDB MCP Server","version":"2.4.0"},"capabilities":{"resources":{"subscribe":false,"listChanged":true},"tools":{"listChanged":true},"prompts":{"listChanged":true}}},"id":1}
{"jsonrpc":"2.0","result":{"tools":[{"name":"orders_for","description":"Orders of one customer","inputSchema":{"type":"object","properties":{"customer":{"type":"string"}},"required":["customer"]}}]},"id":2}
{"jsonrpc":"2.0","result":{"content":[{"type":"text","text":"[{\"id\":1,\"total\":20.0}]"}]},"id":3}
{"jsonrpc":"2.0","error":{"code":-32002,"message":"Tool not found: query"},"id":4}
```

## Notes and limits

- `builtin_tools: false` removes the built-in tools. The call to `query` then fails.
- `.output /dev/null` keeps statement results off stdout, which carries the protocol.
- This limits the tools, not the database file. Open a production database read-only as well (not tested here).

Combines with: any extension whose functions the tool SQL calls.

Tested on DuckDB 2.0.1, duckdb_mcp 2.4.0.
