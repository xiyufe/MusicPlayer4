#include "path_utils.h"

namespace core::library {

namespace {

std::string genericUtf8(const std::filesystem::path& p) {
    auto u8 = p.generic_u8string();
    return std::string(u8.begin(), u8.end());
}

std::string cleanGeneric(std::filesystem::path p) {
    p = p.lexically_normal();
    std::string s = genericUtf8(p);

    // 去掉 Windows 扩展长度路径前缀（weakly_canonical 在部分标准库实现下会带 \\?\）
    if (s.rfind("//?/UNC/", 0) == 0) {
        s = "//" + s.substr(8);
    } else if (s.rfind("//?/", 0) == 0) {
        s = s.substr(4);
    }

#ifdef _WIN32
    if (s.size() >= 2 && s[1] == ':' && s[0] >= 'a' && s[0] <= 'z') {
        s[0] = static_cast<char>(s[0] - 'a' + 'A');
    }
#endif

    // 去末尾 '/'，但保留 POSIX 根 "/" 和 Windows 盘符根 "C:/"
    while (s.size() > 1 && s.back() == '/' &&
           !(s.size() == 3 && s[1] == ':')) {
        s.pop_back();
    }
    return s;
}

} // namespace

std::filesystem::path pathFromUtf8(const std::string& utf8) {
    return std::filesystem::path(std::u8string(
        reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

std::string pathToUtf8(const std::filesystem::path& p) {
    auto u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
}

std::string normalizePathLexical(const std::string& utf8) {
    if (utf8.empty()) return "";
    return cleanGeneric(pathFromUtf8(utf8));
}

std::string normalizePath(const std::string& utf8) {
    if (utf8.empty()) return "";
    namespace fs = std::filesystem;
    fs::path p = pathFromUtf8(utf8);
    std::error_code ec;
    fs::path abs = fs::absolute(p, ec);
    if (!ec && !abs.empty()) p = abs;
    ec.clear();
    fs::path canon = fs::weakly_canonical(p, ec);
    if (!ec && !canon.empty()) p = canon;
    return cleanGeneric(p);
}

bool isPathInside(const std::string& path, const std::string& dir) {
    if (path.empty() || dir.empty() || path.size() < dir.size()) return false;
    for (size_t i = 0; i < dir.size(); ++i) {
        char a = path[i], b = dir[i];
#ifdef _WIN32
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
#endif
        if (a != b) return false;
    }
    if (path.size() == dir.size()) return true;
    if (dir.back() == '/') return true;
    return path[dir.size()] == '/';
}

void splitNormalizedPath(const std::string& norm_file,
                         std::string& out_folder,
                         std::string& out_name) {
    auto p = pathFromUtf8(norm_file);
    out_name = pathToUtf8(p.filename());
    std::string folder = genericUtf8(p.parent_path());
    // parent_path() 对 "C:/a.mp3" 返回 "C:"，补回根斜杠成 "C:/"
    if (folder.size() == 2 && folder[1] == ':') folder.push_back('/');
    while (folder.size() > 1 && folder.back() == '/' &&
           !(folder.size() == 3 && folder[1] == ':')) {
        folder.pop_back();
    }
    out_folder = folder;
}

} // namespace core::library
