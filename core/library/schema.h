#pragma once

struct sqlite3;

namespace core::library::schema {

// 当前 schema 版本：合并后的单一 v1（早期开发阶段不做 v2–v5 增量迁移，升级时删库重扫）。
constexpr int kLatestVersion = 1;

// 空库直接建全套 v1 表/索引/视图并写入 schema_version=1；已是 v1 直接返回 true。
// 若库中存在非 v1 的 schema_version 或残留业务表，拒绝打开并返回 false（需删除旧库重扫）。
bool applyMigrations(sqlite3* db);

} // namespace core::library::schema