// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Unit tests for idfxx_persistent_log: the line ring, including appends that are stopped between
// their stores, as a reset would stop them.

#include "../src/line_ring.hpp"
#include "sdkconfig.h"
#include "unity.h"

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

using namespace idfxx::persistent_log;

static_assert(std::is_trivially_default_constructible_v<line_ring<16>>);
static_assert(std::is_trivially_copyable_v<line_ring<16>>);
static_assert(std::is_standard_layout_v<line_ring<16>>);
static_assert(line_ring<16>::modulus == uint64_t{1} << 32);
static_assert(line_ring<6144>::modulus % 6144 == 0);
static_assert(line_ring<6144>::modulus <= uint64_t{1} << 32);

namespace {

std::string str(const ring_bytes& b) {
    std::string s(b.first.begin(), b.first.end());
    s.append(b.second.begin(), b.second.end());
    return s;
}

template<size_t N>
line_ring<N> fresh() {
    line_ring<N> r;
    std::memset(&r, 0xA5, sizeof r);
    r.reset();
    return r;
}

// Returns empty pending bytes that end at the index that the caller gives.
pending_bytes ending_at(uint32_t end) {
    pending_bytes p;
    p.end = end;
    return p;
}

void assert_same(std::string_view expected, const std::string& actual) {
    TEST_ASSERT_EQUAL_size_t(expected.size(), actual.size());
    TEST_ASSERT_TRUE(expected == actual);
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
struct stop {};
#endif

} // namespace

TEST_CASE("line_ring is valid after a reset and empty", "[persistent_log]") {
    auto r = fresh<16>();
    TEST_ASSERT_TRUE(r.valid());
    TEST_ASSERT_EQUAL_size_t(0, r.unflushed());
    TEST_ASSERT_EQUAL_size_t(0, r.pending().size());
    TEST_ASSERT_EQUAL_size_t(0, r.tail(100).size());
    TEST_ASSERT_EQUAL_UINT32(0, r.dropped);
}

TEST_CASE("line_ring rejects random contents", "[persistent_log]") {
    line_ring<6144> r;
    uint32_t x = 12345;
    for (int round = 0; round < 50; ++round) {
        auto* bytes = reinterpret_cast<unsigned char*>(&r);
        for (size_t i = 0; i < sizeof r; ++i) {
            x = x * 1664525 + 1013904223;
            bytes[i] = static_cast<unsigned char>(x >> 24);
        }
        TEST_ASSERT_FALSE(r.valid());
    }
}

TEST_CASE("line_ring rejects indices out of order", "[persistent_log]") {
    auto r = fresh<16>();
    r.append("0123456789");
    TEST_ASSERT_TRUE(r.valid());

    auto bad = r;
    bad.head = bad.begin + 17; // more than the ring holds
    TEST_ASSERT_FALSE(bad.valid());
    bad = r;
    bad.flushed = bad.head + 1; // flushed past the head
    TEST_ASSERT_FALSE(bad.valid());
    bad = r;
    bad.begin = 3; // begin past flushed
    TEST_ASSERT_FALSE(bad.valid());
    bad = r;
    bad.magic ^= 1;
    TEST_ASSERT_FALSE(bad.valid());
    bad = r;
    bad.head = 0xFFFFFFFF; // behind begin, modulo 2^32
    TEST_ASSERT_FALSE(bad.valid());

    auto odd = fresh<6144>();
    odd.head = static_cast<uint32_t>(line_ring<6144>::modulus); // past the modulus
    TEST_ASSERT_FALSE(odd.valid());
}

TEST_CASE("line_ring rejects a ring of another size", "[persistent_log]") {
    // After a firmware update that changes the ring's size, the memory holds a valid ring of the
    // old size. Its indices are in order and span fewer bytes than either size.
    auto small = fresh<16>();
    small.append("0123456789");
    TEST_ASSERT_TRUE(small.valid());
    line_ring<32> large;
    std::memset(&large, 0xA5, sizeof large);
    std::memcpy(&large, &small, sizeof small);
    TEST_ASSERT_FALSE(large.valid());
    // Start resets a ring that isn't valid, so the old ring's bytes are never flushed.
    large.reset();
    TEST_ASSERT_TRUE(large.valid());
    TEST_ASSERT_EQUAL_size_t(0, large.unflushed());
    TEST_ASSERT_EQUAL_size_t(0, large.tail(100).size());

    // The same holds for a larger ring read as a smaller one.
    auto big = fresh<32>();
    big.append("0123456789");
    TEST_ASSERT_TRUE(big.valid());
    line_ring<16> little;
    std::memcpy(&little, &big, sizeof little);
    TEST_ASSERT_FALSE(little.valid());
    little.reset();
    TEST_ASSERT_TRUE(little.valid());
    TEST_ASSERT_EQUAL_size_t(0, little.unflushed());
}

TEST_CASE("line_ring never gives more than it holds, whatever its fields", "[persistent_log]") {
    // As after a power-on, the fields hold whatever was in memory, even when the magic is correct.
    line_ring<16> r;
    uint32_t x = 777;
    auto next = [&x] {
        x = x * 1664525 + 1013904223;
        return x;
    };
    for (int round = 0; round < 200; ++round) {
        std::memset(r.data, 'g', sizeof r.data);
        r.magic = round % 2 == 0 ? line_ring<16>::ring_magic : next();
        r.begin = next();
        r.flushed = next();
        r.head = next();
        r.dropped = next();
        r.dropped_at_flush = next();
        if (round % 4 == 0) {
            // The indices are in order, but they span more than the ring holds.
            r.begin = r.flushed = next() % 1000;
            r.head = r.flushed + 17 + next() % 1000;
        }
        TEST_ASSERT_FALSE(r.valid());
        TEST_ASSERT_TRUE(r.pending().size() <= 16);
        TEST_ASSERT_TRUE(r.unflushed() > 16 || r.pending().size() == r.unflushed());
        TEST_ASSERT_TRUE(r.tail(100).size() <= 16);
    }
}

TEST_CASE("line_ring end_line ends a partial last line", "[persistent_log]") {
    // An empty ring has no line to end.
    auto r = fresh<16>();
    r.end_line();
    TEST_ASSERT_EQUAL_UINT32(0, r.head);

    // The last line has already ended.
    r.append("one\n");
    r.end_line();
    assert_same("one\n", str(r.pending()));

    // The ring ends partway through a line, as a reset between two appends of one line leaves it.
    r.append("tw");
    r.end_line();
    assert_same("one\ntw\n", str(r.pending()));
    r.end_line();
    assert_same("one\ntw\n", str(r.pending()));

    // The ring ends partway through a line that is already flushed. The newline is still added.
    auto f = fresh<16>();
    f.append("one\nthr");
    f.mark_flushed(f.pending());
    f.end_line();
    assert_same("\n", str(f.pending()));
    assert_same("one\nthr\n", str(f.tail(100)));

    // The partial line wraps across the end of `data`.
    auto w = fresh<16>();
    w.append("0123456789abcd\n");
    w.mark_flushed(w.pending());
    w.append("xy");
    w.end_line();
    assert_same("xy\n", str(w.pending()));
    TEST_ASSERT_TRUE(w.valid());
}

TEST_CASE(
    "line_ring gives what's appended as pending until it's marked flushed",
    "[persistent_log]"
) {
    auto r = fresh<16>();
    r.append("one\n");
    r.append("two\n");
    auto p = r.pending();
    assert_same("one\ntwo\n", str(p));
    TEST_ASSERT_EQUAL_UINT32(8, p.end);

    r.append("three\n");
    r.mark_flushed(p);
    assert_same("three\n", str(r.pending()));

    // The pending bytes wrap across the end of `data`, so they are in two spans.
    r.append("four\n");
    p = r.pending();
    TEST_ASSERT_FALSE(p.second.empty());
    assert_same("three\nfour\n", str(p));
    r.mark_flushed(p);
    TEST_ASSERT_EQUAL_size_t(0, r.pending().size());
    TEST_ASSERT_EQUAL_UINT32(0, r.dropped);
    TEST_ASSERT_TRUE(r.valid());
}

TEST_CASE(
    "line_ring drops and counts the oldest unflushed bytes when it overruns",
    "[persistent_log]"
) {
    auto r = fresh<16>();
    r.append("0123456789");
    r.append("abcdefghij");
    assert_same("456789abcdefghij", str(r.pending()));
    TEST_ASSERT_EQUAL_UINT32(4, r.dropped);
    TEST_ASSERT_TRUE(r.valid());

    // Flushed bytes are overwritten without being counted as dropped.
    r.mark_flushed(r.pending());
    r.append("klmnop");
    assert_same("klmnop", str(r.pending()));
    TEST_ASSERT_EQUAL_UINT32(4, r.dropped);
}

TEST_CASE("line_ring counts the bytes lost since the last flush", "[persistent_log]") {
    auto r = fresh<16>();
    TEST_ASSERT_EQUAL_UINT32(0, r.pending().lost);
    r.append("0123456789");
    r.append("abcdefghij"); // overruns by 4
    auto p = r.pending();
    TEST_ASSERT_EQUAL_UINT32(4, p.lost);
    r.mark_flushed(p);
    TEST_ASSERT_EQUAL_UINT32(0, r.pending().lost);
    TEST_ASSERT_EQUAL_UINT32(4, r.dropped);

    // Overwriting flushed bytes isn't counted as a loss.
    r.append("klmnopqrstuvw");
    TEST_ASSERT_EQUAL_UINT32(0, r.pending().lost);
    // Losses add up until a flush. Here, an overrun is followed by text longer than the ring.
    r.append("0123456789"); // overruns by 7
    TEST_ASSERT_EQUAL_UINT32(7, r.pending().lost);
    r.append("ABCDEFGHIJKLMNOPQRST"); // 4 bytes cut off, and the 16 pending bytes released
    TEST_ASSERT_EQUAL_UINT32(7 + 4 + 16, r.pending().lost);
    r.mark_flushed(r.pending());
    TEST_ASSERT_EQUAL_UINT32(0, r.pending().lost);

    // A reset clears the losses.
    r.append("0123456789abcdefghij");
    TEST_ASSERT_TRUE(r.pending().lost > 0);
    r.reset();
    TEST_ASSERT_EQUAL_UINT32(0, r.pending().lost);
    TEST_ASSERT_TRUE(r.valid());
}

TEST_CASE(
    "line_ring counts as lost only what an overrun took past a flush's bytes",
    "[persistent_log]"
) {
    // The flush had already copied the bytes that an overrun then released, so they were flushed,
    // not lost.
    auto r = fresh<16>();
    r.append("0123456789");
    auto p = r.pending();
    r.append("abcdefghijklmn"); // releases 8 of p's 10 bytes
    r.mark_flushed(p);
    TEST_ASSERT_EQUAL_UINT32(0, r.pending().lost);
    assert_same("abcdefghijklmn", str(r.pending()));

    // Bytes released past the end of the flush were never written, so they are lost.
    auto s = fresh<16>();
    s.append("0123456789");
    auto q = s.pending();
    s.append("abcdefghij"); // releases 4 of q's bytes
    s.append("klmnopqrst"); // releases q's other 6, and 4 past it
    s.mark_flushed(q);
    TEST_ASSERT_EQUAL_UINT32(4, s.pending().lost);
    assert_same("efghijklmnopqrst", str(s.pending()));

    // A loss that happened before the flush took its bytes is reported by that flush, and isn't
    // reported again.
    auto t = fresh<16>();
    t.append("0123456789");
    t.append("abcdefghij"); // overruns by 4
    auto u = t.pending();
    TEST_ASSERT_EQUAL_UINT32(4, u.lost);
    t.append("klm"); // releases 3 of u's bytes
    t.mark_flushed(u);
    TEST_ASSERT_EQUAL_UINT32(0, t.pending().lost);
    assert_same("klm", str(t.pending()));
}

TEST_CASE("line_ring keeps the end of text longer than itself", "[persistent_log]") {
    auto r = fresh<16>();
    r.append("xyz");
    r.append("0123456789abcdefghij"); // 20 bytes
    assert_same("456789abcdefghij", str(r.pending()));
    TEST_ASSERT_EQUAL_UINT32(3 + 4, r.dropped);
    TEST_ASSERT_TRUE(r.valid());
}

TEST_CASE("line_ring mark_flushed ignores a stale or future index", "[persistent_log]") {
    auto r = fresh<16>();
    r.append("0123456789");
    auto p = r.pending();
    // The writer copies p and writes it out. While it does, appends overrun past p.end.
    r.append("abcdefghij");
    r.append("klmnopqrst");
    uint32_t flushed = r.flushed;
    TEST_ASSERT_EQUAL_UINT32(14, flushed);
    r.mark_flushed(p);
    TEST_ASSERT_EQUAL_UINT32(flushed, r.flushed);
    r.mark_flushed(ending_at(r.head + 1));
    TEST_ASSERT_EQUAL_UINT32(flushed, r.flushed);
    r.mark_flushed(ending_at(0xFFFFFFFF));
    TEST_ASSERT_EQUAL_UINT32(flushed, r.flushed);
    r.mark_flushed(r.pending());
    TEST_ASSERT_EQUAL_size_t(0, r.unflushed());
    TEST_ASSERT_TRUE(r.valid());
}

TEST_CASE("line_ring mark_flushed moves past bytes an overrun released", "[persistent_log]") {
    auto r = fresh<16>();
    r.append("0123456789");
    auto p = r.pending();
    r.append("abcdefghijklmn"); // releases 8 of p's 10 bytes
    TEST_ASSERT_EQUAL_UINT32(8, r.flushed);
    r.mark_flushed(p);
    TEST_ASSERT_EQUAL_UINT32(10, r.flushed);
    assert_same("abcdefghijklmn", str(r.pending()));
}

TEST_CASE("line_ring tail begins at the start of a line", "[persistent_log]") {
    auto r = fresh<64>();
    r.append("one\ntwo\nthree\n"); // 14 bytes
    assert_same("one\ntwo\nthree\n", str(r.tail(100)));
    assert_same("one\ntwo\nthree\n", str(r.tail(14)));
    assert_same("two\nthree\n", str(r.tail(10)));
    assert_same("three\n", str(r.tail(9)));
    assert_same("", str(r.tail(4)));
    assert_same("", str(r.tail(0)));
    // Flushed bytes are still included in the tail.
    r.mark_flushed(r.pending());
    assert_same("two\nthree\n", str(r.tail(10)));
}

TEST_CASE(
    "line_ring tail of a wrapped ring leaves out its partial first line",
    "[persistent_log]"
) {
    auto r = fresh<16>();
    r.append("aaaa\n");
    r.append("bbbb\n");
    r.append("cccc\n");
    r.append("dddd\n"); // 20 bytes, so the oldest 4 are gone
    assert_same("bbbb\ncccc\ndddd\n", str(r.tail(100)));
    assert_same("cccc\ndddd\n", str(r.tail(10)));
    // The tail wraps across the end of `data`.
    r.append("ee\n");
    assert_same("cccc\ndddd\nee\n", str(r.tail(100)));
}

TEST_CASE(
    "line_ring tail begins at an entry, past the lines that continue one",
    "[persistent_log]"
) {
    auto r = fresh<64>();
    r.append("1 one\n\ta\n\tb\n2 two\n\tc\n"); // 21 bytes
    assert_same("1 one\n\ta\n\tb\n2 two\n\tc\n", str(r.tail(21)));
    // The requested size reaches back to the start of a line that continues an entry.
    assert_same("2 two\n\tc\n", str(r.tail(15)));
    // The requested size reaches back to partway through a line, and more lines of its entry
    // follow it.
    assert_same("2 two\n\tc\n", str(r.tail(14)));
    assert_same("2 two\n\tc\n", str(r.tail(13)));
    // When the requested size holds only an entry's continuation lines, the tail is empty.
    assert_same("", str(r.tail(3)));
    assert_same("", str(r.tail(5)));

    // This ring wraps, and its oldest bytes are partway through an entry.
    auto w = fresh<16>();
    w.append("1 a\n\tb\n");
    w.append("2 c\n\td\n");
    w.append("3 e\n"); // 18 bytes, so the oldest 2 are gone
    assert_same("2 c\n\td\n3 e\n", str(w.tail(100)));
    // This ring wraps, and its oldest byte is partway through a continuation line, with another
    // continuation line after it.
    auto v = fresh<16>();
    v.append("1 a\n\tbb\n\tc\n");
    v.append("2 d\n");
    v.append("3 efg\n"); // 21 bytes, so the oldest 5 are gone
    assert_same("2 d\n3 efg\n", str(v.tail(100)));
}

TEST_CASE("line_ring indices wrap at the modulus", "[persistent_log]") {
    auto r = fresh<6144>();
    uint32_t near = static_cast<uint32_t>(line_ring<6144>::modulus - 5);
    r.begin = near;
    r.flushed = near;
    r.head = near;
    TEST_ASSERT_TRUE(r.valid());
    r.append("ab\n");
    r.append("0123456789\n");
    TEST_ASSERT_TRUE(r.valid());
    TEST_ASSERT_EQUAL_UINT32(9, r.head);
    assert_same("ab\n0123456789\n", str(r.pending()));
    assert_same("0123456789\n", str(r.tail(11)));
    // `begin` was set by hand, not by reset(), so the oldest line may be partial.
    assert_same("0123456789\n", str(r.tail(100)));
    r.mark_flushed(r.pending());
    TEST_ASSERT_EQUAL_size_t(0, r.unflushed());

    auto p2 = fresh<16>();
    p2.begin = p2.flushed = p2.head = 0xFFFFFFFC;
    p2.append("abcdefgh");
    TEST_ASSERT_TRUE(p2.valid());
    TEST_ASSERT_EQUAL_UINT32(4, p2.head);
    assert_same("abcdefgh", str(p2.pending()));
}

// The append is stopped by an exception thrown from its step hook.
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
TEST_CASE("line_ring is consistent after an append stopped at any step", "[persistent_log]") {
    // Each case gives the ring's contents, how many of those bytes are flushed, and the text to
    // append. Together, the cases reach every step, with and without dropping bytes, and across the
    // end of `data`.
    struct scenario {
        const char* before;
        size_t flush;
        const char* text;
    };
    int reached[5] = {};
    for (scenario s : {
             scenario{"one\ntwo\n", 0, "abc\n"},
             scenario{"one\ntwo\n", 8, "abcdefghijk\n"},
             scenario{"one\ntwo\nthree\n", 4, "four\nfive\n"},
             scenario{"one\ntwo\nthree\n", 0, "four\nfive\n"},
             scenario{"one\n", 0, "0123456789abcdefghij\n"},
         }) {
        for (auto at : {
                 append_step::counted_dropped,
                 append_step::released_unflushed,
                 append_step::released_oldest,
                 append_step::copied_part,
                 append_step::copied,
             }) {
            auto r = fresh<16>();
            r.append("zzzzzzzzzzzzz\n"); // so that the appends below don't start at data[0]
            r.mark_flushed(r.pending());
            r.append(std::string_view(s.before).substr(0, s.flush));
            r.mark_flushed(r.pending());
            r.append(std::string_view(s.before).substr(s.flush));
            std::string history = std::string("zzzzzzzzzzzzz\n") + s.before;
            std::string pending_before = str(r.pending());
            uint32_t dropped_before = r.dropped;

            bool stopped = false;
            try {
                r.append(s.text, [&](append_step step) {
                    if (step == at) {
                        throw stop{};
                    }
                });
            } catch (const stop&) {
                stopped = true;
            }
            if (!stopped) {
                continue; // this append has no such step
            }
            ++reached[static_cast<int>(at)];

            // Check the ring as the next boot would find it. It is valid, and it holds what it
            // held before, or the newest part of that. None of the new text appears, completely or
            // in part.
            TEST_ASSERT_TRUE(r.valid());
            std::string pending = str(r.pending());
            TEST_ASSERT_TRUE(std::string_view(pending_before).ends_with(pending));
            std::string tail = str(r.tail(16));
            TEST_ASSERT_TRUE(std::string_view(history).ends_with(tail));
            // The tail also begins at the start of a line.
            size_t from = history.size() - tail.size();
            TEST_ASSERT_TRUE(tail.empty() || from == 0 || history[from - 1] == '\n');
            // Bytes released from pending are counted as dropped.
            TEST_ASSERT_TRUE(r.dropped - dropped_before >= pending_before.size() - pending.size());

            // The ring also accepts appends again.
            r.append("next\n");
            TEST_ASSERT_TRUE(r.valid());
            TEST_ASSERT_TRUE((pending + "next\n").ends_with(str(r.pending())));
            TEST_ASSERT_TRUE(str(r.pending()).ends_with("next\n"));
            // When the stopped append had released everything, `begin` is no longer where reset()
            // put it, so the tail can't tell that "next" starts a line.
            std::string tail_after = str(r.tail(16));
            TEST_ASSERT_TRUE(
                tail_after.ends_with("next\n") || (tail.empty() && tail_after.empty())
            );
        }
    }
    for (int n : reached) {
        TEST_ASSERT_GREATER_THAN(0, n);
    }
}
#endif

namespace {

// A ring of 16 bytes that holds "zz\n", flushed, and then each text of `texts`, in turn, not
// flushed.
line_ring<16> flushed_then(const std::vector<std::string_view>& texts) {
    auto r = fresh<16>();
    r.append("zz\n");
    r.mark_flushed(r.pending());
    for (auto text : texts) {
        r.append(text);
    }
    return r;
}

// A ring of 16 bytes that holds "zz\n", flushed, and then "aaaa\nbbbb\n", marked flushed for a
// write to flash that a reset stops. The write began at index 3 and was to end at index 13. Each
// text of `during` is appended while the write is in progress.
line_ring<16> in_flight(const std::vector<std::string_view>& during = {}) {
    auto r = flushed_then({"aaaa\nbbbb\n"});
    r.mark_flushed(r.pending());
    for (auto text : during) {
        r.append(text);
    }
    return r;
}

// A ring of 16 bytes whose pending bytes wrap: "456789abcdef" at the end of `data`, then "ghij". 4
// bytes were lost before them.
line_ring<16> lossy_ring() {
    auto r = fresh<16>();
    r.append("0123456789");
    r.append("abcdefghij");
    return r;
}

// Checks that two rings hold the same state. With `more_dropped`, `actual` may count more bytes as
// dropped than `expected`, and report more of them as lost, but never fewer.
template<size_t N>
void assert_same_ring(
    const line_ring<N>& expected,
    const line_ring<N>& actual,
    bool more_dropped = false
) {
    TEST_ASSERT_TRUE(actual.valid());
    TEST_ASSERT_EQUAL_UINT32(expected.begin, actual.begin);
    TEST_ASSERT_EQUAL_UINT32(expected.flushed, actual.flushed);
    TEST_ASSERT_EQUAL_UINT32(expected.head, actual.head);
    if (more_dropped) {
        TEST_ASSERT_TRUE(actual.dropped >= expected.dropped);
        TEST_ASSERT_TRUE(actual.pending().lost >= expected.pending().lost);
    } else {
        TEST_ASSERT_EQUAL_UINT32(expected.dropped, actual.dropped);
        TEST_ASSERT_EQUAL_UINT32(expected.dropped_at_flush, actual.dropped_at_flush);
    }
    assert_same(str(expected.pending()), str(actual.pending()));
}

} // namespace

TEST_CASE(
    "line_ring rewind_flushed marks the bytes that didn't reach flash again",
    "[persistent_log]"
) {
    // `to` at the start of a line.
    auto r = in_flight({"cc\n"});
    r.rewind_flushed(3, 8, 13);
    TEST_ASSERT_TRUE(r.valid());
    TEST_ASSERT_EQUAL_UINT32(8, r.flushed);
    assert_same("bbbb\ncc\n", str(r.pending()));
    TEST_ASSERT_EQUAL_UINT32(0, r.pending().lost);
    TEST_ASSERT_EQUAL_UINT32(0, r.dropped);
    // A second call leaves the ring as it is.
    r.rewind_flushed(3, 8, 13);
    TEST_ASSERT_EQUAL_UINT32(8, r.flushed);

    // `to` in the middle of a line goes back to the start of that line.
    r = in_flight();
    r.rewind_flushed(3, 10, 13);
    TEST_ASSERT_EQUAL_UINT32(8, r.flushed);
    assert_same("bbbb\n", str(r.pending()));
    r = in_flight();
    r.rewind_flushed(3, 4, 13);
    TEST_ASSERT_EQUAL_UINT32(3, r.flushed);

    // Nothing reached flash.
    r = in_flight();
    r.rewind_flushed(3, 3, 13);
    TEST_ASSERT_EQUAL_UINT32(3, r.flushed);
    assert_same("aaaa\nbbbb\n", str(r.pending()));
    TEST_ASSERT_EQUAL_UINT32(0, r.dropped);

    // `to` in a line that starts with a tab goes back to the start of its entry.
    r = flushed_then({"aa\n\tbbb\n\tc\n"});
    r.mark_flushed(r.pending());
    r.rewind_flushed(3, 8, 14);
    TEST_ASSERT_EQUAL_UINT32(3, r.flushed);
    assert_same("aa\n\tbbb\n\tc\n", str(r.pending()));
    r.mark_flushed(r.pending());
    r.rewind_flushed(3, 11, 14);
    TEST_ASSERT_EQUAL_UINT32(3, r.flushed);
    r.mark_flushed(r.pending());
    r.rewind_flushed(3, 6, 14);
    TEST_ASSERT_EQUAL_UINT32(3, r.flushed);
    TEST_ASSERT_EQUAL_UINT32(0, r.dropped);
}

TEST_CASE(
    "line_ring rewind_flushed stops at begin and counts what it can't mark",
    "[persistent_log]"
) {
    // An append during the write moved `begin` to 5, inside "aaaa\n". The byte at index 4, which
    // didn't reach flash, is gone.
    auto r = in_flight({"ccccccc\n"});
    TEST_ASSERT_EQUAL_UINT32(5, r.begin);
    r.rewind_flushed(3, 4, 13);
    TEST_ASSERT_TRUE(r.valid());
    TEST_ASSERT_EQUAL_UINT32(5, r.flushed);
    TEST_ASSERT_EQUAL_UINT32(1, r.dropped);
    TEST_ASSERT_EQUAL_UINT32(1, r.pending().lost);
    assert_same("aa\nbbbb\nccccccc\n", str(r.pending()));

    // `to` is after `begin`, but the start of its line is before `begin`. Only `start` is known to
    // begin a line, so the bytes from `start` to `begin` are counted.
    r = in_flight({"ccccccc\n"});
    r.rewind_flushed(3, 6, 13);
    TEST_ASSERT_EQUAL_UINT32(5, r.flushed);
    TEST_ASSERT_EQUAL_UINT32(2, r.dropped);

    // The start of the line is after `begin`, so nothing is lost.
    r = in_flight({"ccccccc\n"});
    r.rewind_flushed(3, 9, 13);
    TEST_ASSERT_EQUAL_UINT32(8, r.flushed);
    TEST_ASSERT_EQUAL_UINT32(0, r.dropped);

    // The appends also dropped unflushed bytes after the write's end, and counted them. Only the
    // bytes of the write from `to` on are counted now. `flushed` is already at `begin`.
    r = in_flight({"cc\n", "0123456789abcd\n"});
    TEST_ASSERT_EQUAL_UINT32(2, r.dropped);
    TEST_ASSERT_EQUAL_UINT32(15, r.begin);
    TEST_ASSERT_EQUAL_UINT32(15, r.flushed);
    r.rewind_flushed(3, 8, 13);
    TEST_ASSERT_TRUE(r.valid());
    TEST_ASSERT_EQUAL_UINT32(15, r.flushed);
    TEST_ASSERT_EQUAL_UINT32(7, r.dropped);
    TEST_ASSERT_EQUAL_UINT32(7, r.pending().lost);
}

TEST_CASE(
    "line_ring rewind_flushed changes nothing at flushed or for indices out of order",
    "[persistent_log]"
) {
    // Everything reached flash.
    auto r = in_flight();
    r.rewind_flushed(3, 13, 13);
    TEST_ASSERT_EQUAL_UINT32(13, r.flushed);
    // The bytes were never marked flushed, as when a reset comes before mark_flushed().
    r = fresh<16>();
    r.append("aaaa\nbbbb\n");
    r.rewind_flushed(0, 0, 10);
    TEST_ASSERT_EQUAL_UINT32(0, r.flushed);
    // `start` after `to`, `to` after `end`, and `to` past the head.
    r = in_flight();
    r.rewind_flushed(8, 4, 13);
    TEST_ASSERT_EQUAL_UINT32(13, r.flushed);
    r.rewind_flushed(3, 10, 8);
    TEST_ASSERT_EQUAL_UINT32(13, r.flushed);
    r.rewind_flushed(3, r.head + 1, 13);
    TEST_ASSERT_EQUAL_UINT32(13, r.flushed);
    TEST_ASSERT_EQUAL_UINT32(0, r.dropped);
    TEST_ASSERT_TRUE(r.valid());
}

// The call is stopped by an exception thrown from its step hook.
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
TEST_CASE("line_ring rewind_flushed is consistent after a stop at any step", "[persistent_log]") {
    // Each case gives what was appended during the write, and where the write stopped. Together,
    // the cases reach every step.
    struct scenario {
        std::vector<std::string_view> during;
        uint32_t to;
    };
    int reached[2] = {};
    for (const scenario& s : {
             scenario{{}, 10},
             scenario{{"ccccccc\n"}, 4},
             scenario{{"ccccccc\n"}, 6},
             scenario{{"cc\n", "0123456789abcd\n"}, 8},
         }) {
        auto done = in_flight(s.during);
        done.rewind_flushed(3, s.to, 13);
        for (auto at : {rewind_step::counted_dropped, rewind_step::moved_flushed}) {
            auto r = in_flight(s.during);
            bool stopped = false;
            try {
                r.rewind_flushed(3, s.to, 13, [&](rewind_step step) {
                    if (step == at) {
                        throw stop{};
                    }
                });
            } catch (const stop&) {
                stopped = true;
            }
            if (!stopped) {
                continue; // this call has no such step
            }
            ++reached[static_cast<int>(at)];

            // The next boot finds the ring valid, and calls again. The two calls leave the ring as
            // one call does, except that they may count the lost bytes twice. They never count
            // fewer.
            TEST_ASSERT_TRUE(r.valid());
            r.rewind_flushed(3, s.to, 13);
            assert_same_ring(done, r, true);
        }
        // A call after a call that completed leaves `flushed` where it is.
        auto again = done;
        again.rewind_flushed(3, s.to, 13);
        TEST_ASSERT_EQUAL_UINT32(done.flushed, again.flushed);
        TEST_ASSERT_TRUE(again.dropped >= done.dropped);
    }
    for (int n : reached) {
        TEST_ASSERT_GREATER_THAN(0, n);
    }
}
#endif

namespace {

// Takes the pending bytes of a copy of `start`, appends each text of `during`, and marks the bytes
// flushed in two parts: the first `n` bytes, then the rest. Checks that this leaves the ring as one
// mark_flushed() of all the bytes does.
void assert_split_marks_all(
    const line_ring<16>& start,
    size_t n,
    const std::vector<std::string_view>& during = {}
) {
    auto whole = start;
    const auto p = whole.pending();
    for (auto text : during) {
        whole.append(text);
    }
    whole.mark_flushed(p);

    auto split = start;
    auto q = split.pending();
    for (auto text : during) {
        split.append(text);
    }
    const auto front = line_ring<16>::split_front(q, n);
    split.mark_flushed(front);
    split.mark_flushed(q);
    assert_same_ring(whole, split);
}

} // namespace

TEST_CASE("line_ring split_front splits the first bytes off pending bytes", "[persistent_log]") {
    // The pending bytes wrap: "456789abcdef" at the end of `data`, then "ghij". 4 bytes were lost
    // before them.
    auto r = lossy_ring();
    const auto all = r.pending();
    TEST_ASSERT_EQUAL_size_t(12, all.first.size());
    TEST_ASSERT_EQUAL_UINT32(4, all.lost);
    TEST_ASSERT_EQUAL_UINT32(20, all.end);

    // Within the first run.
    auto p = all;
    auto front = line_ring<16>::split_front(p, 3);
    assert_same("456", str(front));
    TEST_ASSERT_EQUAL_UINT32(7, front.end);
    TEST_ASSERT_EQUAL_UINT32(4, front.lost);
    assert_same("789abcdefghij", str(p));
    TEST_ASSERT_EQUAL_UINT32(20, p.end);
    TEST_ASSERT_EQUAL_UINT32(0, p.lost);

    // At the end of the first run. The rest is then the first run of p.
    p = all;
    front = line_ring<16>::split_front(p, 12);
    assert_same("456789abcdef", str(front));
    TEST_ASSERT_TRUE(front.second.empty());
    TEST_ASSERT_EQUAL_UINT32(16, front.end);
    assert_same("ghij", str(p));
    TEST_ASSERT_EQUAL_size_t(4, p.first.size());
    TEST_ASSERT_TRUE(p.second.empty());
    TEST_ASSERT_EQUAL_UINT32(0, p.lost);

    // Across the wrap.
    p = all;
    front = line_ring<16>::split_front(p, 14);
    assert_same("456789abcdefgh", str(front));
    TEST_ASSERT_EQUAL_UINT32(18, front.end);
    TEST_ASSERT_EQUAL_UINT32(4, front.lost);
    assert_same("ij", str(p));
    TEST_ASSERT_EQUAL_size_t(2, p.first.size());
    TEST_ASSERT_TRUE(p.second.empty());
    TEST_ASSERT_EQUAL_UINT32(20, p.end);

    // No bytes. The first part still reports the loss.
    p = all;
    front = line_ring<16>::split_front(p, 0);
    TEST_ASSERT_EQUAL_size_t(0, front.size());
    TEST_ASSERT_EQUAL_UINT32(4, front.end);
    TEST_ASSERT_EQUAL_UINT32(4, front.lost);
    assert_same(str(all), str(p));
    TEST_ASSERT_EQUAL_UINT32(20, p.end);
    TEST_ASSERT_EQUAL_UINT32(0, p.lost);

    // A number larger than the size of p is taken as that size.
    for (size_t n : {size_t{16}, size_t{17}, size_t{1000}}) {
        p = all;
        front = line_ring<16>::split_front(p, n);
        assert_same(str(all), str(front));
        TEST_ASSERT_EQUAL_UINT32(20, front.end);
        TEST_ASSERT_EQUAL_UINT32(4, front.lost);
        TEST_ASSERT_EQUAL_size_t(0, p.size());
        TEST_ASSERT_EQUAL_UINT32(20, p.end);
        TEST_ASSERT_EQUAL_UINT32(0, p.lost);
    }
}

TEST_CASE(
    "line_ring marking the parts of a split in turn marks what one mark_flushed marks",
    "[persistent_log]"
) {
    // Pending bytes that wrap and report a loss, split at each point.
    auto lossy = lossy_ring();
    for (size_t n = 0; n <= 17; ++n) {
        assert_split_marks_all(lossy, n);
    }

    // Appends after pending() release some of the bytes, all of them, or all of them and more.
    auto plain = fresh<16>();
    plain.append("0123456789");
    for (size_t n : {size_t{0}, size_t{3}, size_t{8}, size_t{9}, size_t{10}}) {
        assert_split_marks_all(plain, n, {"abcdefghijklmn"});
        assert_split_marks_all(plain, n, {"abcdefghij", "klmnopqrst"});
    }
    // As above, when the pending bytes report a loss.
    for (size_t n : {size_t{0}, size_t{2}, size_t{5}, size_t{16}}) {
        assert_split_marks_all(lossy, n, {"klm"});
        assert_split_marks_all(lossy, n, {"klmnopqrstuvwxyz"});
    }

    // Appends between the two marks, as during a flush. The loss and the bytes of p are marked
    // as told. Only the bytes that the appends released past the end of p are lost.
    auto r = lossy;
    auto p = r.pending();
    r.mark_flushed(line_ring<16>::split_front(p, 5));
    TEST_ASSERT_EQUAL_UINT32(0, r.pending().lost);
    r.append("klmnopqrst"); // releases 5 bytes of p
    r.mark_flushed(p);
    TEST_ASSERT_TRUE(r.valid());
    TEST_ASSERT_EQUAL_UINT32(20, r.flushed);
    TEST_ASSERT_EQUAL_UINT32(0, r.pending().lost);
    assert_same("klmnopqrst", str(r.pending()));
    r = lossy;
    p = r.pending();
    r.mark_flushed(line_ring<16>::split_front(p, 5));
    r.append("klmnopqrstuvwxyz"); // releases the other 11 bytes of p
    r.append("AB");               // releases 2 bytes past p
    r.mark_flushed(p);
    TEST_ASSERT_TRUE(r.valid());
    TEST_ASSERT_EQUAL_UINT32(2, r.pending().lost);
    assert_same("mnopqrstuvwxyzAB", str(r.pending()));
}

TEST_CASE(
    "line_ring drop_unwritten counts the bytes of a write that are behind flushed",
    "[persistent_log]"
) {
    // The write's bytes are all behind `flushed`, so all of them are counted.
    auto r = in_flight({"cc\n"});
    r.drop_unwritten(3, 13);
    TEST_ASSERT_TRUE(r.valid());
    TEST_ASSERT_EQUAL_UINT32(13, r.flushed);
    TEST_ASSERT_EQUAL_UINT32(10, r.dropped);
    TEST_ASSERT_EQUAL_UINT32(10, r.pending().lost);
    assert_same("cc\n", str(r.pending()));
    // A flush then reports the loss once.
    r.mark_flushed(r.pending());
    TEST_ASSERT_EQUAL_UINT32(0, r.pending().lost);

    // Only the bytes up to `flushed` are counted.
    r = flushed_then({"aaaa\n"});
    r.mark_flushed(r.pending());
    r.append("bbbb\n");
    r.drop_unwritten(3, 13);
    TEST_ASSERT_EQUAL_UINT32(8, r.flushed);
    TEST_ASSERT_EQUAL_UINT32(5, r.dropped);
    assert_same("bbbb\n", str(r.pending()));

    // Appends during the write dropped unflushed bytes after its end, and counted them. Only the
    // bytes of the write, up to `end`, are counted now.
    r = in_flight({"cc\n", "0123456789abcd\n"});
    TEST_ASSERT_EQUAL_UINT32(2, r.dropped);
    TEST_ASSERT_EQUAL_UINT32(15, r.flushed);
    r.drop_unwritten(3, 13);
    TEST_ASSERT_TRUE(r.valid());
    TEST_ASSERT_EQUAL_UINT32(15, r.flushed);
    TEST_ASSERT_EQUAL_UINT32(12, r.dropped);
    TEST_ASSERT_EQUAL_UINT32(12, r.pending().lost);
}

TEST_CASE(
    "line_ring drop_unwritten counts nothing for bytes not flushed or for bad indices",
    "[persistent_log]"
) {
    // The bytes were never marked flushed, as when a reset comes between the arm of the flush
    // record and mark_flushed(). They are flushed again, so nothing is lost.
    auto r = flushed_then({"aaaa\nbbbb\n"});
    r.drop_unwritten(3, 13);
    TEST_ASSERT_EQUAL_UINT32(3, r.flushed);
    TEST_ASSERT_EQUAL_UINT32(0, r.dropped);
    // `start` after `flushed`.
    r.drop_unwritten(8, 13);
    TEST_ASSERT_EQUAL_UINT32(0, r.dropped);
    assert_same("aaaa\nbbbb\n", str(r.pending()));

    // `start` after `end`, and a write that reached its end.
    r = in_flight();
    r.drop_unwritten(8, 3);
    TEST_ASSERT_EQUAL_UINT32(0, r.dropped);
    r.drop_unwritten(13, 13);
    TEST_ASSERT_EQUAL_UINT32(0, r.dropped);
    TEST_ASSERT_TRUE(r.valid());

    // Indices at or past the modulus.
    auto big = fresh<6144>();
    big.append("aaaa\nbbbb\n");
    big.mark_flushed(big.pending());
    const auto out = static_cast<uint32_t>(line_ring<6144>::modulus);
    big.drop_unwritten(out, 10);
    big.drop_unwritten(0, out);
    big.drop_unwritten(0xFFFFFFFF, 0xFFFFFFFF);
    TEST_ASSERT_EQUAL_UINT32(0, big.dropped);
    TEST_ASSERT_TRUE(big.valid());
    big.drop_unwritten(0, 10);
    TEST_ASSERT_EQUAL_UINT32(10, big.dropped);
}

TEST_CASE(
    "line_ring pending begins at a line only when the byte before it is a newline in the ring",
    "[persistent_log]"
) {
    // After a reset, no byte is before the pending bytes.
    auto r = fresh<16>();
    r.append("aa\n");
    TEST_ASSERT_FALSE(r.pending().at_line);
    // The flushed bytes end with a newline.
    r.mark_flushed(r.pending());
    r.append("bb\n");
    TEST_ASSERT_TRUE(r.pending().at_line);
    // The flushed bytes end in the middle of a line.
    r = fresh<16>();
    r.append("aa");
    r.mark_flushed(r.pending());
    r.append("bb\n");
    TEST_ASSERT_FALSE(r.pending().at_line);

    // Appends overwrite flushed bytes, but the newline before the pending bytes is still in the
    // ring.
    r = fresh<16>();
    r.append("aaaa\n");
    r.mark_flushed(r.pending());
    r.append("bbbbbbbbbbbbb\n");
    TEST_ASSERT_EQUAL_UINT32(3, r.begin);
    TEST_ASSERT_TRUE(r.pending().at_line);
    // An append drops a pending byte, so the byte before the pending bytes is gone.
    r.append("cc\n");
    TEST_ASSERT_EQUAL_UINT32(r.begin, r.flushed);
    TEST_ASSERT_EQUAL_UINT32(1, r.pending().lost);
    TEST_ASSERT_FALSE(r.pending().at_line);

    // drop_unwritten leaves `flushed` where it is, after the newline that ends the write. The
    // next pending bytes report the loss, and begin at a line.
    r = in_flight({"cc\n"});
    r.drop_unwritten(3, 13);
    TEST_ASSERT_EQUAL_UINT32(10, r.pending().lost);
    TEST_ASSERT_TRUE(r.pending().at_line);
    // When appends during the write dropped bytes after its end, the byte before `flushed` is
    // gone.
    r = in_flight({"cc\n", "0123456789abcd\n"});
    r.drop_unwritten(3, 13);
    TEST_ASSERT_FALSE(r.pending().at_line);
}

TEST_CASE("line_ring split_front gives each part whether it begins at a line", "[persistent_log]") {
    auto r = flushed_then({"aa\nbbb\n"});
    const auto all = r.pending();
    TEST_ASSERT_TRUE(all.at_line);

    // The first part begins where p began. The rest begins at a line when the first part ends
    // with a newline.
    auto p = all;
    auto front = line_ring<16>::split_front(p, 3);
    TEST_ASSERT_TRUE(front.at_line);
    TEST_ASSERT_TRUE(p.at_line);
    p = all;
    front = line_ring<16>::split_front(p, 2);
    TEST_ASSERT_TRUE(front.at_line);
    TEST_ASSERT_FALSE(p.at_line);
    // With no bytes split off, the rest begins where p began.
    p = all;
    front = line_ring<16>::split_front(p, 0);
    TEST_ASSERT_TRUE(front.at_line);
    TEST_ASSERT_TRUE(p.at_line);
    // Pending bytes that begin in the middle of a line.
    auto lossy = lossy_ring();
    p = lossy.pending();
    TEST_ASSERT_FALSE(p.at_line);
    front = line_ring<16>::split_front(p, 3);
    TEST_ASSERT_FALSE(front.at_line);
    TEST_ASSERT_FALSE(p.at_line);

    // The first part ends in the second run, after the wrap.
    r = flushed_then({"0123456789ab\n", "c\n"});
    const auto wrapped = r.pending();
    TEST_ASSERT_FALSE(wrapped.second.empty());
    TEST_ASSERT_TRUE(wrapped.at_line);
    p = wrapped;
    front = line_ring<16>::split_front(p, 15);
    TEST_ASSERT_FALSE(front.second.empty());
    TEST_ASSERT_TRUE(p.at_line);
    p = wrapped;
    front = line_ring<16>::split_front(p, 14);
    TEST_ASSERT_FALSE(p.at_line);
    p = wrapped;
    front = line_ring<16>::split_front(p, 13);
    TEST_ASSERT_TRUE(front.second.empty());
    TEST_ASSERT_TRUE(p.at_line);
}
