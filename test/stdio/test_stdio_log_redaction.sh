#!/bin/bash
# Advisory item 5b: the stdio SERVER transport must not write the raw request or
# response line to the MCP log at DEBUG. Client-side protocol logging already
# redacts bodies (MCPLogger::LogProtocolMessage); the server side must do the same.
#
# The canary sits at the start of the line: the transport truncates the logged line to 100 chars.
# Liveness: the log must hold "[stdio]" DEBUG lines (so the logger fired) and the
# line count must show the request was received. Only then does the absence of the
# canary mean anything.
# Not part of `make test` (sqllogictest only): run it by hand or from integration_test.
export DUCKDB_AGENT_MODE=0
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
DUCKDB="${DUCKDB:-${PROJECT_DIR}/build/release/duckdb}"
EXTENSION="${EXTENSION:-${PROJECT_DIR}/build/release/extension/duckdb_mcp/duckdb_mcp.duckdb_extension}"
CANARY="SECRET-CANARY-5b9d"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
LOG="$T/mcp.log"

cat > "$T/init.sql" <<SQL
.mode list
.headers off
LOAD '${EXTENSION}';
SET mcp_log_level = 'debug';
SET mcp_log_file = '${LOG}';
PRAGMA mcp_publish_tool('echo', 'echo', 'SELECT 1 AS v', '{}', '[]', 'markdown');
PRAGMA mcp_server_start('stdio');
SQL
printf '%s\n' \
  '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"t","version":"1"}}}' \
  "{\"token\":\"${CANARY}\",\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"echo\",\"arguments\":{}}}" \
  > "$T/req.ldjson"

timeout 30 "$DUCKDB" -unsigned -init "$T/init.sql" < "$T/req.ldjson" > "$T/out" 2> "$T/err"

fail=0
if ! grep -q "\[stdio\]" "$LOG" 2>/dev/null; then
  echo "FAIL (liveness): no [stdio] DEBUG lines in the log; the check proves nothing"; fail=1
fi
if ! grep -q '"id":2' "$T/out"; then
  echo "FAIL (liveness): the tools/call got no response"; fail=1
fi
if grep -q "$CANARY" "$LOG" "$T/err" 2>/dev/null; then
  echo "FAIL: the raw request line reached the log or stderr"; fail=1
fi
[ $fail = 0 ] && echo "PASS: stdio server log holds no request body"
exit $fail
