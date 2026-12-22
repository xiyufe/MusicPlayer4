#pragma once

struct sqlite3;

namespace core::library::schema {

// 当前代码支持的最新 schema 版本。每加一版迁移，同步 +1。
constexpr int kLatestVersion = 1;

// 把 db 迁移到 kLatestVersion。已经是，什么都不做。
// 每版迁移在独立事务里执行；任一失败则回滚并返回 false。
bool applyMigrations(sqlite3* db);

} // namespace core::library::schema