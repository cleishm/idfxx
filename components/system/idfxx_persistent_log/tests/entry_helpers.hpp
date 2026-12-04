// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Helpers that the tests use to read entries and to compare lists of entries.

#pragma once

#include "sdkconfig.h"

#include "idfxx/persistent_log"
#include "unity.h"

#include <idfxx/app>

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#ifdef CONFIG_IDFXX_STD_FORMAT
#include <format>
#endif

namespace idfxx::persistent_log::testing {

// Returns a fault's line as std::format writes it. Without std::format, it calls the code that
// writes the line for std::format.
inline std::string header_line(const fault& e) {
#ifdef CONFIG_IDFXX_STD_FORMAT
    std::string line = std::format("{}", e);
#else
    std::string line;
    detail::format_fault(e, [&line](std::string_view piece) { line.append(piece); });
#endif
    TEST_ASSERT_LESS_OR_EQUAL_size_t(max_fault_line_size, line.size());
    return line;
}

// The version and the ELF SHA-256 prefix that a fault of this build has.
struct build_identity {
    std::string_view version;
    std::array<std::byte, detail::fault_elf_sha256_size> elf_sha256;
};

// Returns this build's version and the first bytes of its ELF SHA-256.
inline build_identity this_build() {
    build_identity b{idfxx::app::version(), {}};
    const auto sha = idfxx::app::elf_sha256();
    std::copy_n(sha.begin(), b.elf_sha256.size(), b.elf_sha256.begin());
    return b;
}

// The stored text of each entry that `r` returns.
inline std::vector<std::string> stored_entries(entry_reader& r) {
    std::vector<std::string> out;
    entry e;
    while (true) {
        auto more = r.try_next(e);
        TEST_ASSERT_TRUE(more.has_value());
        if (!*more) {
            return out;
        }
        out.emplace_back(idfxx::persistent_log::detail::entry_access::stored(e));
    }
}

// The stored text of each entry that read_newest(count) returns.
inline std::vector<std::string> read_newest(size_t count) {
    auto r = try_read_newest(count);
    TEST_ASSERT_TRUE(r.has_value());
    return stored_entries(*r);
}

// The last `count` of `all`, or all of them.
inline std::vector<std::string> last_of(const std::vector<std::string>& all, size_t count) {
    return {all.end() - static_cast<ptrdiff_t>(std::min(count, all.size())), all.end()};
}

// The stored text of each entry in `text`, as next_entry() splits it.
inline std::vector<std::string> split_entries(std::string_view text) {
    std::vector<std::string> out;
    entry e;
    while (next_entry(text, e)) {
        out.emplace_back(idfxx::persistent_log::detail::entry_access::stored(e));
    }
    return out;
}

} // namespace idfxx::persistent_log::testing
