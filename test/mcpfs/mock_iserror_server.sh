#!/bin/sh
# Mock MCP server for test/sql/mcp_call_tool_iserror.test. tools/call for
# `ok_tool` succeeds; any other tool answers with a normal result that carries
# isError:true, as the MCP spec says a tool failure should be reported.

respond() {
    printf '{"jsonrpc":"2.0","id":%s,"result":%s}\n' "$1" "$2"
}

INIT_RESULT='{"protocolVersion":"2024-11-05","capabilities":{"tools":{}},"serverInfo":{"name":"iserror-mock","version":"1.0"}}'

while IFS= read -r line; do
    method=$(printf '%s' "$line" | sed -n 's/.*"method":"\([^"]*\)".*/\1/p')
    id=$(printf '%s' "$line" | sed -n 's/.*"id":\([0-9][0-9]*\).*/\1/p')
    if [ -z "$id" ]; then
        continue
    fi
    case "$method" in
    initialize) respond "$id" "$INIT_RESULT" ;;
    ping) respond "$id" '{}' ;;
    tools/call)
        if printf '%s' "$line" | grep -q '"name":"ok_tool"'; then
            respond "$id" '{"content":[{"type":"text","text":"mock tool fine"}],"isError":false}'
        elif printf '%s' "$line" | grep -q '"name":"multi_tool"'; then
            respond "$id" '{"content":[{"type":"text","text":"first problem"},{"type":"image","data":"x","mimeType":"image/png"},{"type":"text","text":"second problem"}],"isError":true}'
        elif printf '%s' "$line" | grep -q '"name":"image_tool"'; then
            respond "$id" '{"content":[{"type":"image","data":"x","mimeType":"image/png"}],"isError":true}'
        else
            respond "$id" '{"content":[{"type":"text","text":"mock tool failed"}],"isError":true}'
        fi
        ;;
    *) printf '{"jsonrpc":"2.0","id":%s,"error":{"code":-32601,"message":"Method not found"}}\n' "$id" ;;
    esac
done
