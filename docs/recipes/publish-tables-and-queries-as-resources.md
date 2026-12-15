# Publish a table and a report as MCP resources

Use this when a client needs fixed data to read, not tools to call.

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
CREATE TABLE products AS SELECT * FROM (VALUES (1,'lamp','home',25.0),(2,'desk','office',180.0),(3,'chair','office',95.0)) t(id,name,category,price);
PRAGMA mcp_publish_table('products', 'data://tables/products', 'csv');
PRAGMA mcp_publish_query('SELECT category, count(*) AS n, avg(price) AS avg_price FROM products GROUP BY category ORDER BY category', 'data://reports/by_category', 'markdown', 3600);
PRAGMA mcp_server_start('stdio', 'localhost', 0, '{"builtin_tools": false}');
EOF
cat > requests.jsonl <<'EOF'
{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"t","version":"1"}}}
{"jsonrpc":"2.0","method":"notifications/initialized"}
{"jsonrpc":"2.0","id":2,"method":"resources/list"}
{"jsonrpc":"2.0","id":3,"method":"resources/read","params":{"uri":"data://tables/products"}}
{"jsonrpc":"2.0","id":4,"method":"resources/read","params":{"uri":"data://reports/by_category"}}
EOF
```

## Run the server

```bash
duckdb -init server.sql < requests.jsonl
```

## Output

```text
{"jsonrpc":"2.0","result":{"protocolVersion":"2024-11-05","serverInfo":{"name":"DuckDB MCP Server","version":"2.4.0"},"capabilities":{"resources":{"subscribe":false,"listChanged":true},"tools":{"listChanged":true},"prompts":{"listChanged":true}}},"id":1}
{"jsonrpc":"2.0","result":{"resources":[{"uri":"data://reports/by_category","name":"data://reports/by_category","description":"Query result in markdown format (refresh: 3600s)","mimeType":"text/markdown"},{"uri":"data://tables/products","name":"data://tables/products","description":"Table 'products' in csv format","mimeType":"text/csv"}]},"id":2}
{"jsonrpc":"2.0","result":{"contents":[{"uri":"data://tables/products","mimeType":"text/csv","text":"id,name,category,price\n1,lamp,home,25.0\n2,desk,office,180.0\n3,chair,office,95.0\n"}]},"id":3}
{"jsonrpc":"2.0","result":{"contents":[{"uri":"data://reports/by_category","mimeType":"text/markdown","text":"| category | n | avg_price |\n|---|---:|---:|\n| home | 1 | 25.0 |\n| office | 2 | 137.5 |\n"}]},"id":4}
```

## Notes and limits

- A published table is a copy taken at publish time. A later change to the table does not show.
- The last argument of `mcp_publish_query` is the refresh interval in seconds. The minimum is 60 (not tested here).
- Formats are `csv`, `json` and `markdown`.
- Give a URI yourself. Clients use it to read the resource.

Combines with: [Read another server's resources as SQL tables](read-another-servers-resources-in-sql.md).

Tested on DuckDB 2.0.1, duckdb_mcp 2.4.0.
