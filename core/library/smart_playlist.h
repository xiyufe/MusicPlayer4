#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace core::library {

// 编译后 SQL 的绑定参数：文本或 64 位整数。
struct SmartBindValue {
    bool        is_text = false;
    int64_t     i = 0;
    std::string s;

    static SmartBindValue text(std::string v) { SmartBindValue b; b.is_text = true; b.s = std::move(v); return b; }
    static SmartBindValue integer(int64_t v)  { SmartBindValue b; b.i = v; return b; }
};

// §1.15 白名单编译产物：whereSql 只由硬编码片段拼接，用户字符串从不进入 SQL 文本。
struct CompiledSmartQuery {
    std::string                whereSql;        // 不含 "WHERE" 关键字，例如 "((t.year > ?)) AND (NOT ...)"
    std::vector<SmartBindValue> params;         // 与 whereSql 中 '?' 一一对应
    bool                       needsStatsJoin  = false; // 需要 LEFT JOIN v_stats s ON s.stats_key = t.work_key
    bool                       needsRatingJoin = false; // 需要 LEFT JOIN track_ratings tr ON tr.work_key = t.work_key
};

// 把 playlists.smart_query 的 JSON 编译成安全 SQL 片段。
// 失败返回 false 并写 err，out 保持清空；不抛异常。
bool compileSmartQuery(const std::string& smartQueryJson,
                       CompiledSmartQuery& out,
                       std::string* err = nullptr);

} // namespace core::library
