// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/cpu>
 * @file cpu.hpp
 * @brief CPU-related types and utilities.
 *
 * @defgroup idfxx_cpu CPU Utilities
 * @brief CPU identification and core affinity types.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/error>

#include <freertos/FreeRTOS.h>
#include <soc/soc_caps.h>
#include <string>

namespace idfxx {

/**
 * @headerfile <idfxx/cpu>
 * @brief Identifies a specific CPU core.
 *
 * Use with `std::optional<core_id>` for core affinity settings,
 * where `std::nullopt` means "any core".
 *
 * @note Only cores available on the target chip are defined.
 *       On single-core chips, only `core_0` exists.
 *
 * @code
 * // Pin task to core 0
 * .core_affinity = core_id::core_0
 *
 * // Allow task to run on any core
 * .core_affinity = std::nullopt
 * @endcode
 */
enum class core_id : unsigned int {
    core_0 = 0,
#if SOC_CPU_CORES_NUM > 1
    core_1 = 1,
#endif
};

/**
 * @brief Returns a string representation of a CPU core identifier.
 *
 * @param c The core identifier to convert.
 * @return "CORE_0", "CORE_1" (on multi-core chips), or "unknown(N)" for unrecognized values.
 */
[[nodiscard]] inline std::string to_string(core_id c) {
    switch (c) {
    case core_id::core_0:
        return "CORE_0";
#if SOC_CPU_CORES_NUM > 1
    case core_id::core_1:
        return "CORE_1";
#endif
    default:
        return "unknown(" + std::to_string(static_cast<unsigned int>(c)) + ")";
    }
}

/**
 * @headerfile <idfxx/cpu>
 * @brief A FreeRTOS task priority.
 *
 * A priority is a level from 0 (the lowest) to @ref max. The highest level is
 * `configMAX_PRIORITIES - 1`.
 *
 * A priority from a constant is checked when the code is compiled. The constructor is implicit, so
 * that a designated initializer such as `.priority = 5` takes a constant. A priority from a value
 * that is known only when the code runs is made with @ref make.
 *
 * @code
 * task::config cfg{.name = "worker", .priority = 5}; // checked when the code is compiled
 * task_priority p = 3;                                // checked when the code is compiled
 * auto r = task_priority::make(level);                // checked when the code runs
 * auto lowest = task_priority::min();
 * auto highest = task_priority::max();
 * @endcode
 */
class task_priority {
public:
    /** @brief Creates priority 0, the lowest priority. */
    constexpr task_priority() noexcept = default;

    /**
     * @brief Creates a priority from a constant level.
     *
     * The compiler rejects a level that is larger than `max().value()`.
     *
     * @param value The priority level. Must be a constant expression.
     */
    consteval task_priority(unsigned int value)
        : _value(value) {
        if (value > _max_value) {
            _priority_exceeds_max(); // not constexpr: a level that is too large does not compile
        }
    }

    /**
     * @brief Creates a priority from a level.
     *
     * @param value The priority level.
     * @return The priority, or an error.
     * @retval idfxx::errc::invalid_arg The level is larger than `max().value()`.
     */
    [[nodiscard]] static constexpr result<task_priority> make(unsigned int value) noexcept {
        if (value > _max_value) {
            return error(errc::invalid_arg);
        }
        task_priority p;
        p._value = value;
        return p;
    }

    /**
     * @brief Returns the lowest priority.
     * @return The priority with level 0, which is the priority of the idle task.
     */
    [[nodiscard]] static constexpr task_priority min() noexcept { return task_priority{}; }

    /**
     * @brief Returns the highest priority.
     * @return The priority with level `configMAX_PRIORITIES - 1`.
     */
    [[nodiscard]] static constexpr task_priority max() noexcept {
        return task_priority{_max_value};
    }

    /**
     * @brief Returns the priority level.
     * @return The priority level, from 0 to `max().value()`.
     */
    [[nodiscard]] constexpr unsigned int value() const noexcept { return _value; }

    /**
     * @brief Compares two priorities.
     * @return The ordering of the two priority levels.
     */
    [[nodiscard]] constexpr auto operator<=>(const task_priority&) const noexcept = default;

private:
    /// @cond INTERNAL
    static constexpr unsigned int _max_value = configMAX_PRIORITIES - 1;
    static void _priority_exceeds_max();
    /// @endcond

    unsigned int _value = 0;
};

/**
 * @brief Returns a string representation of a task priority.
 *
 * @param p The task priority to convert.
 * @return The priority value as a decimal string.
 */
[[nodiscard]] inline std::string to_string(task_priority p) {
    return std::to_string(p.value());
}

} // namespace idfxx

/** @} */ // end of idfxx_cpu

#ifdef CONFIG_IDFXX_STD_FORMAT
/** @cond INTERNAL */
#include <algorithm>
#include <format>
namespace std {
template<>
struct formatter<idfxx::core_id> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::core_id c, FormatContext& ctx) const {
        auto s = to_string(c);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};

template<>
struct formatter<idfxx::task_priority> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    auto format(idfxx::task_priority p, FormatContext& ctx) const {
        auto s = to_string(p);
        return std::copy(s.begin(), s.end(), ctx.out());
    }
};
} // namespace std
/** @endcond */
#endif // CONFIG_IDFXX_STD_FORMAT
