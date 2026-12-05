// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @file line_ring.hpp
 * @brief A ring of log text in memory, which stays readable after a reset at any instant.
 *
 * @defgroup idfxx_persistent_log_line_ring Line ring
 * @brief Holds the log lines that are waiting to be written to flash, and the newest lines, which
 *        give a fault its context.
 *
 * A @ref idfxx::persistent_log::line_ring is a plain struct, so that it can live in memory that
 * survives deep sleep and the reset after a panic (`RTC_NOINIT_ATTR`). There it starts with
 * whatever the memory held. Text is appended at the ring's head. A writer takes the text that
 * hasn't been flushed yet, and marks it flushed once it is in flash. When the waiting text grows
 * larger than the ring, the oldest text is dropped and counted. The ring then tells the next flush
 * how many bytes were lost.
 *
 * A reset can come between any two stores of an append, and the ring must read back consistently
 * after the reset. The indices that release old bytes move before the new bytes are copied over the
 * old ones. The head moves only after the copy. Bytes beyond the head are never trusted.
 *
 * @code
 * RTC_NOINIT_ATTR idfxx::persistent_log::line_ring<6144> ring;
 *
 * if (!ring.valid()) {
 *     ring.reset();
 * }
 * ring.append("12.345 +1234 - wake reason=timer\n");
 *
 * auto p = ring.pending();
 * // write p.first and p.second to flash (noting p.lost, if any were dropped), then:
 * ring.mark_flushed(p);
 * @endcode
 * @{
 */

#include "log_line.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <type_traits>

namespace idfxx::persistent_log {

/**
 * @brief The steps of @ref line_ring::append. A reset may come at any of these steps.
 */
enum class append_step {
    /// The bytes about to be lost are counted in `dropped`.
    counted_dropped,
    /// `flushed` has moved past the unflushed bytes that the new bytes will overwrite.
    released_unflushed,
    /// `begin` has moved past the bytes that the new bytes will overwrite.
    released_oldest,
    /// The new bytes up to the end of `data` are copied.
    copied_part,
    /// All the new bytes are copied. The head hasn't moved yet.
    copied,
};

/**
 * @brief The steps of @ref line_ring::rewind_flushed. A reset may come at any of these steps.
 */
enum class rewind_step {
    /// The bytes that appends overwrote before they reached flash are counted in `dropped`.
    counted_dropped,
    /// `flushed` has moved back.
    moved_flushed,
};

/**
 * @brief Up to two runs of bytes, in order, that together make a range of the ring.
 */
struct ring_bytes {
    /// The first run.
    std::span<const char> first;
    /// The run after the first, from the start of `data`. It is empty when the range doesn't
    /// wrap.
    std::span<const char> second;

    /** @brief Returns the number of bytes in both runs. */
    [[nodiscard]] size_t size() const noexcept { return first.size() + second.size(); }
};

/**
 * @brief The bytes not yet flushed, and how many bytes were lost before them, as returned by
 *        @ref line_ring::pending.
 *
 * Pass it to @ref line_ring::mark_flushed once the bytes are flushed.
 */
struct pending_bytes : ring_bytes {
    /// The head at the time of the @ref line_ring::pending call. The bytes end there.
    uint32_t end = 0;
    /// The number of bytes lost before they were flushed, since the last
    /// @ref line_ring::mark_flushed (or @ref line_ring::reset). When it is not 0, the bytes may
    /// begin in the middle of a line, unless `at_line` is true.
    uint32_t lost = 0;
    /// True when the bytes begin at the start of a line. That is known only when the byte before
    /// them is still in the ring, and is a newline.
    bool at_line = false;
};

/**
 * @brief A ring of @p N bytes of log text, with the indices of its oldest, unflushed and newest
 *        bytes.
 *
 * The indices count bytes appended since @ref reset, modulo the largest multiple of @p N that
 * fits in 32 bits, so that a byte's place in `data` is its index modulo @p N. The ring allocates no
 * memory and has no lock. Callers that append from several tasks serialize the calls themselves.
 *
 * @tparam N The size of the ring in bytes.
 */
template<size_t N>
struct line_ring {
    static_assert(N > 0 && N <= 0x40000000, "the ring must be between 1 byte and 1 GiB");

    /// What `magic` holds once the ring has been reset. It is "MLR2" with @p N XORed in, so that
    /// rings of different sizes have different magics.
    static constexpr uint32_t ring_magic = 0x32524C4D ^ static_cast<uint32_t>(N);

    /// The modulus of the indices.
    static constexpr uint64_t modulus = (uint64_t{1} << 32) / N * N;

    /** @brief Returns the index @p by bytes after @p index. @p by is at most `modulus`. */
    [[nodiscard]] static uint32_t advance(uint32_t index, uint32_t by) noexcept {
        return static_cast<uint32_t>((uint64_t{index} + by) % modulus);
    }

    /** @brief Returns the index @p by bytes before @p index. @p by is at most `modulus`. */
    [[nodiscard]] static uint32_t back(uint32_t index, uint32_t by) noexcept {
        return static_cast<uint32_t>((uint64_t{index} + modulus - by) % modulus);
    }

    /** @brief Returns the number of bytes from @p from to @p to. */
    [[nodiscard]] static uint32_t distance(uint32_t from, uint32_t to) noexcept {
        return static_cast<uint32_t>((uint64_t{to} + modulus - from) % modulus);
    }

    /// @ref ring_magic once the ring has been reset. After a power-on, it may hold any other
    /// value.
    uint32_t magic;
    /// The index of the oldest byte that can be trusted.
    uint32_t begin;
    /// The index of the oldest byte not yet flushed.
    uint32_t flushed;
    /// The index one past the newest byte.
    uint32_t head;
    /// The number of bytes lost before they were flushed, since the last reset.
    uint32_t dropped;
    /// The part of `dropped` that the last @ref mark_flushed (or @ref reset) accounted for.
    /// `dropped` minus this value is the number of lost bytes that no flush has been told about.
    /// Any value is consistent with the indices, so @ref valid can't check it.
    uint32_t dropped_at_flush;
    /// The bytes, each at its index modulo @p N.
    char data[N];

    /**
     * @brief Returns true when the ring holds a state that an append or a reset could have left.
     *
     * After a power-on, the memory is random. After a firmware update that changes the ring's
     * size, the memory may hold a ring of the old size. The magic must match, and the indices must
     * be in order (`begin`, then `flushed`, then `head`) and span at most @p N bytes. The magic
     * depends on @p N, so a ring of another size is not valid.
     */
    [[nodiscard]] bool valid() const noexcept {
        if (magic != ring_magic || begin >= modulus || flushed >= modulus || head >= modulus) {
            return false;
        }
        uint32_t span = distance(begin, head);
        return span <= N && distance(begin, flushed) <= span;
    }

    /** @brief Empties the ring and marks it valid. */
    void reset() noexcept {
        // A reset in the middle of this leaves the magic wrong, so the next boot resets the ring
        // again.
        magic = 0;
        _fence();
        begin = 0;
        flushed = 0;
        head = 0;
        dropped = 0;
        dropped_at_flush = 0;
        _fence();
        magic = ring_magic;
    }

    /**
     * @brief Appends text.
     *
     * If the bytes not yet flushed and the new ones together exceed @p N, the oldest unflushed
     * bytes are dropped and counted in `dropped`. When the text is longer than @p N, only its last
     * @p N bytes are appended, and the rest are counted as dropped.
     *
     * @param text The bytes to append.
     */
    void append(std::string_view text) noexcept {
        append(text, [](append_step) noexcept {});
    }

    /**
     * @brief Appends text, calling @p checkpoint after each step.
     *
     * This is for tests. A checkpoint that throws stops the append at that step, as a reset would.
     *
     * @param text       The bytes to append.
     * @param checkpoint Called with each @ref append_step as it completes.
     */
    template<typename Checkpoint>
    void append(std::string_view text, Checkpoint&& checkpoint) {
        size_t lost = 0;
        if (text.size() > N) {
            lost = text.size() - N;
            text.remove_prefix(lost);
        }
        uint32_t len = static_cast<uint32_t>(text.size());

        // Release the bytes that the new bytes will overwrite, before overwriting them. `flushed`
        // moves before `begin`, so that `begin` is never past `flushed`.
        uint32_t waiting = distance(flushed, head);
        uint32_t over = waiting + len > N ? waiting + len - static_cast<uint32_t>(N) : 0;
        if (lost + over > 0) {
            // The loss is counted first, so if a reset comes before `flushed` moves, too many lost
            // bytes are counted, but no loss is hidden.
            dropped += static_cast<uint32_t>(lost + over);
            _fence();
            checkpoint(append_step::counted_dropped);
        }
        if (over > 0) {
            flushed = advance(flushed, over);
            _fence();
            checkpoint(append_step::released_unflushed);
        }
        uint32_t held = distance(begin, head);
        if (held + len > N) {
            begin = advance(begin, held + len - static_cast<uint32_t>(N));
            _fence();
            checkpoint(append_step::released_oldest);
        }

        size_t at = head % N;
        size_t first = len < N - at ? len : N - at;
        std::memcpy(data + at, text.data(), first);
        _fence();
        checkpoint(append_step::copied_part);
        std::memcpy(data, text.data() + first, len - first);
        _fence();
        checkpoint(append_step::copied);

        head = advance(head, len);
    }

    /**
     * @brief Ends the last line, if it was cut short.
     *
     * A reset can come between the appends that make up a line. The ring's last byte is then in
     * the middle of that line, and the next line appended would continue it. If the ring holds any
     * bytes, and the last byte written (flushed or not) isn't `'\n'`, this appends a `'\n'`. Call
     * it at startup after @ref valid (or @ref reset), before appending the first new line.
     *
     * @code
     * if (!ring.valid()) {
     *     ring.reset();
     * }
     * ring.end_line();
     * @endcode
     */
    void end_line() noexcept {
        if (head != begin && data[back(head, 1) % N] != '\n') {
            append("\n");
        }
    }

    /** @brief Returns the number of bytes not yet flushed. */
    [[nodiscard]] size_t unflushed() const noexcept { return distance(flushed, head); }

    /**
     * @brief Returns the bytes not yet flushed, oldest first.
     *
     * It never returns more than @p N bytes, even from a ring that isn't @ref valid. The spans
     * point into `data`, and an append that drops unflushed bytes overwrites them. Copy the bytes
     * out under the same lock as the appends, before writing them anywhere slow.
     */
    [[nodiscard]] pending_bytes pending() const noexcept {
        pending_bytes p;
        static_cast<ring_bytes&>(p) = _range(flushed, distance(flushed, head));
        p.end = head;
        p.lost = dropped - dropped_at_flush;
        p.at_line = flushed != begin && data[back(flushed, 1) % N] == '\n';
        return p;
    }

    /**
     * @brief Marks the bytes that @ref pending returned as flushed, and marks the loss that it
     *        reported as told.
     *
     * The ring then starts counting losses again. The next @ref pending reports in `lost` only the
     * bytes that were lost after @ref pending returned @p p and that @p p didn't hold. Appends may
     * drop bytes of @p p after @ref pending returns it. Those bytes were copied out with @p p, so
     * they aren't lost.
     *
     * A reset between the two stores of this call leaves the bytes unmarked, so they are flushed
     * again. A reset before the call has the same effect. Either way, the reset never hides a loss.
     * A reset after the call, while the bytes are written, leaves them marked. They are still in
     * the ring, and @ref rewind_flushed marks the bytes that didn't reach flash as not flushed
     * again.
     *
     * @param p The value that an earlier @ref pending returned, with no @ref reset since. If
     *          appends have since dropped bytes past its end, `flushed` is already further on, and
     *          it stays there.
     */
    void mark_flushed(const pending_bytes& p) noexcept {
        uint32_t upto = p.end;
        bool moves = upto < modulus && distance(flushed, upto) <= distance(flushed, head);
        // The bytes of p that appends have released since p was returned. That is all of them if
        // `flushed` is past p's end, and otherwise the bytes up to `flushed`.
        uint32_t taken = static_cast<uint32_t>(p.size());
        if (moves) {
            taken = distance(back(upto, taken), flushed);
        }
        // Mark as told the loss that p reported, and the bytes of p dropped since. Never mark more
        // than the drops not yet told.
        uint64_t told = uint64_t{p.lost} + taken;
        uint32_t untold = dropped - dropped_at_flush;
        dropped_at_flush += told < untold ? static_cast<uint32_t>(told) : untold;
        _fence();
        if (moves) {
            flushed = upto;
        }
    }

    /**
     * @brief Splits the first @p n bytes off bytes that @ref pending returned.
     *
     * It returns the first @p n bytes of @p p, with the loss that @p p reports. @p p keeps the
     * bytes after them, and reports no loss. Its `at_line` then says whether the first part ends
     * with a newline. Pass the first part to @ref mark_flushed before the
     * rest is written, and pass @p p after that. The two calls together mark what one call with
     * the whole of @p p marks.
     *
     * @param p The value that an earlier @ref pending returned. It keeps the bytes after the first
     *          @p n.
     * @param n The number of bytes to split off. A value larger than the size of @p p is taken as
     *          that size.
     */
    [[nodiscard]] static pending_bytes split_front(pending_bytes& p, size_t n) noexcept {
        const size_t size = p.size();
        n = n < size ? n : size;
        const size_t in_first = n < p.first.size() ? n : p.first.size();
        pending_bytes front;
        front.first = p.first.first(in_first);
        front.second = p.second.first(n - in_first);
        front.end = back(p.end, static_cast<uint32_t>(size - n));
        front.lost = p.lost;
        front.at_line = p.at_line;
        if (n > 0) {
            p.at_line = (front.second.empty() ? front.first.back() : front.second.back()) == '\n';
        }
        p.first = p.first.subspan(in_first);
        p.second = p.second.subspan(n - in_first);
        if (p.first.empty()) {
            p.first = p.second;
            p.second = {};
        }
        p.lost = 0;
        return front;
    }

    /**
     * @brief Marks as not flushed the bytes of a write to flash that a reset stopped.
     *
     * A flush marks bytes as flushed before it writes them. If a reset comes during the write,
     * the bytes that didn't reach flash are still in the ring, before `flushed`. This moves
     * `flushed` back to the first of them, so that the next @ref pending returns them again. Call
     * it at startup, after @ref valid (or @ref reset), before the bytes are flushed again.
     *
     * When @p to is in the middle of an entry, `flushed` moves back to the start of that entry, so
     * that the entry is flushed again whole. An entry starts at a line that doesn't start with a
     * tab (see @ref idfxx_persistent_log_line). The entry's first part is then in flash twice.
     * Appends during the write may have overwritten bytes that didn't reach flash. In that case,
     * `flushed` moves back only to `begin`, and the overwritten bytes are counted in `dropped`.
     * The next @ref pending then reports them as lost, and the bytes may begin in the middle of an
     * entry. When `begin` has passed the start of the entry that @p to is in, that start is not
     * known. The bytes from @p start up to `begin` are then counted as lost. That count is too
     * high, but it never hides a loss. When @p to is at or past `flushed`, nothing changes.
     *
     * A reset at any step leaves the ring valid. A second call with the same arguments leaves
     * `flushed` where the first call put it. When the call counted overwritten bytes, a second
     * call counts them again, so a reset before the caller notes that the call is done can count
     * them twice. It never hides them.
     *
     * @param start The index of the first byte that the write began with. It begins an entry.
     * @param to    The index of the first byte that didn't reach flash.
     * @param end   The index one past the last byte that the write was to write.
     */
    void rewind_flushed(uint32_t start, uint32_t to, uint32_t end) noexcept {
        rewind_flushed(start, to, end, [](rewind_step) noexcept {});
    }

    /**
     * @brief Marks as not flushed the bytes of a write to flash that a reset stopped, calling
     *        @p checkpoint after each step.
     *
     * This is for tests. A checkpoint that throws stops the call at that step, as a reset would.
     *
     * @param start      The index of the first byte that the write began with. It begins an entry.
     * @param to         The index of the first byte that didn't reach flash.
     * @param end        The index one past the last byte that the write was to write.
     * @param checkpoint Called with each @ref rewind_step as it completes.
     */
    template<typename Checkpoint>
    void rewind_flushed(uint32_t start, uint32_t to, uint32_t end, Checkpoint&& checkpoint) {
        if (start >= modulus || to >= modulus || end >= modulus) {
            return;
        }
        // Each index is taken as its distance back from the head. A larger distance is an older
        // byte. The indices come from the ring before the reset, so none of them is past the head.
        const uint32_t back_start = distance(start, head);
        const uint32_t back_to = distance(to, head);
        const uint32_t back_end = distance(end, head);
        const uint32_t back_begin = distance(begin, head);
        const uint32_t back_flushed = distance(flushed, head);
        if (back_to <= back_flushed || back_start < back_to || back_to < back_end) {
            return;
        }
        // Find the start of the entry that `to` is in. That is the start of its line, or of the
        // nearest line before it that doesn't start with a tab. Only the bytes from `begin` on can
        // be read, because appends may have overwritten the older ones. `start` begins an entry.
        uint32_t back_point = back_to;
        if (back_to <= back_begin) {
            const uint32_t floor = back_start < back_begin ? back_start : back_begin;
            for (;;) {
                while (back_point < floor && data[back(head, back_point + 1) % N] != '\n') {
                    ++back_point;
                }
                // A line that starts with a tab continues the entry before it.
                if (back_point >= floor || back_point == 0 ||
                    data[back(head, back_point) % N] != '\t') {
                    break;
                }
                ++back_point;
            }
            if (back_point == back_begin && back_begin < back_start) {
                // The search reached `begin`, and the byte before it can't be read. `begin` has
                // passed the start of the entry, and only `start` is known to begin an entry
                // before it.
                back_point = back_start;
            }
        }
        uint32_t back_target = back_point;
        uint32_t gap = 0;
        if (back_point > back_begin) {
            // The bytes from the point up to `begin` are overwritten. The bytes past `end` that
            // appends overwrote were not flushed, so the appends counted them already.
            back_target = back_begin;
            gap = back_point - (back_begin > back_end ? back_begin : back_end);
        }
        // The loss is counted first, so if a reset comes before `flushed` moves, the next call
        // counts it again, but no loss is hidden.
        if (gap > 0) {
            dropped += gap;
            _fence();
            checkpoint(rewind_step::counted_dropped);
        }
        if (back_target > back_flushed) {
            flushed = back(head, back_target);
            _fence();
            checkpoint(rewind_step::moved_flushed);
        }
    }

    /**
     * @brief Counts as lost the bytes of a write to flash that a reset stopped, when the number of
     *        bytes that reached flash is not known.
     *
     * A flush marks bytes as flushed before it writes them. This counts in `dropped` the bytes
     * from @p start that are before `flushed`, up to @p end. The next @ref pending then reports
     * them as lost. `flushed` doesn't move, and the byte before it stays in the ring. As a result,
     * `at_line` still says whether the bytes that @ref pending returns begin at the start of a
     * line. Some of the bytes may have reached flash, so the count may be too high, but it never
     * hides a loss. When @p start is at or past `flushed`, the write didn't begin, and the bytes
     * are still not flushed. Nothing is then counted. Appends that overwrote bytes past @p end
     * counted those bytes already, so they are not counted again. Call it at startup, after
     * @ref valid, before the bytes are flushed again.
     *
     * A reset before the caller notes that the call is done can count the bytes twice. It never
     * hides them.
     *
     * @param start The index of the first byte that the write began with.
     * @param end   The index one past the last byte that the write was to write.
     */
    void drop_unwritten(uint32_t start, uint32_t end) noexcept {
        if (start >= modulus || end >= modulus) {
            return;
        }
        // Each index is taken as its distance back from the head, as in rewind_flushed().
        const uint32_t back_start = distance(start, head);
        const uint32_t back_end = distance(end, head);
        const uint32_t back_flushed = distance(flushed, head);
        if (back_start <= back_flushed || back_start < back_end) {
            return;
        }
        dropped += back_start - (back_flushed > back_end ? back_flushed : back_end);
    }

    /**
     * @brief Returns the newest whole entries, up to @p n bytes in total.
     *
     * The newest bytes might begin in the middle of a line, or on a line that starts with a tab
     * and so continues the entry before it. In that case, the bytes returned begin instead at the
     * next line that doesn't start with a tab (see @ref idfxx_persistent_log_line). If there is no
     * such line, nothing is returned. The oldest byte that the ring holds counts as the start of a
     * line only while nothing has been overwritten since the last reset.
     *
     * @param n The largest number of bytes to return.
     */
    [[nodiscard]] ring_bytes tail(size_t n) const noexcept {
        uint32_t held = _clamp(distance(begin, head));
        uint32_t count = n < held ? static_cast<uint32_t>(n) : held;
        uint32_t start = back(head, count);
        // `begin` starts a line only where reset() put it. Once `begin` has moved, the byte before
        // it is gone. (Its index comes back to 0 once in `modulus` bytes, and a tail taken then may
        // begin in the middle of a line.)
        bool at_line = count < held ? data[back(start, 1) % N] == '\n' : begin == 0;
        const auto at = [this, start](size_t i) {
            return data[advance(start, static_cast<uint32_t>(i)) % N];
        };
        size_t skip = detail::entry_start(at, 0, count, at_line);
        if (skip == count) {
            return {};
        }
        return _range(
            advance(start, static_cast<uint32_t>(skip)), count - static_cast<uint32_t>(skip)
        );
    }

private:
    static void _fence() noexcept { std::atomic_signal_fence(std::memory_order_seq_cst); }

    // Limits a count to N. A larger count comes only from a ring that isn't valid.
    static uint32_t _clamp(uint32_t count) noexcept {
        return count < N ? count : static_cast<uint32_t>(N);
    }

    [[nodiscard]] ring_bytes _range(uint32_t from, uint32_t count) const noexcept {
        count = _clamp(count);
        size_t at = from % N;
        size_t first = count < N - at ? count : N - at;
        return {
            .first = std::span<const char>(data + at, first),
            .second = std::span<const char>(data, count - first),
        };
    }
};

} // namespace idfxx::persistent_log

/** @} */
