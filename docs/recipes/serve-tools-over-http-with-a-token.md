# Run the server over HTTP with a token

Use this when clients connect over the network and you do not want them to start DuckDB themselves.

## Install

```sql
INSTALL duckdb_mcp FROM community;
LOAD duckdb_mcp;
```

## Make the input

```bash
cat > server.sql <<'EOF'
LOAD duckdb_mcp;
CREATE TABLE orders AS SELECT * FROM (VALUES (1,'ana',20.0),(2,'ben',35.5)) t(id,customer,total);
PRAGMA mcp_server_start('http', 'localhost', 18931, '{"auth_token": "change-me", "require_auth": true}');
EOF
cat > call.sh <<'EOF'
body='{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"query","arguments":{"sql":"SELECT sum(total) AS s FROM orders","format":"csv"}}}'
call() { curl -s -w ' [%{http_code}]\n' -X POST http://localhost:18931/mcp -H 'Content-Type: application/json' "$@" -d "$body"; }
curl -s -w ' [%{http_code}]\n' http://localhost:18931/health
call
call -H 'Authorization: Bearer wrong'
call -H 'Authorization: Bearer change-me'
EOF
```

## Run the server

The command blocks and serves until you stop it. Run it in its own terminal.

<!-- bg -->
```bash
duckdb -init server.sql
```

## Call it

In a second terminal, in the same folder:

```bash
bash call.sh
```

## Output

```text
{"status":"ok"} [200]
{"jsonrpc":"2.0","error":{"code":-32001,"message":"Unauthorized: authentication required"},"id":null} [401]
{"jsonrpc":"2.0","error":{"code":-32003,"message":"Forbidden: invalid credentials"},"id":null} [403]
{"jsonrpc":"2.0","result":{"content":[{"type":"text","text":"s\n55.5\n"}]},"id":1} [200]
```

## Notes and limits

- On the test machine, `localhost` listened on the IPv6 loopback `[::1]` only.
- No token gives 401. A wrong token gives 403. `/health` answers without a token unless you set `auth_health_endpoint`.
- Use a long random token, not `change-me`.
- Plain `http` sends the token unencrypted. For another machine, use `https` or a proxy that adds TLS (not tested here).
- Each client with the token can use every published tool, including `query`. Add `"builtin_tools": false` to publish only your own tools.

Combines with: any extension whose functions the tool SQL calls.

Tested on DuckDB 2.0.1, duckdb_mcp 2.4.0.
