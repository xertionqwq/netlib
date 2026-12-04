#ifndef NETLIB_HEADERFIELDS_H
#define NETLIB_HEADERFIELDS_H

#include <algorithm>
#include <string_view>

namespace netlib::http::detail {

// HTTP 头字段共享工具：供 HttpRequest 与 HttpResponse 复用 RFC 9110 字段名/值校验及大小写无关比较
inline unsigned char asciiLower(unsigned char byte) {
    return byte >= 'A' && byte <= 'Z'
        ? static_cast<unsigned char>(byte + ('a' - 'A')) : byte;
}

// ASCII 大小写无关透明比较器：支持直接用 std::string_view 查找 HeaderMap，零临时 string 分配
struct CaseInsensitiveLess {
    using is_transparent = void;

    bool operator()(std::string_view left, std::string_view right) const {
        return std::lexicographical_compare(left.begin(), left.end(), right.begin(), right.end(),
            [](unsigned char a, unsigned char b) { return asciiLower(a) < asciiLower(b); });
    }
};

// ASCII 大小写无关单遍判等：先比长度快速剪枝，语义与 CaseInsensitiveLess 等价
inline bool asciiCaseEqual(std::string_view left, std::string_view right) {
    return left.size() == right.size() &&
           std::equal(left.begin(), left.end(), right.begin(), [](unsigned char a, unsigned char b) {
               return asciiLower(a) == asciiLower(b);
           });
}

// 校验 RFC 9110 字段名合法 token 字符（tchar）
inline bool isTokenChar(unsigned char byte) {
    const unsigned char lower = asciiLower(byte);
    return (lower >= 'a' && lower <= 'z') || (byte >= '0' && byte <= '9') ||
           std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(byte)) != std::string_view::npos;
}

// 校验头字段名非空且全为合法 token 字符（拦截冒号前带空格等走私畸形头）
inline bool isFieldName(std::string_view field) {
    return !field.empty() && std::all_of(field.begin(), field.end(), isTokenChar);
}

// 剥离头值首尾可选空白（OWS：ASCII 空格与 Tab）
inline std::string_view trimOWS(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
        value.remove_suffix(1);
    return value;
}

// 检测头值或状态短语中的非法控制字节（拒绝 NUL/CR/LF 等控制符及 DEL，保留 Tab 与 UTF-8/obs-text）
inline bool hasInvalidFieldByte(std::string_view value) {
    return std::any_of(value.begin(), value.end(), [](unsigned char byte) {
        return (byte < 0x20 && byte != '\t') || byte == 0x7f;
    });
}

} // namespace netlib::http::detail

#endif // NETLIB_HEADERFIELDS_H
