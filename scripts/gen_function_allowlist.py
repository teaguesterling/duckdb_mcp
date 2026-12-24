#!/usr/bin/env python3
"""Generate src/server/function_allowlist.inc: the built-in function allowlist of the read tools.

Usage:
    scripts/gen_function_allowlist.py DUCKDB_BINARY [-o src/server/function_allowlist.inc]
    scripts/gen_function_allowlist.py DUCKDB_BINARY --sql-list    # quoted names, for the i2w test

DUCKDB_BINARY is a duckdb built with this extension and the bundled extensions (build/release/duckdb).
The script reads duckdb_functions() and writes one line per function name: name, class, reason.

  * A scalar, aggregate, window or macro without side effects is ALLOW.
  * A table function, table macro or side-effect scalar is ALLOW or REFUSE only as the lists
    below say (the same decisions as test/sql/advisory/i2w_function_classification.test).
  * Any other table function or side-effect scalar stops the script: classify it here first.

A person reads the diff of the .inc file. No name enters without review.
"""
import argparse
import json
import os
import subprocess
import sys

# Refused by name: the same names as kDeniedFns in src/server/tool_handlers.cpp, plus the
# functions a READ ONLY transaction or the DeniedFileSystem stops today (refused here too,
# because an allowlist should not rest on a second layer for a name it can decide itself).
REFUSE = {
    # file readers
    **{n: "opens files itself" for n in (
        "read_text", "read_blob", "read_csv", "read_csv_auto", "read_json", "read_json_auto",
        "read_json_objects", "read_ndjson", "read_ndjson_auto", "read_parquet", "parquet_scan",
        "read_xlsx", "read_arrow", "sniff_csv", "glob", "read_duckdb", "parquet_metadata",
        "parquet_full_metadata", "parquet_kv_metadata", "parquet_schema", "parquet_file_metadata",
        "sqlite_scan", "sqlite_attach", "postgres_scan", "postgres_query", "mysql_scan",
        "mysql_query", "delta_scan", "iceberg_scan", "read_json_objects_auto", "read_ndjson_objects",
        "read_single_csv_file", "read_single_json_file", "read_single_parquet_file",
        "parquet_bloom_probe", "parquet_page_index")},
    "getenv": "exposes the server environment",
    "query": "runs SQL built at run time",
    "json_execute_serialized_sql": "runs SQL built at run time",
    # engine or process state
    **{n: "changes engine or process state" for n in (
        "enable_logging", "disable_logging", "truncate_duckdb_logs", "register_external_resource_type",
        "create_external_resource", "register_external_resource", "deregister_external_resource",
        "destroy_external_resource", "add_grammar_extension", "remove_grammar_extension",
        "enable_profiling", "disable_profiling", "checkpoint", "force_checkpoint", "write_log",
        "nextval", "currval", "setval")},
    "extension_repository_url": "sends a network request to a host the query names",
    "shell_history": "returns the host shell's earlier SQL",
    "arrow_scan": "takes raw memory pointers",
    "arrow_scan_dumb": "takes raw memory pointers",
    # MCP actions
    **{n: "acts on an attached or running MCP server" for n in (
        "mcp_call_tool", "mcp_get_resource", "mcp_get_prompt", "mcp_list_resources",
        "mcp_list_prompts", "mcp_reconnect_server", "mcp_server_health", "mcp_get_diagnostics",
        "mcp_publish_execution_tool", "mcp_list_tools", "mcp_server_start", "mcp_server_stop",
        "mcp_server_status", "mcp_server_send_request")},
}

# Table functions, table macros and side-effect scalars judged inert (read only, no process-wide effect).
ALLOW_TABLE = set("""
query_table json_each json_tree summary duckdb_approx_database_count duckdb_available_metrics
duckdb_columns duckdb_connection_count duckdb_constraints duckdb_coordinate_systems duckdb_databases
duckdb_dependencies duckdb_dialects duckdb_eviction_queues duckdb_extension_repositories
duckdb_extensions duckdb_external_file_cache duckdb_external_resource_types duckdb_external_resources
duckdb_functions duckdb_grammar_changes duckdb_grammar_extensions duckdb_indexes duckdb_keywords
duckdb_live_query_metrics duckdb_log_contexts duckdb_logs duckdb_logs_parsed duckdb_memory
duckdb_optimizers duckdb_prepared_statements duckdb_profiling_settings duckdb_schemas
duckdb_secret_type_parameters duckdb_secret_types duckdb_secrets duckdb_sequences duckdb_settings
duckdb_table_sample duckdb_tables duckdb_temporary_files duckdb_triggers duckdb_types duckdb_variables
duckdb_views generate_series histogram histogram_values icu_calendar_names mcp_resources
mcp_server_config mcp_tools pg_timezone_names pragma_collations pragma_database_size
pragma_metadata_info pragma_platform pragma_show pragma_storage_info pragma_table_info
pragma_user_agent pragma_version range repeat repeat_row seq_scan test_all_types test_vector_types
unnest which_secret
""".split())
ALLOW_SIDE_EFFECT = set("""
current_connection_id current_query current_query_id current_transaction_id error gen_random_uuid
random setseed sleep_ms stats uuid uuidv4 uuidv7 vector_type
""".split())

QUERY = """
SELECT function_name AS name,
       list(DISTINCT function_type ORDER BY function_type) AS types,
       coalesce(bool_or(has_side_effects), false) AS side_effects
FROM duckdb_functions() GROUP BY function_name ORDER BY function_name
"""


def classify(name, types, side_effects):
    """Return (class, reason). Raise ValueError for a name nobody has decided."""
    if name in REFUSE:
        return "REFUSE", REFUSE[name]
    if name.startswith("mcp_") and name not in ALLOW_TABLE:
        return "REFUSE", "acts on or changes an MCP server"
    if "table" in types or "table_macro" in types:
        if name in ALLOW_TABLE:
            return "ALLOW", "inert table function"
        raise ValueError("unclassified table function %r: add it to ALLOW_TABLE or REFUSE" % name)
    if "scalar" in types and side_effects:
        if name in ALLOW_SIDE_EFFECT:
            return "ALLOW", "inert scalar with side-effect flag"
        raise ValueError("unclassified side-effect scalar %r: add it to ALLOW_SIDE_EFFECT or REFUSE" % name)
    if set(types) == {"pragma"}:
        return "REFUSE", "pragma, not a function of a SELECT"
    return "ALLOW", "%s without side effects" % "/".join(t for t in types if t != "pragma")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("duckdb")
    ap.add_argument("-o", "--output", default="src/server/function_allowlist.inc")
    ap.add_argument("--sql-list", action="store_true", help="print every name as 'name', for the i2w test")
    args = ap.parse_args()

    # LOAD first: the built duckdb does not load this extension by itself.
    ext = os.path.join(os.path.dirname(os.path.abspath(args.duckdb)), "extension", "duckdb_mcp", "duckdb_mcp.duckdb_extension")
    run = lambda sql: subprocess.run([args.duckdb, "-unsigned", "-no-agent", "-json", "-c", "LOAD '%s'" % ext, "-c", sql],
                                     check=True, capture_output=True, text=True).stdout
    version = json.loads(run("SELECT version() AS v"))[0]["v"]
    rows = json.loads(run(QUERY))

    # Names this script has decided but this build lacks (a newer DuckDB adds them) stay in the file,
    # so one generated list serves every DuckDB leg of CI.
    present = {r["name"] for r in rows}
    for name in sorted((set(REFUSE) | ALLOW_TABLE | ALLOW_SIDE_EFFECT) - present):
        rows.append({"name": name, "types": ["table"] if name in ALLOW_TABLE else ["scalar"],
                     "side_effects": name in ALLOW_SIDE_EFFECT})

    entries, errors = [], []
    for row in rows:
        try:
            entries.append((row["name"].lower(),) + classify(row["name"], row["types"], row["side_effects"]))
        except ValueError as e:
            errors.append(str(e))
    if errors:
        sys.exit("\n".join(errors))
    entries = sorted(set(entries))

    if args.sql_list:
        print(", ".join("'%s'" % n.replace("'", "''") for n, _, _ in entries))
        return

    lines = [
        "// Generated by scripts/gen_function_allowlist.py from DuckDB %s. Reviewed by hand." % version,
        "// One line per function name: name, class, reason. Regenerate, then read the diff:",
        "// no name enters the allowlist without review. Used by query_function_policy='allowlist'.",
    ]
    for name, cls, reason in entries:
        lines.append('{"%s", FunctionClass::%s, "%s"},' % (name.replace("\\", "\\\\").replace('"', '\\"'), cls, reason))
    with open(args.output, "w") as f:
        f.write("\n".join(lines) + "\n")
    allow = sum(1 for e in entries if e[1] == "ALLOW")
    print("wrote %d names (%d allow, %d refuse) to %s" % (len(entries), allow, len(entries) - allow, args.output))


if __name__ == "__main__":
    main()
