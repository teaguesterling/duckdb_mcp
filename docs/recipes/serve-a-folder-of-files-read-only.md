# Serve a folder of CSV and Parquet files to an agent, read-only

Use this when an agent, such as Claude, must query your data files but must not change them or read other files.

## Install

```sql
INSTALL duckdb_mcp FROM community;
LOAD duckdb_mcp;
```

## Make the input

```bash
mkdir data
printf 'code,name\nnorth,North depot\nsouth,South depot\n' > data/regions.csv
duckdb -c "COPY (SELECT * FROM (VALUES (1,'north',20.0),(2,'south',35.5),(3,'north',12.0)) t(id,region,total)) TO 'data/orders.parquet'"
echo 'note,private' > outside.csv
cat > server.sql <<'EOF'
.output /dev/null
LOAD duckdb_mcp;
CREATE VIEW orders AS SELECT * FROM read_parquet('data/orders.parquet');
CREATE VIEW regions AS SELECT * FROM read_csv('data/regions.csv');
SET allowed_directories = ['data/'];
SET enable_external_access = false;
SET lock_configuration = true;
PRAGMA mcp_server_start('stdio');
EOF
cat > requests.jsonl <<'EOF'
{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"t","version":"1"}}}
{"jsonrpc":"2.0","method":"notifications/initialized"}
{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"query","arguments":{"sql":"SELECT r.name, sum(o.total) AS total FROM orders o JOIN regions r ON o.region = r.code GROUP BY 1 ORDER BY 1","format":"markdown"}}}
{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"query","arguments":{"sql":"SELECT * FROM read_csv('outside.csv')"}}}
{"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"query","arguments":{"sql":"DROP VIEW orders"}}}
{"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"execute","arguments":{"statement":"DELETE FROM orders"}}}
EOF
```

## Run the server

```bash
duckdb -init server.sql < requests.jsonl
```

## Output

```text
{"jsonrpc":"2.0","result":{"protocolVersion":"2024-11-05","serverInfo":{"name":"DuckDB MCP Server","version":"2.4.0"},"capabilities":{"resources":{"subscribe":false,"listChanged":true},"tools":{"listChanged":true},"prompts":{"listChanged":true}}},"id":1}
{"jsonrpc":"2.0","result":{"content":[{"type":"text","text":"| name | total |\n|---|---:|\n| North depot | 32.0 |\n| South depot | 35.5 |\n"}]},"id":2}
{"jsonrpc":"2.0","result":{"content":[{"type":"text","text":"SQL error: Permission Error: Cannot access file \"outside.csv\" - file system operations are disabled by configuration\n\nLINE 1: SELECT * FROM read_csv('outside.csv')\n                      ^^^^^^^^^^^^^^^^^^^^^^^"}],"isError":true},"id":3}
{"jsonrpc":"2.0","result":{"content":[{"type":"text","text":"Query tool only allows read-only statements (got DROP). Use the execute tool for DDL/DML operations."}],"isError":true},"id":4}
{"jsonrpc":"2.0","error":{"code":-32002,"message":"Tool not found: execute"},"id":5}
```

## Connect Claude

Put this in the `.mcp.json` file of the folder that holds `server.sql` (not tested with a Claude client here):

```json
{"mcpServers": {"files": {"command": "duckdb", "args": ["-init", "server.sql"]}}}
```

## Notes and limits

- `query` accepts read-only statements only. The `execute` tool is off by default.
- The three `SET` lines are DuckDB settings. They stop `read_csv` and other readers from reaching files outside `data/`. Without them, `query` can read any file that the process can read.
- Keep `lock_configuration` last, so that a later statement cannot turn the access back on.
- The paths are relative to the folder where `duckdb` starts.
- To add a file, add a `CREATE VIEW` line to `server.sql`.

Combines with: the `parquet` extension, which DuckDB loads for `.parquet` files.

Tested on DuckDB 2.0.1, duckdb_mcp 2.4.0.
