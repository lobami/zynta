// =============================================================================
// zynta — database binding regression tests
// =============================================================================
// These tests cover the error contract of the database layer:
//
//   * a successful statement leaves no pending error
//   * a failing statement (bad SQL) leaves a readable error message
//   * a connection that cannot be opened reports why
//   * the error message survives the C-linkage shim that the novis
//     binary uses
//
// The novis side turns a pending error into a runtime error, so a
// silent "no rows" result is not an acceptable way to report a broken
// query.

#include "zynta_db.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

static int failures = 0;

static void check(bool cond, const std::string& what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++failures;
    }
}

static std::string read_error(void* handle) {
    char buf[512];
    int64_t n = zynta_db_error_impl(handle, buf, (int64_t)sizeof(buf));
    if (n <= 0) return std::string();
    return std::string(buf, (std::size_t)(n < (int64_t)sizeof(buf) - 1
                                               ? n
                                               : (int64_t)sizeof(buf) - 1));
}

int main() {
    const char* path = "/tmp/zynta_test_db_errors.sqlite";
    std::remove(path);

    // ---- 1. happy path: no pending error, rows come back -----------------
    void* conn = zynta_db_connect_impl((std::string("sqlite://") + path).c_str());
    check(conn != nullptr, "connect returns a handle");
    check(read_error(conn).empty(), "a successful connect leaves no error");

    int64_t created = zynta_db_exec_impl(conn, "CREATE TABLE t(id INTEGER, name TEXT)");
    check(created >= 0, "CREATE TABLE succeeds");
    check(read_error(conn).empty(), "a successful exec leaves no error");

    zynta_db_exec_impl(conn, "INSERT INTO t(id, name) VALUES (1, 'alice')");
    zynta_db_exec_impl(conn, "INSERT INTO t(id, name) VALUES (2, 'bob')");
    check(read_error(conn).empty(), "successful inserts leave no error");

    void* packed = zynta_db_query_impl(conn, "SELECT id, name FROM t ORDER BY id");
    check(packed != nullptr, "a successful query returns a result");
    check(read_error(conn).empty(), "a successful query leaves no error");

    // The packed value is a zynta ValuePtr (array of dicts). We only
    // need to know that it holds two rows.
    {
        auto* sp = static_cast<zynta::ValuePtr*>(packed);
        zynta::ValuePtr v = *sp;
        check(v->kind == zynta::Value::Kind::Array, "query result is an array");
        const auto& items = std::get<std::vector<zynta::ValuePtr>>(v->data);
        check(items.size() == 2, "the query returns two rows");
        delete sp;
    }

    // ---- 2. a failing query reports the SQL error -----------------------
    packed = zynta_db_query_impl(conn, "SELECT * FROM no_such_table");
    {
        std::string err = read_error(conn);
        check(!err.empty(), "a failing query leaves an error message");
        check(err.find("no such table") != std::string::npos,
              "the error message names the missing table: " + err);
        check(packed == nullptr,
              "a failed query returns no result, not an empty row set");
        if (packed) {
            delete static_cast<zynta::ValuePtr*>(packed);
        }
    }

    // ---- 3. a failing exec reports the SQL error ------------------------
    int64_t rc = zynta_db_exec_impl(conn, "INSERT INTO no_such_table VALUES (1)");
    check(rc < 0, "a failing exec reports a negative row count");
    {
        std::string err = read_error(conn);
        check(!err.empty(), "a failing exec leaves an error message");
        check(err.find("no such table") != std::string::npos,
              "the exec error message names the missing table: " + err);
    }

    // ---- 4. a successful statement clears the previous error ------------
    zynta_db_exec_impl(conn, "CREATE TABLE t2(id INTEGER)");
    check(read_error(conn).empty(), "a later successful statement clears the error");

    // ---- 5. the row count belongs to the statement that ran -------------
    // sqlite3_changes() is stale for statements that are not DML, so a
    // CREATE TABLE used to report the count of the statement before it.
    {
        int64_t inserted = zynta_db_exec_impl(conn, "INSERT INTO t(id, name) VALUES (3, 'carol')");
        check(inserted == 1, "an INSERT reports one changed row");
        int64_t ddl = zynta_db_exec_impl(conn, "CREATE TABLE t3(id INTEGER)");
        check(ddl == 0, "a CREATE TABLE reports no changed row");
        int64_t updated = zynta_db_exec_impl(conn, "UPDATE t SET name = 'x' WHERE id = 1");
        check(updated == 1, "an UPDATE reports the changed row");
    }

    zynta_db_close_impl(conn);

    // ---- 6. a connection that cannot be opened reports why --------------
    void* bad = zynta_db_connect_impl("sqlite:///nonexistent-directory/zynta.db");
    check(bad != nullptr, "a failed connect still returns a handle to read the error from");
    {
        std::string err = read_error(bad);
        check(!err.empty(), "a failed connect leaves an error message");
        check(err.find("unable to open database file") != std::string::npos,
              "the connect error explains the failure: " + err);
    }
    zynta_db_close_impl(bad);

    // ---- 7. an unsupported URL scheme is reported ------------------------
    void* unsupported = zynta_db_connect_impl("mongodb://localhost/db");
    check(unsupported != nullptr, "an unsupported scheme still returns a handle");
    {
        std::string err = read_error(unsupported);
        check(!err.empty(), "an unsupported scheme leaves an error message");
        check(err.find("unsupported") != std::string::npos,
              "the error names the unsupported scheme: " + err);
    }
    zynta_db_close_impl(unsupported);

    // ---- 8. the error buffer contract ------------------------------------
    {
        void* h = zynta_db_connect_impl("sqlite://:memory:");
        check(h != nullptr, "in-memory connect works");
        check(zynta_db_error_impl(h, nullptr, 0) == 0,
              "a null buffer reports no error length");
        char tiny[4];
        std::memset(tiny, 'x', sizeof(tiny));
        zynta_db_exec_impl(h, "SELECT * FROM missing");
        int64_t len = zynta_db_error_impl(h, tiny, (int64_t)sizeof(tiny));
        check(len > 0, "the error length is reported");
        check(tiny[sizeof(tiny) - 1] == '\0', "the error buffer is NUL-terminated");
        check(std::strlen(tiny) == sizeof(tiny) - 1,
              "a short buffer holds the truncated message");
        zynta_db_close_impl(h);
    }

    std::remove(path);
    if (failures == 0) {
        std::printf("zynta db tests: ok\n");
        return 0;
    }
    std::fprintf(stderr, "zynta db tests: %d failure(s)\n", failures);
    return 1;
}
