#include "smart_playlist.h"
#include "sort_key.h"

#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace core::library {

namespace {

struct JsonVal {
    enum class Type { Null, Bool, Int, Double, String, Array, Object };
    Type type = Type::Null;
    bool b = false;
    int64_t i = 0;
    double d = 0;
    std::string s;
    std::vector<JsonVal> arr;
    std::vector<std::pair<std::string, JsonVal>> obj;

    const JsonVal* find(const std::string& key) const {
        for (const auto& kv : obj) if (kv.first == key) return &kv.second;
        return nullptr;
    }
};

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) out.push_back(static_cast<char>(cp));
    else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

class JsonParser {
public:
    explicit JsonParser(const std::string& text) : s_(text) {}

    bool parse(JsonVal& root, std::string& err) {
        skipWs();
        if (!parseValue(root, 0, err)) return false;
        skipWs();
        if (pos_ != s_.size()) { err = "trailing characters after JSON root"; return false; }
        return true;
    }

private:
    const std::string& s_;
    size_t pos_ = 0;

    void skipWs() {
        while (pos_ < s_.size()) {
            char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }

    bool parseHex4(uint32_t& out) {
        if (pos_ + 4 > s_.size()) return false;
        out = 0;
        for (int k = 0; k < 4; ++k) {
            char c = s_[pos_++];
            out <<= 4;
            if (c >= '0' && c <= '9') out |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') out |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') out |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        return true;
    }

    bool parseString(std::string& out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            unsigned char c = static_cast<unsigned char>(s_[pos_++]);
            if (c == '"') return true;
            if (c < 0x20) return false; // JSON 不允许未转义控制字符
            if (c != '\\') { out.push_back(static_cast<char>(c)); continue; }
            if (pos_ >= s_.size()) return false;
            char esc = s_[pos_++];
            switch (esc) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u': {
                    uint32_t u1 = 0;
                    if (!parseHex4(u1)) return false;
                    if (u1 >= 0xD800 && u1 <= 0xDBFF) {
                        if (pos_ + 2 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') return false;
                        pos_ += 2;
                        uint32_t u2 = 0;
                        if (!parseHex4(u2) || u2 < 0xDC00 || u2 > 0xDFFF) return false;
                        appendUtf8(out, 0x10000 + ((u1 - 0xD800) << 10) + (u2 - 0xDC00));
                    } else if (u1 >= 0xDC00 && u1 <= 0xDFFF) {
                        return false; // 孤立低代理项非法
                    } else {
                        appendUtf8(out, u1);
                    }
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    bool parseNumber(JsonVal& out) {
        size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size()) return false;
        if (s_[pos_] == '0') {
            ++pos_;
            if (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') return false; // 前导零非法
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        } else {
            return false;
        }
        bool isInt = true;
        if (pos_ < s_.size() && s_[pos_] == '.') {
            isInt = false;
            ++pos_;
            size_t dStart = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
            if (pos_ == dStart) return false;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            isInt = false;
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            size_t dStart = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
            if (pos_ == dStart) return false;
        }
        std::string tok = s_.substr(start, pos_ - start);
        if (isInt) {
            int64_t v = 0;
            auto res = std::from_chars(tok.data(), tok.data() + tok.size(), v);
            if (res.ec == std::errc() && res.ptr == tok.data() + tok.size()) {
                out.type = JsonVal::Type::Int;
                out.i = v;
                return true;
            }
        }
        char* endp = nullptr;
        double dv = std::strtod(tok.c_str(), &endp);
        if (!endp || *endp != '\0' || !std::isfinite(dv)) return false;
        out.type = JsonVal::Type::Double;
        out.d = dv;
        return true;
    }

    bool parseValue(JsonVal& out, int depth, std::string& err) {
        if (depth > 64) { err = "JSON nesting exceeds parser safety limit (64)"; return false; }
        if (pos_ >= s_.size()) { err = "unexpected end of JSON"; return false; }
        char c = s_[pos_];
        if (c == '{') {
            ++pos_;
            out.type = JsonVal::Type::Object;
            skipWs();
            if (pos_ < s_.size() && s_[pos_] == '}') { ++pos_; return true; }
            while (true) {
                skipWs();
                std::string key;
                if (!parseString(key)) { err = "object key must be a string"; return false; }
                for (const auto& kv : out.obj) {
                    if (kv.first == key) { err = "duplicate object key: " + key; return false; }
                }
                skipWs();
                if (pos_ >= s_.size() || s_[pos_] != ':') { err = "expected ':' after key"; return false; }
                ++pos_;
                skipWs();
                JsonVal val;
                if (!parseValue(val, depth + 1, err)) return false;
                out.obj.emplace_back(std::move(key), std::move(val));
                skipWs();
                if (pos_ >= s_.size()) { err = "unterminated object"; return false; }
                if (s_[pos_] == '}') { ++pos_; return true; }
                if (s_[pos_] != ',') { err = "expected ',' in object"; return false; }
                ++pos_;
            }
        }
        if (c == '[') {
            ++pos_;
            out.type = JsonVal::Type::Array;
            skipWs();
            if (pos_ < s_.size() && s_[pos_] == ']') { ++pos_; return true; }
            while (true) {
                skipWs();
                JsonVal val;
                if (!parseValue(val, depth + 1, err)) return false;
                out.arr.push_back(std::move(val));
                skipWs();
                if (pos_ >= s_.size()) { err = "unterminated array"; return false; }
                if (s_[pos_] == ']') { ++pos_; return true; }
                if (s_[pos_] != ',') { err = "expected ',' in array"; return false; }
                ++pos_;
            }
        }
        if (c == '"') {
            out.type = JsonVal::Type::String;
            if (!parseString(out.s)) { err = "invalid string literal"; return false; }
            return true;
        }
        if (s_.compare(pos_, 4, "true") == 0) { pos_ += 4; out.type = JsonVal::Type::Bool; out.b = true; return true; }
        if (s_.compare(pos_, 5, "false") == 0) { pos_ += 5; out.type = JsonVal::Type::Bool; out.b = false; return true; }
        if (s_.compare(pos_, 4, "null") == 0) { pos_ += 4; out.type = JsonVal::Type::Null; return true; }
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber(out);
        err = std::string("unexpected character: ") + c;
        return false;
    }
};

std::string asciiLower(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::string escapeLike(const std::string& s) {
    std::string out;
    out.reserve(s.size() * 2);
    for (char c : s) {
        if (c == '\\' || c == '%' || c == '_') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

enum class FieldKind { Text, Int, Time, Bool };

struct FieldRule {
    FieldKind kind;
    std::set<std::string> ops;
    std::string col;          // tracks 列名，或派生列的 SQL 表达式（仅来自本白名单常量）
};

const std::map<std::string, FieldRule>& fieldWhitelist() {
    static const std::map<std::string, FieldRule> kMap = {
        {"title",          {FieldKind::Text, {"is", "contains", "starts"}, "t.title_search"}},
        {"artist",         {FieldKind::Text, {"is", "contains"},           "t.artist_search"}},
        {"album",          {FieldKind::Text, {"is", "contains"},           "t.album_search"}},
        {"genre",          {FieldKind::Text, {"is", "contains"},           ""}}, // 走 track_genres EXISTS
        {"year",           {FieldKind::Int,  {"is", "greater", "less", "between"}, "t.year"}},
        {"duration_ms",    {FieldKind::Int,  {"greater", "less", "between"},       "t.duration_ms"}},
        {"bitrate",        {FieldKind::Int,  {"greater", "less", "between"},       "t.bitrate"}},
        {"sample_rate",    {FieldKind::Int,  {"is", "greater", "less"},            "t.sample_rate"}},
        {"codec",          {FieldKind::Text, {"is"},                               "t.codec"}},
        {"channels",       {FieldKind::Int,  {"is"},                               "t.channels"}},
        {"added_at",       {FieldKind::Time, {"within_days", "before_days"},       "t.added_at"}},
        {"last_played",    {FieldKind::Time, {"within_days", "before_days", "never"}, "s.last_played_at"}},
        {"play_count",     {FieldKind::Int,  {"is", "greater", "less", "between"}, "COALESCE(s.play_count, 0)"}},
        {"total_played_ms",{FieldKind::Int,  {"greater", "less", "between"},       "COALESCE(s.total_played_ms, 0)"}},
        {"rating",         {FieldKind::Int,  {"is", "greater", "less"},            "COALESCE(tr.rating, 0)"}},
        {"is_missing",     {FieldKind::Bool, {"is"},                               "t.has_local_file"}},
    };
    return kMap;
}

int64_t nowWallMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

constexpr int kMaxConditionDepth = 8;
constexpr int kMaxLeaves = 64;

class ConditionCompiler {
public:
    CompiledSmartQuery out;

    bool compile(const JsonVal& root, std::string& err) {
        if (root.type != JsonVal::Type::Object) {
            err = "smart query root must be a JSON object";
            return false;
        }
        // 版本兼容（doc 2.4）：若带 version 必须为整数 1；未知键一律拒绝，不静默忽略
        for (const auto& kv : root.obj) {
            if (kv.first == "version") {
                if (kv.second.type != JsonVal::Type::Int || kv.second.i != 1) {
                    err = "unsupported smart_query version (expected integer 1)";
                    return false;
                }
            }
        }
        std::vector<std::string> nodeKeys;
        for (const auto& kv : root.obj) {
            if (kv.first != "version") nodeKeys.push_back(kv.first);
        }
        std::string childErr;
        std::string sql = compileNode(root, nodeKeys, 1, childErr, /*isRoot=*/true);
        if (sql.empty()) { err = childErr; return false; }
        out.whereSql = std::move(sql);
        return true;
    }

private:
    int leafCount_ = 0;

    std::string compileNode(const JsonVal& node, std::vector<std::string> childLogicKeys,
                            int depth, std::string& err, bool isRoot = false) {
        if (depth > kMaxConditionDepth) {
            err = "condition nesting depth exceeds limit (8)";
            return "";
        }
        if (node.type != JsonVal::Type::Object) {
            err = "condition node must be an object";
            return "";
        }
        // 识别是否为逻辑节点（只含 all/any/not，根节点额外允许 version）
        bool isLogic = false;
        for (const auto& kv : node.obj) {
            if (kv.first == "all" || kv.first == "any" || kv.first == "not") isLogic = true;
            if (kv.first == "version" && isRoot) continue;
            if (kv.first != "all" && kv.first != "any" && kv.first != "not" && !(isRoot && kv.first == "version")) {
                // 既不是逻辑键也不是叶子三键之一，稍后统一报未知字段/结构错误
            }
        }

        if (isLogic) {
            std::vector<std::string> allowed = {"all", "any", "not"};
            for (const auto& kv : node.obj) {
                if (isRoot && kv.first == "version") continue;
                bool okKey = false;
                for (const auto& a : allowed) if (kv.first == a) okKey = true;
                if (!okKey) { err = "logic node has unknown key: " + kv.first; return ""; }
            }
            if (childLogicKeys.size() != 1) {
                err = "logic node must contain exactly one of all/any/not";
                return "";
            }
            const std::string& op = childLogicKeys[0];
            const JsonVal* child = node.find(op);
            if (op == "not") {
                if (!child || child->type != JsonVal::Type::Object) {
                    err = "'not' value must be a condition object";
                    return "";
                }
                std::string sub = compileNode(*child, {"not"}, depth + 1, err, false);
                // 子节点若是叶子则不需要 keys 匹配，单独处理见下方（此处不预填 keys）
                if (sub.empty()) return "";
                return "(NOT " + sub + ")";
            }
            if (!child || child->type != JsonVal::Type::Array || child->arr.empty()) {
                err = "'" + op + "' value must be a non-empty array";
                return "";
            }
            std::string joined = "(";
            for (size_t i = 0; i < child->arr.size(); ++i) {
                std::vector<std::string> ckeys;
                for (const auto& kv : child->arr[i].obj) ckeys.push_back(kv.first);
                std::string sub = compileAnyChild(child->arr[i], ckeys, depth + 1, err);
                if (sub.empty()) return "";
                if (i > 0) joined += (op == "all" ? " AND " : " OR ");
                joined += sub;
            }
            joined += ")";
            return joined;
        }

        // 叶子节点：必须恰好包含 field / op / value，无多余字段
        if (node.obj.size() != 3 || !node.find("field") || !node.find("op") || !node.find("value")) {
            err = "leaf node must have exactly {field, op, value}";
            return "";
        }
        if (node.find("field")->type != JsonVal::Type::String || node.find("op")->type != JsonVal::Type::String) {
            err = "leaf 'field' and 'op' must be strings";
            return "";
        }
        if (++leafCount_ > kMaxLeaves) {
            err = "too many leaf conditions (limit 64)";
            return "";
        }
        const std::string& field = node.find("field")->s;
        const std::string& op = node.find("op")->s;
        const JsonVal& val = *node.find("value");

        auto it = fieldWhitelist().find(field);
        if (it == fieldWhitelist().end()) {
            err = "field not in whitelist: " + field;
            return "";
        }
        const FieldRule& rule = it->second;
        if (rule.ops.count(op) == 0) {
            err = "operator '" + op + "' is not allowed for field '" + field + "'";
            return "";
        }

        if (field == "genre") {
            if (val.type != JsonVal::Type::String) { err = "genre value must be string"; return ""; }
            std::string sub;
            std::string bindVal;
            if (op == "is") {
                sub = "EXISTS (SELECT 1 FROM track_genres tg JOIN genres g ON g.id = tg.genre_id "
                      "WHERE tg.track_id = t.id AND g.normalized_name = ?)";
                bindVal = normalizeName(val.s);
            } else { // contains
                sub = "EXISTS (SELECT 1 FROM track_genres tg JOIN genres g ON g.id = tg.genre_id "
                      "WHERE tg.track_id = t.id AND g.normalized_name LIKE ? ESCAPE '\\')";
                bindVal = "%" + escapeLike(normalizeName(val.s)) + "%";
            }
            out.params.push_back(SmartBindValue::text(bindVal));
            return "(" + sub + ")";
        }

        if (field == "is_missing") {
            if (val.type != JsonVal::Type::Bool) { err = "is_missing value must be bool"; return ""; }
            // is_missing=true → has_local_file=0；is_missing=false → has_local_file=1
            out.params.push_back(SmartBindValue::integer(val.b ? 0 : 1));
            return "(t.has_local_file = ?)";
        }

        if (op == "never") {
            // last_played never：value 接受 null / true / 0 等任意 JSON 值但不参与绑定
            if (rule.col.rfind("s.", 0) == 0) out.needsStatsJoin = true;
            return "(" + rule.col + " IS NULL)";
        }

        if (op == "between") {
            if (val.type != JsonVal::Type::Array || val.arr.size() != 2 ||
                val.arr[0].type != JsonVal::Type::Int || val.arr[1].type != JsonVal::Type::Int) {
                err = "'between' value must be an array of two integers [lo, hi]";
                return "";
            }
            markJoin(field);
            out.params.push_back(SmartBindValue::integer(val.arr[0].i));
            out.params.push_back(SmartBindValue::integer(val.arr[1].i));
            return "(" + rule.col + " BETWEEN ? AND ?)";
        }

        if (op == "within_days" || op == "before_days") {
            if (val.type != JsonVal::Type::Int || val.i < 0) {
                err = "day-count value for " + op + " must be a non-negative integer";
                return "";
            }
            markJoin(field);
            const int64_t dayMs = 86400000LL;
            // 防 value 超大导致 int64 溢出
            if (val.i > (int64_t{1} << 40)) {
                err = "day-count value too large";
                return "";
            }
            int64_t ts = nowWallMs() - val.i * dayMs;
            out.params.push_back(SmartBindValue::integer(ts));
            if (op == "within_days") return "(" + rule.col + " IS NOT NULL AND " + rule.col + " >= ?)";
            return "(" + rule.col + " IS NOT NULL AND " + rule.col + " < ?)";
        }

        if (rule.kind == FieldKind::Text) {
            if (val.type != JsonVal::Type::String) { err = "text value must be a string for field " + field; return ""; }
            std::string v = val.s;
            if (field == "title" || field == "artist" || field == "album") v = asciiLower(v);
            else if (field == "codec") v = asciiLower(v);
            if (op == "is") {
                out.params.push_back(SmartBindValue::text(v));
                return "(" + rule.col + " = ?)";
            }
            if (op == "contains") {
                out.params.push_back(SmartBindValue::text("%" + escapeLike(v) + "%"));
                return "(" + rule.col + " LIKE ? ESCAPE '\\')";
            }
            // starts
            out.params.push_back(SmartBindValue::text(escapeLike(v) + "%"));
            return "(" + rule.col + " LIKE ? ESCAPE '\\')";
        }

        // 整数比较：is / greater / less
        if (val.type != JsonVal::Type::Int) {
            err = "integer value required for field " + field;
            return "";
        }
        markJoin(field);
        out.params.push_back(SmartBindValue::integer(val.i));
        if (op == "is") return "(" + rule.col + " = ?)";
        if (op == "greater") return "(" + rule.col + " > ?)";
        return "(" + rule.col + " < ?)";
    }

    std::string compileAnyChild(const JsonVal& child, std::vector<std::string> keys,
                               int depth, std::string& err) {
        // 判断 child 是否为逻辑节点（所有键都属于 all/any/not）
        bool allLogicKeys = !keys.empty();
        for (const auto& k : keys) if (k != "all" && k != "any" && k != "not") allLogicKeys = false;
        if (allLogicKeys) return compileNode(child, keys, depth, err, false);
        return compileNode(child, {}, depth, err, false);
    }

    void markJoin(const std::string& field) {
        if (field == "last_played" || field == "play_count" || field == "total_played_ms") {
            out.needsStatsJoin = true;
        } else if (field == "rating") {
            out.needsRatingJoin = true;
        }
    }
};

} // namespace

bool compileSmartQuery(const std::string& smartQueryJson, CompiledSmartQuery& out, std::string* err) {
    if (err) err->clear();
    out = CompiledSmartQuery{};
    JsonVal root;
    std::string parseErr;
    JsonParser p(smartQueryJson);
    if (!p.parse(root, parseErr)) {
        if (err) *err = "invalid smart_query JSON: " + parseErr;
        return false;
    }
    ConditionCompiler cc;
    std::string cErr;
    if (!cc.compile(root, cErr)) {
        if (err) *err = "invalid smart_query condition: " + cErr;
        return false;
    }
    out = std::move(cc.out);
    return true;
}

} // namespace core::library
