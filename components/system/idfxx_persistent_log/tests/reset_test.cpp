// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// Tests for idfxx_persistent_log's service: the reset that start finds, and the core dump that
// tells more about the reset. The tests supply both through the service's reset source. They run
// on the test app's "log" partition, with capture off.

#include "sdkconfig.h"

#include "../src/flash_log.hpp"
#include "../src/reset.hpp"
#include "../src/rtc.hpp"
#include "../src/sector_store.hpp"
#include "entry_helpers.hpp"
#include "idfxx/persistent_log"
#include "test_cleanup.hpp"
#include "unity.h"

#include <idfxx/partition>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <esp_app_desc.h>
#include <freertos/FreeRTOS.h>
#include <functional>
#include <freertos/task.h>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pl = idfxx::persistent_log;
namespace internal = idfxx::persistent_log::internal;
using idfxx::reset_reason;

namespace {

// =============================================================================
// A reset and a core dump of the tests' own
// =============================================================================

struct fake_dump {
    reset_reason reason = reset_reason::power_on;
    esp_err_t check = ESP_ERR_NOT_FOUND;
    uint32_t crc = 0;
    bool crc_fails = false;
    bool has_summary = false;
    internal::dump_summary summary;
    std::string panic_reason;
    // How often the image's CRC was asked for.
    int crc_reads = 0;
    // What RTC memory said about a fault being recorded when the image's CRC was last asked for:
    // 1 or 0, or -1 when the record in RTC memory wasn't valid.
    int recording_at_crc = -1;
    // The RTC timer and the uptime, in microseconds.
    uint64_t rtc_us = 0;
    int64_t uptime_us = 0;
    // The wall-clock time that clock_config()'s clock returns.
    std::optional<std::chrono::system_clock::time_point> wall;
    // Called once, when start reads the reset reason to take the reset. The log is open and takes
    // lines then, and the reset's fault is not recorded yet.
    std::function<void()> before_take;
};

// What RTC memory says about a fault being recorded: 1 or 0, or -1 when the record in RTC memory
// isn't valid.
int recording_now() {
    const auto& f = internal::rtc().faults;
    return internal::valid(f) ? static_cast<int>(f.recording) : -1;
}

fake_dump s_fake;

reset_reason fake_reason() {
    // Start also reads the reason while it opens the log, before the log takes lines.
    if (s_fake.before_take && pl::started()) {
        std::exchange(s_fake.before_take, nullptr)();
    }
    return s_fake.reason;
}

esp_err_t fake_check() {
    return s_fake.check;
}

idfxx::result<uint32_t> fake_crc() {
    ++s_fake.crc_reads;
    s_fake.recording_at_crc = recording_now();
    if (s_fake.crc_fails) {
        return idfxx::error(idfxx::errc::fail);
    }
    return s_fake.crc;
}

bool fake_summary(internal::dump_summary& out) {
    if (!s_fake.has_summary) {
        return false;
    }
    out = s_fake.summary;
    return true;
}

size_t fake_panic_reason(std::span<char> out) {
    const size_t n = std::min(s_fake.panic_reason.size(), out.size() - 1);
    std::memcpy(out.data(), s_fake.panic_reason.data(), n);
    out[n] = '\0';
    return n;
}

uint64_t fake_rtc_us() {
    return s_fake.rtc_us;
}

int64_t fake_uptime_us() {
    return s_fake.uptime_us;
}

// Restores ESP-IDF's reset source. The reset stays marked as taken for the rest of the boot, so
// that later starts add nothing for it.
void restore_source() {
    (void)pl::try_stop();
    internal::reset_hooks() = internal::esp_reset_source();
}

void use_fake() {
    idfxx::test::run_after_each_test(restore_source);
    s_fake = {};
    internal::reset_hooks() = {
        .reason = fake_reason,
        .image_check = fake_check,
        .image_crc = fake_crc,
        .summary = fake_summary,
        .panic_reason = fake_panic_reason,
        .rtc_us = fake_rtc_us,
        .uptime_us = fake_uptime_us,
    };
}

// Returns the running app's ELF SHA-256 in hex, as a dump of the app holds it.
std::array<char, 65> app_sha() {
    std::array<char, 65> sha{};
    esp_app_get_elf_sha256(sha.data(), sha.size());
    return sha;
}

// Sets up a complete dump of this build on Xtensa, for a crash in task "pl_task".
void xtensa_dump(uint32_t crc) {
    s_fake.check = ESP_OK;
    s_fake.crc = crc;
    s_fake.has_summary = true;
    auto& s = s_fake.summary;
    s = {};
    s.kind = internal::dump_summary::arch::xtensa;
    std::memcpy(s.task.data(), "pl_task", 8);
    s.pc = 0x42001234;
    for (uint32_t i = 0; i < s.backtrace.size(); ++i) {
        s.backtrace[i] = 0x42000000 + i;
    }
    s.depth = 3;
    s.exc_cause = 28;
    s.exc_vaddr = 0x1234;
    s.elf_sha256 = app_sha();
}

// What RTC memory said about a fault being recorded at the last erase of a shared_store, as
// recording_now() gives it.
int s_recording_at_erase = -1;

// A store that passes each call on to a RAM store that the test keeps, so that the RAM store
// outlives a stop. At each erase, it notes what RTC memory says about a fault being recorded.
class shared_store final : public pl::sector_store {
public:
    explicit shared_store(std::shared_ptr<pl::ram_sector_store> ram)
        : sector_store(ram->size(), ram->sector_size(), ram->write_size())
        , _ram(std::move(ram)) {}

private:
    idfxx::result<void> do_read(size_t offset, idfxx::byte_span dst) const override {
        return _ram->try_read(offset, dst);
    }
    idfxx::result<void> do_read_raw(size_t offset, idfxx::byte_span dst) const override {
        return _ram->try_read_raw(offset, dst);
    }
    idfxx::result<void> do_write(size_t offset, idfxx::byte_view src) override {
        return _ram->try_write(offset, src);
    }
    idfxx::result<void> do_erase_sector(size_t index) override {
        s_recording_at_erase = recording_now();
        return _ram->try_erase_sector(index);
    }

    std::shared_ptr<pl::ram_sector_store> _ram;
};

pl::config reset_config() {
    pl::config c;
    c.boot_count = 3;
    c.wall_clock = [] { return std::optional<std::chrono::system_clock::time_point>{}; };
    c.writer = std::nullopt;
#ifdef CONFIG_IDFXX_STD_FORMAT
    c.capture = std::nullopt;
#endif
    return c;
}

void start_after(reset_reason reason, pl::config c = reset_config());

// The config of reset_config(), with the boot count `boot`, and a wall clock that returns
// s_fake.wall.
pl::config clock_config(uint32_t boot) {
    pl::config c = reset_config();
    c.boot_count = boot;
    c.wall_clock = [] { return s_fake.wall; };
    return c;
}

// The version and the first bytes of the ELF SHA-256 of the firmware that "crashed".
constexpr std::string_view crashed_version = "pl-crashed-1.0";
constexpr std::array<uint8_t, 8> crashed_elf = {0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0};

// A wall-clock time to start from.
const std::chrono::system_clock::time_point t0 =
    std::chrono::sys_days{std::chrono::January / 1 / 2026} + std::chrono::hours(10);

// Starts the boot that crashes, with boot count 5, after a power-on. At the start, the uptime is
// 5 s, the RTC timer is 100 s and the wall clock is t0. Then it stops the log. The stop flushes,
// which refreshes the time record with the same times.
void start_crashing_boot() {
    s_fake.uptime_us = 5'000'000;
    s_fake.rtc_us = 100'000'000;
    s_fake.wall = t0;
    start_after(reset_reason::power_on, clock_config(5));
    TEST_ASSERT_TRUE(pl::try_stop().has_value());
}

// Starts once with a reset that adds nothing, then empties the log and the faults. That includes
// the suppressed faults and both notes of which dump was taken: the one in RTC memory, and the one
// in the fault slots, which a clear of the faults keeps. The partition is erased.
void start_clean() {
    (void)pl::try_stop();
    use_fake();
    s_fake.reason = reset_reason::deep_sleep;
    internal::rearm_reset();
    TEST_ASSERT_TRUE(pl::try_start(reset_config()).has_value());
    TEST_ASSERT_TRUE(pl::try_clear().has_value());
    TEST_ASSERT_TRUE(pl::try_clear_faults().has_value());
    TEST_ASSERT_TRUE(pl::try_stop().has_value());
    auto part = idfxx::partition::try_find("log");
    TEST_ASSERT_TRUE(part.has_value());
    TEST_ASSERT_TRUE(part->try_erase_range(0, part->size()).has_value());
    internal::rtc().faults.has_core_dump_crc = 0;
    internal::rtc().faults.core_dump_crc = 0;
    internal::seal(internal::rtc().faults);
}

// Starts as if after a reset of `reason`, with the dump that s_fake holds.
void start_after(reset_reason reason, pl::config c) {
    (void)pl::try_stop();
    s_fake.reason = reason;
    internal::rearm_reset();
    TEST_ASSERT_TRUE_MESSAGE(pl::try_start(std::move(c)).has_value(), "try_start failed");
}

// Loses what RTC memory holds for the faults, as a power cycle does: the note of which dump was
// taken, and the suppressed kinds. Then starts as if after the power-on reset.
void power_cycle(pl::config c = reset_config()) {
    (void)pl::try_stop();
    internal::rtc().faults = {};
    internal::seal(internal::rtc().faults);
    start_after(reset_reason::power_on, std::move(c));
}

std::string read_all() {
    auto r = pl::try_read_text();
    TEST_ASSERT_TRUE(r.has_value());
    std::string all;
    std::array<char, 256> chunk;
    while (true) {
        auto n = r->try_next(chunk);
        TEST_ASSERT_TRUE(n.has_value());
        if (n->empty()) {
            return all;
        }
        all.append(*n);
    }
}

size_t occurrences(std::string_view hay, std::string_view needle) {
    size_t n = 0;
    for (size_t at = 0; (at = hay.find(needle, at)) != std::string_view::npos; ++at) {
        ++n;
    }
    return n;
}

std::vector<pl::fault> faults() {
    std::vector<pl::fault> out;
    auto r = pl::try_read_faults();
    TEST_ASSERT_TRUE(r.has_value());
    pl::fault f;
    while (r->try_next(f).value_or(false)) {
        out.push_back(f);
    }
    return out;
}

// Returns the only fault recorded, after checking that it is of `kind`.
pl::fault only_fault(std::string_view kind) {
    auto got = faults();
    TEST_ASSERT_EQUAL_size_t(1, got.size());
    TEST_ASSERT_TRUE(got[0].kind() == kind);
    return got[0];
}

} // namespace

// =============================================================================
// Kinds of reset
// =============================================================================

TEST_CASE("persistent_log start records a fault reset as a fault of its kind", "[persistent_log]") {
    start_clean();
    // start_clean's start is the boot that crashes.
    const uint32_t wake = internal::rtc().wake.wake;
    start_after(reset_reason::task_watchdog);
    const pl::fault f = only_fault("task_watchdog");
    // Without a dump, nothing more is known. The task is left empty too, because the task that
    // started the log isn't the one that faulted.
    TEST_ASSERT_TRUE(f.detail().empty());
    TEST_ASSERT_TRUE(f.task().empty());
    TEST_ASSERT_EQUAL_HEX32(0, f.exception_pc());
    TEST_ASSERT_EQUAL_size_t(0, f.frames().size());
    // The fault has the boot and the wake of the boot that crashed. That boot's wall clock wasn't
    // set.
    TEST_ASSERT_TRUE(f.caused_reset());
    TEST_ASSERT_TRUE(f.boot() == 3u);
    TEST_ASSERT_TRUE(f.wake() == wake);
    TEST_ASSERT_FALSE(f.wall_time().has_value());
    const std::string all = read_all();
    TEST_ASSERT_EQUAL_size_t(1, occurrences(all, " E persistent_log: fault kind=task_watchdog\n"));
    TEST_ASSERT_EQUAL_size_t(0, occurrences(all, "reset reason="));
    TEST_ASSERT_EQUAL_INT(0, s_fake.crc_reads);
}

TEST_CASE("persistent_log start names each kind of fault reset", "[persistent_log]") {
    start_clean();
    for (auto [reason, name] : std::array<std::pair<reset_reason, std::string_view>, 7>{{
             {reset_reason::panic, "panic"},
             {reset_reason::interrupt_watchdog, "interrupt_watchdog"},
             {reset_reason::task_watchdog, "task_watchdog"},
             {reset_reason::watchdog, "watchdog"},
             {reset_reason::brownout, "brownout"},
             {reset_reason::power_glitch, "power_glitch"},
             {reset_reason::cpu_lockup, "cpu_lockup"},
         }}) {
        start_after(reason);
        TEST_ASSERT_TRUE(faults().back().kind() == name);
    }
    // The slots hold the newest faults.
    TEST_ASSERT_EQUAL_size_t(pl::fault_config{}.slot_count, faults().size());
}

TEST_CASE("persistent_log start adds nothing after deep sleep", "[persistent_log]") {
    start_clean();
    start_after(reset_reason::deep_sleep);
    TEST_ASSERT_EQUAL_size_t(0, faults().size());
    TEST_ASSERT_TRUE(read_all().empty());
}

TEST_CASE(
    "persistent_log start counts the wakes that the reset source reports",
    "[persistent_log]"
) {
    start_clean();
    // After a reset of another kind, the wake count is 0.
    start_after(reset_reason::software);
    TEST_ASSERT_EQUAL_UINT32(0, internal::rtc().wake.wake);
    TEST_ASSERT_TRUE(pl::try_clear().has_value());
    pl::append("pl after the reset");
    TEST_ASSERT_TRUE(read_all().starts_with("3.0 "));
    // Each wake from deep sleep adds one to the count. The entries are stamped with the count, and
    // start adds no entry for the reset.
    TEST_ASSERT_TRUE(pl::try_clear().has_value());
    start_after(reset_reason::deep_sleep);
    start_after(reset_reason::deep_sleep);
    TEST_ASSERT_EQUAL_UINT32(2, internal::rtc().wake.wake);
    pl::append("pl after two wakes");
    const std::string all = read_all();
    TEST_ASSERT_TRUE(all.starts_with("3.2 "));
    TEST_ASSERT_TRUE(all.ends_with(" pl after two wakes\n"));
    TEST_ASSERT_EQUAL_size_t(0, occurrences(all, "reset reason="));
    TEST_ASSERT_EQUAL_size_t(0, faults().size());
    // Leave the wake count as a boot other than a wake leaves it.
    TEST_ASSERT_TRUE(pl::try_stop().has_value());
    internal::check_rtc(false);
}

TEST_CASE(
    "persistent_log status counts survive a wake and clear at another reset",
    "[persistent_log]"
) {
    start_clean();
    start_after(reset_reason::software);
    auto st = pl::try_status();
    TEST_ASSERT_TRUE(st.has_value());
    TEST_ASSERT_EQUAL_UINT32(0, st->wake);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(st->bytes_written));
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(st->dropped));
    TEST_ASSERT_EQUAL_UINT32(0, st->write_failures);
    // The flush writes the entry for the reset.
    TEST_ASSERT_TRUE(pl::try_flush().has_value());
    st = pl::try_status();
    TEST_ASSERT_TRUE(st.has_value());
    const auto written = static_cast<uint32_t>(st->bytes_written);
    TEST_ASSERT_GREATER_THAN_UINT32(0, written);
    // Set the other counts as a lost line and failed writes would.
    TEST_ASSERT_TRUE(pl::try_stop().has_value());
    auto& counters = internal::rtc().counters;
    counters.dropped.add(9);
    counters.write_failures += 2;
    internal::seal(counters);

    // A wake from deep sleep keeps the counts.
    start_after(reset_reason::deep_sleep);
    st = pl::try_status();
    TEST_ASSERT_TRUE(st.has_value());
    TEST_ASSERT_EQUAL_UINT32(1, st->wake);
    TEST_ASSERT_EQUAL_UINT32(written, static_cast<uint32_t>(st->bytes_written));
    TEST_ASSERT_EQUAL_UINT32(9, static_cast<uint32_t>(st->dropped));
    TEST_ASSERT_EQUAL_UINT32(2, st->write_failures);

    // Any other reset clears them, with the wake count.
    start_after(reset_reason::software);
    st = pl::try_status();
    TEST_ASSERT_TRUE(st.has_value());
    TEST_ASSERT_EQUAL_UINT32(0, st->wake);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(st->bytes_written));
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(st->dropped));
    TEST_ASSERT_EQUAL_UINT32(0, st->write_failures);
}

TEST_CASE(
    "persistent_log status counts what a reset leaves in RTC memory after the reset",
    "[persistent_log]"
) {
    start_clean();
    // Lines that a reset leaves in RTC memory before a flush writes them. They are more than the
    // ring holds, so the ring drops the oldest of them.
    auto& ring = internal::rtc_ring();
    std::array<char, 48> line;
    for (int i = 0; i < 2 * CONFIG_IDFXX_PERSISTENT_LOG_RTC_RING_SIZE / 32; ++i) {
        const int n =
            std::snprintf(line.data(), line.size(), "3.0 +1 - pl left by reset %05d\n", i);
        ring.append(std::string_view(line.data(), static_cast<size_t>(n)));
    }
    TEST_ASSERT_GREATER_THAN_UINT32(0, ring.dropped - ring.dropped_at_flush);
    auto& counters = internal::rtc().counters;
    counters.write_failures = 2;
    internal::seal(counters);

    // The reset sets the counts to 0. The lines and the loss stay in RTC memory, and they count in
    // the new span.
    start_after(reset_reason::software);
    auto st = pl::try_status();
    TEST_ASSERT_TRUE(st.has_value());
    const uint32_t pending = ring.dropped - ring.dropped_at_flush;
    TEST_ASSERT_GREATER_THAN_UINT32(0, pending);
    TEST_ASSERT_EQUAL_UINT32(0, st->wake);
    TEST_ASSERT_EQUAL_UINT32(0, st->write_failures);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(st->bytes_written));
    TEST_ASSERT_EQUAL_UINT32(pending, static_cast<uint32_t>(st->dropped));
    TEST_ASSERT_EQUAL_size_t(ring.unflushed(), st->unflushed);

    // The flush writes the lines and reports the loss, and both count.
    TEST_ASSERT_TRUE(pl::try_flush().has_value());
    const std::string all = read_all();
    TEST_ASSERT_EQUAL_size_t(1, occurrences(all, " I persistent_log: reset reason=software\n"));
    TEST_ASSERT_GREATER_THAN_size_t(0, occurrences(all, " - pl left by reset "));
    constexpr std::string_view label = " - W persistent_log: dropped ";
    const size_t at = all.find(label);
    TEST_ASSERT_TRUE(at != std::string::npos);
    const auto reported =
        static_cast<uint32_t>(std::strtoul(all.c_str() + at + label.size(), nullptr, 10));
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(pending, reported);
    st = pl::try_status();
    TEST_ASSERT_TRUE(st.has_value());
    TEST_ASSERT_EQUAL_UINT32(reported, static_cast<uint32_t>(st->dropped));
    TEST_ASSERT_EQUAL_UINT32(all.size(), static_cast<uint32_t>(st->bytes_written));
    TEST_ASSERT_EQUAL_UINT32(0, st->write_failures);
    TEST_ASSERT_EQUAL_size_t(0, st->unflushed);
}

TEST_CASE("persistent_log start logs the name of any other reset", "[persistent_log]") {
    start_clean();
    start_after(reset_reason::software);
    TEST_ASSERT_EQUAL_size_t(
        1, occurrences(read_all(), " I persistent_log: reset reason=software\n")
    );
    start_after(reset_reason::power_on);
    start_after(reset_reason::unknown);
    start_after(static_cast<reset_reason>(42));
    const std::string all = read_all();
    TEST_ASSERT_EQUAL_size_t(1, occurrences(all, " I persistent_log: reset reason=power_on\n"));
    TEST_ASSERT_EQUAL_size_t(1, occurrences(all, " I persistent_log: reset reason=unknown\n"));
    TEST_ASSERT_EQUAL_size_t(1, occurrences(all, " I persistent_log: reset reason=unknown_42\n"));
    TEST_ASSERT_EQUAL_size_t(0, faults().size());
}

TEST_CASE("persistent_log start takes the reset once a boot", "[persistent_log]") {
    start_clean();
    start_after(reset_reason::software);
    // When the log is stopped and started again without a reset, start logs nothing more.
    TEST_ASSERT_TRUE(pl::try_stop().has_value());
    TEST_ASSERT_TRUE(pl::try_start(reset_config()).has_value());
    TEST_ASSERT_EQUAL_size_t(1, occurrences(read_all(), "reset reason=software"));
}

TEST_CASE(
    "persistent_log start records a fault reset once until another reset",
    "[persistent_log]"
) {
    start_clean();
    start_after(reset_reason::brownout);
    start_after(reset_reason::brownout);
    start_after(reset_reason::panic);
    start_after(reset_reason::brownout);
    TEST_ASSERT_EQUAL_size_t(2, faults().size());
    std::string all = read_all();
    TEST_ASSERT_EQUAL_size_t(
        2, occurrences(all, " W persistent_log: fault repeat kind=brownout\n")
    );
    // A reset that isn't a fault ends the repeats, so the next fault of each kind is recorded
    // again.
    start_after(reset_reason::software);
    start_after(reset_reason::brownout);
    start_after(reset_reason::panic);
    TEST_ASSERT_EQUAL_size_t(4, faults().size());
    // Deep sleep doesn't end the repeats.
    start_after(reset_reason::deep_sleep);
    start_after(reset_reason::panic);
    all = read_all();
    TEST_ASSERT_EQUAL_size_t(1, occurrences(all, " W persistent_log: fault repeat kind=panic\n"));
    TEST_ASSERT_EQUAL_size_t(2, occurrences(all, " E persistent_log: fault kind=panic\n"));
}

TEST_CASE("persistent_log start without fault slots only logs the reset", "[persistent_log]") {
    start_clean();
    xtensa_dump(7);
    auto c = reset_config();
    c.faults = std::nullopt;
    start_after(reset_reason::panic, std::move(c));
    c = reset_config();
    c.faults = std::nullopt;
    start_after(reset_reason::software, std::move(c));
    const std::string all = read_all();
    TEST_ASSERT_EQUAL_size_t(1, occurrences(all, " I persistent_log: reset reason=panic\n"));
    TEST_ASSERT_EQUAL_size_t(1, occurrences(all, " I persistent_log: reset reason=software\n"));
    TEST_ASSERT_EQUAL_size_t(0, occurrences(all, "fault kind="));
    TEST_ASSERT_TRUE(pl::try_fault_count().error() == idfxx::errc::not_supported);
    // The dump is left as it was.
    TEST_ASSERT_EQUAL_INT(0, s_fake.crc_reads);
}

TEST_CASE(
    "persistent_log start carries on when recording the reset's fault fails",
    "[persistent_log]"
) {
    use_fake();
    auto store = std::make_unique<pl::ram_sector_store>(8, 1024);
    auto* raw = store.get();
    // Every write and erase fails, starting with the first. The store still opens, because opening
    // only reads, and then the record fails.
    raw->cut_after(0);
    auto c = reset_config();
    c.storage = std::move(store);
    c.faults = pl::fault_config{.slot_size = 1024, .slot_count = 2};
    start_after(reset_reason::panic, std::move(c));
    raw->restore_power();
    TEST_ASSERT_EQUAL_size_t(0, faults().size());
}

// =============================================================================
// The core dump
// =============================================================================

TEST_CASE("persistent_log start takes a dump's task, PC, backtrace and cause", "[persistent_log]") {
    start_clean();
    xtensa_dump(111);
    s_fake.summary.depth = 20; // more frames than are kept
    start_after(reset_reason::panic);
    const pl::fault f = only_fault("panic");
    TEST_ASSERT_TRUE(f.detail() == "exccause=28 excvaddr=0x00001234 pc=0x42001234");
    TEST_ASSERT_TRUE(f.task() == "pl_task");
    TEST_ASSERT_EQUAL_HEX32(0x42001234, f.exception_pc());
    TEST_ASSERT_EQUAL_size_t(16, f.frames().size());
    TEST_ASSERT_EQUAL_HEX32(0x42000000, f.frames()[0]);
    TEST_ASSERT_EQUAL_HEX32(0x4200000f, f.frames()[15]);
    // The dump is noted as taken.
    TEST_ASSERT_TRUE(internal::valid(internal::rtc().faults));
    TEST_ASSERT_EQUAL_UINT32(1, internal::rtc().faults.has_core_dump_crc);
    TEST_ASSERT_EQUAL_UINT32(111, internal::rtc().faults.core_dump_crc);
    TEST_ASSERT_EQUAL_size_t(
        1,
        occurrences(
            read_all(),
            " E persistent_log: fault kind=panic exccause=28 excvaddr=0x00001234 pc=0x42001234\n"
        )
    );
}

namespace {

// Stops the log, and loses the boot count that RTC memory holds and the ring's lines, as a
// power-on does. Then the ring holds `ring`.
void lose_rtc(std::string_view ring = {}) {
    (void)pl::try_stop();
    internal::check_rtc(false);
    internal::rtc_ring().reset();
    internal::rtc_ring().append(ring);
}

// For measuring the stack that start uses after a reset of `s_stack_reason`, on a task of its own.
// Start is given the boot count `s_stack_boot`, or finds the count when it is std::nullopt.
reset_reason s_stack_reason = reset_reason::deep_sleep;
std::optional<uint32_t> s_stack_boot;
size_t s_stack_free = 0;
TaskHandle_t s_stack_waiter = nullptr;

// The config of reset_config(), with the boot count `s_stack_boot`. start_on_task() passes it to
// start directly, so that only one config is on the task's stack.
pl::config stack_config() {
    auto c = reset_config();
    c.boot_count = s_stack_boot;
    return c;
}

void start_on_task(void*) {
    s_fake.reason = s_stack_reason;
    internal::rearm_reset();
    TEST_ASSERT_TRUE(pl::try_start(stack_config()).has_value());
    s_stack_free = uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t);
    xTaskNotifyGive(s_stack_waiter);
    vTaskSuspend(nullptr);
}

// Returns the stack that start uses after a reset of `reason`, given the boot count `boot`. Without
// a count, RTC memory holds no count and the ring holds no entry, so that start reads flash to find
// the count.
size_t start_stack(reset_reason reason, std::optional<uint32_t> boot) {
    (void)pl::try_stop();
    if (!boot) {
        lose_rtc();
    }
    constexpr uint32_t stack = 8192;
    s_stack_reason = reason;
    s_stack_boot = boot;
    s_stack_waiter = xTaskGetCurrentTaskHandle();
    TaskHandle_t task = nullptr;
    TEST_ASSERT_EQUAL(
        pdPASS,
        xTaskCreate(start_on_task, "pl_start", stack, nullptr, uxTaskPriorityGet(nullptr), &task)
    );
    TEST_ASSERT_EQUAL(1, ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10000)));
    vTaskDelete(task);
    return stack - s_stack_free;
}

} // namespace

TEST_CASE(
    "persistent_log start records a reset's fault on a stack of its own",
    "[persistent_log]"
) {
    start_clean();
    const size_t empty = start_stack(reset_reason::deep_sleep, 3);
    // The reset's entry is stamped. Start finds the boot count from it once it is in flash.
    start_after(reset_reason::power_on);
    TEST_ASSERT_TRUE(pl::try_stop().has_value());
    const size_t given = start_stack(reset_reason::deep_sleep, 3);
    const size_t plain = start_stack(reset_reason::deep_sleep, std::nullopt);
    xtensa_dump(160);
    const size_t recording = start_stack(reset_reason::panic, std::nullopt);
    std::printf(
        "start takes %u bytes of stack with a given boot count and an empty log, %u with a given "
        "boot count, %u when it finds the count in flash, %u when it also records a panic\n",
        unsigned(empty),
        unsigned(given),
        unsigned(plain),
        unsigned(recording)
    );
    TEST_ASSERT_EQUAL_UINT32(4, pl::try_status()->boot);
    TEST_ASSERT_LESS_OR_EQUAL_size_t(plain + 512, recording);
    // The fault is recorded as usual.
    const pl::fault f = only_fault("panic");
    TEST_ASSERT_TRUE(f.detail() == "exccause=28 excvaddr=0x00001234 pc=0x42001234");
    TEST_ASSERT_TRUE(f.task() == "pl_task");
    TEST_ASSERT_EQUAL_UINT32(160, internal::rtc().faults.core_dump_crc);
}

TEST_CASE(
    "persistent_log start leaves a dump to the next boot when its fault isn't recorded",
    "[persistent_log]"
) {
    start_clean();
    xtensa_dump(130);
    auto ram = std::make_shared<pl::ram_sector_store>(8, 1024);
    const auto config_on = [&ram] {
        auto c = reset_config();
        c.storage = std::make_unique<shared_store>(ram);
        c.faults = pl::fault_config{.slot_size = 1024, .slot_count = 2};
        return c;
    };
    // The record fails, so the dump isn't noted as taken.
    ram->cut_after(0);
    start_after(reset_reason::panic, config_on());
    ram->restore_power();
    TEST_ASSERT_EQUAL_size_t(0, faults().size());
    TEST_ASSERT_TRUE(internal::valid(internal::rtc().faults));
    TEST_ASSERT_EQUAL_UINT32(0, internal::rtc().faults.has_core_dump_crc);
    // The fault's entry is followed by an entry that says that the fault is not recorded.
    const std::string all = read_all();
    const size_t fault = all.find(
        " E persistent_log: fault kind=panic exccause=28 excvaddr=0x00001234 pc=0x42001234\n"
    );
    const size_t lost = all.find(" W persistent_log: fault not recorded kind=panic\n");
    TEST_ASSERT_TRUE(fault != std::string::npos && lost != std::string::npos);
    TEST_ASSERT_TRUE(fault < lost);
    // At the next boot, with the same reset and dump, the fault is recorded with what the dump
    // tells.
    start_after(reset_reason::panic, config_on());
    const pl::fault f = only_fault("panic");
    TEST_ASSERT_TRUE(f.detail() == "exccause=28 excvaddr=0x00001234 pc=0x42001234");
    TEST_ASSERT_TRUE(f.task() == "pl_task");
    TEST_ASSERT_EQUAL_UINT32(1, internal::rtc().faults.has_core_dump_crc);
    TEST_ASSERT_EQUAL_UINT32(130, internal::rtc().faults.core_dump_crc);
    // A repeat records nothing, but start still takes the dump.
    s_fake.crc = 131;
    start_after(reset_reason::panic, config_on());
    TEST_ASSERT_EQUAL_size_t(1, faults().size());
    TEST_ASSERT_EQUAL_UINT32(131, internal::rtc().faults.core_dump_crc);
    // After a power cycle, with the fault slots noting dump 130, the record of a new dump fails.
    // Neither note takes the new dump, so the next boot takes it.
    power_cycle(config_on());
    // With the log's lines in flash, start has only the fault to write.
    TEST_ASSERT_TRUE(pl::try_flush().has_value());
    s_fake.crc = 132;
    ram->cut_after(0);
    start_after(reset_reason::panic, config_on());
    ram->restore_power();
    TEST_ASSERT_EQUAL_size_t(1, faults().size());
    TEST_ASSERT_EQUAL_UINT32(0, internal::rtc().faults.has_core_dump_crc);
    start_after(reset_reason::panic, config_on());
    auto got = faults();
    TEST_ASSERT_EQUAL_size_t(2, got.size());
    TEST_ASSERT_TRUE(got.back().task() == "pl_task");
    TEST_ASSERT_EQUAL_UINT32(132, internal::rtc().faults.core_dump_crc);
}

TEST_CASE(
    "persistent_log start takes a panic at another PC as a repeat of the kind", "[persistent_log]"
) {
    start_clean();
    xtensa_dump(140);
    start_after(reset_reason::panic);
    // The same cause and address at another PC is the same kind, so it is a repeat. Start logs the
    // repeat with its own detail, and takes the dump.
    s_fake.crc = 141;
    s_fake.summary.pc = 0x42009999;
    start_after(reset_reason::panic);
    auto got = faults();
    TEST_ASSERT_EQUAL_size_t(1, got.size());
    TEST_ASSERT_TRUE(got[0].detail() == "exccause=28 excvaddr=0x00001234 pc=0x42001234");
    TEST_ASSERT_EQUAL_UINT32(141, internal::rtc().faults.core_dump_crc);
    TEST_ASSERT_EQUAL_size_t(
        1,
        occurrences(
            read_all(),
            " W persistent_log: fault repeat kind=panic exccause=28 excvaddr=0x00001234 "
            "pc=0x42009999\n"
        )
    );
    // After a reset that isn't a fault, the next panic is recorded, with what its dump tells.
    start_after(reset_reason::software);
    s_fake.crc = 142;
    start_after(reset_reason::panic);
    got = faults();
    TEST_ASSERT_EQUAL_size_t(2, got.size());
    TEST_ASSERT_TRUE(got[1].detail() == "exccause=28 excvaddr=0x00001234 pc=0x42009999");
}

TEST_CASE("persistent_log start leaves a watchdog's PC out of its detail", "[persistent_log]") {
    start_clean();
    xtensa_dump(150);
    start_after(reset_reason::interrupt_watchdog);
    TEST_ASSERT_TRUE(
        only_fault("interrupt_watchdog").detail() == "exccause=28 excvaddr=0x00001234"
    );
    start_clean();
    xtensa_dump(151);
    s_fake.summary.kind = internal::dump_summary::arch::riscv;
    s_fake.summary.mcause = 7;
    s_fake.summary.mtval = 0x20;
    start_after(reset_reason::task_watchdog);
    TEST_ASSERT_TRUE(only_fault("task_watchdog").detail() == "mcause=0x00000007 mtval=0x00000020");
}

TEST_CASE("persistent_log start takes a dump's panic reason as the detail", "[persistent_log]") {
    start_clean();
    xtensa_dump(112);
    s_fake.panic_reason = "abort() was called at PC 0x42001234 on core 0";
    start_after(reset_reason::task_watchdog);
    const pl::fault f = only_fault("task_watchdog");
    TEST_ASSERT_TRUE(f.detail() == "abort() was called at PC 0x42001234 on core 0");
    TEST_ASSERT_EQUAL_size_t(3, f.frames().size());
    // A long panic reason is shortened to fit.
    start_clean();
    xtensa_dump(113);
    s_fake.panic_reason = std::string(300, 'r');
    start_after(reset_reason::interrupt_watchdog);
    TEST_ASSERT_TRUE(only_fault("interrupt_watchdog").detail() == std::string(159, 'r'));
    // The panic reason is shortened before the log sees it. When the cut falls in the middle of a
    // character, that character is dropped.
    start_clean();
    xtensa_dump(115);
    s_fake.panic_reason = std::string(158, 'r') + "\xE2\x82\xAC";
    start_after(reset_reason::interrupt_watchdog);
    TEST_ASSERT_TRUE(only_fault("interrupt_watchdog").detail() == std::string(158, 'r'));
}

TEST_CASE(
    "persistent_log start takes a RISC-V dump's cause and return address",
    "[persistent_log]"
) {
    start_clean();
    xtensa_dump(114);
    auto& s = s_fake.summary;
    s.kind = internal::dump_summary::arch::riscv;
    s.depth = 0;
    s.pc = 0x42005678;
    s.ra = 0x42009abc;
    s.mcause = 5;
    s.mtval = 0x10;
    start_after(reset_reason::panic);
    const pl::fault f = only_fault("panic");
    TEST_ASSERT_TRUE(f.detail() == "mcause=0x00000005 mtval=0x00000010 pc=0x42005678");
    TEST_ASSERT_EQUAL_HEX32(0x42005678, f.exception_pc());
    TEST_ASSERT_EQUAL_size_t(2, f.frames().size());
    TEST_ASSERT_EQUAL_HEX32(0x42005678, f.frames()[0]);
    TEST_ASSERT_EQUAL_HEX32(0x42009abc, f.frames()[1]);
}

TEST_CASE(
    "persistent_log start leaves a dump of another reset, or a broken one",
    "[persistent_log]"
) {
    // The dump can't be for this kind of reset, so the image isn't even read.
    start_clean();
    xtensa_dump(115);
    start_after(reset_reason::watchdog);
    TEST_ASSERT_TRUE(only_fault("watchdog").detail().empty());
    TEST_ASSERT_EQUAL_INT(0, s_fake.crc_reads);
    // When the image isn't complete, or there is none, the image isn't read either.
    start_clean();
    xtensa_dump(116);
    s_fake.check = ESP_ERR_INVALID_SIZE;
    start_after(reset_reason::panic);
    TEST_ASSERT_TRUE(only_fault("panic").task().empty());
    TEST_ASSERT_EQUAL_INT(0, s_fake.crc_reads);
    // An image that can't be read.
    start_clean();
    xtensa_dump(117);
    s_fake.crc_fails = true;
    start_after(reset_reason::panic);
    TEST_ASSERT_TRUE(only_fault("panic").task().empty());
    TEST_ASSERT_EQUAL_UINT32(0, internal::rtc().faults.has_core_dump_crc);
}

TEST_CASE("persistent_log start leaves a dump of another build", "[persistent_log]") {
    start_clean();
    xtensa_dump(118);
    s_fake.summary.elf_sha256[0] = s_fake.summary.elf_sha256[0] == '0' ? '1' : '0';
    start_after(reset_reason::panic);
    // The fault takes nothing from the dump, and nothing from the task that started the log.
    const pl::fault f = only_fault("panic");
    TEST_ASSERT_TRUE(f.detail().empty());
    TEST_ASSERT_TRUE(f.task().empty());
    TEST_ASSERT_EQUAL_HEX32(0, f.exception_pc());
    TEST_ASSERT_EQUAL_size_t(0, f.frames().size());
    TEST_ASSERT_EQUAL_UINT32(0, internal::rtc().faults.has_core_dump_crc);
    // The same holds for a dump that names no build.
    start_clean();
    xtensa_dump(119);
    s_fake.summary.elf_sha256 = {};
    start_after(reset_reason::panic);
    TEST_ASSERT_TRUE(only_fault("panic").detail().empty());
    // The two SHA-256s are compared only as far as the shorter one goes.
    start_clean();
    xtensa_dump(120);
    s_fake.summary.elf_sha256[8] = '\0';
    start_after(reset_reason::panic);
    TEST_ASSERT_FALSE(only_fault("panic").detail().empty());
}

TEST_CASE(
    "persistent_log start uses each dump once, told apart by its whole image",
    "[persistent_log]"
) {
    start_clean();
    xtensa_dump(121);
    start_after(reset_reason::panic);
    TEST_ASSERT_FALSE(only_fault("panic").detail().empty());
    // After another panic with the same image, the dump was already taken, so the fault has no
    // detail.
    TEST_ASSERT_TRUE(pl::try_clear_faults().has_value());
    start_after(reset_reason::panic);
    TEST_ASSERT_TRUE(only_fault("panic").detail().empty());
    // The same summary in another image is a new dump.
    TEST_ASSERT_TRUE(pl::try_clear_faults().has_value());
    s_fake.crc = 122;
    start_after(reset_reason::panic);
    TEST_ASSERT_TRUE(
        only_fault("panic").detail() == "exccause=28 excvaddr=0x00001234 pc=0x42001234"
    );
    TEST_ASSERT_EQUAL_UINT32(122, internal::rtc().faults.core_dump_crc);
}

namespace {

// Checks that a fault took nothing from a dump.
void assert_no_dump(const pl::fault& f) {
    TEST_ASSERT_TRUE(f.detail().empty());
    TEST_ASSERT_TRUE(f.task().empty());
    TEST_ASSERT_EQUAL_HEX32(0, f.exception_pc());
    TEST_ASSERT_EQUAL_size_t(0, f.frames().size());
}

} // namespace

TEST_CASE(
    "persistent_log start doesn't use a dump again after a power cycle",
    "[persistent_log]"
) {
    start_clean();
    xtensa_dump(170);
    start_after(reset_reason::panic);
    TEST_ASSERT_TRUE(only_fault("panic").task() == "pl_task");
    // RTC memory no longer notes the dump, but the fault slots do. A panic that writes no new dump
    // leaves the same image in flash, and the fault takes nothing from it.
    power_cycle();
    TEST_ASSERT_EQUAL_UINT32(0, internal::rtc().faults.has_core_dump_crc);
    start_after(reset_reason::panic);
    auto got = faults();
    TEST_ASSERT_EQUAL_size_t(2, got.size());
    TEST_ASSERT_TRUE(got.back().kind() == "panic");
    assert_no_dump(got.back());
    TEST_ASSERT_EQUAL_UINT32(0, internal::rtc().faults.has_core_dump_crc);
}

TEST_CASE(
    "persistent_log start doesn't use a dump again after a clear and a power cycle",
    "[persistent_log]"
) {
    start_clean();
    xtensa_dump(171);
    start_after(reset_reason::panic);
    TEST_ASSERT_TRUE(only_fault("panic").task() == "pl_task");
    TEST_ASSERT_TRUE(pl::try_clear_faults().has_value());
    power_cycle();
    start_after(reset_reason::panic);
    assert_no_dump(only_fault("panic"));
}

TEST_CASE(
    "persistent_log start doesn't use a dump again once its fault is overwritten",
    "[persistent_log]"
) {
    start_clean();
    xtensa_dump(172);
    start_after(reset_reason::panic);
    TEST_ASSERT_TRUE(only_fault("panic").task() == "pl_task");
    // Faults that take no dump fill every slot, so the panic that took the dump is gone.
    const size_t slots = pl::fault_config{}.slot_count;
    for (size_t i = 0; i < slots; ++i) {
        TEST_ASSERT_TRUE(pl::try_record_fault("plain").value_or(false));
    }
    auto got = faults();
    TEST_ASSERT_EQUAL_size_t(slots, got.size());
    for (const auto& f : got) {
        TEST_ASSERT_TRUE(f.kind() == "plain");
    }
    power_cycle();
    start_after(reset_reason::panic);
    got = faults();
    TEST_ASSERT_EQUAL_size_t(slots, got.size());
    TEST_ASSERT_TRUE(got.back().kind() == "panic");
    assert_no_dump(got.back());
}

TEST_CASE("persistent_log start uses a new dump after a power cycle", "[persistent_log]") {
    start_clean();
    xtensa_dump(173);
    start_after(reset_reason::panic);
    power_cycle();
    // The same summary in another image is a new dump.
    s_fake.crc = 174;
    start_after(reset_reason::panic);
    auto got = faults();
    TEST_ASSERT_EQUAL_size_t(2, got.size());
    TEST_ASSERT_TRUE(got.back().detail() == "exccause=28 excvaddr=0x00001234 pc=0x42001234");
    TEST_ASSERT_TRUE(got.back().task() == "pl_task");
    TEST_ASSERT_EQUAL_size_t(3, got.back().frames().size());
    TEST_ASSERT_EQUAL_UINT32(1, internal::rtc().faults.has_core_dump_crc);
    TEST_ASSERT_EQUAL_UINT32(174, internal::rtc().faults.core_dump_crc);
}

// =============================================================================
// A reset while a fault is recorded
// =============================================================================

namespace {

// Leaves RTC memory as a reset in the middle of a fault record leaves it.
void reset_while_recording() {
    (void)pl::try_stop();
    internal::rtc().faults.recording = 1;
    internal::seal(internal::rtc().faults);
}

constexpr std::string_view interrupted_line =
    " W persistent_log: fault not recorded kind=panic the previous boot reset while recording a "
    "fault\n";

} // namespace

TEST_CASE("persistent_log start notes a reset fault's record in RTC memory", "[persistent_log]") {
    start_clean();
    xtensa_dump(180);
    start_after(reset_reason::panic);
    // The note is set while the dump is read, and cleared once the fault is recorded.
    TEST_ASSERT_EQUAL_INT(1, s_fake.recording_at_crc);
    TEST_ASSERT_EQUAL_INT(0, recording_now());
    TEST_ASSERT_TRUE(only_fault("panic").task() == "pl_task");
    // A repeat clears it too.
    s_fake.crc = 181;
    start_after(reset_reason::panic);
    TEST_ASSERT_EQUAL_INT(1, s_fake.recording_at_crc);
    TEST_ASSERT_EQUAL_INT(0, recording_now());
    // A record that fails clears it too.
    start_after(reset_reason::software);
    auto ram = std::make_shared<pl::ram_sector_store>(8, 1024);
    auto c = reset_config();
    c.storage = std::make_unique<shared_store>(ram);
    c.faults = pl::fault_config{.slot_size = 1024, .slot_count = 2};
    ram->cut_after(0);
    s_fake.crc = 182;
    start_after(reset_reason::panic, std::move(c));
    ram->restore_power();
    TEST_ASSERT_EQUAL_size_t(0, faults().size());
    TEST_ASSERT_EQUAL_INT(1, s_fake.recording_at_crc);
    TEST_ASSERT_EQUAL_INT(0, recording_now());
}

TEST_CASE(
    "persistent_log start doesn't record a fault reset that occurred while a fault was recorded",
    "[persistent_log]"
) {
    start_clean();
    xtensa_dump(183);
    reset_while_recording();
    start_after(reset_reason::panic);
    // Nothing is recorded, and the dump isn't read. The note is cleared, and an entry says that the
    // reset is not recorded.
    TEST_ASSERT_EQUAL_size_t(0, faults().size());
    TEST_ASSERT_EQUAL_INT(0, s_fake.crc_reads);
    TEST_ASSERT_EQUAL_INT(0, recording_now());
    std::string all = read_all();
    TEST_ASSERT_EQUAL_size_t(1, occurrences(all, interrupted_line));
    TEST_ASSERT_EQUAL_size_t(0, occurrences(all, "fault kind=panic"));
    TEST_ASSERT_EQUAL_size_t(0, occurrences(all, "reset reason="));
    // The reset's kind is suppressed, so another panic is a repeat.
    start_after(reset_reason::brownout);
    s_fake.crc = 184;
    start_after(reset_reason::panic);
    TEST_ASSERT_EQUAL_size_t(1, faults().size());
    TEST_ASSERT_TRUE(faults().back().kind() == "brownout");
    all = read_all();
    TEST_ASSERT_EQUAL_size_t(1, occurrences(all, " W persistent_log: fault repeat kind=panic "));
    TEST_ASSERT_EQUAL_size_t(1, occurrences(all, interrupted_line));
    // After a reset that isn't a fault, the next panic is recorded as usual.
    start_after(reset_reason::software);
    s_fake.crc = 185;
    start_after(reset_reason::panic);
    auto got = faults();
    TEST_ASSERT_EQUAL_size_t(2, got.size());
    TEST_ASSERT_TRUE(got.back().kind() == "panic");
    TEST_ASSERT_TRUE(got.back().task() == "pl_task");
    TEST_ASSERT_EQUAL_UINT32(185, internal::rtc().faults.core_dump_crc);
}

TEST_CASE(
    "persistent_log start takes another reset as usual after one during a fault record",
    "[persistent_log]"
) {
    start_clean();
    start_after(reset_reason::panic);
    TEST_ASSERT_EQUAL_size_t(1, faults().size());
    // The note is cleared. The reset is logged by name and lifts the suppression of the fault
    // resets' kinds.
    reset_while_recording();
    start_after(reset_reason::software);
    TEST_ASSERT_EQUAL_INT(0, recording_now());
    std::string all = read_all();
    TEST_ASSERT_EQUAL_size_t(1, occurrences(all, " I persistent_log: reset reason=software\n"));
    TEST_ASSERT_EQUAL_size_t(0, occurrences(all, "fault not recorded"));
    start_after(reset_reason::panic);
    TEST_ASSERT_EQUAL_size_t(2, faults().size());
    // A wake from deep sleep clears the note and adds nothing.
    TEST_ASSERT_TRUE(pl::try_clear().has_value());
    reset_while_recording();
    start_after(reset_reason::deep_sleep);
    TEST_ASSERT_EQUAL_INT(0, recording_now());
    TEST_ASSERT_TRUE(read_all().empty());
    // Without fault slots, a fault reset clears the note and is only logged by name.
    start_clean();
    reset_while_recording();
    auto c = reset_config();
    c.faults = std::nullopt;
    start_after(reset_reason::brownout, std::move(c));
    TEST_ASSERT_EQUAL_INT(0, recording_now());
    all = read_all();
    TEST_ASSERT_EQUAL_size_t(1, occurrences(all, " I persistent_log: reset reason=brownout\n"));
    TEST_ASSERT_EQUAL_size_t(0, occurrences(all, "fault not recorded"));
}

TEST_CASE("persistent_log record_fault notes its record in RTC memory", "[persistent_log]") {
    start_clean();
    auto ram = std::make_shared<pl::ram_sector_store>(8, 1024);
    auto c = reset_config();
    c.storage = std::make_unique<shared_store>(ram);
    c.faults = pl::fault_config{.slot_size = 1024, .slot_count = 2};
    start_after(reset_reason::deep_sleep, std::move(c));
    // The note is set while the slot is erased, and cleared once the fault is recorded.
    s_recording_at_erase = -1;
    TEST_ASSERT_TRUE(pl::try_record_fault("pl_k", pl::suppress_repeats).value_or(false));
    TEST_ASSERT_EQUAL_INT(1, s_recording_at_erase);
    TEST_ASSERT_EQUAL_INT(0, recording_now());
    // A repeat, a kind that is not valid, and a record that fails clear it too.
    TEST_ASSERT_FALSE(pl::try_record_fault("pl_k").value_or(true));
    TEST_ASSERT_EQUAL_INT(0, recording_now());
    TEST_ASSERT_TRUE(pl::try_record_fault("bad kind").error() == idfxx::errc::invalid_arg);
    TEST_ASSERT_EQUAL_INT(0, recording_now());
    ram->cut_after(0);
    TEST_ASSERT_FALSE(pl::try_record_fault("pl_j").has_value());
    ram->restore_power();
    TEST_ASSERT_EQUAL_INT(0, recording_now());
    // A note that a reset left, and that start has not yet taken, stays set through a record.
    internal::rtc().faults.recording = 1;
    internal::seal(internal::rtc().faults);
    s_recording_at_erase = -1;
    TEST_ASSERT_TRUE(pl::try_record_fault("pl_j").value_or(false));
    TEST_ASSERT_EQUAL_INT(1, s_recording_at_erase);
    TEST_ASSERT_EQUAL_INT(1, recording_now());
    internal::rtc().faults.recording = 0;
    internal::seal(internal::rtc().faults);
}

namespace {

// The fault record as it was before it held the note of a record and the reset kinds' bits.
struct old_fault_record {
    static constexpr uint32_t record_magic = internal::fault_record::record_magic;

    uint32_t magic;
    uint32_t has_core_dump_crc;
    uint32_t core_dump_crc;
    pl::fault_memory<CONFIG_IDFXX_PERSISTENT_LOG_SUPPRESSED_FAULTS> suppressed;
    uint32_t crc;
};
static_assert(sizeof(old_fault_record) < sizeof(internal::fault_record));

} // namespace

TEST_CASE("persistent_log start rejects a fault record of an older layout", "[persistent_log]") {
    (void)pl::try_stop();
    old_fault_record old{};
    old.has_core_dump_crc = 1;
    old.core_dump_crc = 190;
    old.suppressed.clear();
    old.suppressed.remember(0x1234);
    internal::seal(old);
    TEST_ASSERT_TRUE(internal::sealed(old));
    // The magic is the same, but the CRC covers more words, and is read further on.
    auto& record = internal::rtc().faults;
    std::memset(&record, 0, sizeof record);
    std::memcpy(&record, &old, sizeof old);
    TEST_ASSERT_FALSE(internal::sealed(record));
    // The check finds the record not valid, and zeroes it.
    internal::check_rtc(false);
    TEST_ASSERT_TRUE(internal::valid(record));
    TEST_ASSERT_EQUAL_UINT32(0, record.has_core_dump_crc);
    TEST_ASSERT_EQUAL_UINT32(0, record.core_dump_crc);
    TEST_ASSERT_EQUAL_UINT32(0, record.recording);
    TEST_ASSERT_EQUAL_UINT32(0, record.reset_kinds);
    TEST_ASSERT_FALSE(record.suppressed.holds(0x1234));
}

// =============================================================================
// The reset kinds' own suppression
// =============================================================================

TEST_CASE(
    "persistent_log reset kinds and other kinds don't take each other's room",
    "[persistent_log]"
) {
    constexpr int most = CONFIG_IDFXX_PERSISTENT_LOG_SUPPRESSED_FAULTS;
    char kind[16];
    // Other kinds fill the room for suppressed kinds, and more. The panic stays suppressed.
    start_clean();
    start_after(reset_reason::panic);
    for (int i = 0; i <= most; ++i) {
        std::snprintf(kind, sizeof kind, "pl_k%d", i);
        TEST_ASSERT_TRUE(pl::try_record_fault(kind, pl::suppress_repeats).value_or(false));
    }
    start_after(reset_reason::panic);
    TEST_ASSERT_EQUAL_size_t(
        1, occurrences(read_all(), " W persistent_log: fault repeat kind=panic\n")
    );
    // Every reset kind is suppressed after other kinds fill the room. The other kinds all stay
    // suppressed.
    start_clean();
    start_after(reset_reason::deep_sleep);
    for (int i = 0; i < most; ++i) {
        std::snprintf(kind, sizeof kind, "pl_k%d", i);
        TEST_ASSERT_TRUE(pl::try_record_fault(kind, pl::suppress_repeats).value_or(false));
    }
    for (auto reason : {
             reset_reason::panic,
             reset_reason::interrupt_watchdog,
             reset_reason::task_watchdog,
             reset_reason::watchdog,
             reset_reason::brownout,
             reset_reason::power_glitch,
             reset_reason::cpu_lockup,
         }) {
        start_after(reason);
    }
    TEST_ASSERT_EQUAL_HEX32(0x7f, internal::rtc().faults.reset_kinds);
    for (int i = 0; i < most; ++i) {
        std::snprintf(kind, sizeof kind, "pl_k%d", i);
        TEST_ASSERT_FALSE(pl::try_record_fault(kind).value_or(true));
    }
}

TEST_CASE(
    "persistent_log app faults of a reset kind use the reset kind's bit",
    "[persistent_log]"
) {
    start_clean();
    start_after(reset_reason::deep_sleep);
    TEST_ASSERT_TRUE(pl::try_record_fault("panic", pl::suppress_repeats).value_or(false));
    TEST_ASSERT_EQUAL_HEX32(1, internal::rtc().faults.reset_kinds);
    for (const auto& slot : internal::rtc().faults.suppressed.slots) {
        TEST_ASSERT_EQUAL_HEX32(0, slot.kind);
    }
    // A panic reset is then a repeat.
    start_after(reset_reason::panic);
    TEST_ASSERT_EQUAL_size_t(1, faults().size());
    TEST_ASSERT_EQUAL_size_t(
        1, occurrences(read_all(), " W persistent_log: fault repeat kind=panic\n")
    );
}

TEST_CASE(
    "persistent_log lift_suppression and other resets lift a reset kind's suppression",
    "[persistent_log]"
) {
    start_clean();
    start_after(reset_reason::panic);
    start_after(reset_reason::brownout);
    TEST_ASSERT_EQUAL_HEX32(0x11, internal::rtc().faults.reset_kinds);
    pl::lift_suppression("panic");
    TEST_ASSERT_EQUAL_HEX32(0x10, internal::rtc().faults.reset_kinds);
    TEST_ASSERT_EQUAL_size_t(
        1, occurrences(read_all(), " I persistent_log: fault suppression lifted kind=panic\n")
    );
    start_after(reset_reason::panic);
    TEST_ASSERT_EQUAL_size_t(3, faults().size());
    // A reset that isn't a fault lifts the suppression of every reset kind.
    start_after(reset_reason::software);
    TEST_ASSERT_EQUAL_HEX32(0, internal::rtc().faults.reset_kinds);
    TEST_ASSERT_TRUE(internal::valid(internal::rtc().faults));
    // A clear of the faults lifts it too.
    start_after(reset_reason::cpu_lockup);
    TEST_ASSERT_EQUAL_HEX32(0x40, internal::rtc().faults.reset_kinds);
    TEST_ASSERT_TRUE(pl::try_clear_faults().has_value());
    TEST_ASSERT_EQUAL_HEX32(0, internal::rtc().faults.reset_kinds);
}

// =============================================================================
// When and where a reset fault occurred
// =============================================================================

TEST_CASE(
    "persistent_log a reset fault has the boot and wake of the boot that crashed",
    "[persistent_log]"
) {
    start_clean();
    start_after(reset_reason::power_on, clock_config(5));
    start_after(reset_reason::deep_sleep, clock_config(5));
    TEST_ASSERT_EQUAL_UINT32(1, internal::rtc().wake.wake);
    start_after(reset_reason::panic, clock_config(6));
    const pl::fault f = only_fault("panic");
    TEST_ASSERT_TRUE(f.caused_reset());
    TEST_ASSERT_TRUE(f.boot() == 5u);
    TEST_ASSERT_TRUE(f.wake() == 1u);
    // The fault's entry in the log has the stamp of the boot that recorded the fault.
    TEST_ASSERT_TRUE(read_all().contains("6.0 +"));

    // A fault that record_fault records didn't cause a reset, and every value is known.
    s_fake.wall = t0;
    TEST_ASSERT_TRUE(pl::try_record_fault("pl_after").value_or(false));
    const pl::fault g = faults().back();
    TEST_ASSERT_TRUE(g.kind() == "pl_after");
    TEST_ASSERT_FALSE(g.caused_reset());
    TEST_ASSERT_TRUE(g.boot() == 6u);
    TEST_ASSERT_TRUE(g.wake() == 0u);
    TEST_ASSERT_TRUE(g.uptime().has_value());
    TEST_ASSERT_TRUE(g.wall_time() == t0);
    TEST_ASSERT_FALSE(pl::testing::header_line(g).contains("reset="));
}

TEST_CASE(
    "persistent_log a reset fault has the time of the reset that the RTC timer measures",
    "[persistent_log]"
) {
    start_clean();
    start_crashing_boot();
    // This boot's uptime began 3 s after the last refresh, and it is 1 s now. The recording
    // boot's wall clock doesn't stamp the fault.
    s_fake.uptime_us = 1'000'000;
    s_fake.rtc_us = 100'000'000 + 3'000'000 + 1'000'000;
    s_fake.wall = t0 + std::chrono::hours(1);
    start_after(reset_reason::panic, clock_config(6));
    const pl::fault f = only_fault("panic");
    TEST_ASSERT_TRUE(f.boot() == 5u);
    TEST_ASSERT_TRUE(f.uptime() == std::chrono::milliseconds(8000));
    TEST_ASSERT_TRUE(f.wall_time() == t0 + std::chrono::seconds(3));
    // The fault's entry in the log has the recording boot's wall clock.
    TEST_ASSERT_EQUAL_size_t(
        1,
        occurrences(read_all(), " 2026-01-01T11:00:00Z E persistent_log: fault kind=panic\n")
    );
}

TEST_CASE("persistent_log a flush refreshes the time of the reset fault", "[persistent_log]") {
    start_clean();
    s_fake.uptime_us = 5'000'000;
    s_fake.rtc_us = 100'000'000;
    s_fake.wall = t0;
    start_after(reset_reason::power_on, clock_config(5));
    // A flush with nothing to write still refreshes the time record.
    s_fake.uptime_us = 9'000'000;
    s_fake.rtc_us = 104'000'000;
    s_fake.wall = t0 + std::chrono::seconds(4);
    TEST_ASSERT_TRUE(pl::try_flush().has_value());
    const auto& t = internal::rtc().time;
    TEST_ASSERT_TRUE(internal::valid(t));
    TEST_ASSERT_EQUAL_UINT32(9'000'000, static_cast<uint32_t>(t.uptime_us.value()));
    TEST_ASSERT_EQUAL_UINT32(104'000'000, static_cast<uint32_t>(t.rtc_us.value()));
    TEST_ASSERT_EQUAL_UINT32(1, t.has_wall);
    TEST_ASSERT_EQUAL_UINT32(0, t.sleeping);
    TEST_ASSERT_TRUE(pl::try_stop().has_value());
    // The reset is 2 s after the flush.
    s_fake.uptime_us = 500'000;
    s_fake.rtc_us = 104'000'000 + 2'000'000 + 500'000;
    start_after(reset_reason::task_watchdog, clock_config(6));
    const pl::fault f = only_fault("task_watchdog");
    TEST_ASSERT_TRUE(f.uptime() == std::chrono::milliseconds(11000));
    TEST_ASSERT_TRUE(f.wall_time() == t0 + std::chrono::seconds(6));
}

TEST_CASE(
    "persistent_log a reset fault has no time when the RTC timer went back",
    "[persistent_log]"
) {
    start_clean();
    start_crashing_boot();
    s_fake.uptime_us = 1'000'000;
    s_fake.rtc_us = 50'000'000;
    start_after(reset_reason::watchdog, clock_config(6));
    const pl::fault f = only_fault("watchdog");
    TEST_ASSERT_TRUE(f.boot() == 5u);
    TEST_ASSERT_TRUE(f.wake() == 0u);
    TEST_ASSERT_FALSE(f.uptime().has_value());
    TEST_ASSERT_FALSE(f.wall_time().has_value());
    const std::string line = pl::testing::header_line(f);
    TEST_ASSERT_TRUE(line.contains(" boot=5 wake=0 utc=none uptime=none "));
}

TEST_CASE(
    "persistent_log a reset fault after a boot without the log has no boot, time or firmware",
    "[persistent_log]"
) {
    start_clean();
    start_crashing_boot();
    // A boot that resets before it starts the log.
    internal::begin_boot();
    s_fake.uptime_us = 1'000'000;
    s_fake.rtc_us = 110'000'000;
    start_after(reset_reason::panic, clock_config(6));
    const pl::fault f = only_fault("panic");
    TEST_ASSERT_TRUE(f.caused_reset());
    TEST_ASSERT_FALSE(f.boot().has_value());
    TEST_ASSERT_FALSE(f.wake().has_value());
    TEST_ASSERT_FALSE(f.uptime().has_value());
    TEST_ASSERT_FALSE(f.wall_time().has_value());
    TEST_ASSERT_TRUE(f.version().empty());
    TEST_ASSERT_TRUE(std::ranges::all_of(f.elf_sha256(), [](std::byte b) {
        return b == std::byte{0};
    }));
    const std::string line = pl::testing::header_line(f);
    TEST_ASSERT_TRUE(line.contains(" boot=none wake=none utc=none uptime=none version=\"\" "));
    TEST_ASSERT_TRUE(line.contains(" elf=0000000000000000 "));
    TEST_ASSERT_TRUE(line.ends_with(" reset=1"));

    // With a dump of this build, the version and the ELF SHA-256 are this build's.
    start_clean();
    start_crashing_boot();
    internal::begin_boot();
    xtensa_dump(200);
    start_after(reset_reason::panic, clock_config(6));
    const pl::fault d = only_fault("panic");
    TEST_ASSERT_TRUE(d.task() == "pl_task");
    TEST_ASSERT_FALSE(d.boot().has_value());
    const auto build = pl::testing::this_build();
    TEST_ASSERT_TRUE(d.version() == build.version);
    TEST_ASSERT_EQUAL_MEMORY(build.elf_sha256.data(), d.elf_sha256().data(), 8);
}

TEST_CASE(
    "persistent_log a reset fault during deep sleep has no uptime",
    "[persistent_log]"
) {
    start_clean();
    start_crashing_boot();
    // Deep sleep begins 1 s after the last refresh. The hook notes the sleep, and reads no clock.
    s_fake.uptime_us = 6'000'000;
    s_fake.rtc_us = 101'000'000;
    internal::deep_sleep_hook();
    const auto& t = internal::rtc().time;
    TEST_ASSERT_TRUE(internal::valid(t));
    TEST_ASSERT_EQUAL_UINT32(1, t.sleeping);
    TEST_ASSERT_EQUAL_UINT32(5'000'000, static_cast<uint32_t>(t.uptime_us.value()));
    TEST_ASSERT_EQUAL_UINT32(100'000'000, static_cast<uint32_t>(t.rtc_us.value()));
    // A brownout 10 s into the sleep. The boot after it is 0.5 s into its uptime.
    s_fake.uptime_us = 500'000;
    s_fake.rtc_us = 101'000'000 + 10'000'000 + 500'000;
    start_after(reset_reason::brownout, clock_config(6));
    const pl::fault f = only_fault("brownout");
    TEST_ASSERT_TRUE(f.boot() == 5u);
    TEST_ASSERT_FALSE(f.uptime().has_value());
    TEST_ASSERT_TRUE(f.wall_time() == t0 + std::chrono::seconds(11));

    // The hook does nothing when the time record isn't valid.
    internal::begin_boot();
    internal::deep_sleep_hook();
    TEST_ASSERT_FALSE(internal::valid(internal::rtc().time));
}

namespace {

// Gives the identity record the version "pl-crashed-1.0" and an ELF SHA-256 that starts with
// 123456789abcdef0, as if another firmware wrote it.
void crashed_firmware() {
    auto& id = internal::rtc().identity;
    TEST_ASSERT_TRUE(internal::valid(id));
    std::memset(id.version.data(), 0, sizeof id.version);
    std::memcpy(id.version.data(), crashed_version.data(), crashed_version.size());
    std::memcpy(id.elf_sha256.data(), crashed_elf.data(), crashed_elf.size());
    internal::seal(id);
}

} // namespace

TEST_CASE(
    "persistent_log a reset fault has the firmware that crashed",
    "[persistent_log]"
) {
    start_clean();
    start_crashing_boot();
    crashed_firmware();
    // A dump of the firmware that crashed is taken, whatever the case of its hex digits.
    xtensa_dump(201);
    s_fake.summary.elf_sha256 = {};
    std::memcpy(s_fake.summary.elf_sha256.data(), "123456789ABCDEF0", 16);
    start_after(reset_reason::panic, clock_config(6));
    const pl::fault f = only_fault("panic");
    TEST_ASSERT_TRUE(f.version() == crashed_version);
    TEST_ASSERT_EQUAL_MEMORY(crashed_elf.data(), f.elf_sha256().data(), 8);
    TEST_ASSERT_TRUE(f.task() == "pl_task");
    TEST_ASSERT_TRUE(pl::testing::header_line(f).contains(" version=\"pl-crashed-1.0\" "));

    // A dump of this build is not taken when another firmware crashed.
    start_clean();
    start_crashing_boot();
    crashed_firmware();
    xtensa_dump(202);
    start_after(reset_reason::panic, clock_config(6));
    const pl::fault g = only_fault("panic");
    assert_no_dump(g);
    TEST_ASSERT_TRUE(g.version() == crashed_version);
    TEST_ASSERT_EQUAL_INT(1, s_fake.crc_reads);
}

// =============================================================================
// A reset during a flush
// =============================================================================

namespace {

// Where a reset stops a flush, and what RTC memory held at that moment. Once armed, the reset comes
// at the first store write that `at` accepts. That write stores only `budget` of its bytes, and
// every later access fails, as with the power off. Without `at`, RTC memory is copied after each
// write. The last copy is then what a reset after the flush's last write leaves. With
// `before_text`, the reset comes instead at the first write of the flush's text, which is the
// first write while the flush record is armed. That write stores nothing, and RTC memory is as it
// was after the write before it. Apart from the reset, each write that `fail_write` accepts fails
// and stores nothing, as with a flash error, and each read that `fail_read` accepts fails.
// What a test sets up, which reset_during_flush() clears. It is apart from the copy of RTC memory,
// so that clearing it doesn't put a copy of the ring on the stack.
struct flush_reset_setup {
    bool armed = false;
    std::function<bool(size_t offset)> at;
    size_t budget = 0;
    bool before_text = false;
    std::function<bool(size_t offset)> fail_write;
    std::function<bool(size_t offset)> fail_read;
    // RTC memory has been copied.
    bool kept = false;
};

struct flush_reset : flush_reset_setup {
    internal::ring_type ring;
    internal::rtc_state rtc;
};

flush_reset s_reset;

void keep_rtc() {
    s_reset.ring = internal::rtc_ring();
    s_reset.rtc = internal::rtc();
    s_reset.kept = true;
}

// A store that passes each call on to a RAM store that the test keeps, and that brings the reset
// that s_reset sets up.
class flush_reset_store final : public pl::sector_store {
public:
    explicit flush_reset_store(std::shared_ptr<pl::ram_sector_store> ram)
        : sector_store(ram->size(), ram->sector_size(), ram->write_size())
        , _ram(std::move(ram)) {}

private:
    // Whether s_reset fails a read at `offset`.
    static bool _fails_read(size_t offset) {
        return s_reset.fail_read && s_reset.fail_read(offset);
    }

    idfxx::result<void> do_read(size_t offset, idfxx::byte_span dst) const override {
        if (_fails_read(offset)) {
            return idfxx::error(idfxx::errc::fail);
        }
        return _ram->try_read(offset, dst);
    }
    idfxx::result<void> do_read_raw(size_t offset, idfxx::byte_span dst) const override {
        if (_fails_read(offset)) {
            return idfxx::error(idfxx::errc::fail);
        }
        return _ram->try_read_raw(offset, dst);
    }
    idfxx::result<void> do_write(size_t offset, idfxx::byte_view src) override {
        if (s_reset.fail_write && !_ram->cut() && s_reset.fail_write(offset)) {
            return idfxx::error(idfxx::errc::fail);
        }
        if (!s_reset.armed || (s_reset.at && s_reset.kept) || _ram->cut()) {
            return _ram->try_write(offset, src);
        }
        if (s_reset.before_text && internal::rtc().flush.armed == 1) {
            _ram->cut_after(0);
            return _ram->try_write(offset, src);
        }
        if (s_reset.at) {
            if (s_reset.at(offset)) {
                keep_rtc();
                _ram->cut_after(s_reset.budget);
            }
            return _ram->try_write(offset, src);
        }
        auto written = _ram->try_write(offset, src);
        keep_rtc();
        return written;
    }
    idfxx::result<void> do_erase_sector(size_t index) override {
        return _ram->try_erase_sector(index);
    }

    std::shared_ptr<pl::ram_sector_store> _ram;
};

constexpr size_t reset_sector = 1024;
// The log has the store's first 8 sectors, and the fault slots the other 8.
constexpr size_t reset_log_sectors = 8;

pl::config flush_reset_config(std::shared_ptr<pl::ram_sector_store> ram, size_t slots = 2) {
    auto c = reset_config();
    c.storage = std::make_unique<flush_reset_store>(std::move(ram));
    c.faults = pl::fault_config{.slot_size = 4 * reset_sector, .slot_count = slots};
    return c;
}

// The text of line `i` of the flush that the reset stops. Each entry is about 70 bytes.
std::string flushed_line(int i) {
    std::array<char, 32> head;
    const int n = std::snprintf(head.data(), head.size(), "pl flushed %02d ", i);
    return std::string(head.data(), static_cast<size_t>(n)) +
        std::string(40, static_cast<char>('a' + i % 26));
}

// The number of lines in the flush. They are about 1260 bytes, so they fill the rest of the head
// sector and go on into the next one. They fit in the ring with the lines flushed before them.
constexpr int flushed_count = 18;

// The offset in the store of the first record in the sector after the hint's sector.
size_t next_sector_records(const internal::hint_record& h) {
    return (h.head.sector + 1) % reset_log_sectors * reset_sector + pl::sector_header_size;
}

// Sets up the reset at the first record of the sector after the hint's sector. It is an `arm` for
// reset_during_flush().
void reset_at_next_sector(const internal::hint_record& h) {
    const size_t next = next_sector_records(h);
    s_reset.at = [next](size_t offset) { return offset == next; };
}

struct reset_options {
    // The number of lines in the flush.
    int count = flushed_count;
    // Called before the start after the reset records the panic.
    std::function<void()> before_take;
    // The number of fault slots when the log starts after the reset. With another number, the log
    // has another size.
    size_t restart_slots = 2;
    // The flush is the first flush to the new store, so the log is empty when the flush begins.
    bool empty_log = false;
    // The log ends partway through a line when the flush begins. An earlier flush failed to write
    // the next sector's first record, and the log went on without a restart.
    bool open_line = false;
    // The reset that the start after the reset finds. After a wake from deep sleep, the start adds
    // no lines, and the counts in RTC memory are kept.
    reset_reason reason = reset_reason::panic;
    // Called after RTC memory is put back as the reset left it, before the start after the reset.
    std::function<void(pl::ram_sector_store&)> before_restart;
};

// Runs a boot that a reset stops during a flush, then the start after the reset. The boot starts
// the log on a new store, and flushes lines that leave the log's head partway through a sector
// (unless the options ask for an empty log). Then it appends the lines of the flush, and flushes
// them with the reset that `arm` sets up in s_reset. `arm` is given the hint that the earlier flush
// left, which holds the log's head. After the reset, nothing more reaches flash, and RTC memory is
// put back as the reset left it. The start after the reset finds the reset that the options give,
// a panic by default. Returns the store.
std::shared_ptr<pl::ram_sector_store> reset_during_flush(
    const std::function<void(const internal::hint_record&)>& arm,
    reset_options o = {}
) {
    static_cast<flush_reset_setup&>(s_reset) = {};
    start_clean();
    auto ram = std::make_shared<pl::ram_sector_store>(2 * reset_log_sectors, reset_sector);
    start_after(reset_reason::power_on, flush_reset_config(ram));
    if (!o.empty_log) {
        TEST_ASSERT_TRUE(pl::try_clear().has_value());
        for (int i = 0; i < 8; ++i) {
            pl::append("pl before the flush 0123456789abcdefghijklmnopqrstuvwxyz");
        }
        TEST_ASSERT_TRUE(pl::try_flush().has_value());
        TEST_ASSERT_EQUAL_UINT32(0, internal::rtc().flush.armed);
    }
    if (o.open_line) {
        // The lines fill the head sector, and the write of the next sector's first record fails.
        // The record in the head sector ends partway through a line.
        const size_t next = next_sector_records(internal::rtc().hint);
        for (int i = 0; i < 10; ++i) {
            pl::append("pl open line " + std::string(60, 'O'));
        }
        s_reset.fail_write = [next](size_t offset) { return offset == next; };
        TEST_ASSERT_FALSE(pl::try_flush().has_value());
        s_reset.fail_write = nullptr;
    }
    for (int i = 0; i < o.count; ++i) {
        pl::append(flushed_line(i));
    }
    arm(internal::rtc().hint);
    s_reset.armed = true;
    (void)pl::try_flush();
    s_reset.armed = false;
    s_reset.fail_write = nullptr;
    TEST_ASSERT_TRUE(s_reset.kept);

    ram->cut_after(0);
    (void)pl::try_stop();
    ram->restore_power();
    internal::rtc_ring() = s_reset.ring;
    internal::rtc() = s_reset.rtc;
    if (o.before_restart) {
        o.before_restart(*ram);
    }
    s_fake.before_take = std::move(o.before_take);
    start_after(o.reason, flush_reset_config(ram, o.restart_slots));
    s_reset.fail_read = nullptr;
    // The start disarmed the flush record.
    TEST_ASSERT_TRUE(internal::valid(internal::rtc().flush));
    TEST_ASSERT_EQUAL_UINT32(0, internal::rtc().flush.armed);
    return ram;
}

// Whether `offset` is the offset in the store of the first record of a sector.
bool first_record(size_t offset) {
    return offset % reset_sector == pl::sector_header_size;
}

// The line that reports `n` bytes lost, after its stamp.
std::string loss_line(uint64_t n) {
    return " W persistent_log: dropped " + std::to_string(n) + " bytes\n";
}

// The number of lines in `all` that report a loss.
size_t loss_lines(std::string_view all) {
    return occurrences(all, " W persistent_log: dropped ");
}

// The bytes lost that the counts in RTC memory hold.
uint64_t counted_dropped() {
    auto st = pl::try_status();
    TEST_ASSERT_TRUE(st.has_value());
    return st->dropped;
}

// The number of bytes of text of the flush that the flush record in `r` holds.
uint32_t armed_length(const internal::rtc_state& r) {
    return internal::ring_type::distance(r.flush.begin, r.flush.end);
}

// Checks that each line of `all` that holds text of the flush's lines starts with a stamp. The
// oldest line in the ring that a flush leaves out has lost its start, so it would fail the check
// if it were written.
void assert_no_fragment(std::string_view all) {
    for (size_t at = 0; at < all.size();) {
        const size_t nl = all.find('\n', at);
        const size_t end = nl == std::string_view::npos ? all.size() : nl;
        const std::string_view line = all.substr(at, end - at);
        at = end + 1;
        if (line.contains("pl flushed ")) {
            TEST_ASSERT_TRUE_MESSAGE(line.starts_with("3."), std::string(line).c_str());
            continue;
        }
        for (char c = 'a'; c <= 'z'; ++c) {
            TEST_ASSERT_FALSE_MESSAGE(
                line.contains(std::string(5, c)), std::string(line).c_str()
            );
        }
    }
}

// Checks that `text` holds lines `from` to `to` (not included) of the flush, each whole and once.
// With `cut`, one line may be there whole twice. The flush wrote the first part of that line before
// the reset, and the start ended that part with a newline. When that part ended just before the
// line's newline, it reads as the whole line.
void assert_each_once(std::string_view text, bool cut, int from = 0, int to = flushed_count) {
    int twice = 0;
    for (int i = from; i < to; ++i) {
        const size_t n = occurrences(text, flushed_line(i) + "\n");
        TEST_ASSERT_TRUE_MESSAGE(n == 1 || (cut && n == 2), flushed_line(i).c_str());
        twice += n == 2 ? 1 : 0;
    }
    TEST_ASSERT_TRUE(twice <= 1);
}

// Checks that the log in `all` holds the flush's last line before the entry of the panic, which
// the start after the reset adds.
void assert_before_panic(std::string_view all) {
    const size_t last = all.rfind(flushed_line(flushed_count - 1) + "\n");
    const size_t panic = all.find(" E persistent_log: fault kind=panic\n");
    TEST_ASSERT_TRUE(last != std::string_view::npos && panic != std::string_view::npos);
    TEST_ASSERT_TRUE(last < panic);
}

// Returns the context of the only fault, which is the panic.
std::string panic_context() {
    auto r = pl::try_read_faults();
    TEST_ASSERT_TRUE(r.has_value());
    pl::fault f;
    TEST_ASSERT_TRUE(r->try_next(f).value_or(false));
    TEST_ASSERT_TRUE(f.kind() == "panic");
    std::string context;
    std::array<char, 256> chunk;
    while (true) {
        auto n = r->try_next_context_text(chunk);
        TEST_ASSERT_TRUE(n.has_value());
        if (n->empty()) {
            break;
        }
        context.append(*n);
    }
    TEST_ASSERT_FALSE(r->try_next(f).value_or(true));
    return context;
}

// Checks that the panic's context and the log each hold the flush's lines, each whole and once (see
// assert_each_once() for `cut`), and that the log reports no loss. Returns the log.
std::string assert_recovered(bool cut) {
    assert_each_once(panic_context(), cut);
    std::string all = read_all();
    assert_each_once(all, cut);
    TEST_ASSERT_EQUAL_size_t(0, loss_lines(all));
    return all;
}

} // namespace

TEST_CASE(
    "persistent_log a reset before a flush's lines reach flash leaves them to the next flush",
    "[persistent_log]"
) {
    // The reset comes at the first write of the lines, before it stores anything, or 8 bytes into
    // it, which tears the first record.
    for (size_t budget : {size_t{0}, size_t{8}}) {
        reset_during_flush([budget](const internal::hint_record&) {
            s_reset.at = [](size_t) { return true; };
            s_reset.budget = budget;
        });
        TEST_ASSERT_EQUAL_UINT32(1, s_reset.rtc.flush.armed);
        assert_before_panic(assert_recovered(false));
    }
}

TEST_CASE(
    "persistent_log a reset between two records of a flush leaves the rest to the next flush",
    "[persistent_log]"
) {
    // The lines fill the head sector, and the reset comes before the first record of the next
    // sector, after that sector is started.
    reset_during_flush(reset_at_next_sector);
    TEST_ASSERT_EQUAL_UINT32(1, s_reset.rtc.flush.armed);
    assert_before_panic(assert_recovered(true));
}

TEST_CASE(
    "persistent_log a reset after a flush's last write writes nothing again",
    "[persistent_log]"
) {
    // RTC memory is as it was after the last write, before the flush disarmed its record.
    reset_during_flush([](const internal::hint_record&) {});
    TEST_ASSERT_EQUAL_UINT32(1, s_reset.rtc.flush.armed);
    assert_recovered(false);
}

TEST_CASE(
    "persistent_log a flush before a reset's fault is recorded writes the stopped flush's rest",
    "[persistent_log]"
) {
    // A flush, as the writer task's flush can, runs after the start has opened the log and
    // before the task that records the panic takes the flash lock. The rest of the stopped flush
    // is then in flash, and the panic's context holds it from there.
    bool flushed = false;
    reset_options o;
    o.before_take = [&flushed] {
        flushed = pl::try_flush().has_value() && internal::rtc_ring().unflushed() == 0;
    };
    reset_during_flush(reset_at_next_sector, std::move(o));
    TEST_ASSERT_TRUE(flushed);
    assert_recovered(true);
}

namespace {

// The number of lines of a flush that overflow the ring, and the number of its newest lines that
// are still in the ring after the flush.
constexpr int lossy_count = static_cast<int>(2 * CONFIG_IDFXX_PERSISTENT_LOG_RTC_RING_SIZE / 70);
constexpr int lossy_kept = static_cast<int>(CONFIG_IDFXX_PERSISTENT_LOG_RTC_RING_SIZE / 100);

// Runs reset_during_flush() with lines that overflow the ring, so that the flush first writes the
// line that reports the loss. The start after the reset is a wake from deep sleep, so that it adds
// no lines, and the counts in RTC memory are kept. Then a flush writes what the ring holds. Returns
// the number of bytes that the stopped flush counted as lost.
uint64_t reset_during_lossy_flush(
    const std::function<void(const internal::hint_record&)>& arm,
    reset_options o = {}
) {
    o.count = lossy_count;
    o.reason = reset_reason::deep_sleep;
    uint64_t before = 0;
    reset_during_flush(
        [&before, &arm](const internal::hint_record& h) {
            before = internal::rtc().counters.dropped.value();
            TEST_ASSERT_TRUE(internal::rtc_ring().pending().lost > 0);
            arm(h);
        },
        std::move(o)
    );
    TEST_ASSERT_TRUE(pl::try_flush().has_value());
    TEST_ASSERT_EQUAL_size_t(0, internal::rtc_ring().unflushed());
    const uint64_t lost = s_reset.rtc.counters.dropped.value() - before;
    TEST_ASSERT_TRUE(lost > 0);
    return lost;
}

// Checks the log after a reset that came before the ring marked the loss as reported. The next
// flush reports the loss, so the log holds at least one line that reports it, and no other loss.
// The ring's newest lines are each in the log once, and no part of the line that the flush left out
// is in the log.
void assert_loss_reported_again(uint64_t lost) {
    TEST_ASSERT_EQUAL_UINT32(0, s_reset.rtc.flush.armed);
    const std::string all = read_all();
    TEST_ASSERT_TRUE(occurrences(all, loss_line(lost)) >= 1);
    TEST_ASSERT_EQUAL_size_t(occurrences(all, loss_line(lost)), loss_lines(all));
    assert_each_once(all, false, lossy_count - lossy_kept, lossy_count);
    assert_no_fragment(all);
    TEST_ASSERT_TRUE(counted_dropped() >= s_reset.rtc.counters.dropped.value());
}

// Checks the log after a reset that came after the ring marked the loss as reported. The loss is
// never reported again, and the counts in RTC memory hold it once. The ring's newest lines are each
// in the log once, or twice with `cut`, and no part of the line that the flush left out is in the
// log. With `reported`, the line that reports the loss reached flash before the reset.
void assert_loss_not_reported_again(uint64_t lost, bool reported, bool cut) {
    const std::string all = read_all();
    TEST_ASSERT_EQUAL_size_t(reported ? 1 : 0, loss_lines(all));
    TEST_ASSERT_EQUAL_size_t(reported ? 1 : 0, occurrences(all, loss_line(lost)));
    assert_each_once(all, cut, lossy_count - lossy_kept, lossy_count);
    assert_no_fragment(all);
    TEST_ASSERT_TRUE(counted_dropped() == s_reset.rtc.counters.dropped.value());
}

} // namespace

TEST_CASE(
    "persistent_log a reset during the line that reports a loss reports the loss again",
    "[persistent_log]"
) {
    // The reset comes at the first write of the line that reports the loss, before it stores
    // anything, or 8 bytes into it, which tears the line's record. The ring hasn't marked the loss
    // as reported, so the next flush reports it, and then writes the lines.
    for (size_t budget : {size_t{0}, size_t{8}}) {
        const uint64_t lost = reset_during_lossy_flush([budget](const internal::hint_record&) {
            s_reset.at = [](size_t) { return true; };
            s_reset.budget = budget;
        });
        assert_loss_reported_again(lost);
        TEST_ASSERT_EQUAL_size_t(1, loss_lines(read_all()));
    }
}

TEST_CASE(
    "persistent_log a reset at the newline before the line that reports a loss reports it again",
    "[persistent_log]"
) {
    // The log ends partway through a line, so the line that reports the loss first writes a
    // newline that ends it. The reset comes during the write of that newline.
    for (size_t budget : {size_t{0}, size_t{8}}) {
        reset_options o;
        o.open_line = true;
        const uint64_t lost = reset_during_lossy_flush(
            [budget](const internal::hint_record&) {
                s_reset.at = first_record;
                s_reset.budget = budget;
            },
            std::move(o)
        );
        assert_loss_reported_again(lost);
        TEST_ASSERT_EQUAL_size_t(1, loss_lines(read_all()));
    }
}

TEST_CASE(
    "persistent_log a reset after the line that reports a loss may report the loss twice",
    "[persistent_log]"
) {
    // The line that reports the loss reaches flash whole, and the reset comes before the ring
    // marks the loss as reported. The next flush reports the loss again. That counts it twice, but
    // never hides it.
    const uint64_t lost = reset_during_lossy_flush([](const internal::hint_record&) {
        s_reset.before_text = true;
    });
    assert_loss_reported_again(lost);
    TEST_ASSERT_TRUE(loss_lines(read_all()) <= 2);
}

TEST_CASE(
    "persistent_log a reset after the ring marks a loss reported never reports it again",
    "[persistent_log]"
) {
    // The reset comes at the first write of the lines, before it stores anything, or 8 bytes into
    // it, which tears the first record.
    for (size_t budget : {size_t{0}, size_t{8}}) {
        const uint64_t lost = reset_during_lossy_flush([budget](const internal::hint_record&) {
            s_reset.at = [](size_t) { return internal::rtc().flush.armed == 1; };
            s_reset.budget = budget;
        });
        TEST_ASSERT_EQUAL_UINT32(1, s_reset.rtc.flush.armed);
        assert_loss_not_reported_again(lost, true, false);
    }

    // The reset comes before the first record of the next sector, after the lines fill the head
    // sector.
    const uint64_t lost = reset_during_lossy_flush(reset_at_next_sector);
    TEST_ASSERT_EQUAL_UINT32(1, s_reset.rtc.flush.armed);
    assert_loss_not_reported_again(lost, true, true);
}

TEST_CASE(
    "persistent_log a reset at the newline after a failed loss line never reports the loss",
    "[persistent_log]"
) {
    // The log ends partway through a line. The write of the newline that ends it, before the line
    // that reports the loss, fails, so that line isn't written. The ring marks the loss as
    // reported, and the flush writes the newline again before the lines. The reset comes during
    // that write. The loss is in the counts in RTC memory once, and no flush reports it.
    for (size_t budget : {size_t{0}, size_t{8}}) {
        reset_options o;
        o.open_line = true;
        const uint64_t lost = reset_during_lossy_flush(
            [budget](const internal::hint_record&) {
                auto records = std::make_shared<int>(0);
                s_reset.fail_write = [records](size_t offset) {
                    return first_record(offset) && ++*records == 1;
                };
                s_reset.at = [records](size_t offset) {
                    return first_record(offset) && *records == 2;
                };
                s_reset.budget = budget;
            },
            std::move(o)
        );
        TEST_ASSERT_EQUAL_UINT32(0, s_reset.rtc.flush.armed);
        assert_loss_not_reported_again(lost, false, false);
    }
}

TEST_CASE(
    "persistent_log a reset during the first flush to an empty log leaves the rest to a flush",
    "[persistent_log]"
) {
    // The flush starts the log's first sector, sector 0, so its record has no head. The reset
    // comes before the sector's header is written, before the first record after it, or after the
    // flush's last write.
    for (int point = 0; point < 3; ++point) {
        reset_options o;
        o.empty_log = true;
        reset_during_flush(
            [point](const internal::hint_record&) {
                if (point < 2) {
                    const size_t at = point == 0 ? 0 : pl::sector_header_size;
                    s_reset.at = [at](size_t offset) { return offset == at; };
                }
            },
            std::move(o)
        );
        TEST_ASSERT_EQUAL_UINT32(1, s_reset.rtc.flush.armed);
        TEST_ASSERT_EQUAL_UINT32(0, s_reset.rtc.flush.head.has_head);
        assert_before_panic(assert_recovered(false));
    }
}

TEST_CASE("persistent_log start disarms a flush record that it can't use", "[persistent_log]") {
    // A start on a log of another size can't count the text that reached flash. The lines that
    // the ring marked flushed are counted as lost, and the next flush reports them. The lines that
    // didn't reach flash are lost.
    reset_options o;
    o.restart_slots = 1;
    reset_during_flush(reset_at_next_sector, std::move(o));
    TEST_ASSERT_EQUAL_UINT32(1, s_reset.rtc.flush.armed);
    TEST_ASSERT_TRUE(pl::try_flush().has_value());
    const std::string all = read_all();
    TEST_ASSERT_EQUAL_size_t(0, occurrences(all, flushed_line(flushed_count - 1)));
    TEST_ASSERT_EQUAL_size_t(1, loss_lines(all));
    TEST_ASSERT_EQUAL_size_t(1, occurrences(all, loss_line(armed_length(s_reset.rtc))));
    // The start's own entries are whole, so the flush that reports the loss writes them.
    TEST_ASSERT_TRUE(all.contains(" E persistent_log: fault kind=panic\n"));

    // A start that finds the ring not valid disarms the record.
    TEST_ASSERT_TRUE(pl::try_stop().has_value());
    auto& f = internal::rtc().flush;
    f.armed = 1;
    internal::seal(f);
    internal::rtc_ring().magic = 0;
    start_after(reset_reason::software);
    TEST_ASSERT_TRUE(internal::valid(f));
    TEST_ASSERT_EQUAL_UINT32(0, f.armed);

    // A clear disarms it too.
    f.armed = 1;
    internal::seal(f);
    TEST_ASSERT_TRUE(pl::try_clear().has_value());
    TEST_ASSERT_TRUE(internal::valid(f));
    TEST_ASSERT_EQUAL_UINT32(0, f.armed);
}

namespace {

// Runs reset_during_flush() with a reset before the first record of the next sector, after the
// lines fill the head sector. `before_restart` is called before the start after the reset, which
// is a wake from deep sleep, so that it adds no lines, and the counts in RTC memory are kept. Then
// a flush writes what the ring holds. Checks that the start couldn't count the text that reached
// flash: the flush reports all the text that the ring marked flushed as lost, once. Returns the
// log. With `oldest_erased`, the log's oldest sector isn't a start, so a read leaves out its first
// line, which is the line that reports the loss. That line is then looked for in the store's bytes.
std::string reset_with_unknown_count(
    std::function<void(pl::ram_sector_store&)> before_restart,
    bool oldest_erased = false
) {
    reset_options o;
    o.reason = reset_reason::deep_sleep;
    o.before_restart = std::move(before_restart);
    const auto store = reset_during_flush(reset_at_next_sector, std::move(o));
    TEST_ASSERT_EQUAL_UINT32(1, s_reset.rtc.flush.armed);
    TEST_ASSERT_TRUE(pl::try_flush().has_value());
    const std::string all = read_all();
    const uint32_t length = armed_length(s_reset.rtc);
    if (oldest_erased) {
        const auto bytes = store->bytes();
        const std::string_view raw(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        TEST_ASSERT_EQUAL_size_t(1, loss_lines(raw));
        TEST_ASSERT_EQUAL_size_t(1, occurrences(raw, loss_line(length)));
    } else {
        TEST_ASSERT_EQUAL_size_t(1, loss_lines(all));
        TEST_ASSERT_EQUAL_size_t(1, occurrences(all, loss_line(length)));
    }
    TEST_ASSERT_TRUE(counted_dropped() == s_reset.rtc.counters.dropped.value() + length);
    // The lines that reached flash before the reset are there once. No line is written again.
    for (int i = 0; i < flushed_count; ++i) {
        TEST_ASSERT_TRUE_MESSAGE(
            occurrences(all, flushed_line(i) + "\n") <= 1, flushed_line(i).c_str()
        );
    }
    TEST_ASSERT_EQUAL_size_t(0, occurrences(all, flushed_line(flushed_count - 1)));
    return all;
}

} // namespace

TEST_CASE(
    "persistent_log start counts a stopped flush as lost when its first sector is erased",
    "[persistent_log]"
) {
    // The sector where the text began no longer carries its sequence number.
    reset_with_unknown_count(
        [](pl::ram_sector_store& ram) {
            TEST_ASSERT_TRUE(ram.try_erase_sector(internal::rtc().flush.head.sector).has_value());
        },
        true
    );
}

TEST_CASE(
    "persistent_log start counts a stopped flush as lost when reading its text fails",
    "[persistent_log]"
) {
    // Each read of the records after the text's start in its first sector fails while the flush
    // record is armed. Opening the log reads only the sector headers and the head sector, which
    // is the next sector.
    const std::string all = reset_with_unknown_count([](pl::ram_sector_store&) {
        const auto& f = internal::rtc().flush;
        const size_t from = f.head.sector * reset_sector + f.head.offset;
        const size_t to = (f.head.sector + 1) * reset_sector;
        s_reset.fail_read = [from, to](size_t offset) {
            return internal::rtc().flush.armed == 1 && offset >= from && offset < to;
        };
    });
    // The text that reached flash is in the log.
    TEST_ASSERT_EQUAL_size_t(1, occurrences(all, flushed_line(0) + "\n"));
}

TEST_CASE(
    "persistent_log start counts nothing as lost for a flush that marked nothing flushed",
    "[persistent_log]"
) {
    // The reset comes after the flush armed its record and before the ring marked the lines
    // flushed. The start can't count the text, because the log has another size. The lines are
    // still not flushed, so the next flush writes them, and nothing is lost.
    reset_options o;
    o.reason = reset_reason::deep_sleep;
    o.restart_slots = 1;
    o.before_restart = [](pl::ram_sector_store&) {
        internal::rtc_ring().flushed = internal::rtc().flush.begin;
    };
    reset_during_flush(
        [](const internal::hint_record&) {
            s_reset.at = [](size_t) { return internal::rtc().flush.armed == 1; };
        },
        std::move(o)
    );
    TEST_ASSERT_EQUAL_UINT32(1, s_reset.rtc.flush.armed);
    TEST_ASSERT_TRUE(internal::rtc_ring().valid());
    TEST_ASSERT_TRUE(pl::try_flush().has_value());
    const std::string all = read_all();
    TEST_ASSERT_EQUAL_size_t(0, loss_lines(all));
    assert_each_once(all, false);
    TEST_ASSERT_TRUE(counted_dropped() == s_reset.rtc.counters.dropped.value());
}

// =============================================================================
// The boot count
// =============================================================================

namespace {

// The config of reset_config(), with the log in `ram`, no fault slots, and no boot count, so that
// start finds the count.
pl::config found_count_config(std::shared_ptr<pl::ram_sector_store> ram) {
    auto c = reset_config();
    c.storage = std::make_unique<shared_store>(std::move(ram));
    c.boot_count = std::nullopt;
    c.faults = std::nullopt;
    return c;
}

// A RAM store of `sectors` sectors of 1 KiB, with `text` in its log.
std::shared_ptr<pl::ram_sector_store> ram_with(std::string_view text, size_t sectors = 8) {
    auto ram = std::make_shared<pl::ram_sector_store>(sectors, 1024);
    if (!text.empty()) {
        auto flash = pl::flash_log::try_open(*ram);
        TEST_ASSERT_TRUE(flash.has_value());
        TEST_ASSERT_TRUE(flash->try_append(text).has_value());
    }
    return ram;
}

pl::log_status status_now() {
    auto st = pl::try_status();
    TEST_ASSERT_TRUE(st.has_value());
    return *st;
}

// Returns the line of `text` that ends with `marker`.
std::string line_ending(std::string_view text, std::string_view marker) {
    const size_t at = text.find(std::string(marker) + "\n");
    TEST_ASSERT_TRUE(at != std::string_view::npos);
    const size_t begin = text.rfind('\n', at);
    const size_t from = begin == std::string_view::npos ? 0 : begin + 1;
    return std::string(text.substr(from, at + marker.size() - from));
}

// A store that passes each call on to a RAM store that the test keeps. Each read of a sector before
// sector `readable` fails after the sector's header, so that the log opens but a read back to those
// sectors fails.
class early_sectors_failing_store final : public pl::sector_store {
public:
    early_sectors_failing_store(std::shared_ptr<pl::ram_sector_store> ram, size_t readable = 1)
        : sector_store(ram->size(), ram->sector_size(), ram->write_size())
        , _ram(std::move(ram))
        , _readable(readable) {}

private:
    [[nodiscard]] bool _fails(size_t offset) const {
        return offset % _ram->sector_size() >= pl::sector_header_size &&
            offset / _ram->sector_size() < _readable;
    }
    idfxx::result<void> do_read(size_t offset, idfxx::byte_span dst) const override {
        if (_fails(offset)) {
            return idfxx::error(idfxx::errc::fail);
        }
        return _ram->try_read(offset, dst);
    }
    idfxx::result<void> do_read_raw(size_t offset, idfxx::byte_span dst) const override {
        if (_fails(offset)) {
            return idfxx::error(idfxx::errc::fail);
        }
        return _ram->try_read_raw(offset, dst);
    }
    idfxx::result<void> do_write(size_t offset, idfxx::byte_view src) override {
        return _ram->try_write(offset, src);
    }
    idfxx::result<void> do_erase_sector(size_t index) override {
        return _ram->try_erase_sector(index);
    }

    std::shared_ptr<pl::ram_sector_store> _ram;
    size_t _readable;
};

// The config of found_count_config(), with the log in an early_sectors_failing_store over `ram`
// whose reads fail before sector `readable`. RTC memory then holds no hint, so that opening the log
// reads only the sectors' headers and the head sector.
pl::config
failing_count_config(std::shared_ptr<pl::ram_sector_store> ram, size_t readable = 1) {
    internal::rtc().hint.magic = 0;
    auto c = found_count_config(ram);
    c.storage = std::make_unique<early_sectors_failing_store>(std::move(ram), readable);
    return c;
}

// The wake record as it was before it held the boot count.
struct old_wake_record {
    static constexpr uint32_t record_magic = 0x31574c50; // "PLW1"

    uint32_t magic;
    uint32_t wake;
    uint32_t crc;
};
static_assert(sizeof(old_wake_record) < sizeof(internal::wake_record));

} // namespace

TEST_CASE("persistent_log start counts the first boot of an empty log as 1", "[persistent_log]") {
    use_fake();
    lose_rtc();
    auto ram = ram_with({});
    start_after(reset_reason::power_on, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(1, status_now().boot);
    TEST_ASSERT_EQUAL_UINT32(0, status_now().wake);
    // The reset's entry has the count.
    TEST_ASSERT_TRUE(read_all().starts_with("1.0 "));
}

TEST_CASE(
    "persistent_log start counts one more than the newest stamped entry in flash",
    "[persistent_log]"
) {
    use_fake();
    lose_rtc();
    auto ram = ram_with("4.0 +1 - pl older\n5.2 +9 - pl newest\n\tsecond line\n");
    start_after(reset_reason::power_on, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(6, status_now().boot);
    pl::append("pl after start");
    TEST_ASSERT_TRUE(line_ending(read_all(), "pl after start").starts_with("6.0 "));
}

TEST_CASE(
    "persistent_log start takes the boot count from the ring before flash",
    "[persistent_log]"
) {
    use_fake();
    // The ring's text is newer than the text in flash, so its count is taken, even though it is
    // lower. The ring's newest entry isn't stamped, so the entry before it gives the count.
    lose_rtc("3.1 +1 - pl in the ring\n\tsecond line\npl not stamped\n");
    auto ram = ram_with("5.0 +1 - pl in flash\n");
    start_after(reset_reason::software, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(4, status_now().boot);
}

TEST_CASE(
    "persistent_log start reads back past entries in flash that aren't stamped",
    "[persistent_log]"
) {
    use_fake();
    // The only stamped entry is the oldest. The entries after it fill most of the log, so that
    // start reads back from the end until it has read the whole log. The newest entry starts with
    // a stamp that isn't complete, and an empty line comes before a line that starts with a tab.
    std::string text = "5.0 +1 - pl stamped\n";
    while (text.size() < 10 * 1024) {
        text += "pl not stamped\n\tsecond line\n";
    }
    text += "\n\tpl after an empty line\n7.0 +1 pl stamp without a wall-clock field\n";
    auto ram = ram_with(text, 16);
    // The ring holds no stamped entry, so the count comes from flash.
    lose_rtc("pl not stamped in the ring\n");
    start_after(reset_reason::software, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(6, status_now().boot);
}

TEST_CASE(
    "persistent_log start counts 0 when a read fails while it finds the boot count",
    "[persistent_log]"
) {
    use_fake();
    // The only stamped entry is in the first sector, and the head is in a later sector.
    std::string text = "5.0 +1 - pl stamped\n";
    while (text.size() < 4 * 1024) {
        text += "pl not stamped\n";
    }
    auto ram = ram_with(text, 16);
    lose_rtc();
    start_after(reset_reason::power_on, failing_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(0, status_now().boot);
    pl::append("pl before the wake");
    // A wake from deep sleep keeps the count 0. Flash now reads, so a start that found the count
    // again would take 6.
    start_after(reset_reason::deep_sleep, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(0, status_now().boot);
    TEST_ASSERT_EQUAL_UINT32(1, status_now().wake);
    pl::append("pl after the wake");
    // A later reset that isn't a wake from deep sleep skips the entries with the count 0, and
    // counts on from the newest count that is known.
    start_after(reset_reason::software, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(6, status_now().boot);
    const std::string all = read_all();
    TEST_ASSERT_TRUE(line_ending(all, "pl before the wake").starts_with("0.0 "));
    TEST_ASSERT_TRUE(line_ending(all, "pl after the wake").starts_with("0.1 "));
    // With a given count, start doesn't read back, and takes the count.
    auto c = failing_count_config(ram);
    c.boot_count = 9;
    start_after(reset_reason::software, std::move(c));
    TEST_ASSERT_EQUAL_UINT32(9, status_now().boot);
}

TEST_CASE("persistent_log start skips entries with the boot count 0", "[persistent_log]") {
    use_fake();
    // The ring's newest stamped entry has the count 0, so the count comes from flash.
    lose_rtc("0.0 +1 - pl count not known in the ring\n");
    auto ram = ram_with("5.0 +1 - pl in flash\n0.0 +1 - pl count not known in flash\n");
    start_after(reset_reason::software, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(6, status_now().boot);
}

TEST_CASE(
    "persistent_log records no boot count for a fault when the count is 0",
    "[persistent_log]"
) {
    start_clean();
    auto ram = std::make_shared<pl::ram_sector_store>(8, 1024);
    auto c = reset_config();
    c.storage = std::make_unique<shared_store>(ram);
    c.faults = pl::fault_config{.slot_size = 1024, .slot_count = 2};
    c.boot_count = 0;
    start_after(reset_reason::deep_sleep, std::move(c));
    TEST_ASSERT_TRUE(pl::try_record_fault("pl_k").value_or(false));
    const pl::fault f = only_fault("pl_k");
    TEST_ASSERT_FALSE(f.boot().has_value());
    TEST_ASSERT_FALSE(f.wake().has_value());
}

TEST_CASE(
    "persistent_log start reads only the end of flash when the newest entry is stamped",
    "[persistent_log]"
) {
    use_fake();
    // The newest entry is stamped, and the head is several sectors after the first. Reads of the
    // first sector fail, so the start finds the count only if it reads back no further than the
    // end.
    // The sectors that it reads don't begin at the log's start, so they begin partway through a
    // line.
    std::string text = "5.0 +1 - pl oldest\n";
    while (text.size() < 4 * 1024) {
        text += "pl not stamped\n";
    }
    text += "9.0 +1 - pl newest\n";
    auto ram = ram_with(text, 16);
    lose_rtc();
    start_after(reset_reason::power_on, failing_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(10, status_now().boot);
}

TEST_CASE(
    "persistent_log start reads only the newest sector when it holds a stamped entry",
    "[persistent_log]"
) {
    use_fake();
    // The newest entry is stamped and is wholly in the head sector. Reads of every sector before
    // the head sector fail, so the start finds the count only if it reads no sector but the newest.
    auto ram = std::make_shared<pl::ram_sector_store>(16, 1024);
    uint32_t head = 0;
    {
        auto flash = pl::flash_log::try_open(*ram);
        TEST_ASSERT_TRUE(flash.has_value());
        std::string text = "5.0 +1 - pl oldest\n";
        while (text.size() < 3 * 1024) {
            text += "8.0 +1 - pl older\n";
        }
        TEST_ASSERT_TRUE(flash->try_append(text).has_value());
        head = flash->head()->sector;
        TEST_ASSERT_TRUE(flash->try_append("9.0 +1 - pl newest\n").has_value());
        TEST_ASSERT_EQUAL_UINT32(head, flash->head()->sector);
    }
    TEST_ASSERT_GREATER_THAN_UINT32(1, head);
    lose_rtc();
    start_after(reset_reason::power_on, failing_count_config(ram, head));
    TEST_ASSERT_EQUAL_UINT32(10, status_now().boot);
}

TEST_CASE("persistent_log start keeps the boot count through deep sleep", "[persistent_log]") {
    use_fake();
    lose_rtc();
    auto ram = ram_with("5.0 +1 - pl in flash\n");
    start_after(reset_reason::power_on, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(6, status_now().boot);
    pl::append("pl before sleep");
    TEST_ASSERT_TRUE(pl::try_stop().has_value());
    // The newest entry has the count 6. A start that found the count again would take 7.
    start_after(reset_reason::deep_sleep, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(6, status_now().boot);
    TEST_ASSERT_EQUAL_UINT32(1, status_now().wake);
    // A later reset that isn't a wake from deep sleep counts a new boot.
    start_after(reset_reason::software, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(7, status_now().boot);
    TEST_ASSERT_EQUAL_UINT32(0, status_now().wake);
}

TEST_CASE("persistent_log start keeps the boot count for a later start", "[persistent_log]") {
    use_fake();
    lose_rtc();
    auto ram = ram_with("5.0 +1 - pl in flash\n");
    start_after(reset_reason::power_on, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(6, status_now().boot);
    TEST_ASSERT_TRUE(pl::try_stop().has_value());
    // A second start in the same boot.
    TEST_ASSERT_TRUE(pl::try_start(found_count_config(ram)).has_value());
    TEST_ASSERT_EQUAL_UINT32(6, status_now().boot);
    TEST_ASSERT_EQUAL_UINT32(0, status_now().wake);
}

TEST_CASE("persistent_log start keeps a given boot count", "[persistent_log]") {
    use_fake();
    lose_rtc();
    auto ram = ram_with("5.0 +1 - pl in flash\n");
    auto c = found_count_config(ram);
    c.boot_count = 42;
    start_after(reset_reason::power_on, std::move(c));
    TEST_ASSERT_EQUAL_UINT32(42, status_now().boot);
    // A start after a wake from deep sleep that gives no count uses the given count.
    start_after(reset_reason::deep_sleep, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(42, status_now().boot);
    TEST_ASSERT_EQUAL_UINT32(1, status_now().wake);
    // A later reset that isn't a wake from deep sleep counts on from the given count.
    start_after(reset_reason::software, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(43, status_now().boot);
    // A given count replaces the kept count.
    c = found_count_config(ram);
    c.boot_count = 7;
    start_after(reset_reason::deep_sleep, std::move(c));
    TEST_ASSERT_EQUAL_UINT32(7, status_now().boot);
}

TEST_CASE("persistent_log start counts from 1 again after a clear", "[persistent_log]") {
    use_fake();
    lose_rtc();
    auto ram = ram_with("5.0 +1 - pl in flash\n");
    start_after(reset_reason::power_on, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(6, status_now().boot);
    TEST_ASSERT_TRUE(pl::try_clear().has_value());
    lose_rtc();
    start_after(reset_reason::power_on, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(1, status_now().boot);
}

TEST_CASE(
    "persistent_log start finds the boot count when the wake record is damaged",
    "[persistent_log]"
) {
    use_fake();
    lose_rtc();
    auto ram = ram_with("5.0 +1 - pl in flash\n");
    auto c = found_count_config(ram);
    c.boot_count = 42;
    start_after(reset_reason::power_on, std::move(c));
    TEST_ASSERT_TRUE(pl::try_stop().has_value());
    // A reset in the middle of a change leaves the record's CRC wrong. The start after a wake then
    // takes the boot as a new one, and finds the count from the ring's newest entry.
    internal::rtc().wake.boot ^= 1;
    start_after(reset_reason::deep_sleep, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(43, status_now().boot);
    TEST_ASSERT_EQUAL_UINT32(0, status_now().wake);

    // A record with a flag greater than 1 is not valid, even when it is sealed.
    internal::wake_record r{};
    r.has_boot = 2;
    r.boot = 9;
    internal::seal(r);
    TEST_ASSERT_TRUE(internal::sealed(r));
    TEST_ASSERT_FALSE(internal::valid(r));
}

TEST_CASE("persistent_log start rejects a wake record of an older layout", "[persistent_log]") {
    use_fake();
    lose_rtc();
    old_wake_record old{};
    old.wake = 3;
    internal::seal(old);
    TEST_ASSERT_TRUE(internal::sealed(old));
    auto& record = internal::rtc().wake;
    std::memset(&record, 0, sizeof record);
    std::memcpy(&record, &old, sizeof old);
    TEST_ASSERT_FALSE(internal::valid(record));

    // A start after a wake takes neither the wake count nor a boot count from the old record.
    auto ram = ram_with("5.0 +1 - pl in flash\n");
    start_after(reset_reason::deep_sleep, found_count_config(ram));
    TEST_ASSERT_EQUAL_UINT32(6, status_now().boot);
    TEST_ASSERT_EQUAL_UINT32(0, status_now().wake);
}
