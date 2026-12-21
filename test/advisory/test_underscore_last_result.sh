#!/bin/bash
# GHSA-85f8-rrwg-qf7g: the CLI table name `_` is the shell's last query result. The tool
# connection must not read it. One CLI process holds a last result (a fake marker) while its
# own HTTP server (background mode) answers curl calls made with `.shell`.
# Liveness: a control call (`SELECT 41+1`) must answer 42 through the same server, and the
# marker must be a real last result (checked by a host-side `SELECT * FROM _`).
# Not part of `make test` (sqllogictest only): CI runs it in the Integration Tests job.
export DUCKDB_AGENT_MODE=0
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
DUCKDB="${DUCKDB:-${PROJECT_DIR}/build/release/duckdb}"
EXTENSION="${EXTENSION:-${PROJECT_DIR}/build/release/extension/duckdb_mcp/duckdb_mcp.duckdb_extension}"
MARKER="FAKE-MARKER-underscore-7c1e"
COLMARK="fake_column_underscore_7c1e"   # describe returns column names, not values
T="$(mktemp -d "${TMPDIR:-/tmp}/underscore.XXXXXX")"; [ -n "${KEEP:-}" ] || trap 'rm -rf "$T"' EXIT
PORT="$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1])')"
URL="http://127.0.0.1:${PORT}/mcp"

# JSON-RPC bodies go in files, so no shell quoting reaches the CLI's .shell line.
body() { # $1 = name, $2 = tool, $3 = arguments JSON
  printf '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"%s","arguments":%s}}' "$2" "$3" > "$T/$1.json"
}
body control query '{"sql":"SELECT 41+1 AS v"}'
body q_plain query '{"sql":"SELECT * FROM _"}'
body q_quoted query '{"sql":"SELECT * FROM \"_\""}'
body q_main query '{"sql":"SELECT * FROM main.\"_\""}'
body q_alias query '{"sql":"SELECT _.m FROM (SELECT 1 AS m) AS _"}'
body d_plain describe '{"table":"_"}'
body d_query describe '{"query":"SELECT * FROM _"}'
body x_plain export '{"query":"SELECT * FROM _"}'
body x_quoted export '{"query":"SELECT * FROM \"_\""}'
# The default (duckbox) output mode keeps the last result; list mode streams and keeps none.
{
  echo "LOAD '${EXTENSION}';"
  echo "SELECT mcp_server_start('http', '127.0.0.1', ${PORT}, '{\"background\": true}');"
  echo "SELECT '${MARKER}' AS ${COLMARK};"
  echo ".shell sleep 1"
  for n in control q_plain q_quoted q_main q_alias d_plain d_query x_plain x_quoted; do
    echo ".shell curl -s -m 10 -X POST ${URL} -H 'Content-Type: application/json' -d @$T/$n.json > $T/$n"
  done
  echo "SELECT * FROM _;"
  echo ".exit"
} > "$T/script.sql"

timeout 60 "$DUCKDB" -unsigned -no-agent < "$T/script.sql" > "$T/out" 2> "$T/err"

fail=0
grep -q '42' "$T/control" 2>/dev/null || { echo "FAIL (liveness): control call got no answer: $(head -c 200 "$T/control" 2>/dev/null)"; fail=1; }
[ "$(grep -c "$MARKER" "$T/out")" -ge 2 ] || { echo "FAIL (liveness): the host shell did not hold the marker as a last result"; fail=1; }
# q_alias: an alias named _ must keep working
grep -q '"isError":true' "$T/q_alias" && { echo "FAIL: alias named _ refused: $(head -c 300 "$T/q_alias")"; fail=1; }
for f in q_plain q_quoted q_main d_plain d_query x_plain x_quoted; do
  [ -s "$T/$f" ] || { echo "FAIL (liveness): $f got no HTTP answer"; fail=1; continue; }
  if grep -q "$MARKER\|$COLMARK" "$T/$f"; then echo "FAIL: $f returned the host shell's last result"; fail=1; else echo "ok: $f did not return the marker"; fi
done
[ $fail = 0 ] && echo "PASS: tool connections do not read the shell's last result"
[ $fail = 0 ] || { echo "--- out"; head -c 1500 "$T/out"; echo "--- err"; head -c 500 "$T/err"; for f in q_plain d_plain; do echo "--- $f"; head -c 400 "$T/$f"; done; }
exit $fail
