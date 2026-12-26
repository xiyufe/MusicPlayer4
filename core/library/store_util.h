#pragma once
// LibraryStore 内部共享工具（仅供 library_store.cpp / query.cpp 等实现文件使用，不对外暴露）。
#include <sqlite3.h>
#include <cstdio>
#include <string>

namespace core::library::detail {

// 在连接上注册 local_day(ms) -> "YYYY-MM-DD"（本地时区，含 DST）。定义在 library_store.cpp。
bool registerLocalDayFunction(sqlite3* db);

inline void clearErr(std::string* err) {
    if (err) err->clear();
}

inline void setErr(std::string* err, const std::string& msg) {
    std::fprintf(stderr, "%s\n", msg.c_str());
    if (err) *err = msg;
}

inline void setSqliteErr(sqlite3* db, std::string* err, const char* what,
                         const std::string& overrideMsg = std::string()) {
    std::string m = std::string(what ? what : "sqlite") + ": ";
    if (!overrideMsg.empty()) m += overrideMsg;
    else m += db ? sqlite3_errmsg(db) : "database is not open";
    setErr(err, m);
}

// ---------- Stmt：prepared statement RAII ----------
// 记录最后一次 step 返回码与错误文本，使调用方能区分「没有下一行 (SQLITE_DONE)」与「SQL 出错」。
class Stmt {
public:
    Stmt(sqlite3* db, const char* sql) : db_(db) {
        int rc = sqlite3_prepare_v2(db_, sql, -1, &stmt_, nullptr);
        if (rc != SQLITE_OK) {
            err_msg_ = db_ ? sqlite3_errmsg(db_) : "database is not open";
            std::fprintf(stderr, "sqlite prepare failed: %s | sql=%s\n",
                         err_msg_.c_str(), sql);
            stmt_ = nullptr;
            last_rc_ = rc;
        }
    }
    ~Stmt() { if (stmt_) sqlite3_finalize(stmt_); }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;
    Stmt(Stmt&& o) noexcept
        : db_(o.db_), stmt_(o.stmt_), last_rc_(o.last_rc_), err_msg_(std::move(o.err_msg_)) {
        o.stmt_ = nullptr;
    }
    Stmt& operator=(Stmt&& o) noexcept {
        if (this != &o) {
            if (stmt_) sqlite3_finalize(stmt_);
            db_ = o.db_;
            stmt_ = o.stmt_;
            last_rc_ = o.last_rc_;
            err_msg_ = std::move(o.err_msg_);
            o.stmt_ = nullptr;
        }
        return *this;
    }

    bool valid() const { return stmt_ != nullptr; }
    sqlite3_stmt* stmtHandle() const { return stmt_; }

    // bind 用 1-based 索引（sqlite 约定）
    void bind(int idx, int64_t v) { if (stmt_) sqlite3_bind_int64(stmt_, idx, v); }
    void bind(int idx, int v)     { if (stmt_) sqlite3_bind_int(stmt_, idx, v); }
    void bind(int idx, const std::string& v) {
        if (stmt_) sqlite3_bind_text(stmt_, idx, v.c_str(),
                                     static_cast<int>(v.size()), SQLITE_TRANSIENT);
    }
    void bindNull(int idx) { if (stmt_) sqlite3_bind_null(stmt_, idx); }

    // 返回 sqlite3_step 原始返回码（SQLITE_ROW / SQLITE_DONE / 错误码）
    int stepRaw() {
        if (!stmt_) return last_rc_ != 0 ? last_rc_ : SQLITE_ERROR;
        last_rc_ = sqlite3_step(stmt_);
        if (last_rc_ != SQLITE_ROW && last_rc_ != SQLITE_DONE) {
            err_msg_ = db_ ? sqlite3_errmsg(db_) : "database is not open";
            std::fprintf(stderr, "sqlite step failed: %s\n", err_msg_.c_str());
        }
        return last_rc_;
    }

    // SELECT 用：true 表示有一行可读；结束或出错均为 false（用 hasError() / lastRc() 区分）
    bool step() { return stepRaw() == SQLITE_ROW; }

    // INSERT/UPDATE/DELETE 用：true 表示成功执行完
    bool exec() { return stepRaw() == SQLITE_DONE; }

    bool hasError() const { return last_rc_ != SQLITE_ROW && last_rc_ != SQLITE_DONE; }
    int lastRc() const { return last_rc_; }
    const std::string& lastError() const { return err_msg_; }

    void reset() {
        if (stmt_) {
            sqlite3_reset(stmt_);
            sqlite3_clear_bindings(stmt_);
        }
    }

    // 列读取用 0-based 索引（sqlite 约定）
    int64_t colInt64(int col) { return sqlite3_column_int64(stmt_, col); }
    int colInt(int col)       { return sqlite3_column_int(stmt_, col); }
    std::string colText(int col) {
        const unsigned char* p = sqlite3_column_text(stmt_, col);
        if (!p) return "";
        int n = sqlite3_column_bytes(stmt_, col);
        return std::string(reinterpret_cast<const char*>(p), static_cast<size_t>(n));
    }
    bool colIsNull(int col) { return sqlite3_column_type(stmt_, col) == SQLITE_NULL; }

private:
    sqlite3* db_ = nullptr;
    sqlite3_stmt* stmt_ = nullptr;
    int last_rc_ = SQLITE_ERROR;
    std::string err_msg_;
};

// ---------- ScopedTx：写操作事务守卫 ----------
// 外层无事务时自己 BEGIN IMMEDIATE 并在析构时回滚（除非 commit() 成功）；
// 外层已有事务（如调用方事务或内部已包事务）时不重复 BEGIN，由外层统一提交/回滚。
class ScopedTx {
public:
    ScopedTx(sqlite3* db, std::string* err) : db_(db), err_(err) {
        if (!db_) {
            setSqliteErr(db_, err_, "BEGIN");
            ok_ = false;
            return;
        }
        if (sqlite3_get_autocommit(db_) != 0) {
            owns_ = true;
            char* errmsg = nullptr;
            int rc = sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, &errmsg);
            if (rc != SQLITE_OK) {
                std::string detail = errmsg ? errmsg : "";
                sqlite3_free(errmsg);
                setSqliteErr(db_, err_, "BEGIN IMMEDIATE", detail);
                ok_ = false;
                return;
            }
        }
        ok_ = true;
    }

    ~ScopedTx() {
        if (ok_ && !committed_ && owns_ && db_) {
            sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
        }
    }

    bool ok() const { return ok_; }

    bool commit() {
        if (!ok_) return false;
        if (owns_) {
            char* errmsg = nullptr;
            int rc = sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, &errmsg);
            if (rc != SQLITE_OK) {
                std::string detail = errmsg ? errmsg : "";
                sqlite3_free(errmsg);
                setSqliteErr(db_, err_, "COMMIT", detail);
                return false;  // 析构时回滚
            }
        }
        committed_ = true;
        return true;
    }

    ScopedTx(const ScopedTx&) = delete;
    ScopedTx& operator=(const ScopedTx&) = delete;

private:
    sqlite3* db_ = nullptr;
    std::string* err_ = nullptr;
    bool owns_ = false;
    bool ok_ = false;
    bool committed_ = false;
};

} // namespace core::library::detail
