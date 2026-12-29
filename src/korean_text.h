#pragma once
// Files in the older Korean encoding (CP949, which holds EUC-KR): what Korean programs
// wrote before UTF-8. They're shown as text, and saved as they were.

#define LIBICONV_PLUG   // the system's own, whatever other header is found first
#include <iconv.h>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace koreantext {

inline iconv_t g_read = reinterpret_cast<iconv_t>(-1), g_write = reinterpret_cast<iconv_t>(-1);

// All of it, or nothing.
inline std::optional<std::string> converted(iconv_t cd, const std::string& s) {
    if (cd == reinterpret_cast<iconv_t>(-1)) return std::nullopt;
    (void)::iconv(cd, nullptr, nullptr, nullptr, nullptr);
    std::string from = s, out(s.size() * 2 + 4, '\0');      // (two bytes are three at most)
    char *in = from.data(), *to = out.data();
    std::size_t left = from.size(), room = out.size();
    if (::iconv(cd, &in, &left, &to, &room) != 0 || left) return std::nullopt;
    out.resize(out.size() - room);
    return out;
}

inline bool utf8(std::string_view s) {
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        const std::size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        if (!n || i + n > s.size()) return false;
        for (std::size_t k = 1; k < n; ++k) if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        i += n;
    }
    return true;
}

// Before the sandbox: the tables are files. (The first use reads the rest of them.)
inline void prepare() {
    g_read = ::iconv_open("UTF-8", "CP949");
    g_write = ::iconv_open("CP949", "UTF-8");
    (void)converted(g_read, "\xB0\xA1");
    (void)converted(g_write, "\xEA\xB0\x80");
}

// What such a file says. Nothing if it's UTF-8, or isn't text, or wouldn't be the same
// bytes again when it's saved.
inline std::optional<std::string> read(const std::string& file) {
    if (utf8(file) || file.find('\0') != std::string::npos) return std::nullopt;
    auto text = converted(g_read, file);
    if (!text || converted(g_write, *text) != file) return std::nullopt;
    return text;
}
// The bytes to save. Nothing if it has what the encoding hasn't (an emoji, say).
inline std::optional<std::string> written(const std::string& text) { return converted(g_write, text); }

}  // namespace koreantext
