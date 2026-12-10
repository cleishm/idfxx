// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

// The state that the service keeps in RTC memory. The tests can reach it, so that they can leave it
// as a reset or a power-on would.

#include "fault_memory.hpp"
#include "idfxx/persistent_log.hpp"
#include "line_ring.hpp"
#include "sdkconfig.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <esp_rom_crc.h>
#include <type_traits>

namespace idfxx::persistent_log::internal {

/// The ring that holds the lines waiting to be written to flash.
using ring_type = line_ring<CONFIG_IDFXX_PERSISTENT_LOG_RTC_RING_SIZE>;

/// The service's ring in RTC memory. A change to it races with the log's use of it, unless nothing
/// else adds lines during the change. The tests change it while the log is stopped, or while
/// capture is off.
ring_type& rtc_ring() noexcept;

// The state, other than the ring, that survives deep sleep and a reset. It is held in records that
// are each sealed by a magic and a CRC, so that a reset in the middle of a change to one record
// leaves the others valid. The records hold only words, so that the CRC covers no padding. The
// magic and the CRC distinguish a record from what the memory holds after a power-on, or after an
// update that lays the memory out differently.

/// The position of the log's head, as flash_log::head() gives it, and the geometry (sector size and
/// size) of the log range that it was taken on.
struct head_words {
    // 1 when the log held a head, and 0 when the log was empty.
    uint32_t has_head;
    uint32_t sector_size;
    uint32_t size;
    uint32_t sector;
    uint32_t offset;
    uint32_t seq;
};

/// The hint for flash_log::open, which saves the next open from reading every sector's header. The
/// hint is used only on a range of the same geometry, and flash_log checks it against what the
/// range holds.
struct hint_record {
    static constexpr uint32_t record_magic = 0x31484c50; // "PLH1"

    uint32_t magic;
    head_words head;
    // The CRC of the words before it.
    uint32_t crc;
};

/// The wake count, and the boot count of the boot. check_rtc keeps the boot count through deep
/// sleep, and clears it whenever it clears the wake count. Each start sets it to the count that the
/// start uses. A later start in the boot, and a start after a wake from deep sleep, use that count
/// when their config gives none.
struct wake_record {
    static constexpr uint32_t record_magic = 0x32574c50; // "PLW2"

    uint32_t magic;
    // The number of wakes from deep sleep since the last reset of another kind.
    uint32_t wake;
    // 1 when `boot` holds the boot count, and 0 when no start has set it since the wake count was
    // last cleared.
    uint32_t has_boot;
    uint32_t boot;
    // The CRC of the words before it.
    uint32_t crc;
};

/// A 64-bit count or time, held as two words so that a record holds only words.
struct count_words {
    uint32_t low;
    uint32_t high;

    [[nodiscard]] uint64_t value() const noexcept { return (uint64_t{high} << 32) | low; }

    void set(uint64_t v) noexcept {
        low = static_cast<uint32_t>(v);
        high = static_cast<uint32_t>(v >> 32);
    }

    void add(uint64_t n) noexcept { set(value() + n); }
};

/// The counts that status() reports, since the wake count was last cleared. check_rtc clears them
/// whenever it clears the wake count. The counts change at every flush, so they are held apart
/// from the wake record. A reset in the middle of a change to them then leaves the wake count
/// valid.
struct counter_record {
    static constexpr uint32_t record_magic = 0x31434c50; // "PLC1"

    uint32_t magic;
    // The bytes of log entries that reached the log in flash.
    count_words bytes_written;
    // The bytes of lines lost before they reached flash: the losses that a flush reported or a
    // clear discarded, and the bytes that a failed flush didn't write.
    count_words dropped;
    // The appends to the log in flash that failed.
    uint32_t write_failures;
    // The CRC of the words before it.
    uint32_t crc;
};

/// The number of reset kinds that are faults. Each has a bit of its own in
/// fault_record::reset_kinds.
inline constexpr size_t fault_reset_count = 7;

/// The state for the fault layer. It holds:
/// - the CRC of the image of the last core dump that was taken,
/// - whether a fault is being recorded,
/// - the suppressed kinds of the resets that are faults, as one bit for each kind,
/// - the memory of the other suppressed kinds, with room for
///   CONFIG_IDFXX_PERSISTENT_LOG_SUPPRESSED_FAULTS kinds.
///
/// The CRC is one of two notes of the last dump taken. The fault store's entries in flash hold the
/// other, which is kept across a power cycle. A fault that is suppressed as a repeat writes nothing
/// to flash, so a dump taken only by a suppressed repeat is noted only here.
///
/// The service sets `recording` before it records a fault, and clears it once the record ends. When
/// a start finds it set, the previous boot reset while it recorded a fault.
struct fault_record {
    static constexpr uint32_t record_magic = 0x31464c50; // "PLF1"

    uint32_t magic;
    uint32_t has_core_dump_crc;
    uint32_t core_dump_crc;
    uint32_t recording;
    // Bit i is set when the kind of the i-th reset that is a fault is suppressed.
    uint32_t reset_kinds;
    fault_memory<CONFIG_IDFXX_PERSISTENT_LOG_SUPPRESSED_FAULTS> suppressed;
    // The CRC of the words before it.
    uint32_t crc;
};

/// The boot and the firmware that wrote the time record. Each start that succeeds writes it, at its
/// end. The time record is held apart from it, because the time record changes at every flush. A
/// reset in the middle of a change to the time record then leaves this record valid. check_rtc
/// doesn't handle it or the time record (see begin_boot()).
struct identity_record {
    static constexpr uint32_t record_magic = 0x31494c50; // "PLI1"

    uint32_t magic;
    // The boot count and the wake count of the start.
    uint32_t boot;
    uint32_t wake;
    // The firmware version, NUL-padded. It is NUL-terminated only when it is shorter than the
    // field.
    std::array<uint32_t, detail::fault_version_size / 4> version;
    // The leading bytes of the SHA-256 of the firmware's ELF file, as a fault stores them.
    std::array<uint32_t, detail::fault_elf_sha256_size / 4> elf_sha256;
    // The CRC of the words before it.
    uint32_t crc;
};

/// The time of the last refresh, at each start and at the end of each flush, and whether the device
/// went into deep sleep after it. A start after a fault reset measures the time from the refresh to
/// the reset with the RTC timer.
struct time_record {
    static constexpr uint32_t record_magic = 0x31544c50; // "PLT1"

    uint32_t magic;
    // The time since the boot or the deep-sleep wake, in microseconds.
    count_words uptime_us;
    // The RTC timer, in microseconds.
    count_words rtc_us;
    // Whether wall_us holds the wall-clock time.
    uint32_t has_wall;
    // The wall-clock time, in microseconds since 1970-01-01T00:00:00Z, as a signed value.
    count_words wall_us;
    // 1 when the device went into deep sleep after the refresh.
    uint32_t sleeping;
    // The CRC of the words before it.
    uint32_t crc;
};

/// The text that a flush is writing to the log in flash. A flush arms the record before it writes
/// the text, and disarms it when the write ends. A start that finds the record armed uses it to
/// find the text that didn't reach flash (see recover_flush() in service.cpp).
struct flush_record {
    static constexpr uint32_t record_magic = 0x31504c50; // "PLP1"

    uint32_t magic;
    // 1 while a flush writes the text, and 0 otherwise.
    uint32_t armed;
    // The log's head when the write began. The text begins there. When the log was empty, the
    // text begins in the log's first sector.
    head_words head;
    // The ring indices of the text: its first byte, and one past its last byte.
    uint32_t begin;
    uint32_t end;
    // The CRC of the words before it.
    uint32_t crc;
};

/// The records, in RTC memory.
struct rtc_state {
    hint_record hint;
    wake_record wake;
    fault_record faults;
    counter_record counters;
    identity_record identity;
    time_record time;
    flush_record flush;
};

// A dynamic initializer would wipe them on every boot.
static_assert(std::is_trivially_default_constructible_v<rtc_state>);
static_assert(std::has_unique_object_representations_v<head_words>);
static_assert(std::has_unique_object_representations_v<hint_record>);
static_assert(std::has_unique_object_representations_v<wake_record>);
static_assert(std::has_unique_object_representations_v<fault_record>);
static_assert(std::has_unique_object_representations_v<counter_record>);
static_assert(std::has_unique_object_representations_v<identity_record>);
static_assert(std::has_unique_object_representations_v<time_record>);
static_assert(std::has_unique_object_representations_v<flush_record>);
static_assert(detail::fault_version_size % 4 == 0 && detail::fault_elf_sha256_size % 4 == 0);
static_assert(check_fault_memory<CONFIG_IDFXX_PERSISTENT_LOG_SUPPRESSED_FAULTS>());

/// The CRC of a record's words before its `crc`.
template<typename Record>
uint32_t record_crc(const Record& r) noexcept {
    return esp_rom_crc32_le(
        0, reinterpret_cast<const uint8_t*>(&r), static_cast<uint32_t>(offsetof(Record, crc))
    );
}

/// Seals a record with its current contents.
template<typename Record>
void seal(Record& r) noexcept {
    r.magic = Record::record_magic;
    r.crc = record_crc(r);
}

template<typename Record>
bool sealed(const Record& r) noexcept {
    return r.magic == Record::record_magic && r.crc == record_crc(r);
}

/// Whether a record holds only what sealing it could have left.
inline bool valid(const hint_record& r) noexcept {
    return sealed(r) && r.head.has_head <= 1;
}

inline bool valid(const wake_record& r) noexcept {
    return sealed(r) && r.has_boot <= 1;
}

inline bool valid(const counter_record& r) noexcept {
    return sealed(r);
}

inline bool valid(const identity_record& r) noexcept {
    return sealed(r);
}

inline bool valid(const time_record& r) noexcept {
    return sealed(r) && r.has_wall <= 1 && r.sleeping <= 1;
}

inline bool valid(const flush_record& r) noexcept {
    return sealed(r) && r.armed <= 1 && r.head.has_head <= 1;
}

inline bool valid(const fault_record& r) noexcept {
    return sealed(r) && r.has_core_dump_crc <= 1 && r.recording <= 1 &&
        r.reset_kinds < (uint32_t{1} << fault_reset_count);
}

/// The service's records in RTC memory. The tests change them while the log is stopped.
rtc_state& rtc() noexcept;

/// Checks each record other than the identity record and the time record separately, and zeroes
/// and seals any of them that isn't valid. A zeroed flush record is disarmed. Then it counts the
/// wake. After a wake from deep sleep, the count is one more than before, and the wake record keeps
/// the boot count. Otherwise, the count is 0, the wake record's boot count is cleared, and the
/// counts in the counter record are cleared too. Start runs it once per boot, and the tests run it
/// as a boot would.
///
/// @param deep_sleep_wake Whether the boot is a wake from deep sleep.
void check_rtc(bool deep_sleep_wake) noexcept;

/// Moves the identity record and the time record out of RTC memory, at the start of a boot. It
/// copies each record into RAM, as the record of the previous boot or wake, if the record is valid.
/// Otherwise, the copy is zeroes. Then it zeroes both records in RTC memory. As a result, a boot
/// that resets before it starts the log leaves no records, and the next boot does not take a
/// fault reset as that of an earlier boot. A static initializer runs it once per boot, before
/// app_main. rearm_reset() runs it too, as a boot would.
void begin_boot() noexcept;

/// The hook that runs before deep sleep. If the time record is valid, it notes in the record that
/// the device is going to sleep. It reads no clock. The hook runs with interrupts off and the
/// other core stalled, and on ESP-IDF 5.5 the stalled core can hold the RTC timer's lock. The wall
/// clock may block. The record keeps the time of its last refresh, which gives the same wall-clock
/// time for a later fault reset as a refresh here would. Start registers it once per boot. The
/// tests call it as deep sleep would.
void deep_sleep_hook() noexcept;

} // namespace idfxx::persistent_log::internal
