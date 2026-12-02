#include "apps/portal/cyberdeck_portal_names.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>

namespace {
using namespace cyberdeck_portal::names;

int checks = 0;
int failures = 0;

// Independent oracle: ff_wtoupper() from the pinned IDF v6.1 FatFs
// (components/fatfs/src/ffunicode.c), applied to the 128 CP437 code points in
// uc437 order. Only the equivalence partition is asserted, not the
// representative: FatFs folds U+00B5 to itself while the production table folds
// it to U+039C, which is not a CP437 name character, so the partitions match
// over every representable component.
constexpr std::array<std::uint16_t, 128> k_fatfs_fold_reference{{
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

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(condition)) {                                                                                            \
            ++failures;                                                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                                           \
        }                                                                                                              \
    } while (false)

std::string path_with_length(std::size_t length) {
    if (length == 0)
        return {};
    if (length == 1)
        return "/";
    std::string path = "/";
    std::size_t remaining = length - 1;
    while (remaining != 0) {
        std::size_t component_size = std::min(remaining, k_fat_path_limits.max_lfn_units);
        if (remaining == k_fat_path_limits.max_lfn_units + 1)
            --component_size;
        path.append(component_size, 'x');
        remaining -= component_size;
        if (remaining != 0) {
            path.push_back('/');
            --remaining;
        }
    }
    return path;
}

std::string utf8_repeated(std::string_view scalar, std::size_t count) {
    std::string result;
    result.reserve(scalar.size() * count);
    while (count-- != 0)
        result.append(scalar);
    return result;
}

bool valid_single_oem_character(unsigned int byte) {
    if (byte < 0x20 || byte == 0x7F || byte == '/' || byte == '\\' || byte == '.' || byte == ' ')
        return false;
    constexpr std::string_view prohibited = "\"*:<>?|";
    return byte >= 0x80 || prohibited.find(static_cast<char>(byte)) == prohibited.npos;
}

void exhaustive_cp437_roundtrip() {
    for (unsigned int byte = 0x20; byte <= 0xFF; ++byte) {
        if (!valid_single_oem_character(byte))
            continue;
        const std::string oem(1, static_cast<char>(byte));
        std::string utf8;
        std::string roundtrip;
        CHECK(component_from_cp437(oem, utf8) == error::none);
        CHECK(component_to_cp437(utf8, roundtrip) == error::none);
        CHECK(roundtrip == oem);
    }
}

void conversion_cases() {
    std::string oem;
    std::string utf8;
    CHECK(component_to_cp437("caf\xc3\xa9.txt", oem) == error::none);
    CHECK(oem == std::string("caf\x82.txt", 8));
    CHECK(component_from_cp437(oem, utf8) == error::none);
    CHECK(utf8 == "caf\xc3\xa9.txt");
    CHECK(oem != utf8);

    CHECK(component_to_cp437("\xf0\x9f\x8c\x8d.txt", oem) == error::unrepresentable);
    CHECK(oem.empty());
    CHECK(component_to_cp437(std::string_view("bad\xc0\xaf", 5), oem) == error::invalid_utf8);
    CHECK(component_to_cp437(std::string_view("bad\xed\xa0\x80", 6), oem) == error::invalid_utf8);
    CHECK(component_to_cp437("bad:name", oem) == error::invalid_character);
    CHECK(component_to_cp437("bad\\name", oem) == error::invalid_character);
    CHECK(component_to_cp437("trailing.", oem) == error::invalid_character);
    CHECK(component_to_cp437("trailing ", oem) == error::invalid_character);
    CHECK(component_to_cp437(".", oem) == error::invalid_character);
    CHECK(component_to_cp437("..", oem) == error::invalid_character);
    CHECK(component_to_cp437(std::string_view("a\0b", 3), oem) == error::invalid_character);
    CHECK(component_from_cp437(std::string_view("bad\x7f", 4), utf8) == error::invalid_character);

    // An ASCII 8.3-shaped name is an ordinary CP437 name here. This helper
    // does NOT implement or promise FatFs LFN->SFN alias resolution.
    CHECK(component_to_cp437("LONGFI~1.TXT", oem) == error::none);
    CHECK(oem == "LONGFI~1.TXT");
    CHECK(component_from_cp437(oem, utf8) == error::none);
    CHECK(utf8 == "LONGFI~1.TXT");
    CHECK(component_to_cp437("\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e.txt", oem) == error::unrepresentable);
}

void casefold_cases() {
    std::string folded;
    CHECK(fold_component("report.txt", folded) == error::none);
    CHECK(folded == "REPORT.TXT");
    std::string lower_oem;
    std::string upper_oem;
    CHECK(component_to_cp437("\xc3\xa9.txt", lower_oem) == error::none);
    CHECK(component_to_cp437("\xc3\x89.TXT", upper_oem) == error::none);
    std::string folded_lower;
    std::string folded_upper;
    CHECK(fold_component(lower_oem, folded_lower) == error::none);
    CHECK(fold_component(upper_oem, folded_upper) == error::none);
    CHECK(folded_lower == folded_upper);
    CHECK(fold_component("LONGFI~1.TXT", folded) == error::none);
    CHECK(folded == "LONGFI~1.TXT");
}

bool folds_equal(std::string_view left, std::string_view right) {
    std::string left_oem;
    std::string right_oem;
    std::string left_folded;
    std::string right_folded;
    if (component_to_cp437(left, left_oem) != error::none || component_to_cp437(right, right_oem) != error::none)
        return false;
    if (fold_component(left_oem, left_folded) != error::none || fold_component(right_oem, right_folded) != error::none)
        return false;
    return left_folded == right_folded;
}

void fold_pair_cases() {
    CHECK(folds_equal("\xc3\xa9", "\xc3\x89"));
    CHECK(folds_equal("\xc3\xa4", "\xc3\x84"));
    CHECK(folds_equal("\xc3\xb6", "\xc3\x96"));
    CHECK(folds_equal("\xc3\xbc", "\xc3\x9c"));
    CHECK(folds_equal("\xc3\xb1", "\xc3\x91"));
    CHECK(folds_equal("\xc3\xa7", "\xc3\x87"));
    CHECK(folds_equal("\xc3\xa5", "\xc3\x85"));
    CHECK(folds_equal("\xc3\xbf", "\xc3\xbf"));
}

void fold_partition_cases() {
    std::array<std::string, 128> folded;
    for (std::size_t i = 0; i < folded.size(); ++i) {
        const std::string name(1, static_cast<char>(0x80 + i));
        CHECK(fold_component(name, folded[i]) == error::none);
        CHECK(!folded[i].empty());
    }
    for (std::size_t i = 0; i < folded.size(); ++i) {
        for (std::size_t j = 0; j < folded.size(); ++j) {
            CHECK((folded[i] == folded[j]) == (k_fatfs_fold_reference[i] == k_fatfs_fold_reference[j]));
        }
    }
}

void unicode_spelling_cases() {
    std::string oem;
    CHECK(component_to_cp437("e\xcc\x81", oem) == error::unrepresentable);
    CHECK(component_to_cp437("A\xcc\x8a", oem) == error::unrepresentable);
    CHECK(component_to_cp437("\xce\xbc", oem) == error::unrepresentable);
    CHECK(component_to_cp437("\xc5\xb8", oem) == error::unrepresentable);
    CHECK(component_to_cp437("\xe2\x82\xac", oem) == error::unrepresentable);
    CHECK(!folds_equal("\xc3\x9f", "ss"));
    CHECK(folds_equal("\xc3\x9f", "\xc3\x9f"));
}

void illegal_character_cases() {
    std::string oem;
    std::string utf8;
    std::string encoded;
    constexpr std::string_view illegal = "\"*<>?|";
    for (const char forbidden : illegal) {
        std::string name = "a";
        name.push_back(forbidden);
        name += "b";
        CHECK(component_to_cp437(name, oem) == error::invalid_character);
        CHECK(component_from_cp437(name, utf8) == error::invalid_character);
        CHECK(path_to_cp437("/" + name, encoded) == error::invalid_character);
    }
    std::string control = "a";
    control.push_back(static_cast<char>(0x01));
    control += "z";
    CHECK(component_to_cp437(control, oem) == error::invalid_character);
    CHECK(component_from_cp437(control, utf8) == error::invalid_character);
    std::string del = "a";
    del.push_back(static_cast<char>(0x7f));
    del += "z";
    CHECK(component_to_cp437(del, oem) == error::invalid_character);
    CHECK(component_from_cp437(del, utf8) == error::invalid_character);
    std::string path_control = "/a";
    path_control.push_back(static_cast<char>(0x01));
    path_control += "z";
    CHECK(path_to_cp437(path_control, encoded) == error::invalid_character);
}

void from_cp437_validation_cases() {
    std::string utf8;
    std::string folded;
    CHECK(component_from_cp437("trailing.", utf8) == error::invalid_character);
    CHECK(component_from_cp437("trailing ", utf8) == error::invalid_character);
    CHECK(component_from_cp437(".", utf8) == error::invalid_character);
    CHECK(component_from_cp437("..", utf8) == error::invalid_character);
    CHECK(component_from_cp437("", utf8) == error::invalid_character);
    CHECK(fold_component("trailing.", folded) == error::invalid_character);
    CHECK(fold_component("", folded) == error::invalid_character);
    CHECK(component_to_cp437("", utf8) == error::invalid_character);
}

void budget_parameter_cases() {
    std::string encoded;
    const path_limits small{10, 2, 20};
    CHECK(vfs_relative_path_budget(small) == 10);
    CHECK(path_to_cp437("/123456789", encoded, small) == error::none);
    CHECK(encoded.size() == 10);
    CHECK(path_to_cp437("/1234567890", encoded, small) == error::path_too_long);
    CHECK(encoded.empty());
    const path_limits zero{0, 2, 20};
    CHECK(vfs_relative_path_budget(zero) == 0);
    CHECK(path_to_cp437("/", encoded, zero) == error::path_too_long);
    const path_limits huge{std::numeric_limits<std::size_t>::max(), 2, 20};
    CHECK(vfs_relative_path_budget(huge) == 0);
}

void multibyte_budget_cases() {
    const std::string e = "\xc3\xa9";
    std::string exact = "/";
    for (int i = 0; i < 4; ++i) {
        exact += utf8_repeated(e, 255);
        if (i != 3)
            exact.push_back('/');
    }
    std::string encoded;
    CHECK(exact.size() == 2044);
    CHECK(path_to_cp437(exact, encoded) == error::none);
    CHECK(encoded.size() == 1024);

    std::string over = "/";
    for (int i = 0; i < 3; ++i) {
        over += utf8_repeated(e, 255);
        over.push_back('/');
    }
    over += utf8_repeated(e, 254);
    over.push_back('/');
    over += e;
    CHECK(path_to_cp437(over, encoded) == error::path_too_long);

    const std::string beyond = exact + "/" + e;
    CHECK(path_to_cp437(beyond, encoded) == error::path_too_long);
}

void component_limit_cases() {
    const std::size_t max_units = k_fat_path_limits.max_lfn_units;
    CHECK(max_units > 1);
    std::string oem;
    CHECK(component_to_cp437(std::string(max_units - 1, 'a'), oem) == error::none);
    CHECK(oem.size() == max_units - 1);
    CHECK(component_to_cp437(std::string(max_units, 'a'), oem) == error::none);
    CHECK(oem.size() == max_units);
    CHECK(component_to_cp437(std::string(max_units + 1, 'a'), oem) == error::component_too_long);
    CHECK(component_to_cp437(utf8_repeated("\xc3\xa9", max_units), oem) == error::none);
    CHECK(oem.size() == max_units);
    CHECK(component_to_cp437(utf8_repeated("\xc3\xa9", max_units + 1), oem) == error::component_too_long);
}

void path_limit_cases() {
    const std::size_t budget = vfs_relative_path_budget(k_fat_path_limits);
    CHECK(budget != 0);
    CHECK(budget == k_fat_path_limits.fat_filename_max + 3 - k_fat_path_limits.drive_prefix_bytes - 1);
    std::string encoded;
    const std::string below = path_with_length(budget - 1);
    const std::string exact = path_with_length(budget);
    const std::string over = path_with_length(budget + 1);
    CHECK(below.size() == budget - 1 && path_to_cp437(below, encoded) == error::none);
    CHECK(encoded.size() == below.size());
    CHECK(exact.size() == budget && path_to_cp437(exact, encoded) == error::none);
    CHECK(encoded.size() == budget);
    CHECK(over.size() == budget + 1 && path_to_cp437(over, encoded) == error::path_too_long);
    CHECK(encoded.empty());

    CHECK(path_to_cp437("/", encoded) == error::none && encoded == "/");
    CHECK(path_to_cp437("relative/path", encoded) == error::invalid_path);
    CHECK(path_to_cp437("/a//b", encoded) == error::invalid_path);
    CHECK(path_to_cp437("/a/../b", encoded) == error::invalid_path);
    CHECK(path_to_cp437("/a/./b", encoded) == error::invalid_path);
    CHECK(path_to_cp437("/a/", encoded) == error::invalid_path);
    CHECK(path_to_cp437("/caf\xc3\xa9.txt", encoded) == error::none);
    CHECK(encoded == std::string("/caf\x82.txt", 9));
    CHECK(path_to_cp437("/x/\xf0\x9f\x8c\x8d", encoded) == error::unrepresentable);
}

} // namespace

int main() {
    exhaustive_cp437_roundtrip();
    conversion_cases();
    casefold_cases();
    fold_pair_cases();
    fold_partition_cases();
    unicode_spelling_cases();
    illegal_character_cases();
    from_cp437_validation_cases();
    component_limit_cases();
    path_limit_cases();
    budget_parameter_cases();
    multibyte_budget_cases();
    std::printf("portal names: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
