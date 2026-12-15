# Read another MCP server's resources as SQL tables

Use this when another MCP server has data that you want to filter or join in SQL.

## Install

```sql
INSTALL duckdb_mcp FROM community;
LOAD duckdb_mcp;
```

## Make the input

The other server is a DuckDB server here. Any stdio MCP server that offers resources takes its place.

```bash
cat > server.sql <<'EOF'
.output /dev/null
LOAD duckdb_mcp;
CREATE TABLE products AS SELECT * FROM (VALUES (1,'lamp','home',25.0),(2,'desk','office',180.0),(3,'chair','office',95.0)) t(id,name,category,price);
PRAGMA mcp_publish_table('products', 'data://tables/products', 'csv');
PRAGMA mcp_server_start('stdio', 'localhost', 0, '{"builtin_tools": false}');
EOF
```

## Query

```sql
SET allowed_mcp_commands = 'duckdb';
ATTACH 'duckdb' AS shop (TYPE mcp, ARGS '["-init","server.sql"]');

SELECT unnest(from_json(json_extract(mcp_list_resources('shop'), '$.resources'),
                        '[{"uri":"VARCHAR","mimeType":"VARCHAR"}]'), recursive := true);

SELECT name, price FROM read_csv('mcp://shop/data://tables/products')
WHERE category = 'office' ORDER BY price;
```

## Output

```text
┌────────────────────────┬──────────┐
│          uri           │ mimeType │
├────────────────────────┼──────────┤
│ data://tables/products │ text/csv │
└────────────────────────┴──────────┘
┌───────┬───────┐
│ name  │ price │
├───────┼───────┤
│ chair │ 95.0  │
│ desk  │ 180.0 │
└───────┴───────┘
```

## Notes and limits

- `ATTACH` starts the server as a child process. It is refused until the command is in `allowed_mcp_commands`.
- Give the command the same text as in `ATTACH`. Use a full path for a command that another user can replace.
- The URI after the server name is the resource's own URI, so `mcp://shop/data://tables/products` is correct.
- The only client transport is `stdio`. It does not work on Windows (from the reference docs, not tested here).

Combines with: `read_json` and `read_parquet`, which also accept `mcp://` paths (not tested here).

Tested on DuckDB 2.0.1, duckdb_mcp 2.4.0.
