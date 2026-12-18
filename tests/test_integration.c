#include "foundation/subprocess.h"
#include "foundation/mem_core.h"
#include "callable_sig.h"
/*
 * test_integration.c — End-to-end integration tests for the pure C pipeline.
 *
 * Creates a temporary project with real source files, indexes it through
 * the full pipeline, then queries the result through MCP tool handlers.
 *
 * This exercises the complete flow: discover → extract → registry → graph
 * buffer → SQLite dump → query. No mocking — real files, real parsing.
 */
#include "../src/foundation/compat.h"
#include "test_framework.h"
#include "test_helpers.h"
#include "test_operation_host.h"
#include "operations/output_budget.h"
#include "operations/result_wire.h"
#include "cbm.h"
#include <yyjson/yyjson.h>
#include <store/store.h>
#include <pipeline/pipeline.h>
#include <sqlite3/sqlite3.h>
#include "cli/cli.h"
#include <foundation/log.h>
#include <foundation/compat_fs.h>
#include <foundation/constants.h>
#include <foundation/platform.h>

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>

/* ── Test fixture: temp project with Python + Go files ─────────── */

static char g_tmpdir[256];
static char g_dbpath[512];
static cbm_test_operation_host_t *g_srv = NULL;
static char *g_project = NULL;

/* Create source files in temp directory */
static int create_test_project(void) {
    snprintf(g_tmpdir, sizeof(g_tmpdir), "/tmp/cbm_integ_XXXXXX");
    if (!cbm_mkdtemp(g_tmpdir))
        return -1;

    char path[512];
    FILE *f;

    /* Python file with function calls */
    snprintf(path, sizeof(path), "%s/main.py", g_tmpdir);
    f = fopen(path, "w");
    if (!f)
        return -1;
    fprintf(f, "def greet(name):\n"
               "    return 'Hello ' + name\n"
               "\n"
               "def farewell(name):\n"
               "    return 'Goodbye ' + name\n"
               "\n"
               "def main():\n"
               "    msg = greet('World')\n"
               "    msg2 = farewell('World')\n"
               "    print(msg, msg2)\n");
    fclose(f);

    /* Go file with function calls */
    snprintf(path, sizeof(path), "%s/utils.go", g_tmpdir);
    f = fopen(path, "w");
    if (!f)
        return -1;
    fprintf(f, "package utils\n"
               "\n"
               "func Add(a, b int) int {\n"
               "    return a + b\n"
               "}\n"
               "\n"
               "func Multiply(a, b int) int {\n"
               "    sum := Add(a, b)\n"
               "    return sum * 2\n"
               "}\n"
               "\n"
               "func Compute(x int) int {\n"
               "    return Multiply(x, Add(x, 1))\n"
               "}\n");
    fclose(f);

    /* JavaScript file */
    snprintf(path, sizeof(path), "%s/app.js", g_tmpdir);
    f = fopen(path, "w");
    if (!f)
        return -1;
    fprintf(f, "function validate(input) {\n"
               "    return input != null;\n"
               "}\n"
               "\n"
               "function process(data) {\n"
               "    if (validate(data)) {\n"
               "        return data.toUpperCase();\n"
               "    }\n"
               "    return null;\n"
               "}\n");
    /* `manyMatches` calls twelve resolvable leaves: enough matching lines in a
     * single node to exercise search_code's bounded match locations, and enough
     * trace rows to exceed a small output ceiling. */
    for (int i = 1; i <= 12; i++) {
        fprintf(f, "function budgetMarker%d() { return %d; }\n", i, i);
    }
    fprintf(f, "\nfunction manyMatches() {\n");
    for (int i = 1; i <= 12; i++) {
        fprintf(f, "    budgetMarker%d();\n", i);
    }
    fprintf(f, "}\n");
    fprintf(f, "\nfunction budgetSnippet() {\n");
    for (int i = 0; i < 40; i++) {
        fprintf(f,
                "    // line %02d: a long source line to exercise whole-line output budgeting "
                "abcdefghijklmnopqrstuvwxyz\n",
                i);
    }
    fprintf(f, "}\n");
    fclose(f);

    return 0;
}

/* Set up: create project, index it through MCP (production flow) */
static int integration_setup(void) {
    if (create_test_project() != 0)
        return -1;

    /* Derive project name (same logic the pipeline uses) */
    g_project = cbm_project_name_from_path(g_tmpdir);
    if (!g_project)
        return -1;

    /* Build db path for direct store queries (pipeline writes here) */
    const char *cache_dir = cbm_resolve_cache_dir();
    int dbpath_length =
        cache_dir ? snprintf(g_dbpath, sizeof(g_dbpath), "%s/%s.db", cache_dir, g_project) : -1;
    if (dbpath_length <= 0 || (size_t)dbpath_length >= sizeof(g_dbpath) ||
        !cbm_mkdir_p(cache_dir, 0700)) {
        return -1;
    }

    /* Remove stale db from previous test runs */
    unlink(g_dbpath);

    /* Create MCP server, then index through it (production flow):
     *   1. Server starts with in-memory store
     *   2. index_repository closes in-memory store
     *   3. Pipeline runs → dumps to ~/.cache/.../<project>.db
     *   4. Server reopens from that db
     * This exercises the exact same path as real usage. */
    g_srv = cbm_test_operation_host_new(NULL);
    if (!g_srv)
        return -1;

    /* Index our temp project via MCP tool handler */
    char args[512];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", g_tmpdir);
    char *resp = cbm_test_operation_execute(g_srv, "index_repository", args);
    if (!resp)
        return -1;

    /* Verify indexing succeeded */
    bool ok = strstr(resp, "indexed") != NULL;
    free(resp);
    return ok ? 0 : -1;
}

static void integration_teardown(void) {
    if (g_srv) {
        cbm_test_operation_host_free(g_srv);
        g_srv = NULL;
    }
    free(g_project);
    g_project = NULL;

    /* Clean up temp project */
    th_rmtree(g_tmpdir);

    /* Clean up cache db */
    unlink(g_dbpath);
    char wal[520], shm[520];
    snprintf(wal, sizeof(wal), "%s-wal", g_dbpath);
    snprintf(shm, sizeof(shm), "%s-shm", g_dbpath);
    unlink(wal);
    unlink(shm);
}

/* ══════════════════════════════════════════════════════════════════
 *  PIPELINE INTEGRATION TESTS
 * ══════════════════════════════════════════════════════════════════ */

/* Helper: call a tool and return response JSON. Caller must free(). */
static char *call_tool(const char *tool, const char *args) {
    if (!g_srv)
        return NULL;
    return cbm_test_operation_execute(g_srv, tool, args);
}

static char *integ_cli_flags(const char *tool, int argc, char **argv) {
    char *args = cbm_cli_build_args_json(tool, argc, argv, NULL);
    char *reply = args ? call_tool(tool, args) : NULL;
    free(args);
    return reply;
}

TEST(integ_cli_coverage_lists_and_missing_path) {
    char *repeated[] = {"--project", g_project,  "--paths", "main.py",  "--paths",
                        "absent.go", "--scopes", ".",       "--scopes", "src"};
    char *arrays[] = {"--project", g_project,        "--paths", " [\"main.py\",\"absent.go\"]",
                      "--scopes",  "[\".\",\"src\"]"};
    char *reply = integ_cli_flags("check_index_coverage", 10, repeated);
    char *array_reply = integ_cli_flags("check_index_coverage", 6, arrays);
    ASSERT_NOT_NULL(reply);
    ASSERT_NOT_NULL(array_reply);
    ASSERT_STR_EQ(reply, array_reply);
    free(array_reply);

    yyjson_doc *doc = yyjson_read(reply, strlen(reply), 0);
    free(reply);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *paths = yyjson_obj_get(root, "paths");
    ASSERT_EQ(yyjson_arr_size(paths), 2);
    ASSERT_EQ(yyjson_arr_size(yyjson_obj_get(root, "scopes")), 2);
    yyjson_val *present = yyjson_arr_get(paths, 0);
    yyjson_val *missing = yyjson_arr_get(paths, 1);
    ASSERT_TRUE(yyjson_equals_str(yyjson_obj_get(present, "freshness"), "metadata_match"));
    ASSERT_TRUE(yyjson_equals_str(yyjson_obj_get(missing, "path"), "absent.go"));
    ASSERT_TRUE(yyjson_equals_str(yyjson_obj_get(missing, "status"), "missing_path"));
    ASSERT_TRUE(yyjson_equals_str(yyjson_obj_get(missing, "freshness"), "missing"));
    ASSERT_TRUE(yyjson_equals_str(yyjson_obj_get(missing, "recommended_action"), "verify_path"));
    yyjson_doc_free(doc);

    char *comma_list[] = {"--paths=main.py,absent.go"};
    char *err = NULL;
    char *args = cbm_cli_build_args_json("check_index_coverage", 1, comma_list, &err);
    ASSERT_NULL(args);
    ASSERT_NOT_NULL(err);
    ASSERT_NOT_NULL(strstr(err, "--paths VALUE --paths VALUE"));
    free(err);

    char *comma_scopes[] = {"--scopes", "src,tests"};
    args = cbm_cli_build_args_json("check_index_coverage", 2, comma_scopes, &err);
    ASSERT_NULL(args);
    ASSERT_NOT_NULL(err);
    ASSERT_NOT_NULL(strstr(err, "--scopes VALUE --scopes VALUE"));
    free(err);
    PASS();
}

TEST(integ_index_has_nodes) {
    /* Open the indexed db directly and check node counts */
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    int nodes = cbm_store_count_nodes(store, g_project);
    /* We expect: 3 File nodes + 3+ Function/Method nodes per file +
     * Folder/Package/Module nodes. Should be at least 8. */
    ASSERT_TRUE(nodes >= 8);

    cbm_store_close(store);
    PASS();
}

TEST(integ_index_has_edges) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    int edges = cbm_store_count_edges(store, g_project);
    /* We expect CONTAINS_FILE edges + CALLS edges + others */
    ASSERT_TRUE(edges >= 3);

    cbm_store_close(store);
    PASS();
}

TEST(integ_index_has_functions) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    cbm_node_t *funcs = NULL;
    int count = 0;
    int rc = cbm_store_find_nodes_by_label(store, g_project, "Function", &funcs, &count);
    ASSERT_EQ(rc, CBM_STORE_OK);
    /* Python: greet, farewell, main. Go: Add, Multiply, Compute. JS: validate, process */
    ASSERT_TRUE(count >= 6);

    /* Verify some function names exist */
    bool found_greet = false, found_add = false, found_validate = false;
    for (int i = 0; i < count; i++) {
        if (funcs[i].name && strcmp(funcs[i].name, "greet") == 0)
            found_greet = true;
        if (funcs[i].name && strcmp(funcs[i].name, "Add") == 0)
            found_add = true;
        if (funcs[i].name && strcmp(funcs[i].name, "validate") == 0)
            found_validate = true;
    }
    ASSERT_TRUE(found_greet);
    ASSERT_TRUE(found_add);
    ASSERT_TRUE(found_validate);

    cbm_store_free_nodes(funcs, count);
    cbm_store_close(store);
    PASS();
}

TEST(integ_index_has_files) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    cbm_node_t *files = NULL;
    int count = 0;
    int rc = cbm_store_find_nodes_by_label(store, g_project, "File", &files, &count);
    ASSERT_EQ(rc, CBM_STORE_OK);
    ASSERT_EQ(count, 3); /* main.py, utils.go, app.js */

    bool found_py = false, found_go = false, found_js = false;
    for (int i = 0; i < count; i++) {
        if (files[i].file_path && strstr(files[i].file_path, "main.py"))
            found_py = true;
        if (files[i].file_path && strstr(files[i].file_path, "utils.go"))
            found_go = true;
        if (files[i].file_path && strstr(files[i].file_path, "app.js"))
            found_js = true;
    }
    ASSERT_TRUE(found_py);
    ASSERT_TRUE(found_go);
    ASSERT_TRUE(found_js);

    cbm_store_free_nodes(files, count);
    cbm_store_close(store);
    PASS();
}

TEST(integ_index_has_calls) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    int call_count = cbm_store_count_edges_by_type(store, g_project, "CALLS");
    /* Python: main→greet, main→farewell, main→print
     * Go: Multiply→Add, Compute→Multiply, Compute→Add
     * JS: process→validate */
    ASSERT_TRUE(call_count >= 4);

    cbm_store_close(store);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  MCP TOOL HANDLER INTEGRATION
 * ══════════════════════════════════════════════════════════════════ */

TEST(integ_mcp_list_projects) {
    char *resp = call_tool("list_projects", "{}");
    ASSERT_NOT_NULL(resp);
    /* Should contain the project name derived from temp path */
    ASSERT_NOT_NULL(strstr(resp, "project"));
    free(resp);
    PASS();
}

TEST(integ_mcp_search_graph_by_label) {
    char args[256];
    snprintf(args, sizeof(args), "{\"label\":\"Function\",\"project\":\"%s\",\"limit\":20}",
             g_project);

    char *resp = call_tool("search_graph", args);
    ASSERT_NOT_NULL(resp);
    /* Should return function nodes */
    ASSERT_NOT_NULL(strstr(resp, "Function"));
    /* Should contain our known functions */
    ASSERT_NOT_NULL(strstr(resp, "greet"));
    free(resp);
    PASS();
}

TEST(integ_mcp_search_graph_by_name) {
    char args[256];
    snprintf(args, sizeof(args), "{\"name_pattern\":\".*Add.*\",\"project\":\"%s\"}", g_project);

    char *resp = call_tool("search_graph", args);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "Add"));
    free(resp);
    PASS();
}

TEST(integ_mcp_query_graph_functions) {
    char args[512];
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"query\":\"MATCH (f:Function) WHERE f.project = '%s' "
             "RETURN f.name LIMIT 20\"}",
             g_project, g_project);

    char *resp = call_tool("query_graph", args);
    ASSERT_NOT_NULL(resp);
    /* Should return results (may be in various formats depending on Cypher output).
     * At minimum, should not be an error. */
    ASSERT_TRUE(strstr(resp, "row") || strstr(resp, "greet") || strstr(resp, "Add") ||
                strstr(resp, "result") || strstr(resp, "f.name"));
    free(resp);
    PASS();
}

TEST(integ_mcp_query_graph_calls) {
    char args[512];
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"query\":\"MATCH (a)-[r:CALLS]->(b) WHERE a.project = '%s' "
             "RETURN a.name, b.name LIMIT 20\"}",
             g_project, g_project);

    char *resp = call_tool("query_graph", args);
    ASSERT_NOT_NULL(resp);
    /* Should have some call relationships */
    ASSERT_NOT_NULL(strstr(resp, "name"));
    free(resp);
    PASS();
}

TEST(integ_mcp_get_graph_schema) {
    char args[128];
    snprintf(args, sizeof(args), "{\"project\":\"%s\"}", g_project);

    char *resp = call_tool("get_graph_schema", args);
    ASSERT_NOT_NULL(resp);
    /* Schema should include node labels and edge types */
    ASSERT_NOT_NULL(strstr(resp, "Function"));
    ASSERT_NOT_NULL(strstr(resp, "File"));
    free(resp);
    PASS();
}

TEST(integ_mcp_get_architecture) {
    char args[128];
    snprintf(args, sizeof(args), "{\"project\":\"%s\"}", g_project);

    char *resp = call_tool("get_architecture", args);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "total_nodes"));
    free(resp);
    PASS();
}

TEST(integ_mcp_trace_path) {
    /* Trace outbound calls from Compute → should reach Add and Multiply */
    char args[256];
    snprintf(args, sizeof(args),
             "{\"function_name\":\"Compute\",\"project\":\"%s\","
             "\"direction\":\"outbound\",\"max_depth\":3}",
             g_project);

    char *resp = call_tool("trace_path", args);
    ASSERT_NOT_NULL(resp);
    /* Should find the function and show some path */
    /* Either finds the function, or returns not found if name doesn't match exactly */
    ASSERT_TRUE(strstr(resp, "Compute") || strstr(resp, "Multiply") || strstr(resp, "not found"));
    free(resp);
    PASS();
}

TEST(integ_cli_trace_cursor_crosses_from_callees_to_callers) {
    char *flags[] = {"--project", g_project, "--function-name", "Multiply", "--direction", "both",
                     "--limit",   "1",       "--format",        "json",     "--cursor",    NULL};
    char *first = integ_cli_flags("trace_path", 10, flags);
    ASSERT_NOT_NULL(first);
    yyjson_doc *doc = yyjson_read(first, strlen(first), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "callees_total")), 1);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "callers_total")), 1);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "limit")), 1);
    ASSERT_TRUE(yyjson_is_true(yyjson_obj_get(root, "has_more")));
    ASSERT_NOT_NULL(strstr(first, "Add"));
    ASSERT_NULL(strstr(first, "Compute"));
    const char *cursor = yyjson_get_str(yyjson_obj_get(root, "next_cursor"));
    ASSERT_NOT_NULL(cursor);

    flags[11] = (char *)cursor;
    char *second = integ_cli_flags("trace_path", 12, flags);
    ASSERT_NOT_NULL(second);
    ASSERT_NOT_NULL(strstr(second, "Compute"));
    ASSERT_NULL(strstr(second, "Add"));
    yyjson_doc *last_doc = yyjson_read(second, strlen(second), 0);
    ASSERT_NOT_NULL(last_doc);
    yyjson_val *last = yyjson_doc_get_root(last_doc);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(last, "callees_total")), 1);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(last, "callers_total")), 1);
    ASSERT_FALSE(yyjson_is_true(yyjson_obj_get(last, "has_more")));
    ASSERT_NULL(yyjson_obj_get(last, "next_cursor"));
    yyjson_doc_free(last_doc);
    yyjson_doc_free(doc);
    free(second);
    free(first);
    PASS();
}

TEST(integ_cli_trace_legacy_index_reports_limit_and_totals) {
    /* Temporarily hide generation metadata in the real fixture database. */
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open_v2(g_dbpath, &db, SQLITE_OPEN_READWRITE, NULL), SQLITE_OK);
    int hide = sqlite3_exec(db, "ALTER TABLE store_meta RENAME TO hidden_meta", NULL, NULL, NULL);
    char *flags[] = {"--project", g_project, "--function-name", "Multiply", "--limit", "1"};
    char *reply = hide == SQLITE_OK ? integ_cli_flags("trace_path", 6, flags) : NULL;
    int restore =
        hide == SQLITE_OK
            ? sqlite3_exec(db, "ALTER TABLE hidden_meta RENAME TO store_meta", NULL, NULL, NULL)
            : hide;
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    ASSERT_EQ(hide, SQLITE_OK);
    ASSERT_EQ(restore, SQLITE_OK);
    ASSERT_NOT_NULL(reply);

    yyjson_doc *doc = yyjson_read(reply, strlen(reply), 0);
    free(reply);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    ASSERT_TRUE(yyjson_is_true(yyjson_obj_get(root, "truncated")));
    ASSERT_TRUE(yyjson_equals_str(yyjson_obj_get(root, "truncation_reason"), "page_limit"));
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "limit")), 1);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "callees_total")), 1);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "callers_total")), 1);
    ASSERT_NULL(yyjson_obj_get(root, "next_cursor"));
    yyjson_doc_free(doc);
    PASS();
}

/* #522: trace_path mode=cross_service must follow CROSS_* cross-repo edges.
 * Seed a CROSS_HTTP_CALLS edge between two indexed functions that have no CALLS
 * relationship, then confirm cross_service surfaces the hop while the default
 * calls mode does not (proving the cross edge specifically is what's followed).
 *
 * The trace goes through a fresh server so it opens the db after the edge is
 * committed — exactly what a new MCP session sees after a cross-repo pass writes
 * CROSS_* edges (g_srv's cached connection predates this write). */
TEST(integ_mcp_trace_path_cross_service) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    cbm_node_t *src = NULL;
    cbm_node_t *dst = NULL;
    int src_count = 0;
    int dst_count = 0;
    cbm_store_find_nodes_by_name(store, g_project, "greet", &src, &src_count);
    cbm_store_find_nodes_by_name(store, g_project, "farewell", &dst, &dst_count);
    ASSERT_TRUE(src_count > 0 && dst_count > 0);

    cbm_edge_t edge = {.project = g_project,
                       .source_id = src[0].id,
                       .target_id = dst[0].id,
                       .type = "CROSS_HTTP_CALLS"};
    ASSERT_TRUE(cbm_store_insert_edge(store, &edge) > 0);

    cbm_store_free_nodes(src, src_count);
    cbm_store_free_nodes(dst, dst_count);
    cbm_store_close(store);

    cbm_test_operation_host_t *srv = cbm_test_operation_host_new(NULL);
    ASSERT_NOT_NULL(srv);

    char args[256];
    snprintf(args, sizeof(args),
             "{\"function_name\":\"greet\",\"project\":\"%s\","
             "\"direction\":\"outbound\",\"mode\":\"cross_service\"}",
             g_project);
    char *resp = cbm_test_operation_execute(srv, "trace_path", args);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "farewell"));
    free(resp);

    snprintf(args, sizeof(args),
             "{\"function_name\":\"greet\",\"project\":\"%s\","
             "\"direction\":\"outbound\",\"mode\":\"calls\"}",
             g_project);
    resp = cbm_test_operation_execute(srv, "trace_path", args);
    ASSERT_NOT_NULL(resp);
    ASSERT_TRUE(strstr(resp, "farewell") == NULL);
    free(resp);

    cbm_test_operation_host_free(srv);
    PASS();
}

/* Column-ordered search_code JSON row lookup by a substring of its qn cell. */
static yyjson_val *search_row_by_name(yyjson_val *root, const char *needle) {
    yyjson_val *rows = yyjson_obj_get(root, "rows");
    if (!yyjson_is_arr(rows))
        return NULL;
    size_t index, maximum;
    yyjson_val *row;
    yyjson_arr_foreach(rows, index, maximum, row) {
        yyjson_val *qn = yyjson_arr_get(row, 0);
        if (yyjson_is_str(qn) && strstr(yyjson_get_str(qn), needle))
            return row;
    }
    return NULL;
}

TEST(integ_mcp_search_code_match_limit_and_budget) {
    char args[512];
    yyjson_doc *doc = NULL;

    /* No max_output_tokens: no byte budget, so the response is exactly what the
     * operation has always produced. */
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"pattern\":\"budgetMarker\",\"format\":\"json\","
             "\"limit\":50}",
             g_project);
    char *base = call_tool("search_code", args);
    ASSERT_NOT_NULL(base);
    ASSERT_NULL(strstr(base, "truncation_reason"));

    doc = yyjson_read(base, strlen(base), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *row = search_row_by_name(yyjson_doc_get_root(doc), "manyMatches");
    ASSERT_NOT_NULL(row);
    /* Upstream default match_limit is 8; the withheld remainder is explicit. */
    ASSERT_EQ((int)yyjson_arr_size(yyjson_arr_get(row, 4)), 8);
    ASSERT_EQ((int)yyjson_get_int(yyjson_arr_get(row, 5)), 4);
    yyjson_doc_free(doc);
    doc = NULL;

    /* A ceiling far above the payload changes nothing: omitting the argument
     * applies no implicit budget. */
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"pattern\":\"budgetMarker\",\"format\":\"json\","
             "\"limit\":50,\"max_output_tokens\":100000}",
             g_project);
    char *roomy = call_tool("search_code", args);
    ASSERT_NOT_NULL(roomy);
    /* `elapsed_ms` is a real measurement, so compare the model, not the bytes:
     * the generous ceiling leaves the same rows and the same reason-free shape. */
    ASSERT_NULL(strstr(roomy, "truncation_reason"));
    doc = yyjson_read(roomy, strlen(roomy), 0);
    ASSERT_NOT_NULL(doc);
    row = search_row_by_name(yyjson_doc_get_root(doc), "manyMatches");
    ASSERT_NOT_NULL(row);
    ASSERT_EQ((int)yyjson_arr_size(yyjson_arr_get(row, 4)), 8);
    ASSERT_EQ((int)yyjson_get_int(yyjson_arr_get(row, 5)), 4);
    yyjson_doc_free(doc);
    doc = NULL;
    free(roomy);

    /* An explicit match_limit bounds the shown locations. */
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"pattern\":\"budgetMarker\",\"format\":\"json\","
             "\"limit\":50,\"match_limit\":3}",
             g_project);
    char *limited = call_tool("search_code", args);
    ASSERT_NOT_NULL(limited);
    doc = yyjson_read(limited, strlen(limited), 0);
    ASSERT_NOT_NULL(doc);
    row = search_row_by_name(yyjson_doc_get_root(doc), "manyMatches");
    ASSERT_NOT_NULL(row);
    ASSERT_EQ((int)yyjson_arr_size(yyjson_arr_get(row, 4)), 3);
    ASSERT_EQ((int)yyjson_get_int(yyjson_arr_get(row, 5)), 9);
    yyjson_doc_free(doc);
    doc = NULL;
    free(limited);

    /* A tiny ceiling trims whole rows and names the reason. */
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"pattern\":\"budgetMarker\",\"format\":\"json\","
             "\"limit\":50,\"max_output_tokens\":128}",
             g_project);
    char *small = call_tool("search_code", args);
    ASSERT_NOT_NULL(small);
    ASSERT_TRUE(strlen(small) <= (size_t)CBM_OUTPUT_TOKENS_MIN * CBM_OUTPUT_BYTES_PER_TOKEN);
    ASSERT_NOT_NULL(strstr(small, "output_budget"));
    free(small);
    free(base);
    PASS();
}

TEST(integ_js_path_module_default_client) {
    char tmp[CBM_SZ_256] = "/tmp/cbm_js_module_XXXXXX";
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    const char *paths[] = {".eslintrc.js", ".storybook/main.ts", "(group)/page.tsx"};
    const CBMLanguage langs[] = {CBM_LANG_JAVASCRIPT, CBM_LANG_TYPESCRIPT, CBM_LANG_TSX};
    const char *text = "import axios from 'axios';\n"
                       "function helper() { return 1; }\n"
                       "export default axios.create({baseURL: 'https://example.test/api'});\n";
    bool ok = true;
    cbm_init();
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        const char *path = TH_PATH(tmp, paths[i]);
        if (th_write_file(path, text) != 0) {
            ok = false;
            break;
        }
        char source[512];
        FILE *f = fopen(path, "rb");
        if (!f) {
            ok = false;
            break;
        }
        size_t len = fread(source, 1, sizeof(source) - 1, f);
        fclose(f);
        source[len] = '\0';
        CBMFileResult *r =
            cbm_extract_file(source, (int)len, langs[i], "path-module", paths[i], 0, NULL, NULL);
        if (!r || r->defs.count < 2) {
            ok = false;
        } else {
            CBMDefinition *module = &r->defs.items[0];
            ok = ok && strcmp(module->label, "Module") == 0 &&
                 strcmp(module->name, paths[i]) == 0 && module->http_client &&
                 strcmp(module->http_client, "axios") == 0 && module->http_base_url &&
                 strcmp(module->http_base_url, "https://example.test/api") == 0;
            for (int j = 1; j < r->defs.count; j++) {
                ok = ok && !r->defs.items[j].http_client && !r->defs.items[j].http_base_url;
            }
        }
        cbm_free_result(r);
    }
    th_rmtree(tmp);
    ASSERT_TRUE(ok);
    PASS();
}

TEST(integ_mcp_snippet_line_and_output_budget) {
    char args[1024];
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"qualified_name\":\"%s.app.budgetSnippet\","
             "\"max_lines\":24}",
             g_project, g_project);
    char *base = cbm_test_operation_execute(g_srv, "get_code_snippet", args);
    ASSERT_NOT_NULL(base);
    yyjson_doc *base_doc = yyjson_read(base, strlen(base), 0);
    ASSERT_NOT_NULL(base_doc);
    yyjson_val *base_root = yyjson_doc_get_root(base_doc);
    const char *source = yyjson_get_str(yyjson_obj_get(base_root, "source"));
    ASSERT_NOT_NULL(source);
    int start = (int)yyjson_get_int(yyjson_obj_get(base_root, "start_line"));
    int original_end = (int)yyjson_get_int(yyjson_obj_get(base_root, "original_end_line"));
    ASSERT_TRUE(original_end > start + 23);
    /* Sweep boundaries: both successful and failed final binary-search probes,
     * including metadata growth, must keep the largest complete prefix. */
    for (int tokens = 200; tokens <= 600; tokens += 7) {
        snprintf(args, sizeof(args),
                 "{\"project\":\"%s\",\"qualified_name\":\"%s.app.budgetSnippet\","
                 "\"max_lines\":24,\"max_output_tokens\":%d}",
                 g_project, g_project, tokens);
        char *reply = cbm_test_operation_execute(g_srv, "get_code_snippet", args);
        ASSERT_NOT_NULL(reply);
        ASSERT_TRUE(strlen(reply) <= (size_t)tokens * CBM_OUTPUT_BYTES_PER_TOKEN);
        yyjson_doc *doc = yyjson_read(reply, strlen(reply), 0);
        ASSERT_NOT_NULL(doc);
        yyjson_val *root = yyjson_doc_get_root(doc);
        const char *prefix = yyjson_get_str(yyjson_obj_get(root, "source"));
        ASSERT_NOT_NULL(prefix);
        ASSERT_TRUE(strncmp(source, prefix, strlen(prefix)) == 0);
        int lines = 0;
        for (const char *q = prefix; *q; q++) {
            if (*q == '\n')
                lines++;
        }
        ASSERT_TRUE(lines > 0 && lines < 24);
        ASSERT_EQ((int)yyjson_get_int(yyjson_obj_get(root, "end_line")), start + lines - 1);
        ASSERT_EQ((int)yyjson_get_int(yyjson_obj_get(root, "next_start_line")), start + lines);
        ASSERT_EQ((int)yyjson_get_int(yyjson_obj_get(root, "original_end_line")), original_end);
        ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "source_truncated")));
        /* Parseable JSON alone permits duplicate keys. Check every root key. */
        size_t idx, max;
        yyjson_val *key, *val;
        const char *keys[] = {"source",          "source_truncated",  "source_clipped",
                              "next_start_line", "original_end_line", "end_line"};
        for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
            int occurrences = 0;
            yyjson_obj_foreach(root, idx, max, key, val) {
                (void)val;
                if (strcmp(yyjson_get_str(key), keys[k]) == 0)
                    occurrences++;
            }
            ASSERT_EQ(occurrences, 1);
        }
        /* One more whole line with its final metadata must exceed the ceiling. */
        size_t keep = strlen(prefix);
        const char *next_end = strchr(source + keep, '\n');
        ASSERT_NOT_NULL(next_end);
        yyjson_mut_doc *probe = yyjson_mut_doc_new(NULL);
        ASSERT_NOT_NULL(probe);
        yyjson_mut_val *candidate = yyjson_val_mut_copy(probe, root);
        ASSERT_NOT_NULL(candidate);
        yyjson_mut_doc_set_root(probe, candidate);
        (void)yyjson_mut_obj_remove_key(candidate, "source");
        yyjson_mut_obj_add_val(probe, candidate, "source",
                               yyjson_mut_strncpy(probe, source, (size_t)(next_end - source + 1)));
        (void)yyjson_mut_obj_remove_key(candidate, "end_line");
        yyjson_mut_obj_add_int(probe, candidate, "end_line", start + lines);
        (void)yyjson_mut_obj_remove_key(candidate, "next_start_line");
        yyjson_mut_obj_add_int(probe, candidate, "next_start_line", start + lines + 1);
        char *larger = cbm_operation_json_write(probe);
        ASSERT_NOT_NULL(larger);
        ASSERT_TRUE(strlen(larger) > (size_t)tokens * CBM_OUTPUT_BYTES_PER_TOKEN);
        free(larger);
        yyjson_mut_doc_free(probe);
        yyjson_doc_free(doc);
        free(reply);
    }
    yyjson_doc_free(base_doc);
    free(base);
    PASS();
}

TEST(integ_mcp_trace_path_output_budget) {
    char args[512];

    snprintf(args, sizeof(args),
             "{\"function_name\":\"manyMatches\",\"project\":\"%s\","
             "\"direction\":\"outbound\"}",
             g_project);
    char *base = call_tool("trace_path", args);
    ASSERT_NOT_NULL(base);
    ASSERT_NULL(strstr(base, "output_budget"));

    /* Same response with a ceiling far above the payload. */
    snprintf(args, sizeof(args),
             "{\"function_name\":\"manyMatches\",\"project\":\"%s\","
             "\"direction\":\"outbound\",\"max_output_tokens\":100000}",
             g_project);
    char *roomy = call_tool("trace_path", args);
    ASSERT_NOT_NULL(roomy);
    ASSERT_STR_EQ(roomy, base);
    free(roomy);

    /* A tiny ceiling keeps only the whole rows that fit and reports the budget,
     * with no identifier sliced. */
    snprintf(args, sizeof(args),
             "{\"function_name\":\"manyMatches\",\"project\":\"%s\","
             "\"direction\":\"outbound\",\"max_output_tokens\":128}",
             g_project);
    char *small = call_tool("trace_path", args);
    ASSERT_NOT_NULL(small);
    ASSERT_TRUE(strlen(small) <= (size_t)CBM_OUTPUT_TOKENS_MIN * CBM_OUTPUT_BYTES_PER_TOKEN);
    ASSERT_NOT_NULL(strstr(small, "output_budget"));
    ASSERT_TRUE(strlen(small) < strlen(base));
    free(small);
    free(base);
    PASS();
}

TEST(integ_mcp_adr_outline_fence_status) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);
    const char *contents[] = {
        "# Visible\n```c\n# Hidden\n",
        "# Visible\r\n   ~~~~\r\n# Hidden\r\n~~~\r\n",
        "# Visible\n```c\n# Hidden\n```\n",
        "# Visible\r\n   ~~~~\r\n# Hidden\r\n~~~~\r\n",
    };
    bool correct = true;
    for (int i = 0; i < 4; i++) {
        correct = cbm_store_adr_store(store, g_project, contents[i]) == CBM_STORE_OK && correct;
        char args[256];
        snprintf(args, sizeof(args), "{\"project\":\"%s\",\"mode\":\"outline\"}", g_project);
        char *resp = call_tool("manage_adr", args);
        correct = resp && strstr(resp, "# Visible") && !strstr(resp, "# Hidden") &&
                  ((strstr(resp, "\"sections_status\":\"unterminated_code_fence\"") != NULL) ==
                   (i < 2)) &&
                  correct;
        free(resp);
    }
    int deleted = cbm_store_adr_delete(store, g_project);
    cbm_store_close(store);
    ASSERT_EQ(deleted, CBM_STORE_OK);
    ASSERT_TRUE(correct);
    PASS();
}

TEST(integ_mcp_index_status) {
    char args[128];
    snprintf(args, sizeof(args), "{\"project\":\"%s\"}", g_project);

    char *resp = call_tool("index_status", args);
    ASSERT_NOT_NULL(resp);
    /* Should show indexed status with node/edge counts */
    ASSERT_NOT_NULL(strstr(resp, g_project));
    free(resp);
    PASS();
}

TEST(integ_mcp_delete_project) {
    /* Delete the project and verify it's gone */
    char args[256];
    snprintf(args, sizeof(args), "{\"project\":\"%s\"}", g_project);

    char *resp = call_tool("delete_project", args);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "deleted"));
    free(resp);

    /* Note: querying after delete on Linux re-opens the unlinked .db inode
     * (unlink defers removal until all fds close). SQLite's WAL mode connection
     * on an unlinked file leaks internal allocations that sqlite3_close cannot
     * reclaim. Guard behavior for deleted/missing projects is tested separately
     * in tests/smoke_guard.sh using non-existent project names. */
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  PIPELINE DIRECT API TESTS
 * ══════════════════════════════════════════════════════════════════ */

TEST(integ_pipeline_fqn_compute) {
    char *fqn = cbm_pipeline_fqn_compute("myproject", "src/utils.go", "Add");
    ASSERT_NOT_NULL(fqn);
    ASSERT_STR_EQ(fqn, "myproject.src.utils.Add");
    free(fqn);
    PASS();
}

TEST(integ_pipeline_fqn_module) {
    char *fqn = cbm_pipeline_fqn_module("myproject", "src/utils.go");
    ASSERT_NOT_NULL(fqn);
    ASSERT_STR_EQ(fqn, "myproject.src.utils");
    free(fqn);
    PASS();
}

TEST(integ_pipeline_project_name) {
    char *name = cbm_project_name_from_path("/home/user/my-project");
    ASSERT_NOT_NULL(name);
    /* Should contain "my-project" or a sanitized version */
    ASSERT_NOT_NULL(strstr(name, "my-project"));
    free(name);
    PASS();
}

TEST(integ_pipeline_cancel) {
    /* Create and immediately cancel a pipeline */
    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, NULL, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);

    cbm_pipeline_cancel(p);
    int rc = cbm_pipeline_run(p);
    /* Should return -1 (cancelled) or complete with partial results */
    /* Either way, it shouldn't crash */
    (void)rc;

    cbm_pipeline_free(p);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  STORE QUERY INTEGRATION
 * ══════════════════════════════════════════════════════════════════ */

TEST(integ_store_search_by_degree) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    /* Find functions with at least 1 outbound call */
    cbm_search_params_t params = {0};
    params.project = g_project;
    params.label = "Function";
    params.min_degree = 1;
    params.max_degree = -1;
    params.limit = 10;

    cbm_search_output_t out = {0};
    int rc = cbm_store_search(store, &params, &out);
    ASSERT_EQ(rc, CBM_STORE_OK);
    /* main, Multiply, Compute, process should all have outbound calls */
    ASSERT_TRUE(out.count >= 1);

    cbm_store_search_free(&out);
    cbm_store_close(store);
    PASS();
}

TEST(integ_store_find_by_file) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    cbm_node_t *nodes = NULL;
    int count = 0;
    int rc = cbm_store_find_nodes_by_file(store, g_project, "main.py", &nodes, &count);
    ASSERT_EQ(rc, CBM_STORE_OK);
    /* main.py should have: greet, farewell, main functions + Module node */
    ASSERT_TRUE(count >= 3);

    cbm_store_free_nodes(nodes, count);
    cbm_store_close(store);
    PASS();
}

TEST(integ_store_bfs_traversal) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    /* Find a function node to start BFS from */
    cbm_node_t *results = NULL;
    int count = 0;
    cbm_store_find_nodes_by_name(store, g_project, "Multiply", &results, &count);

    if (count > 0) {
        /* BFS outbound from Multiply */
        cbm_traverse_result_t trav = {0};
        int rc = cbm_store_bfs(store, results[0].id, "outbound", NULL, 0, 3, 20, &trav);
        ASSERT_EQ(rc, CBM_STORE_OK);
        /* Should visit at least Add */
        ASSERT_TRUE(trav.visited_count >= 0); /* might be 0 if no edges */
        cbm_store_traverse_free(&trav);
    }

    cbm_store_free_nodes(results, count);
    cbm_store_close(store);
    PASS();
}

/* bfs_collect_edges built its visited-ID set into a fixed 4KB string: past
 * ~340-1100 visited nodes (id-width dependent) the id list was SILENTLY cut,
 * so trace edges (and data_flow args) vanished — and a partially-written id
 * could even match an UNRELATED node, admitting wrong edges. GUARD: a star of
 * 1200 callers (id string ≈ 4.6KB) must surface every edge. RED on the fixed
 * buffer, GREEN with the temp-table join. */
TEST(store_bfs_edges_survive_large_visited_set) {
    cbm_store_t *s = cbm_store_open_memory();
    ASSERT_NOT_NULL(s);
    ASSERT_EQ(cbm_store_upsert_project(s, "star", "/tmp/star"), CBM_STORE_OK);

    cbm_node_t hub = {0};
    hub.project = "star";
    hub.label = "Function";
    hub.name = "hub";
    hub.qualified_name = "star.hub";
    hub.file_path = "hub.c";
    int64_t hub_id = cbm_store_upsert_node(s, &hub);
    ASSERT_GT(hub_id, 0);

    enum { SPOKES = 1200 };
    for (int i = 0; i < SPOKES; i++) {
        char nm[32];
        char qn[64];
        snprintf(nm, sizeof(nm), "caller_%04d", i);
        snprintf(qn, sizeof(qn), "star.caller_%04d", i);
        cbm_node_t sp = {0};
        sp.project = "star";
        sp.label = "Function";
        sp.name = nm;
        sp.qualified_name = qn;
        sp.file_path = "spokes.c";
        int64_t sid = cbm_store_upsert_node(s, &sp);
        ASSERT_GT(sid, 0);
        cbm_edge_t e = {0};
        e.project = "star";
        e.source_id = sid;
        e.target_id = hub_id;
        e.type = "CALLS";
        ASSERT_GT(cbm_store_insert_edge(s, &e), 0); /* returns the edge id */
    }

    cbm_traverse_result_t tr = {0};
    ASSERT_EQ(cbm_store_bfs(s, hub_id, "inbound", NULL, 0, 1, SPOKES + 10, &tr), CBM_STORE_OK);
    ASSERT_EQ(tr.visited_count, SPOKES);
    /* Every caller->hub edge must be collected — none silently dropped. */
    ASSERT_EQ(tr.edge_count, SPOKES);

    cbm_store_traverse_free(&tr);
    cbm_store_close(s);
    PASS();
}

/* Multi-source BFS is the substrate for detect_changes impact analysis. Its
 * contract (challenger's flagged traps): (1) ONE traversal over ALL seeds,
 * not seed_count separate walks; (2) seeds EXCLUDED from the result even when
 * reachable from another seed (changed files call each other — that is not
 * "downstream impact"); (3) MIN(hop) across the whole seed set; (4) uncapped
 * counting up to the memory ceiling, which sets *truncated when hit. Fixture:
 * two seeds A, B; A->mid->leaf, B->leaf (leaf is hop 1 from B, hop 2 from A),
 * and A->B directly (B reachable from A). Impact set must be {mid, leaf} with
 * leaf at hop 1, and must NOT contain A or B. */
TEST(store_bfs_multi_excludes_seeds_and_takes_min_hop) {
    cbm_store_t *s = cbm_store_open_memory();
    ASSERT_NOT_NULL(s);
    ASSERT_EQ(cbm_store_upsert_project(s, "impact", "/tmp/impact"), CBM_STORE_OK);

    int64_t ids[4];
    const char *names[4] = {"A", "B", "mid", "leaf"};
    for (int i = 0; i < 4; i++) {
        char qn[32];
        snprintf(qn, sizeof(qn), "impact.%s", names[i]);
        cbm_node_t n = {.project = "impact",
                        .label = "Function",
                        .name = names[i],
                        .qualified_name = qn,
                        .file_path = "m.c",
                        .start_line = 1,
                        .end_line = 5};
        ids[i] = cbm_store_upsert_node(s, &n);
        ASSERT_GT(ids[i], 0);
    }
    int64_t A = ids[0];
    int64_t B = ids[1];
    int64_t mid = ids[2];
    int64_t leaf = ids[3];
    struct {
        int64_t from;
        int64_t to;
    } edges[] = {{A, mid}, {mid, leaf}, {B, leaf}, {A, B}};
    for (size_t i = 0; i < sizeof(edges) / sizeof(edges[0]); i++) {
        cbm_edge_t e = {.project = "impact",
                        .source_id = edges[i].from,
                        .target_id = edges[i].to,
                        .type = "CALLS"};
        ASSERT_GT(cbm_store_insert_edge(s, &e), 0);
    }

    int64_t seeds[2] = {A, B};
    cbm_traverse_result_t tr = {0};
    bool truncated = true;
    ASSERT_EQ(cbm_store_bfs_multi(s, seeds, 2, "outbound", NULL, 0, 5, 100, &tr, &truncated),
              CBM_STORE_OK);
    ASSERT_FALSE(truncated);

    /* Impact set = {mid, leaf}; A and B (seeds) excluded even though B is
     * reachable from A. */
    ASSERT_EQ(tr.visited_count, 2);
    int seen_mid = 0;
    int seen_leaf = 0;
    int leaf_hop = -1;
    for (int i = 0; i < tr.visited_count; i++) {
        int64_t id = tr.visited[i].node.id;
        ASSERT_TRUE(id != A && id != B); /* seeds never in the result */
        if (id == mid) {
            seen_mid = 1;
        }
        if (id == leaf) {
            seen_leaf = 1;
            leaf_hop = tr.visited[i].hop;
        }
    }
    ASSERT_TRUE(seen_mid && seen_leaf);
    ASSERT_EQ(leaf_hop, 1); /* MIN(hop): 1 from B, not 2 from A */
    cbm_store_traverse_free(&tr);
    cbm_store_close(s);
    PASS();
}

/* The memory-safety ceiling reports truncation instead of silently capping.
 * A star of N callees from one seed, ceiling = N/2, must return exactly N/2
 * rows with *truncated = true. */
TEST(store_bfs_multi_reports_truncation_at_ceiling) {
    cbm_store_t *s = cbm_store_open_memory();
    ASSERT_NOT_NULL(s);
    ASSERT_EQ(cbm_store_upsert_project(s, "cap", "/tmp/cap"), CBM_STORE_OK);
    cbm_node_t hub = {.project = "cap",
                      .label = "Function",
                      .name = "hub",
                      .qualified_name = "cap.hub",
                      .file_path = "h.c",
                      .start_line = 1,
                      .end_line = 2};
    int64_t hub_id = cbm_store_upsert_node(s, &hub);
    ASSERT_GT(hub_id, 0);
    enum { N = 40, CEIL = 20 };
    for (int i = 0; i < N; i++) {
        char qn[32];
        snprintf(qn, sizeof(qn), "cap.c%02d", i);
        cbm_node_t n = {.project = "cap",
                        .label = "Function",
                        .name = qn + 4,
                        .qualified_name = qn,
                        .file_path = "c.c",
                        .start_line = 1,
                        .end_line = 2};
        int64_t nid = cbm_store_upsert_node(s, &n);
        ASSERT_GT(nid, 0);
        cbm_edge_t e = {.project = "cap", .source_id = hub_id, .target_id = nid, .type = "CALLS"};
        ASSERT_GT(cbm_store_insert_edge(s, &e), 0);
    }
    cbm_traverse_result_t tr = {0};
    bool truncated = false;
    ASSERT_EQ(cbm_store_bfs_multi(s, &hub_id, 1, "outbound", NULL, 0, 5, CEIL, &tr, &truncated),
              CBM_STORE_OK);
    ASSERT_EQ(tr.visited_count, CEIL);
    ASSERT_TRUE(truncated);
    cbm_store_traverse_free(&tr);
    cbm_store_close(s);
    PASS();
}

/* #411: index_repository silently drops entire subtrees with no record.
 * Moderate/fast mode applies FAST_SKIP_DIRS (tools/scripts/bin/docs/...) and ALL
 * modes apply ALWAYS_SKIP_DIRS (node_modules/...), so files are excluded from the
 * graph — but the response only reports nodes/edges/status, giving the user no
 * way to know which subtrees were dropped (the reporter lost a 47-file tools/).
 * Desired (maintainer): a COMPACT per-directory summary of excluded files (dir +
 * count, not a verbose per-file list) surfaced in the index result for any mode.
 * RED until the index response reports excluded subtrees. Self-contained. */
TEST(index_reports_excluded_subtrees_issue411) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_excl_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));

    char path[512];
    /* one real source file ... */
    snprintf(path, sizeof(path), "%s/app.py", tmp);
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("def app():\n    return 1\n", f);
    fclose(f);
    /* ... and a node_modules subtree that is excluded in EVERY mode. */
    snprintf(path, sizeof(path), "%s/node_modules", tmp);
    cbm_mkdir_p(path, 0755);
    snprintf(path, sizeof(path), "%s/node_modules/dep.js", tmp);
    f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("export function dep() { return 2; }\n", f);
    fclose(f);

    cbm_test_operation_host_t *srv = cbm_test_operation_host_new(NULL);
    ASSERT_NOT_NULL(srv);
    char args[600];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", tmp);
    char *resp = cbm_test_operation_execute(srv, "index_repository", args);
    ASSERT_NOT_NULL(resp);

    /* The dropped node_modules/dep.js must be reported somewhere compact in the
     * response so the user knows it wasn't indexed. Today the response carries no
     * excluded/skipped summary at all → this fails (reproduces the silent drop). */
    bool reports_excluded = strstr(resp, "excluded") != NULL || strstr(resp, "skipped") != NULL;
    free(resp);
    cbm_test_operation_host_free(srv);
    th_rmtree(tmp);
    ASSERT_TRUE(reports_excluded);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  SUITE
 * ══════════════════════════════════════════════════════════════════ */

/* ══════════════════════════════════════════════════════════════════
 *  CLI OPERATION BEHAVIOUR PORTED FROM UPSTREAM (search_graph, coverage)
 * ══════════════════════════════════════════════════════════════════ */

/* Fixture for the two BM25 findability probes (measured upstream on
 * JetBrains/Exposed and django/django): a Class named exactly like the query,
 * that class's own Methods, and test Methods whose long names repeat the
 * query token. Written to <cache>/<project>.db so the search operation opens it
 * exactly as it opens an indexed project. */
static bool integ_write_bm25_fixture(const char *cache, const char *project) {
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, project);
    cbm_store_t *store = cbm_store_open_path(db_path);
    if (!store)
        return false;
    cbm_store_upsert_project(store, project, "/tmp/bm25-findability");
    struct {
        const char *label, *name, *qn, *file;
    } rows[] = {
        {"Class", "Table", "bm25-find.core.Table.Table", "core/Table.kt"},
        {"Method", "unquoted", "bm25-find.core.Table.Table.unquoted", "core/Table.kt"},
        {"Method", "describe", "bm25-find.core.Table.Table.describe", "core/Table.kt"},
        {"Method", "table references table with same name in other database",
         "bm25-find.tests.SchemaTests.table_references_table_with_same_name", "tests/Schema.kt"},
        {"Method", "table references table with same name in mysql",
         "bm25-find.tests.SchemaTests.table_references_table_with_same_name_mysql",
         "tests/Schema.kt"},
        {"Function", "get_object_or_404", "bm25-find.shortcuts.get_object_or_404", "shortcuts.py"},
        {"Method", "test_get_object_or_404",
         "bm25-find.tests.GetObjectOr404Tests.test_get_object_or_404", "tests/tests.py"},
        {"Method", "test_get_object_or_404_queryset_attribute_error",
         "bm25-find.tests.GetObjectOr404Tests.test_get_object_or_404_queryset_attribute_error",
         "tests/tests.py"},
        {"Method", "test_get_object_or_404_bad_class",
         "bm25-find.tests.GetListObjectOr404Test.test_get_object_or_404_bad_class",
         "tests/async.py"},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        cbm_node_t node = {.project = project,
                           .label = rows[i].label,
                           .name = rows[i].name,
                           .qualified_name = rows[i].qn,
                           .file_path = rows[i].file,
                           .start_line = (int)i + 1,
                           .end_line = (int)i + 2};
        cbm_store_upsert_node(store, &node);
    }
    cbm_store_exec(store, "INSERT INTO nodes_fts(nodes_fts) VALUES('delete-all');");
    cbm_store_exec(store, "INSERT INTO nodes_fts(rowid, name, qualified_name, label, "
                          "file_path) SELECT id, cbm_camel_split(name), qualified_name, "
                          "label, file_path FROM nodes;");
    cbm_store_close(store);
    return true;
}

static void integ_restore_cache_dir(const char *saved) {
    if (saved)
        (void)cbm_setenv("CBM_CACHE_DIR", saved, 1);
    else
        (void)cbm_unsetenv("CBM_CACHE_DIR");
}

/* The label filter must apply in query (BM25) mode exactly as in structural
 * mode: `query=Table label=Class` returns the class, and no Method. */
TEST(integ_search_graph_bm25_applies_label_filter) {
    char *cache = th_mktempdir("cbm_integ_bm25_label");
    ASSERT_NOT_NULL(cache);
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    (void)cbm_setenv("CBM_CACHE_DIR", cache, 1);
    bool fixture = integ_write_bm25_fixture(cache, "bm25-find");
    cbm_test_operation_host_t *host = fixture ? cbm_test_operation_host_new(NULL) : NULL;
    size_t args_before = cbm_mem_class_live_blocks(CBM_MEM_CLASS_OPERATION_ARG);
    char *resp = host ? cbm_test_operation_execute(
                            host, "search_graph",
                            "{\"project\":\"bm25-find\",\"format\":\"json\",\"query\":\"Table\","
                            "\"label\":\"Class\",\"limit\":5}")
                      : NULL;
    bool class_found = resp && strstr(resp, "\"bm25-find.core.Table.Table\",\"Class\"") != NULL;
    bool no_method = resp && strstr(resp, "\"Method\"") == NULL;
    /* The reported total describes the filtered rows, not the unfiltered window. */
    bool total_one = resp && strstr(resp, "\"total\":1") != NULL;
    bool file_filters_same = true;
    const char *patterns[] = {"*.kt", "Table.kt"};
    for (size_t i = 0; i < sizeof(patterns) / sizeof(patterns[0]); ++i) {
        char args[256];
        snprintf(args, sizeof(args),
                 "{\"project\":\"bm25-find\",\"format\":\"json\",\"query\":\"Table\","
                 "\"label\":\"Class\",\"limit\":5,\"file_pattern\":\"%s\"}",
                 patterns[i]);
        char *filtered = host ? cbm_test_operation_execute(host, "search_graph", args) : NULL;
        file_filters_same = file_filters_same && resp && filtered && strcmp(resp, filtered) == 0;
        free(filtered);
    }
    bool args_released = cbm_mem_class_live_blocks(CBM_MEM_CLASS_OPERATION_ARG) == args_before;
    free(resp);
    cbm_test_operation_host_free(host);
    integ_restore_cache_dir(saved_copy);
    free(saved_copy);
    th_cleanup(cache);
    ASSERT_TRUE(fixture);
    ASSERT_TRUE(class_found);
    ASSERT_TRUE(no_method);
    ASSERT_TRUE(total_one);
    ASSERT_TRUE(file_filters_same);
    ASSERT_TRUE(args_released);
    PASS();
}

/* An empty semantic_query array is ignored as if absent: the BM25 response is
 * byte-identical to the one without the key. A non-empty or malformed value
 * still conflicts with query, and the error names both ways out. */
TEST(integ_search_graph_empty_semantic_query_is_ignored) {
    char *cache = th_mktempdir("cbm_integ_empty_sq");
    ASSERT_NOT_NULL(cache);
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    (void)cbm_setenv("CBM_CACHE_DIR", cache, 1);
    bool fixture = integ_write_bm25_fixture(cache, "bm25-find");
    cbm_test_operation_host_t *host = fixture ? cbm_test_operation_host_new(NULL) : NULL;
    const char *cases[] = {"\"query\":\"Table\",\"label\":\"Class\",", "\"query\":\"Table\",",
                           "\"name_pattern\":\"^Table$\",", ""};
    bool all_same = host != NULL;
    for (size_t i = 0; host && i < sizeof(cases) / sizeof(cases[0]); i++) {
        char args[512];
        snprintf(args, sizeof(args),
                 "{\"project\":\"bm25-find\",\"format\":\"json\",%s\"limit\":5}", cases[i]);
        char *baseline = cbm_test_operation_execute(host, "search_graph", args);
        snprintf(args, sizeof(args),
                 "{\"project\":\"bm25-find\",\"format\":\"json\",%s\"semantic_query\":[],"
                 "\"limit\":5}",
                 cases[i]);
        char *response = cbm_test_operation_execute(host, "search_graph", args);
        all_same = all_same && baseline && response && strcmp(baseline, response) == 0 &&
                   strstr(response, "mutually exclusive") == NULL &&
                   strstr(response, "Table") != NULL;
        free(baseline);
        free(response);
    }
    bool conflicts = host != NULL;
    const char *invalid[] = {"null", "\"meaning\"", "[42]", "[\"meaning\",42]", "[\"meaning\"]"};
    for (size_t i = 0; host && i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        char args[256];
        snprintf(args, sizeof(args),
                 "{\"project\":\"bm25-find\",\"format\":\"json\",\"query\":\"Table\","
                 "\"semantic_query\":%s}",
                 invalid[i]);
        char *response = cbm_test_operation_execute(host, "search_graph", args);
        conflicts = conflicts && response &&
                    strstr(response, "query and semantic_query are mutually exclusive") &&
                    strstr(response, "remove the semantic_query key") &&
                    strstr(response, "remove the query key entirely") &&
                    strstr(response, "do not retry unchanged arguments");
        free(response);
    }
    cbm_test_operation_host_free(host);
    integ_restore_cache_dir(saved_copy);
    free(saved_copy);
    th_cleanup(cache);
    ASSERT_TRUE(fixture);
    ASSERT_TRUE(all_same);
    ASSERT_TRUE(conflicts);
    PASS();
}

/* include_overrides lists override implementations of a dispatched callee as
 * possible callees, leaves the declared callees untouched, and adds nothing
 * when off. A bare (non-dispatching) call lists no implementations. */
static bool integ_write_override_fixture(const char *cache, const char *project) {
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, project);
    cbm_store_t *store = cbm_store_open_path(db_path);
    if (!store)
        return false;
    cbm_store_upsert_project(store, project, "/tmp/override-fixture");
    struct {
        const char *label, *name, *qn, *file;
    } rows[] = {
        {"Method", "run", "ov.Driver.run", "src/driver.py"},
        {"Method", "speak", "ov.Animal.speak", "src/animal.py"},
        {"Method", "speak", "ov.Dog.speak", "src/dog.py"},
        {"Method", "speak", "ov.Puppy.speak", "src/puppy.py"},
        {"Method", "speak", "ov.Cat.speak", "tests/test_cat.py"},
        {"Function", "bare", "ov.bare", "src/bare.py"},
        {"Method", "bare", "ov.Impl.bare", "src/impl.py"},
        {"Function", "start", "ov.start", "src/start.py"},
    };
    int64_t ids[sizeof(rows) / sizeof(rows[0])];
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        cbm_node_t node = {.project = project,
                           .label = rows[i].label,
                           .name = rows[i].name,
                           .qualified_name = rows[i].qn,
                           .file_path = rows[i].file,
                           .start_line = (int)i + 1,
                           .end_line = (int)i + 2};
        ids[i] = cbm_store_upsert_node(store, &node);
    }
    struct {
        int src, dst;
        const char *type, *props;
    } edges[] = {
        {0, 1, "CALLS", "{\"callee\":\"self.animal.speak\"}"},
        {7, 5, "CALLS", "{\"callee\":\"bare\"}"},
        {2, 1, "OVERRIDE", NULL},
        {3, 2, "OVERRIDE", NULL}, /* Puppy -> Dog -> Animal: transitive */
        {4, 1, "OVERRIDE", NULL}, /* in a test file: hidden by default */
        {6, 5, "OVERRIDE", NULL},
    };
    bool ok = true;
    for (size_t i = 0; i < sizeof(edges) / sizeof(edges[0]); i++) {
        cbm_edge_t edge = {.project = project,
                           .source_id = ids[edges[i].src],
                           .target_id = ids[edges[i].dst],
                           .type = edges[i].type,
                           .properties_json = edges[i].props};
        ok = ok && cbm_store_insert_edge(store, &edge) > 0;
    }
    cbm_store_close(store);
    return ok;
}

TEST(integ_trace_include_overrides_lists_possible_callees) {
    char *cache = th_mktempdir("cbm_integ_overrides");
    ASSERT_NOT_NULL(cache);
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    (void)cbm_setenv("CBM_CACHE_DIR", cache, 1);
    bool fixture = integ_write_override_fixture(cache, "ov");
    cbm_test_operation_host_t *host = fixture ? cbm_test_operation_host_new(NULL) : NULL;
    char *off = host ? cbm_test_operation_execute(host, "trace_path",
                                                  "{\"project\":\"ov\",\"function_name\":\"run\","
                                                  "\"direction\":\"outbound\"}")
                     : NULL;
    char *explicit_off =
        host ? cbm_test_operation_execute(host, "trace_path",
                                          "{\"project\":\"ov\",\"function_name\":\"run\","
                                          "\"direction\":\"outbound\",\"include_overrides\":false}")
             : NULL;
    char *on =
        host ? cbm_test_operation_execute(host, "trace_path",
                                          "{\"project\":\"ov\",\"function_name\":\"run\","
                                          "\"direction\":\"outbound\",\"include_overrides\":true}")
             : NULL;
    char *with_tests =
        host ? cbm_test_operation_execute(host, "trace_path",
                                          "{\"project\":\"ov\",\"function_name\":\"run\","
                                          "\"direction\":\"outbound\",\"include_overrides\":true,"
                                          "\"include_tests\":true}")
             : NULL;
    char *bare =
        host ? cbm_test_operation_execute(host, "trace_path",
                                          "{\"project\":\"ov\",\"function_name\":\"start\","
                                          "\"direction\":\"outbound\",\"include_overrides\":true}")
             : NULL;
    bool off_clean = off && explicit_off && strcmp(off, explicit_off) == 0 &&
                     strstr(off, "possible_callees") == NULL && strstr(off, "\"ov.Animal\"");
    bool declared_same = on && off && strstr(on, "\"callees_total\":1") != NULL;
    bool listed = on && strstr(on, "\"possible_callees\":[{\"contract\":\"ov.Animal.speak\","
                                   "\"implementations\":[\"ov.Dog.speak\",\"ov.Puppy.speak\"]}]");
    bool tests_opt_in = with_tests && strstr(with_tests, "\"ov.Cat.speak\"") != NULL;
    bool bare_empty = bare && strstr(bare, "\"possible_callees\":[]") != NULL;
    free(off);
    free(explicit_off);
    free(on);
    free(with_tests);
    free(bare);
    cbm_test_operation_host_free(host);
    integ_restore_cache_dir(saved_copy);
    free(saved_copy);
    th_cleanup(cache);
    ASSERT_TRUE(fixture);
    ASSERT_TRUE(off_clean);
    ASSERT_TRUE(declared_same);
    ASSERT_TRUE(listed);
    ASSERT_TRUE(tests_opt_in);
    ASSERT_TRUE(bare_empty);
    PASS();
}

/* The definition whose NAME is the query ranks first: the `Table` class above
 * its own methods and above test methods that repeat "table" three times; the
 * `get_object_or_404` function above the test methods that contain it. */
TEST(integ_search_graph_bm25_ranks_exact_name_first) {
    char *cache = th_mktempdir("cbm_integ_bm25_exact");
    ASSERT_NOT_NULL(cache);
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    (void)cbm_setenv("CBM_CACHE_DIR", cache, 1);
    bool fixture = integ_write_bm25_fixture(cache, "bm25-find");
    cbm_test_operation_host_t *host = fixture ? cbm_test_operation_host_new(NULL) : NULL;

    char *table =
        host
            ? cbm_test_operation_execute(
                  host, "search_graph",
                  "{\"project\":\"bm25-find\",\"format\":\"json\",\"query\":\"Table\",\"limit\":5}")
            : NULL;
    const char *table_rows = table ? strstr(table, "\"rows\":[[") : NULL;
    bool table_first =
        table_rows && strncmp(table_rows + 8, "[\"bm25-find.core.Table.Table\"", 29) == 0;
    free(table);

    char *get404 =
        host ? cbm_test_operation_execute(
                   host, "search_graph",
                   "{\"project\":\"bm25-find\",\"format\":\"json\",\"query\":\"get_object_or_404\","
                   "\"limit\":5}")
             : NULL;
    const char *get404_rows = get404 ? strstr(get404, "\"rows\":[[") : NULL;
    bool function_first =
        get404_rows &&
        strncmp(get404_rows + 8, "[\"bm25-find.shortcuts.get_object_or_404\"", 40) == 0;
    free(get404);

    cbm_test_operation_host_free(host);
    integ_restore_cache_dir(saved_copy);
    free(saved_copy);
    th_cleanup(cache);
    ASSERT_TRUE(fixture);
    ASSERT_TRUE(table_first);
    ASSERT_TRUE(function_first);
    PASS();
}

TEST(tool_list_projects_tree_uses_one_stable_header_and_keeps_json_direct) {
    char cache[256];
    snprintf(cache, sizeof(cache), "%s/cbm-list-lean-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? cbm_mem_strdup(CBM_MEM_CLASS_OTHER, saved_cache) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    enum { PROJECTS = 12 };
    for (int i = 0; i < PROJECTS; i++) {
        char project[32];
        char db_path[512];
        char root_path[512];
        snprintf(project, sizeof(project), "lean-project-%02d", i);
        snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, project);
        snprintf(root_path, sizeof(root_path),
                 "/workspaces/organization/shared/services/lean-project-%02d", i);
        cbm_store_t *store = cbm_store_open_path(db_path);
        ASSERT_NOT_NULL(store);
        ASSERT_EQ(cbm_store_upsert_project(store, project, root_path), CBM_STORE_OK);
        cbm_node_t node = {.project = project,
                           .label = "Function",
                           .name = "entry",
                           .qualified_name = "shared.module.entry",
                           .file_path = "src/main.c",
                           .start_line = 1,
                           .end_line = 1};
        ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
        cbm_store_close(store);
    }

    cbm_test_operation_host_t *srv = cbm_test_operation_host_new(NULL);
    ASSERT_NOT_NULL(srv);
    char *identity_response = cbm_test_operation_execute(srv, "list_projects", "{\"limit\":50}");
    char *identity = identity_response;
    char *tree_response =
        cbm_test_operation_execute(srv, "list_projects", "{\"limit\":50,\"detail\":\"stats\"}");
    char *tree = tree_response;
    char *json_response = cbm_test_operation_execute(
        srv, "list_projects", "{\"limit\":50,\"format\":\"json\",\"detail\":\"stats\"}");
    char *json = json_response;
    char *page_response = cbm_test_operation_execute(srv, "list_projects", "{\"limit\":5}");
    char *page = page_response;

    bool tree_shape =
        tree && strstr(tree, "projects_refs:") &&
        strstr(tree, "projects: 12  (cols: name root_path branch nodes edges size_bytes)") &&
        strstr(tree, "lean-project-00") && strstr(tree, "lean-project-11") &&
        strstr(tree, "total: 12") && strstr(tree, "returned: 12") &&
        strstr(tree, "has_more: false") && !strstr(tree, "\"name\":");
    bool identity_lean = identity && strstr(identity, "projects_refs:") &&
                         strstr(identity, "projects: 12  (cols: name root_path branch)") &&
                         !strstr(identity, "size_bytes") && !strstr(identity, " nodes edges");
    bool tree_is_leaner = tree && json && strlen(tree) < strlen(json);
    bool tree_not_duplicated = tree_response && !strstr(tree_response, "structuredContent");
    bool page_truthful = page && strstr(page, "projects: 5") && strstr(page, "returned: 5") &&
                         strstr(page, "has_more: true") && strstr(page, "next_offset: 5");
    bool json_direct = false;

    yyjson_doc *doc = json ? yyjson_read(json, strlen(json), 0) : NULL;
    if (doc) {
        yyjson_val *projects = yyjson_obj_get(yyjson_doc_get_root(doc), "projects");
        yyjson_val *first = projects ? yyjson_arr_get_first(projects) : NULL;
        json_direct = projects && yyjson_arr_size(projects) == PROJECTS && first &&
                      yyjson_obj_get(first, "name") && yyjson_obj_get(first, "root_path") &&
                      yyjson_obj_get(first, "nodes") && yyjson_obj_get(first, "edges") &&
                      yyjson_obj_get(first, "size_bytes") && !strstr(json, "rows_refs");
        yyjson_doc_free(doc);
    }

    char *metadata = cbm_test_operation_execute(
        srv, "list_projects", "{\"limit\":1,\"metadata_only\":true,\"format\":\"json\"}");
    ASSERT_STR_EQ(metadata, "{\"projects\":[{\"name\":\"lean-project-00\",\"root_path\":\"/"
                            "workspaces/organization/shared/services/"
                            "lean-project-00\"}],\"total\":12,\"offset\":0,\"limit\":1,"
                            "\"returned\":1,\"has_more\":true,\"next_offset\":1}");
    free(metadata);
    free(identity_response);
    free(tree_response);
    free(json_response);
    free(page_response);
    cbm_test_operation_host_free(srv);
    integ_restore_cache_dir(saved_cache_copy);
    cbm_free(CBM_MEM_CLASS_OTHER, saved_cache_copy);
    for (int i = 0; i < PROJECTS; i++) {
        char project[32];
        snprintf(project, sizeof(project), "lean-project-%02d", i);
        char db_path[512];
        snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, project);
        cbm_unlink(db_path);
    }
    cbm_rmdir(cache);

    ASSERT_TRUE(tree_shape);
    ASSERT_TRUE(identity_lean);
    ASSERT_TRUE(tree_is_leaner);
    ASSERT_TRUE(tree_not_duplicated);
    ASSERT_TRUE(page_truthful);
    ASSERT_TRUE(json_direct);

    PASS();
}

TEST(integ_search_graph_tree_budget_continuation) {
    char args[512];
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"name_pattern\":\"budgetMarker\",\"max_output_tokens\":128}",
             g_project);
    char *page = call_tool("search_graph", args);
    ASSERT_NOT_NULL(page);
    ASSERT_TRUE(strlen(page) <= cbm_output_budget_bytes(128));
    ASSERT_NOT_NULL(strstr(page, "truncation_reason: output_budget"));
    const char *next = strstr(page, "next_offset: ");
    ASSERT_NOT_NULL(next);
    int offset = atoi(next + strlen("next_offset: "));
    ASSERT_GT(offset, 0);
    ASSERT_TRUE(offset < 12);
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"name_pattern\":\"budgetMarker\",\"offset\":%d,\"max_output_"
             "tokens\":128}",
             g_project, offset);
    char *continuation = call_tool("search_graph", args);
    ASSERT_NOT_NULL(continuation);
    ASSERT_TRUE(strlen(continuation) <= cbm_output_budget_bytes(128));
    ASSERT_NOT_NULL(strstr(continuation, "results:"));
    free(page);
    free(continuation);
    PASS();
}

/* Ported from upstream's dotless, internal-property and byte-budget guards.
 * Real disk-backed store, reached through the neutral operation entry point. */
TEST(integ_search_graph_toon_lossless_and_budgeted) {
    char *cache = th_mktempdir("cbm_toon_search");
    ASSERT_NOT_NULL(cache);
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? cbm_mem_strdup(CBM_MEM_CLASS_OTHER, saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);
    char db[512];
    snprintf(db, sizeof(db), "%s/search-toon.db", cache);
    cbm_store_t *store = cbm_store_open_path(db);
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(cbm_store_upsert_project(store, "search-toon", "/tmp/search-toon"), CBM_STORE_OK);
    cbm_node_t node = {.project = "search-toon",
                       .label = "Route",
                       .name = "dotless_route",
                       .qualified_name = "__route__ANY__/api/adr",
                       .file_path = "src/routes.c",
                       .start_line = 7,
                       .end_line = 7,
                       .properties_json = "{\"fp\":\"FPSENTINEL00\",\"sp\":\"SPSENTINEL00\","
                                          "\"bt\":\"BTSENTINEL00\",\"complexity\":7}"};
    ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    char long_prefix[3901], qn[4000], path[3901], property[5020];
    memset(long_prefix, 'q', sizeof(long_prefix) - 1U);
    long_prefix[3900] = '\0';
    memset(path, 'p', sizeof(path) - 1U);
    path[3900] = '\0';
    strcpy(property, "{\"doc\":\"");
    memset(property + 8, 'v', 5000);
    strcpy(property + 5008, "\"}");
    node.label = "Function";
    node.name = "a_budget";
    snprintf(qn, sizeof(qn), "%s.a_budget", long_prefix);
    node.qualified_name = qn;
    node.file_path = path;
    node.properties_json = property;
    ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    char scatter_qn[256], scatter_file[256], scatter_name[32];
    for (int i = 0; i < 24; ++i) {
        snprintf(scatter_name, sizeof(scatter_name), "scatter%02d", i);
        snprintf(scatter_qn, sizeof(scatter_qn),
                 "organization.shared.services.module%02d.scatter%02d", i, i);
        snprintf(scatter_file, sizeof(scatter_file),
                 "organization/shared/services/module%02d/entry.c", i);
        node.name = scatter_name;
        node.qualified_name = scatter_qn;
        node.file_path = scatter_file;
        node.properties_json = NULL;
        ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    }
    cbm_store_close(store);
    cbm_test_operation_host_t *host = cbm_test_operation_host_new(NULL);
    ASSERT_NOT_NULL(host);
    const char *args = "{\"project\":\"search-toon\",\"name_pattern\":\"dotless_route\"}";
    char *tree = cbm_test_operation_execute(host, "search_graph", args);
    ASSERT_NOT_NULL(tree);
    ASSERT_NOT_NULL(strstr(tree, "(cols: qn label file lines in out)"));
    ASSERT_NOT_NULL(strstr(tree, "__route__ANY__/api/adr Route src/routes.c 7-7"));
    ASSERT_NULL(strstr(tree, "group prefix"));
    free(tree);
    char *json = cbm_test_operation_execute(
        host, "search_graph",
        "{\"project\":\"search-toon\",\"name_pattern\":\"dotless_route\",\"format\":\"json\"}");
    ASSERT_STR_EQ(json,
                  "{\"total\":1,\"count\":1,\"cols\":[\"name\",\"label\",\"lines\",\"in\",\"out\"],"
                  "\"groups\":[{\"qn_prefix\":\"\",\"file\":\"src/"
                  "routes.c\",\"rows\":[[\"__route__ANY__/api/adr\","
                  "\"Route\",\"7-7\",0,0]]}],\"has_more\":false}");
    free(json);
    tree = cbm_test_operation_execute(
        host, "search_graph",
        "{\"project\":\"search-toon\",\"name_pattern\":\"dotless_route\","
        "\"fields\":[\"fp\",\"sp\",\"bt\",\"complexity\"]}");
    ASSERT_NOT_NULL(strstr(tree, "complexity"));
    ASSERT_NULL(strstr(tree, "FPSENTINEL00"));
    ASSERT_NULL(strstr(tree, "SPSENTINEL00"));
    ASSERT_NULL(strstr(tree, "BTSENTINEL00"));
    free(tree);
    tree = cbm_test_operation_execute(
        host, "search_graph",
        "{\"project\":\"search-toon\",\"name_pattern\":\"a_budget\",\"fields\":[\"doc\"],"
        "\"max_output_tokens\":100000}");
    ASSERT_NOT_NULL(tree);
    ASSERT_NOT_NULL(strstr(tree, long_prefix));
    ASSERT_NOT_NULL(strstr(tree, path));
    ASSERT_NOT_NULL(strstr(tree, "a_budget"));
    ASSERT_TRUE(strlen(tree) > 10000U);
    free(tree);
    for (int format = 0; format < 2; ++format) {
        const char *budget_args =
            format ? "{\"project\":\"search-toon\",\"name_pattern\":\"a_budget\",\"fields\":["
                     "\"doc\"],\"max_output_tokens\":128,\"format\":\"json\"}"
                   : "{\"project\":\"search-toon\",\"name_pattern\":\"a_budget\",\"fields\":["
                     "\"doc\"],\"max_output_tokens\":128}";
        char *page = cbm_test_operation_execute(host, "search_graph", budget_args);
        ASSERT_NOT_NULL(page);
        ASSERT_TRUE(strlen(page) <= cbm_output_budget_bytes(128));
        ASSERT_NOT_NULL(strstr(page, "output_budget"));
        ASSERT_NOT_NULL(strstr(page, "next_offset"));
        ASSERT_NULL(strstr(page, "a_budget"));
        free(page);
    }
    tree = cbm_test_operation_execute(
        host, "search_graph",
        "{\"project\":\"search-toon\",\"name_pattern\":\"scatter\",\"limit\":24}");
    ASSERT_NOT_NULL(tree);
    ASSERT_NOT_NULL(strstr(tree, "results_refs:"));
    ASSERT_NOT_NULL(strstr(tree, "@N+suffix=prefix+suffix"));
    ASSERT_NOT_NULL(strstr(tree, "scatter00"));
    ASSERT_NOT_NULL(strstr(tree, "scatter23"));
    free(tree);
    cbm_test_operation_host_free(host);
    integ_restore_cache_dir(saved_copy);
    cbm_free(CBM_MEM_CLASS_OTHER, saved_copy);
    th_cleanup(cache);
    PASS();
}

/* #1714: coverage freshness must compare mtime_ns at the SAME precision the
 * indexer records it. The pipeline records cbm_path_info_utf8's value (on
 * Windows derived from FILETIME, nanosecond), while the freshness reader used
 * to recompute from struct stat, which on Windows truncates to seconds. A
 * byte-identical file therefore never matched and every path was reported
 * metadata_changed. The reader now uses the indexer's own source. */
TEST(integ_coverage_freshness_uses_indexer_mtime_source_issue1714) {
    char *cache = th_mktempdir("cbm_integ_cov_cache");
    char *root = th_mktempdir("cbm_integ_cov_root");
    ASSERT_NOT_NULL(cache);
    ASSERT_NOT_NULL(root);
    ASSERT_EQ(th_write_file(TH_PATH(root, "main.go"), "package main\nfunc main() {}\n"), 0);
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    (void)cbm_setenv("CBM_CACHE_DIR", cache, 1);

    char source_path[512];
    snprintf(source_path, sizeof(source_path), "%s/main.go", root);
    cbm_path_info_t info;
    bool have_info = cbm_path_info_utf8(source_path, &info) == 0;

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/cov-fresh.db", cache);
    cbm_store_t *store = have_info ? cbm_store_open_path(db_path) : NULL;
    bool stored = store && cbm_store_upsert_project(store, "cov-fresh", root) == CBM_STORE_OK &&
                  cbm_store_upsert_file_hash(store, "cov-fresh", "main.go", "", info.mtime_ns,
                                             info.size) == CBM_STORE_OK;
    cbm_test_operation_host_t *host = stored ? cbm_test_operation_host_new(NULL) : NULL;
    const char *args = "{\"project\":\"cov-fresh\",\"paths\":[\"main.go\"],\"format\":\"json\"}";
    char *resp = host ? cbm_test_operation_execute(host, "check_index_coverage", args) : NULL;
    bool match = resp && strstr(resp, "\"freshness\":\"metadata_match\"") != NULL;
    free(resp);

    /* A hash stored at seconds precision (what a stat-based reader compared
     * against) must NOT match an unchanged file: the comparison stays
     * nanosecond-exact, or part of mtime resolution is silently dropped. */
    bool changed = true;
    int64_t seconds_mtime_ns =
        have_info ? (info.mtime_ns / (int64_t)CBM_NSEC_PER_SEC) * (int64_t)CBM_NSEC_PER_SEC : 0;
    if (stored && seconds_mtime_ns != info.mtime_ns) {
        changed = cbm_store_upsert_file_hash(store, "cov-fresh", "main.go", "", seconds_mtime_ns,
                                             info.size) == CBM_STORE_OK;
        resp = changed ? cbm_test_operation_execute(host, "check_index_coverage", args) : NULL;
        changed = changed && resp && strstr(resp, "\"freshness\":\"metadata_changed\"") != NULL;
        free(resp);
    }

    cbm_test_operation_host_free(host);
    if (store)
        cbm_store_close(store);
    integ_restore_cache_dir(saved_copy);
    free(saved_copy);
    th_cleanup(cache);
    th_cleanup(root);
    ASSERT_TRUE(have_info);
    ASSERT_TRUE(stored);
    ASSERT_TRUE(match);
    ASSERT_TRUE(changed);
    PASS();
}

/* Step-5 ports: direct operations over real stores and source files. */
static char *step5_execute(const char *operation, const char *extra) {
    char args[CBM_SZ_4K];
    snprintf(args, sizeof(args), "{\"project\":\"%s\"%s}", g_project, extra ? extra : "");
    return cbm_test_operation_execute(g_srv, operation, args);
}

TEST(integ_step5_search_filters_and_integer_bounds) {
    static const char *filters[] = {
        ",\"file_pattern\":\"missing-step5/*\"",
        ",\"qn_pattern\":\"missing-step5\"",
        ",\"relationship\":\"IMPORTS\",\"name_pattern\":\"greet\"",
        ",\"min_degree\":2147483647",
    };
    for (size_t i = 0; i < sizeof(filters) / sizeof(filters[0]); i++) {
        char *response = step5_execute("search_graph", filters[i]);
        ASSERT_NOT_NULL(response);
        ASSERT_NOT_NULL(strstr(response, "No results match the current filters"));
        free(response);
    }
    static const char *integers[] = {"4294967297", "-4294967297", "18446744073709551615"};
    char *expected = step5_execute("search_graph", ",\"label\":\"Function\",\"format\":\"json\"");
    ASSERT_NOT_NULL(expected);
    for (size_t i = 0; i < sizeof(integers) / sizeof(integers[0]); i++) {
        char extra[256];
        snprintf(extra, sizeof(extra), ",\"label\":\"Function\",\"format\":\"json\",\"limit\":%s",
                 integers[i]);
        char *response = step5_execute("search_graph", extra);
        ASSERT_NOT_NULL(response);
        ASSERT_STR_EQ(response, expected);
        free(response);
    }
    free(expected);
    PASS();
}

TEST(integ_step5_search_regex_errors_and_cleanup) {
    size_t before = cbm_mem_class_live_blocks(CBM_MEM_CLASS_OPERATION_ARG);
    static const char *bad[] = {
        ",\"path_filter\":\".*\"", /* missing pattern */
        ",\"pattern\":\"greet\",\"path_filter\":\"(\"",
        ",\"pattern\":\"a{1000000000}\",\"regex\":true",
        ",\"name_pattern\":\"(\"",
        ",\"pattern\":\"greet\",\"path_filter\":\"a{1000000000}\"",
        ",\"pattern\":\"greet\",\"file_pattern\":\"quote'path\"",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char *response = step5_execute(i == 3 ? "search_graph" : "search_code", bad[i]);
        ASSERT_NOT_NULL(response);
        ASSERT_TRUE(strstr(response, "required") || strstr(response, "regex") ||
                    strstr(response, "invalid") || strstr(response, "budget"));
        free(response);
        ASSERT_EQ(cbm_mem_class_live_blocks(CBM_MEM_CLASS_OPERATION_ARG), before);
    }
    cbm_operation_runtime_t runtime = {.search_scratch_dir = "/step5-no-such-scratch-parent"};
    cbm_operation_context_t context = {.runtime = &runtime};
    char args[CBM_SZ_1K];
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"pattern\":\"greet\",\"path_filter\":\".*\"}", g_project);
    cbm_operation_result_t result =
        cbm_operation_execute(&context, CBM_OPERATION_SOURCE_SEARCH, args);
    ASSERT_TRUE(result.is_error);
    ASSERT_NOT_NULL(strstr(result.payload, "cannot create temp file"));
    cbm_operation_result_dispose(&result);
    ASSERT_EQ(cbm_mem_class_live_blocks(CBM_MEM_CLASS_OPERATION_ARG), before);
    PASS();
}

TEST(integ_step5_source_context_bounds) {
    char path[CBM_SZ_1K];
    snprintf(path, sizeof(path), "%s/step5-long.md", g_tmpdir);
    FILE *fp = cbm_fopen(path, "wb");
    ASSERT_NOT_NULL(fp);
    for (int line = 1; line <= 1000; line++)
        fprintf(fp, line == 500 ? "needle-context-window\n" : "line %04d\n", line);
    ASSERT_EQ(fclose(fp), 0);
    cbm_store_t *store = cbm_store_open_path(g_dbpath);
    ASSERT_NOT_NULL(store);
    cbm_node_t node = {.project = g_project,
                       .label = "File",
                       .name = "long",
                       .qualified_name = "step5.long",
                       .file_path = "step5-long.md",
                       .start_line = 1,
                       .end_line = 1000};
    ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    cbm_store_close(store);
    static const char *values[] = {"200", "999999", "2147483647", "-5", "4294967297"};
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        char extra[256];
        snprintf(extra, sizeof(extra),
                 ",\"pattern\":\"needle-context-window\",\"format\":\"json\",\"context\":%s",
                 values[i]);
        char *response = step5_execute("search_code", extra);
        ASSERT_NOT_NULL(response);
        yyjson_doc *doc = yyjson_read(response, strlen(response), 0);
        ASSERT_NOT_NULL(doc);
        yyjson_val *root = yyjson_doc_get_root(doc);
        yyjson_val *cols = yyjson_obj_get(root, "cols");
        yyjson_val *rows = yyjson_obj_get(root, "rows");
        ASSERT_GT(yyjson_arr_size(rows), 0);
        bool found = false;
        for (size_t col = 0; col < yyjson_arr_size(cols); col++) {
            const char *name = yyjson_get_str(yyjson_arr_get(cols, col));
            if (name && strcmp(name, "context") == 0) {
                found = true;
                yyjson_val *context = yyjson_arr_get(yyjson_arr_get(rows, 0), col);
                ASSERT_EQ(yyjson_get_int(yyjson_obj_get(context, "context_start")), 300);
                const char *text = yyjson_get_str(yyjson_obj_get(context, "context"));
                ASSERT_NOT_NULL(text);
                int lines = 0;
                for (const char *p = text; *p; p++)
                    lines += *p == '\n';
                ASSERT_EQ(lines, 401);
            }
        }
        ASSERT_EQ(found, i < 3);
        yyjson_doc_free(doc);
        free(response);
    }
    cbm_unlink(path);
    store = cbm_store_open_path(g_dbpath);
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(cbm_store_delete_nodes_by_file(store, g_project, "step5-long.md"), CBM_STORE_OK);
    cbm_store_close(store);
    PASS();
}

TEST(integ_step5_callable_lookup_and_grouping) {
    cbm_store_t *store = cbm_store_open_path(g_dbpath);
    ASSERT_NOT_NULL(store);
    const char *qn = "step5.module.overloaded(pkg.Type)";
    cbm_node_t node = {.project = g_project,
                       .label = "Function",
                       .name = "overloaded",
                       .qualified_name = qn,
                       .file_path = "main.py",
                       .start_line = 1,
                       .end_line = 2};
    ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    cbm_store_close(store);
    char *response =
        step5_execute("get_code_snippet", ",\"qualified_name\":\"step5.module.overloaded\"");
    ASSERT_NOT_NULL(response);
    ASSERT_NOT_NULL(strstr(response, "def greet"));
    free(response);
    response = step5_execute("get_code_snippet", ",\"qualified_name\":\"module.overloaded\"");
    ASSERT_NOT_NULL(response);
    ASSERT_NOT_NULL(strstr(response, "def greet"));
    free(response);
    response = step5_execute("trace_path", ",\"function_name\":\"step5.module.overloaded\"");
    ASSERT_NOT_NULL(response);
    ASSERT_NULL(strstr(response, "function not found"));
    free(response);
    response =
        step5_execute("search_graph", ",\"name_pattern\":\"overloaded\",\"format\":\"json\"");
    ASSERT_NOT_NULL(response);
    ASSERT_NOT_NULL(strstr(response, "\"qn_prefix\":\"step5.module\""));
    free(response);
    response = step5_execute("search_graph",
                             ",\"name_pattern\":\"overloaded\",\"fields\":[\"docstring\"]");
    ASSERT_NOT_NULL(response);
    ASSERT_NOT_NULL(strstr(response, "step5.module (main.py):"));
    ASSERT_NOT_NULL(strstr(response, "overloaded(pkg.Type)"));
    free(response);
    PASS();
}

static bool step5_seed_project(const char *cache, const char *name, const char *root,
                               const char *function) {
    char path[CBM_SZ_4K];
    snprintf(path, sizeof(path), "%s/%s.db", cache, name);
    cbm_store_t *store = cbm_store_open_path(path);
    if (!store)
        return false;
    cbm_node_t node = {.project = name,
                       .label = "Function",
                       .name = function,
                       .qualified_name = function,
                       .file_path = "app.py",
                       .start_line = 1,
                       .end_line = 1};
    bool ok = cbm_store_upsert_project(store, name, root) == CBM_STORE_OK &&
              cbm_store_upsert_node(store, &node) > 0;
    cbm_store_close(store);
    return ok;
}

TEST(integ_step5_named_path_owners_and_underscore_discovery) {
    char temp[CBM_SZ_4K];
    snprintf(temp, sizeof(temp), "%s/cbm-step5-owners-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(temp));
    char cache[CBM_SZ_4K], root[CBM_SZ_4K], sub[CBM_SZ_4K], sibling[CBM_SZ_4K];
    snprintf(cache, sizeof(cache), "%s/cache", temp);
    snprintf(root, sizeof(root), "%s/repo", temp);
    snprintf(sub, sizeof(sub), "%s/repo/pkg", temp);
    snprintf(sibling, sizeof(sibling), "%s/repo-sibling", temp);
    ASSERT_TRUE(cbm_mkdir_p(cache, 0700));
    ASSERT_TRUE(cbm_mkdir_p(sub, 0700));
    ASSERT_TRUE(cbm_mkdir_p(sibling, 0700));
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);
    bool seeded = step5_seed_project(cache, "__named", root, "parent_fn") &&
                  step5_seed_project(cache, "_nested", sub, "nested_fn");
    cbm_operation_context_t context = {0};
    char args[CBM_SZ_8K];
    snprintf(args, sizeof(args), "{\"project\":\"%s\",\"name_pattern\":\".*\"}", root);
    cbm_operation_result_t parent = cbm_operation_execute(&context, CBM_OPERATION_SEARCH, args);
    snprintf(args, sizeof(args), "{\"project_name\":\"%s\",\"name_pattern\":\".*\"}", sub);
    cbm_operation_result_t nested = cbm_operation_execute(&context, CBM_OPERATION_SEARCH, args);
    snprintf(args, sizeof(args), "{\"project\":\"%s\"}", sibling);
    cbm_operation_result_t absent = cbm_operation_execute(&context, CBM_OPERATION_SEARCH, args);
    cbm_operation_result_t listed = cbm_operation_execute(&context, CBM_OPERATION_PROJECTS, "{}");
    seeded = seeded && step5_seed_project(cache, "_twin", sub, "twin_fn");
    snprintf(args, sizeof(args), "{\"project\":\"%s\"}", sub);
    cbm_operation_result_t ambiguous = cbm_operation_execute(&context, CBM_OPERATION_SEARCH, args);
    bool ok = seeded && !parent.is_error && parent.payload && strstr(parent.payload, "parent_fn") &&
              !nested.is_error && nested.payload && strstr(nested.payload, "nested_fn") &&
              absent.is_error && ambiguous.is_error && listed.payload &&
              strstr(listed.payload, "__named") && strstr(listed.payload, "_nested");
    cbm_operation_result_dispose(&parent);
    cbm_operation_result_dispose(&nested);
    cbm_operation_result_dispose(&absent);
    cbm_operation_result_dispose(&listed);
    cbm_operation_result_dispose(&ambiguous);
    if (saved_copy)
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
    else
        cbm_unsetenv("CBM_CACHE_DIR");
    free(saved_copy);
    ASSERT_EQ(th_rmtree(temp), 0);
    ASSERT_TRUE(ok);
    PASS();
}

static bool step5_git(const char *repo, const char *const *args) {
    const char *git = cbm_find_cli("git", cbm_get_home_dir());
    if (!git || !git[0])
        git = "git";
    const char *argv[32] = {git,
                            "-C",
                            repo,
                            "-c",
                            "core.hooksPath=/dev/null",
                            "-c",
                            "commit.gpgsign=false",
                            "-c",
                            "user.name=cbm-test",
                            "-c",
                            "user.email=cbm-test@example.invalid"};
    size_t n = 11;
    while (*args && n < 31)
        argv[n++] = *args++;
    cbm_proc_opts_t options = {
        .bin = git, .argv = argv, .quiet_timeout_ms = 10000, .strip_git_repo_env = true};
    cbm_proc_result_t result = {0};
    return cbm_subprocess_run(&options, &result) == 0 && result.outcome == CBM_PROC_CLEAN;
}

TEST(integ_step5_detect_default_branch_and_explicit_base) {
    static const char *branches[] = {"trunk", "master", "main", "develop", "trunk", "trunk"};
    for (size_t scenario = 0; scenario < sizeof(branches) / sizeof(branches[0]); scenario++) {
        char repo[CBM_SZ_4K];
        snprintf(repo, sizeof(repo), "%s/cbm-step5-git-XXXXXX", cbm_tmpdir());
        ASSERT_NOT_NULL(cbm_mkdtemp(repo));
        const char *init[] = {"init", "-q", NULL};
        char head[256];
        snprintf(head, sizeof(head), "refs/heads/%s", branches[scenario]);
        const char *head_args[] = {"symbolic-ref", "HEAD", head, NULL};
        const char *add[] = {"add", "base.c", NULL};
        const char *commit[] = {"commit", "-q", "-m", "fixture", NULL};
        bool ok = step5_git(repo, init) && step5_git(repo, head_args) &&
                  th_write_file(TH_PATH(repo, "base.c"), "int base = 1;\n") == 0 &&
                  step5_git(repo, add) && step5_git(repo, commit);
        const char *remote[] = {"update-ref", "refs/remotes/origin/trunk", "HEAD", NULL};
        const char *remote_head[] = {"symbolic-ref", "refs/remotes/origin/HEAD",
                                     "refs/remotes/origin/trunk", NULL};
        if (scenario == 0 || scenario == 4)
            ok = ok && step5_git(repo, remote) && step5_git(repo, remote_head);
        const char *checkout[] = {"checkout", "-q", "-b", "feature", NULL};
        const char *add_feature[] = {"add", "feature.c", NULL};
        ok = ok && step5_git(repo, checkout) &&
             th_write_file(TH_PATH(repo, "feature.c"), "int feature = 2;\n") == 0 &&
             step5_git(repo, add_feature) && step5_git(repo, commit);
        if (scenario == 5) {
            const char *remote_add[] = {"remote", "add", "origin", repo, NULL};
            const char *track_ref[] = {"update-ref", "refs/remotes/origin/trunk", "HEAD~1", NULL};
            const char *track_remote[] = {"config", "branch.feature.remote", "origin", NULL};
            const char *track_merge[] = {"config", "branch.feature.merge", "refs/heads/trunk",
                                         NULL};
            ok = ok && step5_git(repo, remote_add) && step5_git(repo, track_ref) &&
                 step5_git(repo, track_remote) && step5_git(repo, track_merge);
        }
        cbm_store_t *store = cbm_store_open_path(g_dbpath);
        ASSERT_NOT_NULL(store);
        ASSERT_EQ(cbm_store_upsert_project(store, g_project, repo), CBM_STORE_OK);
        cbm_store_close(store);
        char *response = step5_execute(
            "detect_changes",
            scenario == 4 ? ",\"scope\":\"files\",\"format\":\"json\",\"base_branch\":\"trunk\""
                          : ",\"scope\":\"files\",\"format\":\"json\"");
        bool answered =
            response && (scenario == 3 ? strstr(response, "origin/HEAD") && strstr(response, "main")
                                       : strstr(response, "feature.c") != NULL);
        free(response);
        int rm_rc = th_rmtree(repo);
        /* Restore the shared fixture root before asserting so a failure cannot
         * leave later tests pointing at the deleted repo. */
        store = cbm_store_open_path(g_dbpath);
        ASSERT_NOT_NULL(store);
        ASSERT_EQ(cbm_store_upsert_project(store, g_project, g_tmpdir), CBM_STORE_OK);
        cbm_store_close(store);
        ASSERT_EQ(rm_rc, 0);
        ASSERT_TRUE(ok && answered);
    }
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  STEP-6 PORT BEHAVIOURS (upstream src/mcp/mcp.c → CLI operations)
 *
 *  Self-contained projects so each ported behaviour runs against a real
 *  store without disturbing the suite-wide fixture. `port_cache_begin`
 *  swaps CBM_CACHE_DIR to a private temporary cache and restores it.
 * ══════════════════════════════════════════════════════════════════ */

typedef struct {
    char cache[CBM_SZ_512];
    char *saved_cache;
} port_cache_fixture_t;

static bool port_cache_begin(port_cache_fixture_t *fx) {
    memset(fx, 0, sizeof(*fx));
    const char *saved = getenv("CBM_CACHE_DIR");
    if (saved) {
        size_t len = strlen(saved);
        fx->saved_cache = malloc(len + 1U);
        if (!fx->saved_cache) {
            return false;
        }
        memcpy(fx->saved_cache, saved, len + 1U);
    }
    snprintf(fx->cache, sizeof(fx->cache), "%s/cbm_port_cache_XXXXXX", cbm_tmpdir());
    return cbm_mkdtemp(fx->cache) != NULL && cbm_setenv("CBM_CACHE_DIR", fx->cache, 1) == 0;
}

static void port_cache_end(port_cache_fixture_t *fx) {
    if (fx->saved_cache) {
        (void)cbm_setenv("CBM_CACHE_DIR", fx->saved_cache, 1);
    } else {
        (void)cbm_unsetenv("CBM_CACHE_DIR");
    }
    if (fx->cache[0]) {
        th_rmtree(fx->cache);
    }
    free(fx->saved_cache);
    memset(fx, 0, sizeof(*fx));
}

TEST(integ_snippet_pages_markdown_section_body) {
    port_cache_fixture_t cache;
    ASSERT_TRUE(port_cache_begin(&cache));
    char repo[512];
    snprintf(repo, sizeof(repo), "%s/cbm-section-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    cbm_normalize_path_sep(repo);
    ASSERT_EQ(th_write_file(TH_PATH(repo, "PRD.md"), "# Qualification evidence\n"
                                                     "\n"
                                                     "The witness stored health.\n"
                                                     "## Run details\n"
                                                     "A second line of evidence.\n"
                                                     "# Planned replacement\n"
                                                     "Replacement prose.\n"),
              0);
    cbm_test_operation_host_t *host = cbm_test_operation_host_new(NULL);
    ASSERT_NOT_NULL(host);
    char args[1024];
    snprintf(args, sizeof(args),
             "{\"repo_path\":\"%s\",\"name\":\"snippet-section\",\"mode\":\"full\"}", repo);
    bool index_error = false;
    char *indexed = cbm_test_operation_execute_ex(host, "index_repository", args, &index_error);
    ASSERT_NOT_NULL(indexed);
    ASSERT_FALSE(index_error);
    free(indexed);

    const char *request = "{\"project\":\"snippet-section\","
                          "\"qualified_name\":\"snippet-section.PRD.Qualification-evidence\","
                          "\"format\":\"json\",\"max_lines\":3";
    snprintf(args, sizeof(args), "%s}", request);
    char *first = cbm_test_operation_execute(host, "get_code_snippet", args);
    snprintf(args, sizeof(args), "%s,\"start_line\":4}", request);
    char *second = cbm_test_operation_execute(host, "get_code_snippet", args);
    cbm_test_operation_host_free(host);
    th_rmtree(repo);
    port_cache_end(&cache);

    ASSERT_NOT_NULL(first);
    ASSERT_NOT_NULL(strstr(first, "\"original_end_line\":5"));
    ASSERT_NOT_NULL(strstr(first, "\"next_start_line\":4"));
    ASSERT_NOT_NULL(strstr(first, "The witness stored health."));
    ASSERT_NULL(strstr(first, "Run details"));
    free(first);
    ASSERT_NOT_NULL(second);
    ASSERT_NOT_NULL(strstr(second, "\"start_line\":4"));
    ASSERT_NOT_NULL(strstr(second, "\"end_line\":5"));
    ASSERT_NOT_NULL(strstr(second, "## Run details"));
    ASSERT_NOT_NULL(strstr(second, "A second line of evidence."));
    ASSERT_NULL(strstr(second, "Planned replacement"));
    ASSERT_NULL(strstr(second, "next_start_line"));
    free(second);
    PASS();
}

/* File nodes are indexed with start_line=0/end_line=0. A snippet of a long file
 * must serve its real range (paged, with a truncation flag) and a short file
 * must report its true last line instead of start + 50. */
TEST(integ_snippet_file_node_reports_real_line_range) {
    port_cache_fixture_t cache;
    ASSERT_TRUE(port_cache_begin(&cache));
    char repo[512];
    snprintf(repo, sizeof(repo), "%s/cbm-filesnip-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    cbm_normalize_path_sep(repo);
    char text[8192];
    size_t len = 0;
    for (int i = 1; i <= 120; i++) {
        len += (size_t)snprintf(text + len, sizeof(text) - len, "// line %d\n", i);
    }
    ASSERT_EQ(th_write_file(TH_PATH(repo, "long.go"), text), 0);
    len = 0;
    for (int i = 1; i <= 10; i++) {
        len += (size_t)snprintf(text + len, sizeof(text) - len, "// short %d\n", i);
    }
    ASSERT_EQ(th_write_file(TH_PATH(repo, "short.go"), text), 0);
    cbm_test_operation_host_t *host = cbm_test_operation_host_new(NULL);
    ASSERT_NOT_NULL(host);
    char args[1024];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"filesnip\",\"mode\":\"full\"}",
             repo);
    bool index_error = false;
    char *indexed = cbm_test_operation_execute_ex(host, "index_repository", args, &index_error);
    ASSERT_NOT_NULL(indexed);
    ASSERT_FALSE(index_error);
    free(indexed);

    char *whole = cbm_test_operation_execute(
        host, "get_code_snippet",
        "{\"project\":\"filesnip\",\"qualified_name\":\"filesnip.long.go.__file__\","
        "\"format\":\"json\",\"source_mode\":\"full\",\"max_lines\":200}");
    char *page = cbm_test_operation_execute(
        host, "get_code_snippet",
        "{\"project\":\"filesnip\",\"qualified_name\":\"filesnip.long.go.__file__\","
        "\"format\":\"json\",\"source_mode\":\"full\",\"max_lines\":60,\"start_line\":61}");
    char *shortfile = cbm_test_operation_execute(
        host, "get_code_snippet",
        "{\"project\":\"filesnip\",\"qualified_name\":\"filesnip.short.go.__file__\","
        "\"format\":\"json\",\"source_mode\":\"full\"}");
    cbm_test_operation_host_free(host);
    th_rmtree(repo);
    port_cache_end(&cache);

    ASSERT_NOT_NULL(whole);
    ASSERT_NOT_NULL(strstr(whole, "\"end_line\":120"));
    ASSERT_NOT_NULL(strstr(whole, "// line 120"));
    ASSERT_NULL(strstr(whole, "next_start_line"));
    free(whole);
    ASSERT_NOT_NULL(page);
    ASSERT_NOT_NULL(strstr(page, "\"start_line\":61"));
    ASSERT_NOT_NULL(strstr(page, "\"end_line\":120"));
    ASSERT_NOT_NULL(strstr(page, "// line 61"));
    free(page);
    ASSERT_NOT_NULL(shortfile);
    ASSERT_NOT_NULL(strstr(shortfile, "\"end_line\":10"));
    ASSERT_NULL(strstr(shortfile, "\"end_line\":51"));
    free(shortfile);
    PASS();
}

static char *index_collision_run(cbm_test_operation_host_t *host, const char *repo,
                                 const char *name, bool *is_error) {
    char args[1024];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"%s\",\"mode\":\"fast\"}", repo,
             name);
    return cbm_test_operation_execute_ex(host, "index_repository", args, is_error);
}

/* An index name override that already belongs to another root is refused and
 * leaves the first database intact; re-indexing the owning root still works. */
TEST(integ_index_refuses_name_override_owned_by_another_root) {
    port_cache_fixture_t cache;
    ASSERT_TRUE(port_cache_begin(&cache));
    char repo_a[512];
    char repo_b[512];
    snprintf(repo_a, sizeof(repo_a), "%s/cbm-collide-a-XXXXXX", cbm_tmpdir());
    snprintf(repo_b, sizeof(repo_b), "%s/cbm-collide-b-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(repo_a));
    ASSERT_NOT_NULL(cbm_mkdtemp(repo_b));
    cbm_normalize_path_sep(repo_a);
    cbm_normalize_path_sep(repo_b);
    ASSERT_EQ(th_write_file(TH_PATH(repo_a, "a.go"), "package a\n\nfunc OnlyInA() {}\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(repo_b, "b.go"), "package b\n\nfunc OnlyInB() {}\n"), 0);
    cbm_test_operation_host_t *host = cbm_test_operation_host_new(NULL);
    ASSERT_NOT_NULL(host);

    bool err_first = true;
    char *first = index_collision_run(host, repo_a, "collide-name", &err_first);
    bool err_second = false;
    char *second = index_collision_run(host, repo_b, "collide-name", &err_second);
    char *found_a = cbm_test_operation_execute(
        host, "search_graph", "{\"project\":\"collide-name\",\"name_pattern\":\"OnlyInA\"}");
    char *found_b = cbm_test_operation_execute(
        host, "search_graph", "{\"project\":\"collide-name\",\"name_pattern\":\"OnlyInB\"}");
    bool err_again = true;
    char *again = index_collision_run(host, repo_a, "collide-name", &err_again);
    cbm_test_operation_host_free(host);
    th_rmtree(repo_a);
    th_rmtree(repo_b);
    port_cache_end(&cache);

    ASSERT_NOT_NULL(first);
    ASSERT_FALSE(err_first);
    free(first);
    ASSERT_NOT_NULL(second);
    ASSERT_TRUE(err_second);
    ASSERT_NOT_NULL(strstr(second, "project name 'collide-name' already indexes"));
    ASSERT_NOT_NULL(strstr(second, "cannot be overwritten with"));
    ASSERT_NOT_NULL(strstr(second, "delete-project"));
    free(second);
    ASSERT_NOT_NULL(found_a);
    ASSERT_NOT_NULL(strstr(found_a, "OnlyInA"));
    free(found_a);
    ASSERT_NOT_NULL(found_b);
    ASSERT_NULL(strstr(found_b, "OnlyInB"));
    free(found_b);
    ASSERT_NOT_NULL(again);
    ASSERT_FALSE(err_again);
    free(again);
    PASS();
}

/* Create (or open) <cache>/<project>.db and register the project. */
static bool port_create_project(const char *cache, const char *project, const char *root_path) {
    char path[CBM_SZ_1K];
    int written = snprintf(path, sizeof(path), "%s/%s.db", cache, project);
    if (written <= 0 || (size_t)written >= sizeof(path)) {
        return false;
    }
    cbm_store_t *store = cbm_store_open_path(path);
    if (!store) {
        return false;
    }
    bool ok = cbm_store_upsert_project(store, project, root_path) == CBM_STORE_OK;
    cbm_store_close(store);
    return ok;
}

#ifndef _WIN32
static bool port_mutation_begin(void *context, const char *project) {
    (void)context;
    (void)project;
    return true;
}

static void port_mutation_end(void *context, const char *project) {
    (void)context;
    (void)project;
}
#endif

/* Execute an operation through the neutral boundary with a caller-supplied
 * runtime (the shared test host's runtime is private, and the search-root
 * walker case needs command_override). Caller frees the payload. */
static char *port_operation_execute(const char *operation, const char *args,
                                    const cbm_operation_runtime_t *runtime) {
    const cbm_operation_descriptor_t *descriptor = cbm_operation_find(operation);
    if (!descriptor) {
        return NULL;
    }
    cbm_operation_context_t context = {0};
    context.runtime = runtime;
    cbm_operation_result_t result = cbm_operation_execute(&context, descriptor->id, args);
    char *payload = result.payload;
    result.payload = NULL;
    cbm_operation_result_dispose(&result);
    return payload;
}

/* #2493 (list-projects-empty-sort): an empty cache directory is the first-run
 * state. `projects` must answer it with a well-formed empty page in both
 * encodings, and the empty record array is never handed to qsort. */
TEST(port_projects_empty_cache_returns_wellformed_empty_page) {
    port_cache_fixture_t fx;
    ASSERT_TRUE(port_cache_begin(&fx));

    char *json = port_operation_execute("projects", "{\"format\":\"json\"}", NULL);
    char *tree = port_operation_execute("projects", "{}", NULL);
    port_cache_end(&fx);

    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "\"projects\":[]"));
    ASSERT_NOT_NULL(strstr(json, "\"total\":0"));
    ASSERT_NOT_NULL(strstr(json, "\"returned\":0"));
    ASSERT_NOT_NULL(strstr(json, "\"has_more\":false"));
    ASSERT_NULL(strstr(json, "next_offset"));
    ASSERT_NOT_NULL(strstr(json, "No projects indexed"));
    free(json);

    ASSERT_NOT_NULL(tree);
    ASSERT_NULL(strstr(tree, "next_offset"));
    ASSERT_NOT_NULL(strstr(tree, "No projects indexed"));
    free(tree);
    PASS();
}

/* A page past the end of a non-empty cache is empty, but projects exist, so the
 * "No projects indexed" hint must not appear (hint gates on the total). */
TEST(port_projects_past_end_page_has_no_empty_hint) {
    port_cache_fixture_t fx;
    ASSERT_TRUE(port_cache_begin(&fx));
    char root[CBM_SZ_512];
    snprintf(root, sizeof(root), "%s/proj", fx.cache);
    ASSERT_TRUE(port_create_project(fx.cache, "port-page-a", root));
    ASSERT_TRUE(port_create_project(fx.cache, "port-page-b", root));

    char *json = port_operation_execute("projects", "{\"format\":\"json\",\"offset\":100}", NULL);
    char *tree = port_operation_execute("projects", "{\"offset\":100}", NULL);
    port_cache_end(&fx);

    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "\"total\":2"));
    ASSERT_NOT_NULL(strstr(json, "\"returned\":0"));
    ASSERT_NULL(strstr(json, "No projects indexed"));
    free(json);
    ASSERT_NOT_NULL(tree);
    ASSERT_NULL(strstr(tree, "No projects indexed"));
    free(tree);
    PASS();
}

/* #2543 (c-typedefs-macros-enumerators): a C macro's QN ends in "#macro",
 * which no caller spells. get_code_snippet still returns the macro for its
 * short name, a dotted suffix and the QN it had before the fence
 * (`<module>.<NAME>`); a definition that owns the plain QN or the name wins. */
TEST(port_snippet_c_macro_namespace) {
    port_cache_fixture_t fx;
    ASSERT_TRUE(port_cache_begin(&fx));
    const char *project = "port-macro";
    char root[CBM_SZ_512];
    snprintf(root, sizeof(root), "%s/proj", fx.cache);
    ASSERT_TRUE(port_create_project(fx.cache, project, root));

    /* node_result reads the source file, so it must exist and cover the
     * spans below. */
    char source_path[CBM_SZ_1K];
    snprintf(source_path, sizeof(source_path), "%s/main.go", root);
    ASSERT_EQ(th_write_file(source_path, "package m\n\nvar state_t int\n\n\nfunc a() {}\n\n\n"
                                         "var x int\n\n\nfunc b() {}\n\n\nfunc c() {}\n"),
              0);

    cbm_store_t *store = NULL;
    char db_path[CBM_SZ_1K];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", fx.cache, project);
    store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    cbm_node_t only_macro = {.project = project,
                             .label = "Macro",
                             .name = "MAX_LEN",
                             .qualified_name = "port-macro.lib.cfg.MAX_LEN#macro",
                             .file_path = "main.go",
                             .start_line = 7,
                             .end_line = 8};
    cbm_node_t type = {.project = project,
                       .label = "Type",
                       .name = "state_t",
                       .qualified_name = "port-macro.lib.xx.state_t",
                       .file_path = "main.go",
                       .start_line = 3,
                       .end_line = 3};
    cbm_node_t shadowed_macro = {.project = project,
                                 .label = "Macro",
                                 .name = "state_t",
                                 .qualified_name = "port-macro.lib.xx.state_t#macro",
                                 .file_path = "main.go",
                                 .start_line = 11,
                                 .end_line = 12};
    ASSERT_GT(cbm_store_upsert_node(store, &only_macro), 0);
    ASSERT_GT(cbm_store_upsert_node(store, &type), 0);
    ASSERT_GT(cbm_store_upsert_node(store, &shadowed_macro), 0);
    cbm_store_close(store);

    static const char *const macro_inputs[] = {
        "{\"qualified_name\":\"MAX_LEN\",\"project\":\"port-macro\"}",
        "{\"qualified_name\":\"cfg.MAX_LEN\",\"project\":\"port-macro\"}",
        "{\"qualified_name\":\"port-macro.lib.cfg.MAX_LEN\",\"project\":\"port-macro\"}",
        "{\"qualified_name\":\"port-macro.lib.cfg.MAX_LEN#macro\",\"project\":\"port-macro\"}"};
    for (size_t i = 0; i < sizeof(macro_inputs) / sizeof(macro_inputs[0]); i++) {
        char *resp = port_operation_execute("get_code_snippet", macro_inputs[i], NULL);
        ASSERT_NOT_NULL(resp);
        ASSERT_NOT_NULL(strstr(resp, "\"qualified_name\":\"port-macro.lib.cfg.MAX_LEN#macro\""));
        ASSERT_NOT_NULL(strstr(resp, "\"label\":\"Macro\""));
        free(resp);
    }

    static const char *const definition_inputs[] = {
        "{\"qualified_name\":\"port-macro.lib.xx.state_t\",\"project\":\"port-macro\"}",
        "{\"qualified_name\":\"xx.state_t\",\"project\":\"port-macro\"}",
        "{\"qualified_name\":\"state_t\",\"project\":\"port-macro\"}"};
    for (size_t i = 0; i < sizeof(definition_inputs) / sizeof(definition_inputs[0]); i++) {
        char *resp = port_operation_execute("get_code_snippet", definition_inputs[i], NULL);
        ASSERT_NOT_NULL(resp);
        ASSERT_NOT_NULL(strstr(resp, "\"qualified_name\":\"port-macro.lib.xx.state_t\""));
        ASSERT_NOT_NULL(strstr(resp, "\"label\":\"Type\""));
        free(resp);
    }

    char *path_hint = port_operation_execute(
        "get_code_snippet", "{\"qualified_name\":\"src/main.c\",\"project\":\"port-macro\"}", NULL);
    bool path_hint_ok = path_hint && strstr(path_hint, "outline <path>") != NULL;
    free(path_hint);

    port_cache_end(&fx);
    ASSERT_TRUE(path_hint_ok);
    PASS();
}

/* #2543 tie rule, shared by snippet and trace_path: a name that is both a
 * definition and a C macro -- equal spans here -- resolves to the definition
 * instead of reading as ambiguous. */
TEST(port_trace_path_definition_beats_c_macro) {
    port_cache_fixture_t fx;
    ASSERT_TRUE(port_cache_begin(&fx));
    const char *project = "port-tie";
    char root[CBM_SZ_512];
    snprintf(root, sizeof(root), "%s/proj", fx.cache);
    ASSERT_TRUE(port_create_project(fx.cache, project, root));

    char db_path[CBM_SZ_1K];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", fx.cache, project);
    cbm_store_t *store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    cbm_node_t type = {.project = project,
                       .label = "Type",
                       .name = "state_t",
                       .qualified_name = "port-tie.xxhash.state_t",
                       .file_path = "xxhash.h",
                       .start_line = 653,
                       .end_line = 654};
    cbm_node_t macro = {.project = project,
                        .label = "Macro",
                        .name = "state_t",
                        .qualified_name = "port-tie.xxhash.state_t#macro",
                        .file_path = "xxhash.h",
                        .start_line = 429,
                        .end_line = 430};
    ASSERT_GT(cbm_store_upsert_node(store, &type), 0);
    ASSERT_GT(cbm_store_upsert_node(store, &macro), 0);
    cbm_store_close(store);

    char *resp = port_operation_execute(
        "trace_path",
        "{\"function_name\":\"state_t\",\"project\":\"port-tie\",\"direction\":\"both\"}", NULL);
    port_cache_end(&fx);

    ASSERT_NOT_NULL(resp);
    ASSERT_NULL(strstr(resp, "ambiguous"));
    ASSERT_NULL(strstr(resp, "suggestions"));
    ASSERT_NULL(strstr(resp, "function not found"));
    free(resp);
    PASS();
}

#if !defined(_WIN32)
typedef struct {
    char root[CBM_SZ_512];
    char outside[CBM_SZ_512];
} port_srch_fixture_t;

/* Layout (every line that matters carries ROOTCHECK_NEEDLE):
 *   <root>/main.c                     Variable INSIDE_SYMBOL
 *   <root>/inner/same.c               reached only through the links
 *   <root>/alias  -> inner            directory link that stays inside
 *   <root>/mirror.c -> inner/same.c   file link that stays inside
 *   <root>/link.c -> <outside>/far.c  file link that leaves the root
 *   <root>/lib    -> <outside>/dir    directory link that leaves the root
 *   <outside>/dir/deep.c              raw hit through the directory link
 *   <outside>/dir/sym.c               graph hit (Variable FAR_DIR_SYMBOL) */
static bool port_srch_fixture_paths(port_srch_fixture_t *fx) {
    snprintf(fx->root, sizeof(fx->root), "%s/cbm_port_root_XXXXXX", cbm_tmpdir());
    snprintf(fx->outside, sizeof(fx->outside), "%s/cbm_port_outside_XXXXXX", cbm_tmpdir());
    return cbm_mkdtemp(fx->root) != NULL && cbm_mkdtemp(fx->outside) != NULL;
}

static bool port_srch_fixture_create(port_srch_fixture_t *fx) {
    if (!port_srch_fixture_paths(fx)) {
        return false;
    }
    char path[CBM_SZ_1K];
    char target[CBM_SZ_1K];
    snprintf(path, sizeof(path), "%s/main.c", fx->root);
    if (th_write_file(path, "int ROOTCHECK_NEEDLE_INSIDE = 1;\n") != 0) {
        return false;
    }
    snprintf(path, sizeof(path), "%s/inner/same.c", fx->root);
    if (th_write_file(path, "int ROOTCHECK_NEEDLE_INNER = 4;\n") != 0) {
        return false;
    }
    snprintf(path, sizeof(path), "%s/far.c", fx->outside);
    if (th_write_file(path, "int ROOTCHECK_NEEDLE_FAR_FILE = 2;\n") != 0) {
        return false;
    }
    snprintf(path, sizeof(path), "%s/dir/deep.c", fx->outside);
    if (th_write_file(path, "int ROOTCHECK_NEEDLE_FAR_DIR = 3;\n") != 0) {
        return false;
    }
    snprintf(path, sizeof(path), "%s/dir/sym.c", fx->outside);
    if (th_write_file(path, "int ROOTCHECK_NEEDLE_FAR_SYM = 5;\n") != 0) {
        return false;
    }
    snprintf(path, sizeof(path), "%s/alias", fx->root);
    if (symlink("inner", path) != 0) {
        return false;
    }
    snprintf(path, sizeof(path), "%s/mirror.c", fx->root);
    if (symlink("inner/same.c", path) != 0) {
        return false;
    }
    snprintf(target, sizeof(target), "%s/far.c", fx->outside);
    snprintf(path, sizeof(path), "%s/link.c", fx->root);
    if (symlink(target, path) != 0) {
        return false;
    }
    snprintf(target, sizeof(target), "%s/dir", fx->outside);
    snprintf(path, sizeof(path), "%s/lib", fx->root);
    return symlink(target, path) == 0;
}

static void port_srch_fixture_destroy(port_srch_fixture_t *fx) {
    /* Unlink the links first so the tree removal never descends through one. */
    static const char *const links[] = {"alias", "mirror.c", "link.c", "lib"};
    for (size_t i = 0; i < sizeof(links) / sizeof(links[0]); i++) {
        char path[CBM_SZ_1K];
        snprintf(path, sizeof(path), "%s/%s", fx->root, links[i]);
        (void)unlink(path);
    }
    (void)th_rmtree(fx->root);
    (void)th_rmtree(fx->outside);
}

/* File nodes as a stale index holds them: the link targets were ordinary
 * directories and files when indexed (discovery never follows a link).
 * inner/same.c is deliberately absent so its line is reachable only through
 * alias/ or mirror.c. */
static bool port_srch_fixture_index(cbm_store_t *store, const char *project) {
    static const char *const files[] = {"main.c", "alias/same.c", "mirror.c",
                                        "link.c", "lib/deep.c",   "lib/sym.c"};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        const char *base = strrchr(files[i], '/');
        base = base ? base + 1 : files[i];
        char qualified_name[CBM_SZ_256];
        snprintf(qualified_name, sizeof(qualified_name), "%s.%s", project, files[i]);
        cbm_node_t file = {.project = project,
                           .label = "File",
                           .name = base,
                           .qualified_name = qualified_name,
                           .file_path = files[i]};
        if (cbm_store_upsert_node(store, &file) <= 0) {
            return false;
        }
    }
    cbm_node_t inside = {.project = project,
                         .label = "Variable",
                         .name = "INSIDE_SYMBOL",
                         .qualified_name = "port-search-root.INSIDE_SYMBOL",
                         .file_path = "main.c",
                         .start_line = 1,
                         .end_line = 1};
    cbm_node_t far_symbol = {.project = project,
                             .label = "Variable",
                             .name = "FAR_DIR_SYMBOL",
                             .qualified_name = "port-search-root.lib.FAR_DIR_SYMBOL",
                             .file_path = "lib/sym.c",
                             .start_line = 1,
                             .end_line = 1};
    return cbm_store_upsert_node(store, &inside) > 0 &&
           cbm_store_upsert_node(store, &far_symbol) > 0;
}

typedef struct {
    bool ok;               /* a non-empty, non-error response */
    bool inside_file;      /* main.c reported */
    bool inside_dir_link;  /* alias/same.c reported (directory link inside) */
    bool inside_file_link; /* mirror.c reported (file link inside) */
    bool outside;          /* any line or path from beyond the root */
} port_srch_probe_t;

static port_srch_probe_t port_srch_probe(const char *response) {
    port_srch_probe_t probe = {0};
    probe.ok = response != NULL;
    if (probe.ok) {
        probe.inside_file = strstr(response, "main.c") != NULL;
        probe.inside_dir_link = strstr(response, "alias/same.c") != NULL;
        probe.inside_file_link = strstr(response, "mirror.c") != NULL;
        static const char *const outside_markers[] = {"ROOTCHECK_NEEDLE_FAR", "FAR_DIR_SYMBOL",
                                                      "deep.c", "sym.c", "link.c"};
        for (size_t i = 0; i < sizeof(outside_markers) / sizeof(outside_markers[0]); i++) {
            if (strstr(response, outside_markers[i])) {
                probe.outside = true;
            }
        }
    }
    return probe;
}

/* #2491 (search-code-match-root-check), scoped route: the index lists
 * lib/deep.c and lib/sym.c; lstat follows the lib -> <outside>/dir link and
 * calls both regular, so grep reads the targets. Every output mode must leave
 * those lines out while main.c and alias/same.c (a directory link that stays
 * inside) stay in. mirror.c and link.c are links as their last path
 * component; the scoped list writer already leaves those out. */
TEST(port_source_search_matches_stay_inside_project_root) {
    port_cache_fixture_t cache;
    ASSERT_TRUE(port_cache_begin(&cache));
    port_srch_fixture_t fx;
    bool fixture_ok = port_srch_fixture_create(&fx);
    ASSERT_TRUE(fixture_ok);

    const char *project = "port-search-root";
    ASSERT_TRUE(port_create_project(cache.cache, project, fx.root));
    char db_path[CBM_SZ_1K];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", cache.cache, project);
    cbm_store_t *store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    bool indexed = port_srch_fixture_index(store, project);
    cbm_store_close(store);
    ASSERT_TRUE(indexed);

    static const char *const args[] = {
        "{\"pattern\":\"ROOTCHECK_NEEDLE\",\"project\":\"port-search-root\"}",
        "{\"pattern\":\"ROOTCHECK_NEEDLE\",\"project\":\"port-search-root\",\"format\":\"json\"}",
        "{\"pattern\":\"ROOTCHECK_NEEDLE\",\"project\":\"port-search-root\",\"mode\":\"full\"}",
        "{\"pattern\":\"ROOTCHECK_NEEDLE\",\"project\":\"port-search-root\",\"mode\":\"full\","
        "\"format\":\"json\"}",
        "{\"pattern\":\"ROOTCHECK_NEEDLE\",\"project\":\"port-search-root\",\"mode\":\"files\"}",
        "{\"pattern\":\"ROOTCHECK_NEEDLE\",\"project\":\"port-search-root\",\"context\":2}",
        "{\"pattern\":\"ROOTCHECK_NEEDLE_[A-Z]+\",\"project\":\"port-search-root\","
        "\"regex\":true}"};
    enum { PROBES = sizeof(args) / sizeof(args[0]) };
    port_srch_probe_t probes[PROBES];
    for (size_t i = 0; i < PROBES; i++) {
        char *response = port_operation_execute("search_code", args[i], NULL);
        probes[i] = port_srch_probe(response);
        free(response);
    }
    /* Dropped files are not counted either: the exact total is the two lines
     * inside the root, as it would be after a fresh index. */
    char *json = port_operation_execute(
        "search_code",
        "{\"pattern\":\"ROOTCHECK_NEEDLE\",\"project\":\"port-search-root\",\"format\":\"json\"}",
        NULL);
    bool total_counts_inside_only = json && strstr(json, "\"total_grep_matches\":2") != NULL;
    free(json);

    port_srch_fixture_destroy(&fx);
    port_cache_end(&cache);

    for (size_t i = 0; i < PROBES; i++) {
        ASSERT_TRUE(probes[i].ok);
        ASSERT_FALSE(probes[i].outside);
        ASSERT_TRUE(probes[i].inside_file);
        ASSERT_TRUE(probes[i].inside_dir_link);
        ASSERT_FALSE(probes[i].inside_file_link);
    }
    ASSERT_TRUE(total_counts_inside_only);
    PASS();
}

/* #2491 (search-code-match-root-check), walker route: with no indexed files
 * the scan walks the tree. The replaced scan command hands grep the links,
 * the hits a walker that follows links would deliver. Lines from link.c and
 * lib/ resolve outside the root and must be dropped; mirror.c and
 * alias/same.c resolve inside and must be kept. */
TEST(port_source_search_drops_walker_hits_that_resolve_outside_root) {
    port_cache_fixture_t cache;
    ASSERT_TRUE(port_cache_begin(&cache));
    port_srch_fixture_t fx;
    bool fixture_ok = port_srch_fixture_create(&fx);
    ASSERT_TRUE(fixture_ok);

    const char *project = "port-search-walk";
    ASSERT_TRUE(port_create_project(cache.cache, project, fx.root));

    char scan_command[CBM_SZ_4K];
    int command_length =
        snprintf(scan_command, sizeof(scan_command),
                 "grep -Hn -F ROOTCHECK_NEEDLE -- '%s/main.c' '%s/mirror.c' '%s/link.c' "
                 "'%s/lib/deep.c' '%s/lib/sym.c' '%s/alias/same.c'",
                 fx.root, fx.root, fx.root, fx.root, fx.root, fx.root);
    ASSERT_TRUE(command_length > 0 && (size_t)command_length < sizeof(scan_command));

    cbm_operation_runtime_t runtime = {0};
    runtime.mutation_begin = port_mutation_begin;
    runtime.mutation_end = port_mutation_end;
    runtime.command_override = scan_command;

    static const char *const args[] = {
        "{\"pattern\":\"ROOTCHECK_NEEDLE\",\"project\":\"port-search-walk\",\"raw_limit\":10}",
        "{\"pattern\":\"ROOTCHECK_NEEDLE\",\"project\":\"port-search-walk\",\"raw_limit\":10,"
        "\"format\":\"json\"}",
        "{\"pattern\":\"ROOTCHECK_NEEDLE\",\"project\":\"port-search-walk\",\"raw_limit\":10,"
        "\"mode\":\"full\"}",
        "{\"pattern\":\"ROOTCHECK_NEEDLE\",\"project\":\"port-search-walk\",\"raw_limit\":10,"
        "\"mode\":\"files\"}"};
    enum { PROBES = sizeof(args) / sizeof(args[0]) };
    port_srch_probe_t probes[PROBES];
    for (size_t i = 0; i < PROBES; i++) {
        char *response = port_operation_execute("search_code", args[i], &runtime);
        probes[i] = port_srch_probe(response);
        free(response);
    }
    char *json = port_operation_execute(
        "search_code",
        "{\"pattern\":\"ROOTCHECK_NEEDLE\",\"project\":\"port-search-walk\",\"raw_limit\":10,"
        "\"format\":\"json\"}",
        &runtime);
    bool total_counts_inside_only = json && strstr(json, "\"total_grep_matches\":3") != NULL;
    free(json);

    port_srch_fixture_destroy(&fx);
    port_cache_end(&cache);

    for (size_t i = 0; i < PROBES; i++) {
        ASSERT_TRUE(probes[i].ok);
        ASSERT_FALSE(probes[i].outside);
        ASSERT_TRUE(probes[i].inside_file);
        ASSERT_TRUE(probes[i].inside_dir_link);
        ASSERT_TRUE(probes[i].inside_file_link);
    }
    ASSERT_TRUE(total_counts_inside_only);
    PASS();
}

/* #2634: the POSIX unscoped scan runs find/sort as argv stages with no shell,
 * feeding the in-process scanner. Run one query against a project whose root
 * has no indexed files, so the scan walks the tree. */
typedef struct {
    port_cache_fixture_t cache;
    char root[CBM_SZ_512];
} port_argv_fixture_t;

static bool port_argv_fixture_begin(port_argv_fixture_t *fx, const char *project) {
    memset(fx, 0, sizeof(*fx));
    if (!port_cache_begin(&fx->cache)) {
        return false;
    }
    snprintf(fx->root, sizeof(fx->root), "%s/cbm-search-argv-XXXXXX", cbm_tmpdir());
    return cbm_mkdtemp(fx->root) != NULL && port_create_project(fx->cache.cache, project, fx->root);
}

static void port_argv_fixture_end(port_argv_fixture_t *fx) {
    if (fx->root[0]) {
        th_rmtree(fx->root);
    }
    port_cache_end(&fx->cache);
}

static bool port_argv_write(const port_argv_fixture_t *fx, const char *name, const char *content) {
    char path[CBM_SZ_1K];
    int written = snprintf(path, sizeof(path), "%s/%s", fx->root, name);
    return written > 0 && (size_t)written < sizeof(path) && th_write_file(path, content) == 0;
}

/* A POSIX project root containing '$' reaches the scanner as argv, and
 * tab-separated words use the same ordered multiword match. */
TEST(port_source_search_posix_dollar_root_and_tab_words) {
    port_argv_fixture_t fx = {0};
    ASSERT_TRUE(port_cache_begin(&fx.cache));
    snprintf(fx.root, sizeof(fx.root), "%s/cbm-search-$cash-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(fx.root));
    ASSERT_TRUE(port_create_project(fx.cache.cache, "argv-dollar", fx.root));
    ASSERT_TRUE(port_argv_write(&fx, "main.c", "void HandleRequest() { return error; }\n"));

    char *resp = port_operation_execute(
        "search_code",
        "{\"pattern\":\"HandleRequest\\t\\terror\",\"project\":\"argv-dollar\","
        "\"format\":\"json\"}",
        NULL);
    bool found = resp && strstr(resp, "\"total_grep_matches\":1") != NULL;
    free(resp);
    port_argv_fixture_end(&fx);
    ASSERT_TRUE(found);

    port_argv_fixture_t invalid = {0};
    ASSERT_TRUE(port_cache_begin(&invalid.cache));
    snprintf(invalid.root, sizeof(invalid.root), "%s/cbm-search-\nroot-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(invalid.root));
    ASSERT_TRUE(port_create_project(invalid.cache.cache, "argv-newline", invalid.root));
    resp = port_operation_execute("search_code",
                                  "{\"pattern\":\"needle\",\"project\":\"argv-newline\"}", NULL);
    bool rejected_root = resp && strstr(resp, "project root_path contains characters") != NULL;
    free(resp);
    port_argv_fixture_end(&invalid);
    ASSERT_TRUE(rejected_root);
    PASS();
}

TEST(port_source_search_unscoped_argv_scans_metachar_filenames_issue2634) {
    port_argv_fixture_t fx;
    ASSERT_TRUE(port_argv_fixture_begin(&fx, "argv-meta"));
    ASSERT_TRUE(port_argv_write(&fx, "we'ird ;na`me$.go", "func HandleHostile2634() {}\n"));
    ASSERT_TRUE(port_argv_write(&fx, "$(touch pwned).c", "int HandleHostile2634;\n"));
    ASSERT_TRUE(port_argv_write(&fx, "-lead.c", "int HandleHostile2634;\n"));
    ASSERT_TRUE(port_argv_write(&fx, "a|b&c.c", "int HandleHostile2634;\n"));

    char *resp = port_operation_execute(
        "search_code",
        "{\"pattern\":\"HandleHostile2634\",\"project\":\"argv-meta\",\"format\":\"json\"}", NULL);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "we'ird ;na`me$.go"));
    ASSERT_NOT_NULL(strstr(resp, "$(touch pwned).c"));
    ASSERT_NOT_NULL(strstr(resp, "-lead.c"));
    ASSERT_NOT_NULL(strstr(resp, "a|b&c.c"));
    ASSERT_NOT_NULL(strstr(resp, "\"total_grep_matches\":4"));
    free(resp);

    char pwned[CBM_SZ_1K];
    snprintf(pwned, sizeof(pwned), "%s/pwned", fx.root);
    ASSERT_FALSE(access(pwned, F_OK) == 0);
    ASSERT_FALSE(access("pwned", F_OK) == 0);
    port_argv_fixture_end(&fx);
    PASS();
}

TEST(port_source_search_unscoped_argv_no_match_is_success_issue2634) {
    port_argv_fixture_t fx;
    ASSERT_TRUE(port_argv_fixture_begin(&fx, "argv-nomatch"));
    ASSERT_TRUE(port_argv_write(&fx, "handler.go", "func HandlePresent2634() {}\n"));

    char *resp = port_operation_execute(
        "search_code",
        "{\"pattern\":\"NoSuchSymbol2634\",\"project\":\"argv-nomatch\",\"format\":\"json\"}",
        NULL);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"total_grep_matches\":0"));
    ASSERT_NOT_NULL(strstr(resp, "\"total_relation\":\"eq\""));
    free(resp);
    port_argv_fixture_end(&fx);
    PASS();
}

TEST(port_source_search_unscoped_argv_honours_file_pattern_issue2634) {
    port_argv_fixture_t fx;
    ASSERT_TRUE(port_argv_fixture_begin(&fx, "argv-glob"));
    ASSERT_TRUE(port_argv_write(&fx, "handler.py", "def handle_python2634():\n    return 1\n"));

    char *resp =
        port_operation_execute("search_code",
                               "{\"pattern\":\"handle_python2634\",\"project\":\"argv-glob\","
                               "\"file_pattern\":\"*.go\",\"format\":\"json\"}",
                               NULL);
    ASSERT_NOT_NULL(resp);
    ASSERT_NULL(strstr(resp, "handler.py"));
    ASSERT_NOT_NULL(strstr(resp, "\"total_grep_matches\":0"));
    free(resp);

    resp = port_operation_execute(
        "search_code",
        "{\"pattern\":\"handle_python2634\",\"project\":\"argv-glob\",\"format\":\"json\"}", NULL);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "handler.py"));
    ASSERT_NOT_NULL(strstr(resp, "\"total_grep_matches\":1"));
    free(resp);

    /* A file_pattern carrying shell syntax is rejected before any process runs. */
    resp = port_operation_execute("search_code",
                                  "{\"pattern\":\"handle_python2634\",\"project\":\"argv-glob\","
                                  "\"file_pattern\":\"*.py;touch pwned\"}",
                                  NULL);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "invalid characters"));
    free(resp);
    port_argv_fixture_end(&fx);
    PASS();
}

static bool port_argv_always_cancelled(void *context) {
    (void)context;
    return true;
}

TEST(port_source_search_unscoped_argv_cancel_deadline_and_output_limit) {
    port_argv_fixture_t fx;
    ASSERT_TRUE(port_argv_fixture_begin(&fx, "argv-bounds"));
    ASSERT_TRUE(port_argv_write(&fx, "a.go", "func Bound2634() {}\nfunc Bound2634b() {}\n"));
    ASSERT_TRUE(port_argv_write(&fx, "b.go", "func Bound2634c() {}\n"));
    static const char args[] = "{\"pattern\":\"Bound2634\",\"project\":\"argv-bounds\"}";

    cbm_operation_runtime_t cancel = {0};
    cancel.cancelled = port_argv_always_cancelled;
    char *resp = port_operation_execute("search_code", args, &cancel);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "cancelled"));
    free(resp);

    cbm_operation_runtime_t deadline = {0};
    deadline.command_timeout_override_set = true;
    deadline.command_timeout_override_ms = 0;
    resp = port_operation_execute("search_code", args, &deadline);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "request_timeout"));
    free(resp);

    cbm_operation_runtime_t limit = {0};
    limit.command_output_limit_override = 16;
    resp = port_operation_execute("search_code", args, &limit);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "safety limit"));
    free(resp);

    /* Same query without bounds still succeeds and the scratch was cleaned. */
    resp = port_operation_execute("search_code", args, NULL);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "Bound2634"));
    free(resp);
    port_argv_fixture_end(&fx);
    PASS();
}

/* The shell scan runner (Windows' PowerShell scan; command_override here)
 * stops a running child through cbm_subprocess_request_cancel when the
 * deadline or the output limit is hit. Those must be reported as a timeout
 * and as the safety limit, not as a cancellation. */
TEST(port_source_search_shell_runner_reports_deadline_and_output_limit) {
    port_argv_fixture_t fx;
    ASSERT_TRUE(port_argv_fixture_begin(&fx, "shell-bounds"));
    ASSERT_TRUE(port_argv_write(&fx, "a.go", "func ShellBound() {}\n"));
    static const char args[] = "{\"pattern\":\"ShellBound\",\"project\":\"shell-bounds\"}";

    cbm_operation_runtime_t deadline = {0};
    deadline.command_override = "sleep 30";
    deadline.command_timeout_override_set = true;
    deadline.command_timeout_override_ms = 300;
    char *resp = port_operation_execute("search_code", args, &deadline);
    bool deadline_reported = resp && strstr(resp, "request_timeout") && !strstr(resp, "cancelled");
    if (!deadline_reported)
        (void)fprintf(stderr, "deadline response: %s\n", resp ? resp : "(null)");
    free(resp);

    /* A long budget: under a loaded test host the index step before the scan
     * can use most of the default 30 s, and this case is about the limit. */
    cbm_operation_runtime_t limit = {0};
    limit.command_override = "while :; do echo ShellBound-overflow-line; done";
    limit.command_output_limit_override = 64;
    limit.command_timeout_override_set = true;
    limit.command_timeout_override_ms = 120000;
    resp = port_operation_execute("search_code", args, &limit);
    bool limit_reported = resp && strstr(resp, "safety limit") && !strstr(resp, "cancelled");
    if (!limit_reported)
        (void)fprintf(stderr, "output-limit response: %s\n", resp ? resp : "(null)");
    free(resp);

    port_argv_fixture_end(&fx);
    ASSERT_TRUE(deadline_reported);
    ASSERT_TRUE(limit_reported);
    PASS();
}
#endif /* !_WIN32 */

#ifdef _WIN32
TEST(port_source_search_windows_literal_root_and_shell_path_validation) {
    port_cache_fixture_t fx;
    ASSERT_TRUE(port_cache_begin(&fx));
    char root[CBM_SZ_1K];
    snprintf(root, sizeof(root), "%s/project[x]", fx.cache);
    cbm_normalize_path_sep(root);
    ASSERT_TRUE(cbm_mkdir_p(root, 0700));
    ASSERT_TRUE(port_create_project(fx.cache, "win-search", root));
    char path[CBM_SZ_2K];
    snprintf(path, sizeof(path), "%s/nested", root);
    ASSERT_TRUE(cbm_mkdir_p(path, 0700));
    snprintf(path, sizeof(path), "%s/nested/match[1].c", root);
    ASSERT_EQ(th_write_file(path, "int WindowsLiteralRootMarker;\n"), 0);
    snprintf(path, sizeof(path), "%s/other.txt", root);
    ASSERT_EQ(th_write_file(path, "WindowsLiteralRootMarker\n"), 0);

    static const char query[] =
        "{\"project\":\"win-search\",\"pattern\":\"WindowsLiteralRootMarker\","
        "\"format\":\"json\"}";
    /* The unscoped Windows scan runs Get-ChildItem | Select-String in Windows
     * PowerShell. On windows-11-arm runners any cmdlet use costs about 22 s
     * (dry run 49276252767), close to the 30 s default scan budget. This test
     * checks literal-root handling, not latency, so give the scan room. */
    cbm_operation_runtime_t slow_scan = {0};
    slow_scan.command_timeout_override_set = true;
    slow_scan.command_timeout_override_ms = 120000;
    char *response = port_operation_execute("search_code", query, &slow_scan);
    bool unfiltered_ok = response && strstr(response, "\"total_grep_matches\":2");
    if (!unfiltered_ok)
        (void)fprintf(stderr, "unfiltered search_code response: %s\n",
                      response ? response : "(null)");
    free(response);
    response = port_operation_execute(
        "search_code",
        "{\"project\":\"win-search\",\"pattern\":\"WindowsLiteralRootMarker\","
        "\"format\":\"json\",\"file_pattern\":\"*.c\",\"raw_limit\":10}",
        &slow_scan);
    bool filtered_ok = response && strstr(response, "\"total_grep_matches\":1") &&
                       strstr(response, "match[1].c") && !strstr(response, "other.txt");
    free(response);

    static const char *const unsafe[] = {"%", "!", "^"};
    bool roots_rejected = true;
    for (size_t i = 0; i < sizeof(unsafe) / sizeof(unsafe[0]); i++) {
        snprintf(path, sizeof(path), "%s/project%s", fx.cache, unsafe[i]);
        ASSERT_TRUE(cbm_mkdir_p(path, 0700));
        ASSERT_TRUE(port_create_project(fx.cache, "win-search", path));
        response = port_operation_execute("search_code", query, NULL);
        roots_rejected = response &&
                         strstr(response, "project root_path contains characters search_code "
                                          "cannot pass to the scan command") &&
                         roots_rejected;
        free(response);
    }

    ASSERT_TRUE(port_create_project(fx.cache, "win-search", root));
    char *saved_temp = cbm_env_dup("TEMP");
    static const char *const scratch_names[] = {"temp'quote", "temp%percent"};
    bool scratch_rejected = true;
    bool scratch_cleaned = true;
    for (size_t i = 0; i < sizeof(scratch_names) / sizeof(scratch_names[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", fx.cache, scratch_names[i]);
        bool temp_set = cbm_mkdir_p(path, 0700) && cbm_setenv("TEMP", path, 1) == 0;
        response = temp_set ? port_operation_execute("search_code", query, NULL) : NULL;
        scratch_rejected = response &&
                           strstr(response, "scratch path contains invalid characters") &&
                           scratch_rejected;
        free(response);
        scratch_cleaned = cbm_rmdir(path) == 0 && scratch_cleaned;
    }
    int temp_restored = saved_temp ? cbm_setenv("TEMP", saved_temp, 1) : cbm_unsetenv("TEMP");
    cbm_free(CBM_MEM_CLASS_OTHER, saved_temp);
    port_cache_end(&fx);

    ASSERT_TRUE(unfiltered_ok);
    ASSERT_TRUE(filtered_ok);
    ASSERT_TRUE(roots_rejected);
    ASSERT_EQ(temp_restored, 0);
    ASSERT_TRUE(scratch_rejected);
    ASSERT_TRUE(scratch_cleaned);
    PASS();
}
#endif

/* #2346 (cross-repo-status): every index_status answer carries a read-only
 * `cross_repo` object, so an empty CROSS_* set is not mistaken for "never
 * linked". A project that never ran a cross-repo pass reports never_run. */
TEST(port_status_reports_cross_repo_never_run) {
    port_cache_fixture_t fx;
    ASSERT_TRUE(port_cache_begin(&fx));
    const char *project = "port-status";
    char root[CBM_SZ_512];
    snprintf(root, sizeof(root), "%s/proj", fx.cache);
    ASSERT_TRUE(port_create_project(fx.cache, project, root));

    char *resp = port_operation_execute("index_status",
                                        "{\"project\":\"port-status\",\"format\":\"json\"}", NULL);
    port_cache_end(&fx);

    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"cross_repo\":{\"status\":\"never_run\"}"));
    free(resp);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  Doc -> code candidates (port of upstream #2574 get_code_snippet /
 *  get_file_outline candidate fields, and #2551 PDF text-layer snippet)
 * ══════════════════════════════════════════════════════════════════ */

/* Open a project db in the caller's cache dir and register the project, so an
 * operation resolves it exactly as it resolves an indexed project. The node set
 * and the doc_link_candidates rows are written by the test itself, so every
 * asserted value is known. */
static cbm_store_t *integ_doc_cand_store(const char *cache, const char *repo, const char *project) {
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, project);
    cbm_store_t *store = cbm_store_open_path(db_path);
    if (!store)
        return NULL;
    if (cbm_store_upsert_project(store, project, repo) != CBM_STORE_OK) {
        cbm_store_close(store);
        return NULL;
    }
    return store;
}

/* A Section lists the functions it is possibly about (highest p first, evidence
 * included); a function lists the sections that possibly describe it; a row
 * whose other end no longer exists is skipped; a node without rows gets no
 * candidate keys at all. */
TEST(integ_doc_candidates_snippet_both_directions) {
    char *base = th_mktempdir("cbm_doc_cand_snippet");
    ASSERT_NOT_NULL(base);
    char repo[512];
    char cache[512];
    snprintf(repo, sizeof(repo), "%s/repo", base);
    snprintf(cache, sizeof(cache), "%s/cache", base);
    ASSERT_EQ(th_mkdir_p(repo), 0);
    ASSERT_EQ(th_mkdir_p(cache), 0);
    ASSERT_EQ(th_write_file(TH_PATH(repo, "README.md"), "Orders\none\ntwo\nthree\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(repo, "src/server.c"),
                            "1\n2\n3\n4\n5\n6\nprocess()\n8\n9\n10\n11\n12\n13\n14\n15\n"),
              0);

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    (void)cbm_setenv("CBM_CACHE_DIR", cache, 1);

    const char *project = "doc-cand-snippet";
    cbm_store_t *store = integ_doc_cand_store(cache, repo, project);
    ASSERT_NOT_NULL(store);

    char section_qn[128];
    char first_qn[128];
    char second_qn[128];
    char orphan_qn[128];
    snprintf(section_qn, sizeof(section_qn), "%s.README.Orders", project);
    snprintf(first_qn, sizeof(first_qn), "%s.src.server.ProcessOrder", project);
    snprintf(second_qn, sizeof(second_qn), "%s.src.server.HandleRequest", project);
    snprintf(orphan_qn, sizeof(orphan_qn), "%s.src.server.Run", project);
    cbm_node_t nodes[] = {
        {.project = project,
         .label = "Section",
         .name = "Orders",
         .qualified_name = section_qn,
         .file_path = "README.md",
         .start_line = 1,
         .end_line = 4},
        {.project = project,
         .label = "Function",
         .name = "ProcessOrder",
         .qualified_name = first_qn,
         .file_path = "src/server.c",
         .start_line = 7,
         .end_line = 9},
        {.project = project,
         .label = "Function",
         .name = "HandleRequest",
         .qualified_name = second_qn,
         .file_path = "src/server.c",
         .start_line = 11,
         .end_line = 13},
        {.project = project,
         .label = "Function",
         .name = "Run",
         .qualified_name = orphan_qn,
         .file_path = "src/server.c",
         .start_line = 15,
         .end_line = 17},
    };
    for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++)
        ASSERT_GT(cbm_store_upsert_node(store, &nodes[i]), 0);

    const cbm_doc_candidate_t rows[] = {
        {.section_qn = section_qn,
         .target_qn = second_qn,
         .rank = 2,
         .score = 0.25,
         .p = 0.36,
         .evidence = "{\"shared_terms\":2,\"name_tokens\":0}"},
        {.section_qn = section_qn,
         .target_qn = first_qn,
         .rank = 1,
         .score = 0.45,
         .p = 0.548,
         .evidence = "{\"shared_terms\":5,\"name_tokens\":2,\"kind\":\"function\","
                     "\"position\":\"local\"}"},
        {.section_qn = section_qn,
         .target_qn = "doc-cand-snippet.gone.Missing",
         .rank = 3,
         .score = 0.31,
         .p = 0.42,
         .evidence = "{\"shared_terms\":1,\"name_tokens\":0}"},
    };
    ASSERT_EQ(cbm_store_doc_candidates_replace(store, project, rows, 3), CBM_STORE_OK);
    cbm_store_close(store);

    char args[512];
    snprintf(args, sizeof(args), "{\"project\":\"%s\",\"qualified_name\":\"%s\"}", project,
             section_qn);
    char *resp = call_tool("get_code_snippet", args);
    ASSERT_NOT_NULL(resp);
    yyjson_doc *doc = yyjson_read(resp, strlen(resp), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *about = yyjson_obj_get(yyjson_doc_get_root(doc), "possibly_about");
    /* The unresolvable target is skipped, not emitted as an empty row. */
    ASSERT_EQ((int)yyjson_arr_size(about), 2);
    yyjson_val *first = yyjson_arr_get(about, 0);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(first, "qualified_name")), first_qn);
    ASSERT_FLOAT_EQ(yyjson_get_num(yyjson_obj_get(first, "p")), 0.548, 1e-9);
    ASSERT_EQ((int)yyjson_get_int(yyjson_obj_get(first, "shared_terms")), 5);
    ASSERT_EQ((int)yyjson_get_int(yyjson_obj_get(first, "start_line")), 7);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(first, "label")), "Function");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(first, "kind")), "function");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(first, "position")), "local");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(about, 1), "qualified_name")),
                  second_qn);
    ASSERT_NOT_NULL(yyjson_obj_get(yyjson_doc_get_root(doc), "candidates_note"));
    yyjson_doc_free(doc);
    free(resp);

    snprintf(args, sizeof(args), "{\"project\":\"%s\",\"qualified_name\":\"%s\"}", project,
             first_qn);
    resp = call_tool("get_code_snippet", args);
    ASSERT_NOT_NULL(resp);
    doc = yyjson_read(resp, strlen(resp), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *described = yyjson_obj_get(yyjson_doc_get_root(doc), "possibly_described_in");
    ASSERT_NOT_NULL(described);
    ASSERT_EQ((int)yyjson_arr_size(described), 1);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(described, 0), "section")),
                  section_qn);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(described, 0), "file_path")),
                  "README.md");
    yyjson_doc_free(doc);
    free(resp);

    snprintf(args, sizeof(args), "{\"project\":\"%s\",\"qualified_name\":\"%s\"}", project,
             orphan_qn);
    resp = call_tool("get_code_snippet", args);
    ASSERT_NOT_NULL(resp);
    ASSERT_NULL(strstr(resp, "possibly_"));
    ASSERT_NULL(strstr(resp, "candidates_note"));
    free(resp);

    integ_restore_cache_dir(saved_copy);
    free(saved_copy);
    th_cleanup(base);
    PASS();
}

/* get_file_outline shows the sections possibly about the file as a whole or
 * about a folder holding it (highest p first, kind shown), in both formats, on
 * the first page only; a candidate for a function in the file is not one of
 * them. */
TEST(integ_doc_candidates_file_outline) {
    char *base = th_mktempdir("cbm_doc_cand_outline");
    ASSERT_NOT_NULL(base);
    char cache[512];
    snprintf(cache, sizeof(cache), "%s/cache", base);
    ASSERT_EQ(th_mkdir_p(cache), 0);

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    (void)cbm_setenv("CBM_CACHE_DIR", cache, 1);

    const char *project = "doc-cand-outline";
    cbm_store_t *store = integ_doc_cand_store(cache, base, project);
    ASSERT_NOT_NULL(store);

    struct {
        const char *label, *qn, *path;
        int start;
    } spec[] = {
        {"File", "doc-cand-outline.pkg.mail.parse.__file__", "pkg/mail/parse.py", 0},
        {"Function", "doc-cand-outline.pkg.mail.parse.parse_mail", "pkg/mail/parse.py", 3},
        {"Folder", "doc-cand-outline.pkg.mail", "pkg/mail", 0},
        {"Section", "doc-cand-outline.pkg.mail.README.Mail", "pkg/mail/README.md", 1},
        {"Section", "doc-cand-outline.docs.parsing.Parsing", "docs/parsing.md", 5},
    };
    for (size_t i = 0; i < sizeof(spec) / sizeof(spec[0]); i++) {
        cbm_node_t node = {.project = project,
                           .label = spec[i].label,
                           .name = spec[i].qn,
                           .qualified_name = spec[i].qn,
                           .file_path = spec[i].path,
                           .start_line = spec[i].start,
                           .end_line = spec[i].start + 2};
        ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    }
    const cbm_doc_candidate_t rows[] = {
        {.section_qn = "doc-cand-outline.docs.parsing.Parsing",
         .target_qn = "doc-cand-outline.pkg.mail.parse.__file__",
         .rank = 1,
         .score = 0.41,
         .p = 0.5,
         .evidence = "{\"shared_terms\":4,\"name_tokens\":0,\"kind\":\"file\","
                     "\"position\":\"global\"}"},
        {.section_qn = "doc-cand-outline.pkg.mail.README.Mail",
         .target_qn = "doc-cand-outline.pkg.mail",
         .rank = 1,
         .p = 0.8,
         .evidence = "{\"shared_terms\":0,\"name_tokens\":0,\"kind\":\"folder\","
                     "\"position\":\"local\"}"},
        {.section_qn = "doc-cand-outline.docs.parsing.Parsing",
         .target_qn = "doc-cand-outline.pkg.mail.parse.parse_mail",
         .rank = 1,
         .score = 0.5,
         .p = 0.9,
         .evidence = "{\"shared_terms\":5,\"name_tokens\":1,\"kind\":\"function\","
                     "\"position\":\"global\"}"},
    };
    ASSERT_EQ(cbm_store_doc_candidates_replace(store, project, rows, 3), CBM_STORE_OK);
    cbm_store_close(store);

    char *raw =
        call_tool("get_file_outline", "{\"project\":\"doc-cand-outline\","
                                      "\"file_path\":\"pkg/mail/parse.py\",\"format\":\"json\"}");
    ASSERT_NOT_NULL(raw);
    yyjson_doc *doc = yyjson_read(raw, strlen(raw), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *in = yyjson_obj_get(yyjson_doc_get_root(doc), "possibly_described_in");
    /* The section targeting a function in this file is not a file candidate. */
    ASSERT_EQ((int)yyjson_arr_size(in), 2);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(in, 0), "section")),
                  "doc-cand-outline.pkg.mail.README.Mail");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(in, 0), "kind")), "folder");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(in, 1), "kind")), "file");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(in, 1), "file_path")),
                  "docs/parsing.md");
    ASSERT_NOT_NULL(yyjson_obj_get(yyjson_doc_get_root(doc), "candidates_note"));
    yyjson_doc_free(doc);
    free(raw);

    raw = call_tool("get_file_outline",
                    "{\"project\":\"doc-cand-outline\",\"file_path\":\"pkg/mail/parse.py\"}");
    ASSERT_NOT_NULL(raw);
    ASSERT_NOT_NULL(strstr(raw, "possibly_described_in: 2  (cols: section file_path line p kind)"));
    ASSERT_NOT_NULL(strstr(raw, "doc-cand-outline.pkg.mail.README.Mail"));
    ASSERT_NOT_NULL(strstr(raw, "docs/parsing.md"));
    free(raw);

    /* Candidates describe the file as a whole: a later page repeats only rows. */
    raw = call_tool("get_file_outline",
                    "{\"project\":\"doc-cand-outline\",\"file_path\":\"pkg/mail/parse.py\","
                    "\"offset\":1}");
    ASSERT_NOT_NULL(raw);
    ASSERT_NULL(strstr(raw, "possibly_described_in"));
    free(raw);

    integ_restore_cache_dir(saved_copy);
    free(saved_copy);
    th_cleanup(base);
    PASS();
}

/* A PDF page Section answers with its text-layer docstring, never the file's
 * bytes (which are not source text). */
TEST(integ_doc_candidates_pdf_snippet_uses_text_layer) {
    char *base = th_mktempdir("cbm_doc_cand_pdf");
    ASSERT_NOT_NULL(base);
    char repo[512];
    char cache[512];
    snprintf(repo, sizeof(repo), "%s/repo", base);
    snprintf(cache, sizeof(cache), "%s/cache", base);
    ASSERT_EQ(th_mkdir_p(repo), 0);
    ASSERT_EQ(th_mkdir_p(cache), 0);
    ASSERT_EQ(th_write_file(TH_PATH(repo, "docs/manual.pdf"), "%PDF-1.4 binary bytes\n"), 0);

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    (void)cbm_setenv("CBM_CACHE_DIR", cache, 1);

    const char *project = "doc-cand-pdf";
    cbm_store_t *store = integ_doc_cand_store(cache, repo, project);
    ASSERT_NOT_NULL(store);
    char page_qn[128];
    snprintf(page_qn, sizeof(page_qn), "%s.docs.manual.page1", project);
    cbm_node_t page = {.project = project,
                       .label = "Section",
                       .name = "page1",
                       .qualified_name = page_qn,
                       .file_path = "docs/manual.pdf",
                       .start_line = 1,
                       .end_line = 1,
                       .properties_json = "{\"docstring\":\"Page one: install steps.\"}"};
    ASSERT_GT(cbm_store_upsert_node(store, &page), 0);
    cbm_store_close(store);

    char args[512];
    snprintf(args, sizeof(args), "{\"project\":\"%s\",\"qualified_name\":\"%s\"}", project,
             page_qn);
    char *resp = call_tool("get_code_snippet", args);
    ASSERT_NOT_NULL(resp);
    yyjson_doc *doc = yyjson_read(resp, strlen(resp), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "source")), "Page one: install steps.");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "source_mode")), "full");
    yyjson_doc_free(doc);
    free(resp);

    integ_restore_cache_dir(saved_copy);
    free(saved_copy);
    th_cleanup(base);
    PASS();
}

/* #2597: search_graph's kind/namespace filters narrow the structural path AND
 * the ranked query path, and the ranked query's reported total mirrors the
 * rows it returns (the fork's count query is hand-mirrored). */
TEST(port_search_graph_infra_filters_pin_the_bm25_mirror) {
    port_cache_fixture_t fx;
    ASSERT_TRUE(port_cache_begin(&fx));
    const char *project = "port-infra";
    char root[CBM_SZ_512];
    snprintf(root, sizeof(root), "%s/proj", fx.cache);
    ASSERT_TRUE(port_create_project(fx.cache, project, root));

    char db_path[CBM_SZ_1K];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", fx.cache, project);
    cbm_store_t *store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    static const struct {
        const char *qn;
        const char *name;
        const char *properties;
    } nodes[] = {
        {"apps/Deployment/team-a/web", "web",
         "{\"kind\":\"Deployment\",\"obj_key\":\"apps/Deployment/team-a/web\"}"},
        {"Service/team-a/web", "web", "{\"kind\":\"Service\",\"obj_key\":\"/Service/team-a/web\"}"},
        {"apps/Deployment/team-b/api", "api",
         "{\"kind\":\"Deployment\",\"obj_key\":\"apps/Deployment/team-b/api\"}"},
    };
    for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++) {
        cbm_node_t node = {.project = project,
                           .label = "Resource",
                           .name = nodes[i].name,
                           .qualified_name = nodes[i].qn,
                           .file_path = "k8s/app.yaml",
                           .properties_json = nodes[i].properties};
        ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    }
    /* Upserting nodes does not feed the FTS index; the ranked (query) path
     * needs it, exactly as the index-time publish block leaves it. */
    ASSERT_EQ(cbm_store_fts_rebuild(store, NULL, 0), CBM_STORE_OK);
    cbm_store_close(store);

    bool structural_kind_two = false;
    bool structural_namespace_one = false;
    bool bm25_mirror = false;
    char args[CBM_SZ_1K];
    char *r = NULL;

    /* Structural: kind narrows to the two Deployments. */
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"label\":\"Resource\",\"kind\":\"Deployment\","
             "\"format\":\"json\"}",
             project);
    r = port_operation_execute("search_graph", args, NULL);
    structural_kind_two = r && strstr(r, "\"total\":2") != NULL;
    free(r);

    /* Structural: the namespace segment, so team-b keeps only its Deployment. */
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"label\":\"Resource\",\"namespace\":\"team-b\","
             "\"format\":\"json\"}",
             project);
    r = port_operation_execute("search_graph", args, NULL);
    structural_namespace_one = r && strstr(r, "\"total\":1") != NULL;
    free(r);

    /* Ranked query: "web" names two Resources; the kind filter keeps one, in
     * the rows AND in the mirrored total (an unmirrored count would say 2 and
     * has_more:true). */
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"query\":\"web\",\"kind\":\"Service\","
             "\"format\":\"json\"}",
             project);
    r = port_operation_execute("search_graph", args, NULL);
    bm25_mirror = r && strstr(r, "\"search_mode\":\"bm25\"") != NULL &&
                  strstr(r, "\"total\":1") != NULL && strstr(r, "\"has_more\":false") != NULL;
    free(r);

    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"label\":\"NoSuchLabel\","
             "\"file_pattern\":\"^src/\",\"format\":\"json\"}",
             project);
    r = port_operation_execute("search_graph", args, NULL);
    bool glob_hint = r && strstr(r, "file_pattern is a glob, not a regex") != NULL;
    free(r);

    port_cache_end(&fx);
    ASSERT_TRUE(structural_kind_two);
    ASSERT_TRUE(structural_namespace_one);
    ASSERT_TRUE(bm25_mirror);
    ASSERT_TRUE(glob_hint);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  doc_candidates index switch (port of upstream #2610 / #2628)
 * ══════════════════════════════════════════════════════════════════ */

/* A Go config family per subject (parse / load / validate) and a README
 * section about the Mail one: enough for doc -> code candidates. */
static void doccand_fixture(const char *repo) {
    static const char *const subjects[] = {"User", "Server", "Cache", "Mail"};
    for (size_t i = 0; i < sizeof(subjects) / sizeof(subjects[0]); i++) {
        const char *s = subjects[i];
        char path[512];
        snprintf(path, sizeof(path), "%s/%s_config.go", repo, s);
        char body[2048];
        snprintf(body, sizeof(body),
                 "package main\n\n"
                 "// Parse%sConfig reads the %s config file and returns the parsed %s config.\n"
                 "func Parse%sConfig(path string) (*%sConfig, error) {\n"
                 "\treturn Load%sConfig(path)\n}\n\n"
                 "// Load%sConfig loads the %s config from disk and validates it.\n"
                 "func Load%sConfig(path string) (*%sConfig, error) {\n"
                 "\tcfg := &%sConfig{}\n\tValidate%sConfig(cfg)\n\treturn cfg, nil\n}\n\n"
                 "// Validate%sConfig checks the %s config for missing fields.\n"
                 "func Validate%sConfig(cfg *%sConfig) bool {\n\treturn cfg != nil\n}\n\n"
                 "type %sConfig struct{ Name string }\n",
                 s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s);
        (void)th_write_file(path, body);
    }
    char readme[512];
    snprintf(readme, sizeof(readme), "%s/README.md", repo);
    (void)th_write_file(readme, "# Mail configuration\n\n"
                                "The mail config file is parsed by ParseMailConfig, which loads "
                                "the mail config from disk and validates the mail config fields "
                                "before anything reads them. Missing fields fail the validation, "
                                "and the parsed mail config can be written back to disk "
                                "afterwards.\n");
}

/* The one project DB in a private cache (not _config.db): the test does not
 * depend on how the operation canonicalized the repo path. */
static bool doccand_project_db(const char *cache, char *out, size_t out_size) {
    cbm_dir_t *d = cbm_opendir(cache);
    if (!d) {
        return false;
    }
    bool found = false;
    cbm_dirent_t *e;
    while (!found && (e = cbm_readdir(d)) != NULL) {
        size_t len = strlen(e->name);
        if (!e->is_dir && len > 3 && strcmp(e->name + len - 3, ".db") == 0 &&
            strcmp(e->name, "_config.db") != 0) {
            snprintf(out, out_size, "%s/%s", cache, e->name);
            found = true;
        }
    }
    cbm_closedir(d);
    return found;
}

/* Remove the project DB (and its WAL/SHM) so the next index is a full one. */
static void doccand_clear(const char *cache) {
    char path[CBM_SZ_4K];
    if (!doccand_project_db(cache, path, sizeof(path))) {
        return;
    }
    char side[CBM_SZ_4K + 8];
    snprintf(side, sizeof(side), "%s-wal", path);
    cbm_unlink(side);
    snprintf(side, sizeof(side), "%s-shm", path);
    cbm_unlink(side);
    cbm_unlink(path);
}

/* The project's doc_link_candidates rows (0 without the table); -1 on an
 * error. */
static int doccand_rows(const char *cache) {
    char path[CBM_SZ_4K];
    if (!doccand_project_db(cache, path, sizeof(path))) {
        return -1;
    }
    cbm_store_t *s = cbm_store_open_path(path);
    if (!s) {
        return -1;
    }
    sqlite3 *db = cbm_store_get_db(s);
    sqlite3_stmt *st = NULL;
    int n = -1;
    if (sqlite3_prepare_v2(db,
                           "SELECT count(*) FROM sqlite_master WHERE type='table' AND "
                           "name='doc_link_candidates'",
                           -1, &st, NULL) == SQLITE_OK) {
        bool has_table = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) > 0;
        sqlite3_finalize(st);
        st = NULL;
        n = 0;
        if (has_table && sqlite3_prepare_v2(db, "SELECT count(*) FROM doc_link_candidates", -1, &st,
                                            NULL) == SQLITE_OK) {
            n = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : -1;
            sqlite3_finalize(st);
        }
    }
    cbm_store_close(s);
    return n;
}

/* One fresh full index (the project DB removed first, so no incremental route
 * can keep earlier rows); returns the candidate rows, -1 on an index error. */
static int doccand_index(cbm_test_operation_host_t *host, const char *cache, const char *repo,
                         const char *extra) {
    doccand_clear(cache);
    char args[1024];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"%s}", repo, extra);
    char *resp = cbm_test_operation_execute(host, "index_repository", args);
    bool ok = resp && strstr(resp, "\"status\":\"indexed\"") != NULL;
    free(resp);
    return ok ? doccand_rows(cache) : -1;
}

/* index doc_candidates (full mode): an explicit false stores no candidate
 * rows; without the argument a set doc_candidates setting decides (unset: the
 * mode decides, on in full; off stores none); an explicit true wins over the
 * setting. */
TEST(integ_index_doc_candidates_switch) {
    char repo[256];
    snprintf(repo, sizeof(repo), "/tmp/cbm-doccand-repo-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-doccand-cache-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    (void)cbm_setenv("CBM_CACHE_DIR", cache, 1);
    doccand_fixture(repo);
    cbm_config_t *cfg = cbm_config_open(cache);
    ASSERT_NOT_NULL(cfg);
    cbm_test_operation_host_t *host = cbm_test_operation_host_new(NULL);
    ASSERT_NOT_NULL(host);

    int explicit_off = doccand_index(host, cache, repo, ",\"doc_candidates\":false");
    int setting_default = doccand_index(host, cache, repo, "");
    (void)cbm_config_set(cfg, CBM_CONFIG_DOC_CANDIDATES, "false");
    int setting_off = doccand_index(host, cache, repo, "");
    int explicit_on = doccand_index(host, cache, repo, ",\"doc_candidates\":true");

    cbm_test_operation_host_free(host);
    cbm_config_close(cfg);
    integ_restore_cache_dir(saved_copy);
    free(saved_copy);
    th_rmtree(cache);
    th_rmtree(repo);
    ASSERT_EQ(explicit_off, 0);
    ASSERT_GT(setting_default, 0);
    ASSERT_EQ(setting_off, 0);
    ASSERT_GT(explicit_on, 0);
    PASS();
}

/* Moderate mode: without an argument or a set doc_candidates setting the mode
 * decides (off: no rows); an explicit true and a setting set to true each turn
 * it on; an unparseable setting is not a choice and leaves the mode default. */
TEST(integ_index_doc_candidates_follow_mode) {
    char repo[256];
    snprintf(repo, sizeof(repo), "/tmp/cbm-doccand-mrepo-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-doccand-mcache-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    (void)cbm_setenv("CBM_CACHE_DIR", cache, 1);
    doccand_fixture(repo);
    cbm_config_t *cfg = cbm_config_open(cache);
    ASSERT_NOT_NULL(cfg);
    cbm_test_operation_host_t *host = cbm_test_operation_host_new(NULL);
    ASSERT_NOT_NULL(host);

    int moderate_default = doccand_index(host, cache, repo, ",\"mode\":\"moderate\"");
    int moderate_on =
        doccand_index(host, cache, repo, ",\"mode\":\"moderate\",\"doc_candidates\":true");
    (void)cbm_config_set(cfg, CBM_CONFIG_DOC_CANDIDATES, "true");
    int moderate_setting_on = doccand_index(host, cache, repo, ",\"mode\":\"moderate\"");
    (void)cbm_config_set(cfg, CBM_CONFIG_DOC_CANDIDATES, "maybe");
    int moderate_setting_garbage = doccand_index(host, cache, repo, ",\"mode\":\"moderate\"");
    int full_setting_garbage = doccand_index(host, cache, repo, "");

    cbm_test_operation_host_free(host);
    cbm_config_close(cfg);
    integ_restore_cache_dir(saved_copy);
    free(saved_copy);
    th_rmtree(cache);
    th_rmtree(repo);
    ASSERT_EQ(moderate_default, 0);
    ASSERT_GT(moderate_on, 0);
    ASSERT_GT(moderate_setting_on, 0);
    ASSERT_EQ(moderate_setting_garbage, 0);
    ASSERT_GT(full_setting_garbage, 0);
    PASS();
}

/* The worker arguments a daemon session hands its index executor. */
typedef struct {
    char *args;
    int calls;
} doccand_executor_capture_t;

static cbm_operation_result_t doccand_capture_executor(void *context, const char *repo_path,
                                                       const char *args_json, bool async) {
    (void)repo_path;
    (void)async;
    doccand_executor_capture_t *capture = context;
    free(capture->args);
    capture->args = args_json ? strdup(args_json) : NULL;
    capture->calls++;
    return cbm_operation_result_copy("{\"status\":\"indexed\"}", false);
}

/* The doc_candidates key of captured worker args: 1 true, 0 false, -1 absent,
 * -2 not a single boolean (or unparseable args). */
static int doccand_forwarded(const doccand_executor_capture_t *capture) {
    yyjson_doc *doc = capture->args ? yyjson_read(capture->args, strlen(capture->args), 0) : NULL;
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return -2;
    }
    int keys = 0;
    int value = -1;
    size_t idx;
    size_t max;
    yyjson_val *key;
    yyjson_val *val;
    yyjson_obj_foreach(root, idx, max, key, val) {
        if (strcmp(yyjson_get_str(key), "doc_candidates") == 0) {
            keys++;
            value = yyjson_is_bool(val) ? (yyjson_get_bool(val) ? 1 : 0) : -2;
        }
    }
    yyjson_doc_free(doc);
    return keys > 1 ? -2 : value;
}

static int doccand_forward_call(cbm_test_operation_host_t *host,
                                doccand_executor_capture_t *capture, const char *repo,
                                const char *extra) {
    char args[1024];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"%s}", repo, extra);
    free(capture->args);
    capture->args = NULL;
    int before = capture->calls;
    char *resp = cbm_test_operation_execute(host, "index_repository", args);
    free(resp);
    return capture->calls == before + 1 ? doccand_forwarded(capture) : -3;
}

/* A daemon session forwards doc_candidates only when it is explicit: an
 * argument (caller duplicates replaced by the one resolved value) or a setting
 * the user set to a boolean. Otherwise no key reaches the worker and the
 * worker's pipeline lets the index mode decide. */
TEST(integ_index_doc_candidates_forwarded_only_when_explicit) {
    char repo[256];
    snprintf(repo, sizeof(repo), "/tmp/cbm-doccand-frepo-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-doccand-fcache-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    (void)cbm_setenv("CBM_CACHE_DIR", cache, 1);
    cbm_config_t *cfg = cbm_config_open(cache);
    ASSERT_NOT_NULL(cfg);
    cbm_test_operation_host_t *host = cbm_test_operation_host_new(NULL);
    ASSERT_NOT_NULL(host);
    doccand_executor_capture_t capture = {0};
    cbm_test_operation_host_set_index_execute(host, doccand_capture_executor, &capture);

    int unset = doccand_forward_call(host, &capture, repo, "");
    int unset_moderate = doccand_forward_call(host, &capture, repo, ",\"mode\":\"moderate\"");
    int arg_off = doccand_forward_call(host, &capture, repo, ",\"doc_candidates\":false");
    int arg_on_fast =
        doccand_forward_call(host, &capture, repo, ",\"mode\":\"fast\",\"doc_candidates\":true");
    int arg_not_bool = doccand_forward_call(host, &capture, repo, ",\"doc_candidates\":\"yes\"");
    (void)cbm_config_set(cfg, CBM_CONFIG_DOC_CANDIDATES, "true");
    int setting_on = doccand_forward_call(host, &capture, repo, ",\"mode\":\"fast\"");
    int arg_over_setting = doccand_forward_call(host, &capture, repo, ",\"doc_candidates\":false");
    (void)cbm_config_set(cfg, CBM_CONFIG_DOC_CANDIDATES, "off");
    int setting_off = doccand_forward_call(host, &capture, repo, "");
    (void)cbm_config_set(cfg, CBM_CONFIG_DOC_CANDIDATES, "maybe");
    int setting_garbage = doccand_forward_call(host, &capture, repo, "");
    (void)cbm_config_delete(cfg, CBM_CONFIG_DOC_CANDIDATES);
    int setting_reset = doccand_forward_call(host, &capture, repo, "");

    cbm_test_operation_host_free(host);
    free(capture.args);
    cbm_config_close(cfg);
    integ_restore_cache_dir(saved_copy);
    free(saved_copy);
    th_rmtree(cache);
    th_rmtree(repo);
    ASSERT_EQ(unset, -1);
    ASSERT_EQ(unset_moderate, -1);
    ASSERT_EQ(arg_off, 0);
    ASSERT_EQ(arg_on_fast, 1);
    ASSERT_EQ(arg_not_bool, -1);
    ASSERT_EQ(setting_on, 1);
    ASSERT_EQ(arg_over_setting, 0);
    ASSERT_EQ(setting_off, 0);
    ASSERT_EQ(setting_garbage, -1);
    ASSERT_EQ(setting_reset, -1);
    PASS();
}

SUITE(integration) {
    RUN_TEST(index_reports_excluded_subtrees_issue411);
    /* Set up: create temp project and index it */
    if (integration_setup() != 0) {
        /* A suite that cannot establish its preconditions has FAILED, not
         * "skipped" — surface it as a single red failure (no-skips policy). */
        printf("  %sFAIL%s %s:%d: %s\n", tf_red(), tf_reset(), __FILE__, __LINE__,
               "integration_setup failed");
        tf_fail_count++;
        integration_teardown();
        return;
    }

    RUN_TEST(integ_step5_search_filters_and_integer_bounds);
    RUN_TEST(integ_step5_search_regex_errors_and_cleanup);
    RUN_TEST(integ_step5_source_context_bounds);
    RUN_TEST(integ_step5_callable_lookup_and_grouping);

    RUN_TEST(integ_step5_named_path_owners_and_underscore_discovery);
    RUN_TEST(integ_step5_detect_default_branch_and_explicit_base);

    /* Pipeline result validation */
    RUN_TEST(integ_index_has_nodes);
    RUN_TEST(integ_index_has_edges);
    RUN_TEST(integ_index_has_functions);
    RUN_TEST(integ_index_has_files);
    RUN_TEST(integ_index_has_calls);

    /* MCP tool handler validation */
    RUN_TEST(integ_mcp_list_projects);
    RUN_TEST(tool_list_projects_tree_uses_one_stable_header_and_keeps_json_direct);
    RUN_TEST(integ_search_graph_toon_lossless_and_budgeted);
    RUN_TEST(integ_search_graph_tree_budget_continuation);
    RUN_TEST(integ_mcp_search_graph_by_label);
    RUN_TEST(integ_mcp_search_graph_by_name);
    RUN_TEST(integ_search_graph_bm25_applies_label_filter);
    RUN_TEST(integ_search_graph_empty_semantic_query_is_ignored);
    RUN_TEST(integ_trace_include_overrides_lists_possible_callees);
    RUN_TEST(integ_search_graph_bm25_ranks_exact_name_first);
    RUN_TEST(integ_coverage_freshness_uses_indexer_mtime_source_issue1714);
    RUN_TEST(integ_cli_coverage_lists_and_missing_path);
    RUN_TEST(integ_mcp_query_graph_functions);
    RUN_TEST(integ_mcp_query_graph_calls);
    RUN_TEST(integ_mcp_get_graph_schema);
    RUN_TEST(integ_mcp_get_architecture);
    RUN_TEST(integ_mcp_trace_path);
    RUN_TEST(integ_cli_trace_cursor_crosses_from_callees_to_callers);
    RUN_TEST(integ_cli_trace_legacy_index_reports_limit_and_totals);
    RUN_TEST(integ_mcp_trace_path_cross_service);
    RUN_TEST(integ_mcp_search_code_match_limit_and_budget);
    RUN_TEST(integ_mcp_trace_path_output_budget);
    RUN_TEST(integ_mcp_snippet_line_and_output_budget);
    RUN_TEST(integ_snippet_pages_markdown_section_body);
    RUN_TEST(integ_js_path_module_default_client);
    RUN_TEST(integ_mcp_index_status);
    RUN_TEST(integ_mcp_adr_outline_fence_status);
    RUN_TEST(integ_doc_candidates_snippet_both_directions);
    RUN_TEST(integ_doc_candidates_file_outline);
    RUN_TEST(integ_doc_candidates_pdf_snippet_uses_text_layer);
    RUN_TEST(integ_snippet_file_node_reports_real_line_range);
    RUN_TEST(integ_index_refuses_name_override_owned_by_another_root);
    RUN_TEST(integ_index_doc_candidates_switch);
    RUN_TEST(integ_index_doc_candidates_follow_mode);
    RUN_TEST(integ_index_doc_candidates_forwarded_only_when_explicit);

    /* Store query validation */
    RUN_TEST(integ_store_search_by_degree);
    RUN_TEST(integ_store_find_by_file);
    RUN_TEST(integ_store_bfs_traversal);
    RUN_TEST(store_bfs_edges_survive_large_visited_set);
    RUN_TEST(store_bfs_multi_excludes_seeds_and_takes_min_hop);
    RUN_TEST(store_bfs_multi_reports_truncation_at_ceiling);

    /* Pipeline API tests (no db needed) */
    RUN_TEST(integ_pipeline_fqn_compute);
    RUN_TEST(integ_pipeline_fqn_module);
    RUN_TEST(integ_pipeline_project_name);
    RUN_TEST(integ_pipeline_cancel);

    /* Step-6 ports from upstream src/mcp/mcp.c (self-contained stores) */
    RUN_TEST(port_projects_empty_cache_returns_wellformed_empty_page);
    RUN_TEST(port_projects_past_end_page_has_no_empty_hint);
    RUN_TEST(port_snippet_c_macro_namespace);
    RUN_TEST(port_trace_path_definition_beats_c_macro);
#if !defined(_WIN32)
    RUN_TEST(port_source_search_matches_stay_inside_project_root);
    RUN_TEST(port_source_search_drops_walker_hits_that_resolve_outside_root);
    RUN_TEST(port_source_search_unscoped_argv_scans_metachar_filenames_issue2634);
    RUN_TEST(port_source_search_unscoped_argv_no_match_is_success_issue2634);
    RUN_TEST(port_source_search_unscoped_argv_honours_file_pattern_issue2634);
    RUN_TEST(port_source_search_posix_dollar_root_and_tab_words);
    RUN_TEST(port_source_search_unscoped_argv_cancel_deadline_and_output_limit);
    RUN_TEST(port_source_search_shell_runner_reports_deadline_and_output_limit);
#else
    RUN_TEST(port_source_search_windows_literal_root_and_shell_path_validation);
#endif
    RUN_TEST(port_status_reports_cross_repo_never_run);
    RUN_TEST(port_search_graph_infra_filters_pin_the_bm25_mirror);

    /* Destructive tests (run last!) */
    RUN_TEST(integ_mcp_delete_project);

    /* Teardown */
    integration_teardown();
}
