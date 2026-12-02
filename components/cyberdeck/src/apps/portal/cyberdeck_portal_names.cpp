#include "apps/portal/cyberdeck_portal_names.h"

#include <array>
#include <limits>

namespace cyberdeck_portal::names {
namespace {

// CP437 decode table is sourced from FatFs ffunicode.c (uc437). Uppercase
// codepoints match the mounted FatFs ff_wtoupper behavior over this table.
constexpr std::array<std::uint16_t, 128> k_cp437_unicode{{
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE,
    0x00EC, 0x00C4, 0x00C5, 0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6,
    0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192, 0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA,
    0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB, 0x2591, 0x2592, 0x2593, 0x2502,
    0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510, 0x2514,
    0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550,
    0x256C, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C,
    0x2588, 0x2584, 0x258C, 0x2590, 0x2580, 0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4,
    0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229, 0x2261, 0x00B1, 0x2265, 0x2264, 0x2320,
    0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0,
}};

constexpr std::array<std::uint16_t, 128> k_cp437_upper_unicode{{
    0x00C7, 0x00DC, 0x00C9, 0x00C2, 0x00C4, 0x00C0, 0x00C5, 0x00C7, 0x00CA, 0x00CB, 0x00C8, 0x00CF, 0x00CE,
    0x00CC, 0x00C4, 0x00C5, 0x00C9, 0x00C6, 0x00C6, 0x00D4, 0x00D6, 0x00D2, 0x00DB, 0x00D9, 0x0178, 0x00D6,
    0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0191, 0x00C1, 0x00CD, 0x00D3, 0x00DA, 0x00D1, 0x00D1, 0x00AA,
    0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB, 0x2591, 0x2592, 0x2593, 0x2502,
    0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510, 0x2514,
    0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550,
    0x256C, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C,
    0x2588, 0x2584, 0x258C, 0x2590, 0x2580, 0x0391, 0x00DF, 0x0393, 0x03A0, 0x03A3, 0x03A3, 0x00B5, 0x03A4,
    0x03A6, 0x0398, 0x03A9, 0x0394, 0x221E, 0x03A6, 0x0395, 0x2229, 0x2261, 0x00B1, 0x2265, 0x2264, 0x2320,
    0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0,
}};

bool next_utf8(std::string_view input, std::size_t &offset, std::uint32_t &codepoint) {
    if (offset >= input.size())
        return false;
    const auto lead = static_cast<std::uint8_t>(input[offset]);
    std::size_t width;
    if (lead < 0x80) {
        width = 1;
        codepoint = lead;
    } else if (lead >= 0xC2 && lead <= 0xDF) {
        width = 2;
        codepoint = lead & 0x1F;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
        width = 3;
        codepoint = lead & 0x0F;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
        width = 4;
        codepoint = lead & 0x07;
    } else {
        return false;
    }
    if (input.size() - offset < width)
        return false;
    for (std::size_t i = 1; i < width; ++i) {
        const auto continuation = static_cast<std::uint8_t>(input[offset + i]);
        if ((continuation & 0xC0) != 0x80)
            return false;
        codepoint = (codepoint << 6) | (continuation & 0x3F);
    }
    if ((width == 2 && codepoint < 0x80) || (width == 3 && codepoint < 0x800) || (width == 4 && codepoint < 0x10000) ||
        (codepoint >= 0xD800 && codepoint <= 0xDFFF) || codepoint > 0x10FFFF)
        return false;
    offset += width;
    return true;
}

std::uint32_t decode_oem(std::uint8_t byte) {
    return byte < 0x80 ? byte : k_cp437_unicode[byte - 0x80];
}

bool encode_oem(std::uint32_t codepoint, std::uint8_t &byte) {
    if (codepoint < 0x80) {
        byte = static_cast<std::uint8_t>(codepoint);
        return true;
    }
    for (std::size_t i = 0; i < k_cp437_unicode.size(); ++i) {
        if (k_cp437_unicode[i] == codepoint) {
            byte = static_cast<std::uint8_t>(i + 0x80);
            return true;
        }
    }
    return false;
}

std::uint32_t uppercase(std::uint32_t codepoint) {
    if (codepoint >= 'a' && codepoint <= 'z')
        return codepoint - ('a' - 'A');
    for (std::size_t i = 0; i < k_cp437_unicode.size(); ++i) {
        if (k_cp437_unicode[i] == codepoint)
            return k_cp437_upper_unicode[i];
    }
    return codepoint;
}

void append_utf8(std::uint32_t codepoint, std::string &out) {
    if (codepoint <= 0x7F) {
        out.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else if (codepoint <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    }
}

bool forbidden_fat_character(std::uint32_t codepoint) {
    if (codepoint < 0x20 || codepoint == 0x7F)
        return true;
    if (codepoint >= 0x80)
        return false;
    constexpr std::string_view forbidden = "\"*:<>?|\\";
    return forbidden.find(static_cast<char>(codepoint)) != forbidden.npos;
}

error validate_oem_component(std::string_view oem, std::size_t max_lfn_units) {
    if (oem.empty() || oem == "." || oem == "..")
        return error::invalid_character;
    if (oem.size() > max_lfn_units)
        return error::component_too_long;
    for (const unsigned char byte : oem) {
        if (forbidden_fat_character(decode_oem(byte)) || byte == '/' || byte == '\\')
            return error::invalid_character;
    }
    if (oem.back() == '.' || oem.back() == ' ')
        return error::invalid_character;
    return error::none;
}

error encode_component_unbounded(std::string_view utf8, std::string &oem) {
    std::string encoded;
    encoded.reserve(utf8.size());
    std::size_t offset = 0;
    while (offset < utf8.size()) {
        std::uint32_t codepoint = 0;
        if (!next_utf8(utf8, offset, codepoint))
            return error::invalid_utf8;
        if (forbidden_fat_character(codepoint) || codepoint == '/' || codepoint == '\\')
            return error::invalid_character;
        std::uint8_t byte = 0;
        if (!encode_oem(codepoint, byte))
            return error::unrepresentable;
        encoded.push_back(static_cast<char>(byte));
    }
    if (encoded.empty() || encoded == "." || encoded == ".." || encoded.back() == '.' || encoded.back() == ' ')
        return error::invalid_character;
    oem = std::move(encoded);
    return error::none;
}

} // namespace

std::size_t vfs_relative_path_budget(const path_limits &limits) {
    constexpr std::size_t buffer_extra_bytes = 3;
    constexpr std::size_t nul_bytes = 1;
    if (limits.fat_filename_max > std::numeric_limits<std::size_t>::max() - buffer_extra_bytes)
        return 0;
    const std::size_t capacity = limits.fat_filename_max + buffer_extra_bytes;
    if (limits.drive_prefix_bytes >= capacity || capacity - limits.drive_prefix_bytes <= nul_bytes)
        return 0;
    return capacity - limits.drive_prefix_bytes - nul_bytes;
}

error component_to_cp437(std::string_view utf8, std::string &oem) {
    oem.clear();
    const error encoded = encode_component_unbounded(utf8, oem);
    if (encoded != error::none)
        return encoded;
    const error valid = validate_oem_component(oem, k_fat_path_limits.max_lfn_units);
    if (valid != error::none)
        oem.clear();
    return valid;
}

error component_from_cp437(std::string_view oem, std::string &utf8) {
    utf8.clear();
    const error valid = validate_oem_component(oem, k_fat_path_limits.max_lfn_units);
    if (valid != error::none)
        return valid;
    std::string decoded;
    decoded.reserve(oem.size() * 2);
    for (const unsigned char byte : oem) {
        const std::uint32_t codepoint = decode_oem(byte);
        if (codepoint <= 0x7F) {
            decoded.push_back(static_cast<char>(codepoint));
        } else if (codepoint <= 0x7FF) {
            decoded.push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
            decoded.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        } else {
            decoded.push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
            decoded.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
            decoded.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        }
    }
    utf8 = std::move(decoded);
    return error::none;
}

error fold_component(std::string_view oem, std::string &folded) {
    folded.clear();
    const error valid = validate_oem_component(oem, k_fat_path_limits.max_lfn_units);
    if (valid != error::none)
        return valid;
    folded.reserve(oem.size() * 2);
    for (const unsigned char byte : oem)
        append_utf8(uppercase(decode_oem(byte)), folded);
    return error::none;
}

error component_to_cp437(std::string_view utf8, char *out, std::size_t capacity, std::size_t &length) {
    length = 0;
    if (out == nullptr || capacity < 2)
        return error::component_too_long;
    std::size_t offset = 0;
    std::size_t written = 0;
    while (offset < utf8.size()) {
        std::uint32_t codepoint = 0;
        if (!next_utf8(utf8, offset, codepoint))
            return error::invalid_utf8;
        if (forbidden_fat_character(codepoint) || codepoint == '/' || codepoint == '\\')
            return error::invalid_character;
        std::uint8_t byte = 0;
        if (!encode_oem(codepoint, byte))
            return error::unrepresentable;
        if (written + 1 >= capacity)
            return error::component_too_long;
        out[written++] = static_cast<char>(byte);
    }
    out[written] = '\0';
    const error valid = validate_oem_component(std::string_view(out, written), k_fat_path_limits.max_lfn_units);
    if (valid != error::none) {
        out[0] = '\0';
        return valid;
    }
    length = written;
    return error::none;
}

error fold_component(std::string_view oem, char *out, std::size_t capacity, std::size_t &length) {
    length = 0;
    if (out == nullptr || capacity < 2)
        return error::component_too_long;
    const error valid = validate_oem_component(oem, k_fat_path_limits.max_lfn_units);
    if (valid != error::none)
        return valid;
    std::size_t written = 0;
    for (const unsigned char byte : oem) {
        const std::uint32_t codepoint = uppercase(decode_oem(byte));
        char encoded[4];
        std::size_t width = 0;
        if (codepoint <= 0x7F) {
            encoded[width++] = static_cast<char>(codepoint);
        } else if (codepoint <= 0x7FF) {
            encoded[width++] = static_cast<char>(0xC0 | (codepoint >> 6));
            encoded[width++] = static_cast<char>(0x80 | (codepoint & 0x3F));
        } else {
            encoded[width++] = static_cast<char>(0xE0 | (codepoint >> 12));
            encoded[width++] = static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
            encoded[width++] = static_cast<char>(0x80 | (codepoint & 0x3F));
        }
        if (written + width + 1 > capacity)
            return error::component_too_long;
        for (std::size_t index = 0; index < width; ++index)
            out[written++] = encoded[index];
    }
    out[written] = '\0';
    length = written;
    return error::none;
}

error path_to_cp437(std::string_view utf8_path, std::string &oem_path, const path_limits &limits) {
    oem_path.clear();
    if (utf8_path.empty() || utf8_path.front() != '/' || (utf8_path.size() > 1 && utf8_path.back() == '/'))
        return error::invalid_path;
    if (utf8_path == "/") {
        oem_path = "/";
        return oem_path.size() <= vfs_relative_path_budget(limits) ? error::none : error::path_too_long;
    }
    std::string converted;
    converted.reserve(utf8_path.size());
    converted.push_back('/');
    std::size_t start = 1;
    while (start < utf8_path.size()) {
        const std::size_t slash = utf8_path.find('/', start);
        const std::size_t end = slash == utf8_path.npos ? utf8_path.size() : slash;
        const std::string_view component = utf8_path.substr(start, end - start);
        if (component.empty() || component == "." || component == "..")
            return error::invalid_path;
        std::string encoded;
        const error result = encode_component_unbounded(component, encoded);
        if (result != error::none)
            return result;
        const error component_result = validate_oem_component(encoded, limits.max_lfn_units);
        if (component_result != error::none)
            return component_result;
        const std::size_t budget = vfs_relative_path_budget(limits);
        if (encoded.size() > budget || converted.size() > budget - encoded.size())
            return error::path_too_long;
        converted.append(encoded);
        if (slash == utf8_path.npos)
            break;
        if (converted.size() == vfs_relative_path_budget(limits))
            return error::path_too_long;
        converted.push_back('/');
        start = slash + 1;
    }
    if (converted.size() > vfs_relative_path_budget(limits))
        return error::path_too_long;
    oem_path = std::move(converted);
    return error::none;
}

} // namespace cyberdeck_portal::names
