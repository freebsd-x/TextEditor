#pragma once
// Files in UTF-16, as Windows' Notepad saved "Unicode": a mark first (FF FE, or FE FF for
// the other order), then two bytes for a character. They're shown as text, and saved as
// they were.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace widetext {

enum class Order : uint8_t { None, Little, Big };

inline Order orderOf(std::string_view file) {
    return file.starts_with("\xFF\xFE") ? Order::Little : file.starts_with("\xFE\xFF") ? Order::Big : Order::None;
}

// The bytes to save, the mark first. Nothing if the text isn't UTF-8.
inline std::optional<std::string> written(std::string_view text, Order order) {
    std::string out;
    out.reserve(text.size() * 2 + 2);
    const auto put = [&](uint32_t unit) {
        const char high = static_cast<char>(unit >> 8), low = static_cast<char>(unit & 0xFF);
        out += order == Order::Big ? high : low;
        out += order == Order::Big ? low : high;
    };
    put(0xFEFF);
    for (std::size_t i = 0; i < text.size();) {
        const auto c = static_cast<unsigned char>(text[i]);
        const std::size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        if (!n || i + n > text.size()) return std::nullopt;
        uint32_t cp = n == 1 ? c : c & (0x7Fu >> n);
        for (std::size_t k = 1; k < n; ++k) {
            const auto more = static_cast<unsigned char>(text[i + k]);
            if ((more & 0xC0) != 0x80) return std::nullopt;
            cp = cp << 6 | (more & 0x3Fu);
        }
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) return std::nullopt;
        if (cp < 0x10000) put(cp);
        else put(0xD800 + ((cp - 0x10000) >> 10)), put(0xDC00 + ((cp - 0x10000) & 0x3FF));
        i += n;
    }
    return out;
}

// What such a file says. Nothing if it has no mark, or isn't whole characters.
inline std::optional<std::string> read(std::string_view file) {
    const Order order = orderOf(file);
    if (order == Order::None || file.size() % 2) return std::nullopt;
    const auto unit = [&](std::size_t i) {
        const auto a = static_cast<unsigned char>(file[i]), b = static_cast<unsigned char>(file[i + 1]);
        return static_cast<uint32_t>(order == Order::Big ? a << 8 | b : b << 8 | a);
    };
    std::string out;
    out.reserve(file.size());
    for (std::size_t i = 2; i < file.size(); i += 2) {
        uint32_t cp = unit(i);
        if (cp == 0 || (cp >= 0xDC00 && cp < 0xE000)) return std::nullopt;
        if (cp >= 0xD800 && cp < 0xDC00) {
            if (i + 3 >= file.size()) return std::nullopt;
            const uint32_t low = unit(i += 2);
            if (low < 0xDC00 || low >= 0xE000) return std::nullopt;
            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
        }
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) out += {static_cast<char>(0xC0 | cp >> 6), static_cast<char>(0x80 | (cp & 0x3F))};
        else if (cp < 0x10000) out += {static_cast<char>(0xE0 | cp >> 12), static_cast<char>(0x80 | (cp >> 6 & 0x3F)), static_cast<char>(0x80 | (cp & 0x3F))};
        else out += {static_cast<char>(0xF0 | cp >> 18), static_cast<char>(0x80 | (cp >> 12 & 0x3F)), static_cast<char>(0x80 | (cp >> 6 & 0x3F)), static_cast<char>(0x80 | (cp & 0x3F))};
    }
    return out;
}

}  // namespace widetext
