// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/**
 * @headerfile <idfxx/event>
 * @file event.hpp
 * @brief Event loop library.
 *
 * @defgroup idfxx_event Event Loop Component
 * @brief Type-safe event loop management.
 *
 * Provides event loops for posting and subscribing to events with
 * type-safe event bases and IDs.
 *
 * Depends on @ref idfxx_core for error handling.
 * @{
 */

#include "sdkconfig.h"

#include <idfxx/chrono>
#include <idfxx/cpu>
#include <idfxx/error>
#include <idfxx/sched>

#include <concepts>
#include <cstdint>
#include <esp_event.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

/**
 * @brief Defines an event base.
 *
 * Creates an event_base with the given name and enum type. The event base name string is
 * automatically derived from the variable name.
 *
 * @param name The variable name for the event base.
 * @param id_enum The enum class for event IDs within this base.
 *
 * Only one event base may be defined for a given enum type. Defining a second
 * base for the same enum will cause a compilation error (duplicate definition
 * of the ADL lookup function).
 *
 * @code
 * // Define event IDs
 * enum class app_event_id { started, stopped };
 *
 * // Define the event base (typically in a header)
 * IDFXX_EVENT_DEFINE_BASE(app_events, app_event_id);
 *
 * // Define typed events
 * inline constexpr idfxx::event<app_event_id> started{app_event_id::started};
 *
 * // Use it
 * loop.post(started);
 * @endcode
 */
#define IDFXX_EVENT_DEFINE_BASE(name, id_enum)                                                     \
    inline constexpr char _##name##_base[] = #name;                                                \
    inline constexpr ::idfxx::event_base<id_enum> name{_##name##_base};                            \
    constexpr ::idfxx::event_base<id_enum> idfxx_get_event_base(id_enum*) {                        \
        return name;                                                                               \
    }

namespace idfxx {

template<typename IdEnum>
class event_base;

/**
 * @headerfile <idfxx/event>
 * @brief Typed event base template.
 *
 * Represents a category of related events, parameterized by an enum type
 * that defines the specific event IDs within that category. This ensures
 * type safety when registering listeners and posting events.
 *
 * @tparam IdEnum The enum type for event IDs within this base.
 *
 * @code
 * // Define a custom event category
 * enum class my_event_id { started, stopped };
 * IDFXX_EVENT_DEFINE_BASE(my_events, my_event_id);
 *
 * // Use with ESP-IDF event categories
 * inline const event_base<wifi_event_t> wifi{WIFI_EVENT};
 * @endcode
 */
template<typename IdEnum>
class event_base {
public:
    /** @brief The enum type for event IDs. */
    using id_type = IdEnum;

    /**
     * @brief Constructs from an ESP-IDF event base pointer.
     *
     * @param base The event base pointer (must have static storage duration).
     *
     * @warning For custom event bases, use the IDFXX_EVENT_DEFINE_BASE macro
     * instead of this constructor. The macro creates the underlying ESP-IDF
     * event base with proper static storage duration.
     *
     * Only use this constructor directly when wrapping existing ESP-IDF system event
     * bases (e.g., `WIFI_EVENT`, `IP_EVENT`):
     *
     * @code
     * // Wrap ESP-IDF system events - use constructor directly
     * inline const event_base<wifi_event_t> wifi{WIFI_EVENT};
     * inline const event_base<ip_event_t> ip{IP_EVENT};
     *
     * // Define custom event bases - use the macro instead
     * enum class my_event_id { started, stopped };
     * IDFXX_EVENT_DEFINE_BASE(my_events, my_event_id);
     * @endcode
     */
    constexpr event_base(esp_event_base_t base) noexcept
        : _base(base) {}

    /**
     * @brief Returns the underlying ESP-IDF event base.
     * @return The esp_event_base_t value.
     */
    [[nodiscard]] constexpr esp_event_base_t idf_base() const noexcept { return _base; }

private:
    esp_event_base_t _base;
};

/**
 * @headerfile <idfxx/event>
 * @brief Concept for types that can be received as event data.
 *
 * A type satisfies receivable_event_data if it is trivially copyable
 * (allowing automatic reconstruction via static cast) or provides a
 * static `from_opaque(const void*)` method for custom reconstruction.
 *
 * Trivially copyable types satisfy this concept automatically without
 * needing to provide `from_opaque`. Types that require custom
 * reconstruction (e.g., wrapping C structs into richer C++ types)
 * can provide a static `from_opaque` method instead.
 *
 * @tparam T The type to check.
 */
template<typename T>
concept receivable_event_data = std::is_trivially_copyable_v<T> || requires(const void* data) {
    { T::from_opaque(data) } -> std::same_as<T>;
};

/**
 * @headerfile <idfxx/event>
 * @brief Concept for types that can be both received and posted as event data.
 *
 * A type satisfies event_data if it can be received and is trivially copyable,
 * so that ESP-IDF can memcpy it into the event queue. Trivially copyable types
 * satisfy both this and receivable_event_data without needing `from_opaque`.
 *
 * Types that are only received (e.g., system event data from ESP-IDF that wraps
 * non-trivial C++ types) need only satisfy receivable_event_data.
 *
 * @tparam T The type to check.
 */
template<typename T>
concept event_data = receivable_event_data<T> && std::is_trivially_copyable_v<T>;

/**
 * @headerfile <idfxx/event>
 * @brief A typed event that pairs an event ID with its data type.
 *
 * Used to register type-safe event listeners where the callback receives
 * the correct data type directly, rather than a raw void pointer. The event
 * base is looked up automatically from the enum type via ADL (see
 * IDFXX_EVENT_DEFINE_BASE).
 *
 * @warning Only one event should be defined per enum value. Defining multiple
 * events with the same ID but different data types is not detected at compile
 * time and will result in undefined behavior (the listener will attempt to
 * reconstruct the wrong type from the event data).
 *
 * @tparam IdEnum The event ID enum type.
 * @tparam DataType The event data type (must satisfy receivable_event_data), or void for events
 * without data.
 *
 * @code
 * // Define typed events
 * inline constexpr event<my_event, my_data> data_event{my_event::with_data};
 * inline constexpr event<my_event> simple_event{my_event::no_data};
 *
 * // Register type-safe listeners
 * loop.listener_add(data_event, [](const my_data& d) { ... });
 * loop.listener_add(simple_event, []() { ... });
 * @endcode
 */
template<typename IdEnum, typename DataType = void>
    requires(std::is_void_v<DataType> || receivable_event_data<DataType>)
struct event {
    static_assert(sizeof(IdEnum) <= sizeof(int32_t), "event ID enum must fit in int32_t");

    /** @brief The event ID. */
    IdEnum id;
};

/// @cond INTERNAL

/**
 * @brief Looks up the event base for an enum type via ADL.
 *
 * Calls the `idfxx_get_event_base` function defined by IDFXX_EVENT_DEFINE_BASE,
 * which is found via argument-dependent lookup on the enum type.
 */
template<typename IdEnum>
constexpr event_base<IdEnum> event_base_lookup() {
    return idfxx_get_event_base(static_cast<IdEnum*>(nullptr));
}

/// @endcond

/**
 * @headerfile <idfxx/event>
 * @brief Concept for event ID enums whose event base is a compile-time constant.
 *
 * Only events with such a base can be posted from an ISR (see
 * event_loop::post_from_isr()). A base from IDFXX_EVENT_DEFINE_BASE is a
 * compile-time constant. A base that wraps an ESP-IDF event base variable, such
 * as `WIFI_EVENT` or `IP_EVENT`, is not.
 *
 * @tparam IdEnum The event ID enum type.
 */
template<typename IdEnum>
concept constant_event_base =
    requires { typename std::bool_constant<(event_base_lookup<IdEnum>().idf_base() != nullptr)>; };

/// @cond INTERNAL

/**
 * @brief Reconstructs a value of type T from a type-erased pointer.
 *
 * If T provides a static `from_opaque(const void*)` method, it is used.
 * Otherwise, the data is reconstructed via static_cast (valid for trivially
 * copyable types).
 */
template<typename T>
T from_opaque_data(const void* data) {
    if constexpr (requires {
                      { T::from_opaque(data) } -> std::same_as<T>;
                  }) {
        return T::from_opaque(data);
    } else {
        return *static_cast<const T*>(data);
    }
}

/// @endcond

/// @cond INTERNAL
template<typename DataType>
struct event_handler_traits {
    using type = std::move_only_function<void(const DataType&) const>;
};

template<>
struct event_handler_traits<void> {
    using type = std::move_only_function<void() const>;
};
/// @endcond

/**
 * @headerfile <idfxx/event>
 * @brief Handler type for typed event listeners.
 *
 * For events with data (DataType is not void), the handler receives a const reference
 * to the data type. For events without data (DataType is void), the handler takes no arguments.
 *
 * When exceptions are enabled, an exception thrown by the handler is logged and
 * otherwise ignored. Other listeners for the event still run, and the event loop
 * keeps dispatching later events.
 *
 * @tparam DataType The event data type, or void for events without data.
 */
template<typename DataType>
using event_handler = typename event_handler_traits<DataType>::type;

/**
 * @headerfile <idfxx/event>
 * @brief Callback type for wildcard event listeners.
 *
 * Used with the wildcard listener overload that receives all events from a base.
 * The callback receives the event base, ID, and raw event data pointer.
 *
 * Exceptions thrown by the callback are handled in the same way as for event_handler.
 *
 * @tparam IdEnum The event ID enum type.
 */
template<typename IdEnum>
using opaque_event_handler =
    std::move_only_function<void(event_base<IdEnum> base, IdEnum id, void* event_data) const>;

class user_event_loop;

/**
 * @headerfile <idfxx/event>
 * @brief Base class for event loops.
 *
 * Provides listener registration and event posting operations. The
 * compiler inlines each `*_from_isr` method into its caller. In an
 * `IRAM_ATTR` ISR, the method's code is in IRAM. This type
 * is non-copyable and move-only. A moved-from object must not be used: any
 * operation other than destruction or assignment is undefined behavior.
 *
 * A post with a timeout that finds no space in the event queue returns after
 * the timeout has passed, not before. A zero or negative timeout tries once
 * without waiting. A post from the task that dispatches the loop's events
 * does not wait for space, because only that task can make space.
 *
 * @code
 * // Define typed events
 * inline constexpr event<my_event> started{my_event::started};
 *
 * void register_listeners(event_loop& loop) {
 *     loop.listener_add(started,
 *         []() { idfxx::log::info("event", "Event received"); });
 * }
 *
 * // Use with user-created loop (with task)
 * auto loop = event_loop({.name = "events"});
 * register_listeners(loop);
 *
 * // Use with system loop
 * event_loop::create_system();
 * register_listeners(event_loop::system());
 * @endcode
 */
class event_loop {
public:
    class listener_handle;
    class unique_listener_handle;

    // =========================================================================
    // System (default) loop lifecycle
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates the system (default) event loop.
     *
     * Listeners on the system event loop run on the system event task. The
     * stack size of that task is CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE.
     * The default size is too small for listeners that format log messages.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    inline static void create_system() { unwrap(try_create_system()); }

    /**
     * @brief Destroys the system (default) event loop.
     *
     * Removes all listeners from the loop and destroys their callbacks.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    inline static void destroy_system() { unwrap(try_destroy_system()); }
#endif

    /**
     * @brief Creates the system (default) event loop.
     *
     * Listeners on the system event loop run on the system event task. The
     * stack size of that task is CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE.
     * The default size is too small for listeners that format log messages.
     *
     * @return Success or an error if already created or on failure.
     */
    [[nodiscard]] static result<void> try_create_system();

    /**
     * @brief Destroys the system (default) event loop.
     *
     * Removes all listeners from the loop and destroys their callbacks.
     *
     * @return Success or an error.
     */
    [[nodiscard]] static result<void> try_destroy_system();

    /**
     * @brief Returns a reference to the system (default) event loop.
     *
     * @return A reference to the event_loop representing the system event loop.
     * @note The system loop must have been created via create_system() first.
     */
    [[nodiscard]] static event_loop& system();

    // =========================================================================
    // Event loop creation (with dedicated task)
    // =========================================================================

    /**
     * @headerfile <idfxx/event>
     * @brief Configuration for a dedicated event dispatch task.
     */
    struct task_config {
        /** @brief Name of the task. */
        std::string_view name;
        /** @brief Stack size for the task. */
        size_t stack_size = 2048;
        /** @brief Priority for the task. */
        task_priority priority = 5;
        /**
         * @brief Core affinity for the task.
         * @note If nullopt, the task can run on any core.
         */
        std::optional<core_id> core_affinity = std::nullopt;
    };

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates an event loop with a dedicated dispatch task.
     *
     * The task automatically dispatches events from the queue.
     *
     * @param task Configuration for the dedicated dispatch task.
     * @param queue_size Maximum number of events in the queue. Must be at most `INT32_MAX`.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p queue_size is larger than
     *         `INT32_MAX`, or with the error from ESP-IDF on another failure.
     */
    [[nodiscard]] explicit event_loop(task_config task, size_t queue_size = 32);
#endif

    /**
     * @brief Creates an event loop with a dedicated dispatch task.
     *
     * The task automatically dispatches events from the queue.
     *
     * @param task Configuration for the dedicated dispatch task.
     * @param queue_size Maximum number of events in the queue. Must be at most `INT32_MAX`.
     * @return An event loop with automatic dispatch, or an error.
     * @retval invalid_arg @p queue_size is larger than `INT32_MAX`.
     */
    [[nodiscard]] static result<event_loop> make(task_config task, size_t queue_size = 32);

    // =========================================================================
    // Listener registration (typed event)
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Registers a type-safe listener for a specific event.
     *
     * The callback receives the event data directly as its correct type, rather than
     * as a raw void pointer. For events without data, the callback takes no arguments.
     *
     * @tparam IdEnum The event ID enum type.
     * @tparam DataType The event data type (or void for events without data).
     * @param event The typed event to listen for.
     * @param callback Function called when the event occurs. Takes ownership of the callback.
     * @return A listener handle for the registered listener.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     *
     * @code
     * loop.listener_add(wifi::sta_disconnected,
     *     [](const wifi::disconnected_event_data& info) {
     *         log::warn("wifi", "Disconnected: {}", static_cast<int>(info.reason));
     *     });
     *
     * loop.listener_add(wifi::sta_start, []() {
     *     log::info("wifi", "Station started");
     * });
     * @endcode
     */
    template<typename IdEnum, typename DataType>
    listener_handle listener_add(event<IdEnum, DataType> event, event_handler<DataType> callback);

    /**
     * @brief Registers a listener for any event from a base.
     *
     * The callback receives the event base, ID, and raw event data pointer.
     * This overload is intended for wildcard listeners where the data type
     * cannot be known at compile time.
     *
     * @tparam IdEnum The event ID enum type.
     * @param base The event base.
     * @param callback Function called when any event from this base occurs. Takes ownership of the
     * callback.
     * @return A listener handle for the registered listener.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    template<typename IdEnum>
    listener_handle listener_add(
        event_base<IdEnum> base,
        opaque_event_handler<std::type_identity_t<IdEnum>> callback
    );
#endif

    /**
     * @brief Registers a type-safe listener for a specific event.
     *
     * The callback receives the event data directly as its correct type, rather than
     * as a raw void pointer. For events without data, the callback takes no arguments.
     *
     * @tparam IdEnum The event ID enum type.
     * @tparam DataType The event data type (or void for events without data).
     * @param event The typed event to listen for.
     * @param callback Function called when the event occurs. Takes ownership of the callback.
     * @return A listener handle, or an error.
     */
    template<typename IdEnum, typename DataType>
    [[nodiscard]] result<listener_handle>
    try_listener_add(event<IdEnum, DataType> event, event_handler<DataType> callback);

    /**
     * @brief Registers a listener for any event from a base.
     *
     * The callback receives the event base, ID, and raw event data pointer.
     * This overload is intended for wildcard listeners where the data type
     * cannot be known at compile time.
     *
     * @tparam IdEnum The event ID enum type.
     * @param base The event base.
     * @param callback Function called when any event from this base occurs. Takes ownership of the
     * callback.
     * @return A listener handle, or an error.
     */
    template<typename IdEnum>
    [[nodiscard]] result<listener_handle> try_listener_add(
        event_base<IdEnum> base,
        opaque_event_handler<std::type_identity_t<IdEnum>> callback
    );

    // =========================================================================
    // Listener removal
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Removes a listener by handle.
     *
     * A listener can remove itself from inside its callback. The callback then runs to its end, and
     * is destroyed afterward.
     *
     * @param handle The listener handle to remove.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p handle is an invalid handle,
     *         with idfxx::errc::not_found if the listener was already removed or its loop was
     *         destroyed, or with the error from ESP-IDF on another failure.
     */
    void listener_remove(listener_handle handle);
#endif

    /**
     * @brief Removes a listener by handle.
     *
     * A listener can remove itself from inside its callback. The callback then runs to its end, and
     * is destroyed afterward.
     *
     * @param handle The listener handle to remove.
     * @return Success or an error.
     * @retval invalid_arg @p handle is an invalid handle.
     * @retval not_found The listener was already removed, or its loop was destroyed.
     */
    result<void> try_listener_remove(listener_handle handle);

    // =========================================================================
    // Event posting
    // =========================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Posts an event without data, waiting indefinitely.
     *
     * @tparam IdEnum The event ID enum type.
     * @param evt The event to post.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     *
     * @code
     * loop.post(started);
     * @endcode
     */
    template<typename IdEnum>
    void post(event<IdEnum> evt) {
        unwrap(try_post(evt));
    }

    /**
     * @brief Posts an event without data, with a timeout.
     *
     * @tparam IdEnum The event ID enum type.
     * @tparam Rep The representation type of the duration.
     * @tparam Period The period type of the duration.
     * @param evt The event to post.
     * @param timeout Maximum time to wait for space in the event queue.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure or timeout.
     */
    template<typename IdEnum, typename Rep, typename Period>
    void post(event<IdEnum> evt, const std::chrono::duration<Rep, Period>& timeout) {
        unwrap(try_post(evt, timeout));
    }

    /**
     * @brief Posts an event with data, waiting indefinitely.
     *
     * @tparam IdEnum The event ID enum type.
     * @tparam DataType The event data type.
     * @param evt The event to post.
     * @param data The event data.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     *
     * @code
     * loop.post(data_ready, my_data{42});
     * @endcode
     */
    template<typename IdEnum, typename DataType>
        requires event_data<DataType>
    void post(event<IdEnum, DataType> evt, const DataType& data) {
        unwrap(try_post(evt, data));
    }

    /**
     * @brief Posts an event with data, with a timeout.
     *
     * @tparam IdEnum The event ID enum type.
     * @tparam DataType The event data type (must satisfy event_data).
     * @tparam Rep The representation type of the duration.
     * @tparam Period The period type of the duration.
     * @param evt The event to post.
     * @param data The event data.
     * @param timeout Maximum time to wait for space in the event queue.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure or timeout.
     */
    template<typename IdEnum, typename DataType, typename Rep, typename Period>
        requires event_data<DataType>
    void post(
        event<IdEnum, DataType> evt,
        const DataType& data,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        unwrap(try_post(evt, data, timeout));
    }
#endif

    /**
     * @brief Posts an event without data, waiting indefinitely.
     *
     * @tparam IdEnum The event ID enum type.
     * @param evt The event to post.
     * @return Success or an error.
     */
    template<typename IdEnum>
    [[nodiscard]] result<void> try_post(event<IdEnum> evt) {
        return _post(
            event_base_lookup<IdEnum>().idf_base(),
            static_cast<int32_t>(evt.id),
            nullptr,
            0,
            portMAX_DELAY
        );
    }

    /**
     * @brief Posts an event without data, with a timeout.
     *
     * @tparam IdEnum The event ID enum type.
     * @tparam Rep The representation type of the duration.
     * @tparam Period The period type of the duration.
     * @param evt The event to post.
     * @param timeout Maximum time to wait for space in the event queue.
     * @return Success or an error (e.g., timeout).
     */
    template<typename IdEnum, typename Rep, typename Period>
    [[nodiscard]] result<void>
    try_post(event<IdEnum> evt, const std::chrono::duration<Rep, Period>& timeout) {
        return _post_for(
            event_base_lookup<IdEnum>().idf_base(),
            static_cast<int32_t>(evt.id),
            nullptr,
            0,
            timeout
        );
    }

    /**
     * @brief Posts an event with data, waiting indefinitely.
     *
     * The data type must satisfy event_data (receivable and trivially copyable).
     *
     * @tparam IdEnum The event ID enum type.
     * @tparam DataType The event data type (must satisfy event_data).
     * @param evt The event to post.
     * @param data The event data.
     * @return Success or an error.
     */
    template<typename IdEnum, typename DataType>
        requires event_data<DataType>
    [[nodiscard]] result<void> try_post(event<IdEnum, DataType> evt, const DataType& data) {
        return _post(
            event_base_lookup<IdEnum>().idf_base(),
            static_cast<int32_t>(evt.id),
            &data,
            sizeof(data),
            portMAX_DELAY
        );
    }

    /**
     * @brief Posts an event with data, with a timeout.
     *
     * The data type must satisfy event_data (receivable and trivially copyable).
     *
     * @tparam IdEnum The event ID enum type.
     * @tparam DataType The event data type (must satisfy event_data).
     * @tparam Rep The representation type of the duration.
     * @tparam Period The period type of the duration.
     * @param evt The event to post.
     * @param data The event data.
     * @param timeout Maximum time to wait for space in the event queue.
     * @return Success or an error (e.g., timeout).
     */
    template<typename IdEnum, typename DataType, typename Rep, typename Period>
        requires event_data<DataType>
    [[nodiscard]] result<void> try_post(
        event<IdEnum, DataType> evt,
        const DataType& data,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        return _post_for(
            event_base_lookup<IdEnum>().idf_base(),
            static_cast<int32_t>(evt.id),
            &data,
            sizeof(data),
            timeout
        );
    }

#ifdef CONFIG_ESP_EVENT_POST_FROM_ISR
    // =========================================================================
    // ISR operations
    // =========================================================================

    /**
     * @headerfile <idfxx/event>
     * @brief Result of posting an event from ISR context.
     */
    struct isr_post_result {
        bool success; ///< true if the event was added to the loop's queue.
        bool yield;   ///< true if a context switch should be requested.
    };

    /**
     * @brief Posts an event without data from ISR context.
     *
     * A task can also call this inside a critical section, where
     * @ref try_post is not allowed. The task then calls idfxx::yield() after
     * the critical section if the yield field is true.
     *
     * The post does not wait. It fails if the loop's queue is full.
     *
     * The event's base must be a compile-time constant, such as a base from
     * IDFXX_EVENT_DEFINE_BASE. Events of the ESP-IDF bases, such as Wi-Fi and
     * IP events, cannot be posted from an ISR.
     *
     * @tparam IdEnum The event ID enum type (must satisfy constant_event_base).
     * @param evt The event to post.
     * @return Result containing success status and whether a context switch
     *         should be requested.
     *
     * @note Only available when CONFIG_ESP_EVENT_POST_FROM_ISR is enabled in menuconfig.
     * @note Pass the yield field to idfxx::yield_from_isr() to perform the
     *       context switch if needed.
     * @note An ISR installed with `intr_flag::iram` can call this only when
     *       CONFIG_ESP_EVENT_POST_FROM_IRAM_ISR is enabled.
     *
     * @code
     * void IRAM_ATTR my_isr() {
     *     auto [success, yield] = loop->post_from_isr(started);
     *     idfxx::yield_from_isr(yield);
     * }
     * @endcode
     */
    template<typename IdEnum>
        requires constant_event_base<IdEnum>
    [[nodiscard, gnu::always_inline]] isr_post_result post_from_isr(event<IdEnum> evt) noexcept {
        // As a constant, the base needs no call into flash, even in a build
        // that does not inline the lookup.
        constexpr esp_event_base_t base = event_base_lookup<IdEnum>().idf_base();
        return _post_from_isr(base, static_cast<int32_t>(evt.id), nullptr, 0);
    }

    /**
     * @brief Posts an event with data from ISR context.
     *
     * A task can also call this inside a critical section, where
     * @ref try_post is not allowed. The task then calls idfxx::yield() after
     * the critical section if the yield field is true.
     *
     * The post does not wait. It fails if the loop's queue is full. The loop
     * copies at most 4 bytes of data from an ISR, so the data type must not
     * be larger.
     *
     * The event's base must be a compile-time constant, such as a base from
     * IDFXX_EVENT_DEFINE_BASE. Events of the ESP-IDF bases, such as Wi-Fi and
     * IP events, cannot be posted from an ISR.
     *
     * @tparam IdEnum The event ID enum type (must satisfy constant_event_base).
     * @tparam DataType The event data type (must satisfy event_data, at most
     *                  4 bytes).
     * @param evt The event to post.
     * @param data The event data.
     * @return Result containing success status and whether a context switch
     *         should be requested.
     *
     * @note Only available when CONFIG_ESP_EVENT_POST_FROM_ISR is enabled in menuconfig.
     * @note Pass the yield field to idfxx::yield_from_isr() to perform the
     *       context switch if needed.
     * @note An ISR installed with `intr_flag::iram` can call this only when
     *       CONFIG_ESP_EVENT_POST_FROM_IRAM_ISR is enabled.
     *
     * @code
     * void IRAM_ATTR my_isr() {
     *     auto [success, yield] = loop->post_from_isr(level_changed, uint8_t{1});
     *     idfxx::yield_from_isr(yield);
     * }
     * @endcode
     */
    template<typename IdEnum, typename DataType>
        requires constant_event_base<IdEnum> && event_data<DataType> && (sizeof(DataType) <= 4)
    [[nodiscard, gnu::always_inline]] isr_post_result
    post_from_isr(event<IdEnum, DataType> evt, const DataType& data) noexcept {
        constexpr esp_event_base_t base = event_base_lookup<IdEnum>().idf_base();
        return _post_from_isr(base, static_cast<int32_t>(evt.id), &data, sizeof(data));
    }
#endif

    /**
     * @brief Returns the underlying ESP-IDF event loop handle.
     * @return The esp_event_loop_handle_t, or nullptr for the system loop.
     */
    [[nodiscard]] esp_event_loop_handle_t idf_handle() const { return _handle; }

    /**
     * @brief Destroys the event loop.
     *
     * Removes all listeners from the loop and destroys their callbacks. This does not apply to the
     * system loop, which destroy_system() destroys.
     *
     * Do not destroy the event loop in a callback that runs on the loop's own task. The destructor
     * deletes that task. Do not destroy a user_event_loop in a callback that its run() calls,
     * because run() continues to use the loop after the callback returns.
     */
    ~event_loop();

    event_loop(const event_loop&) = delete;
    event_loop& operator=(const event_loop&) = delete;

    /** @brief Move constructor. Transfers ownership of the event loop. */
    event_loop(event_loop&& other) noexcept;

    /** @brief Move assignment. Transfers ownership of the event loop. */
    event_loop& operator=(event_loop&& other) noexcept;

protected:
    event_loop() = default;

    /**
     * @brief Constructs an event_loop with the given handle.
     * @param handle The ESP-IDF event loop handle, or nullptr for the system loop.
     * @param system If true, this is the system event loop singleton.
     */
    explicit event_loop(esp_event_loop_handle_t handle, bool system = false)
        : _handle(handle)
        , _system(system) {}

private:
    static result<listener_handle> register_listener(
        esp_event_loop_handle_t loop,
        esp_event_base_t base,
        int32_t id,
        std::move_only_function<void(esp_event_base_t, int32_t, void*) const> callback
    );

    template<typename IdEnum>
    static result<listener_handle> register_listener(
        esp_event_loop_handle_t loop,
        esp_event_base_t base,
        int32_t id,
        opaque_event_handler<IdEnum> callback
    );

    static result<void> unregister_listener(uint64_t id);

    void _delete() noexcept;
    result<void>
    _post(esp_event_base_t base, int32_t id, const void* data, size_t size, TickType_t ticks);

#ifdef CONFIG_ESP_EVENT_POST_FROM_ISR
    [[gnu::always_inline]] isr_post_result
    _post_from_isr(esp_event_base_t base, int32_t id, const void* data, size_t size) noexcept {
        BaseType_t woken = pdFALSE;
        esp_err_t err = ESP_ERR_INVALID_STATE;
        if (_system) {
            err = esp_event_isr_post(base, id, data, size, &woken);
        } else if (_handle != nullptr) {
            err = esp_event_isr_post_to(_handle, base, id, data, size, &woken);
        }
        return {err == ESP_OK, woken == pdTRUE};
    }
#endif

    // Repeats _post() until it succeeds, fails with an error other than a timeout, or the timeout
    // has passed. Returns the result of the last attempt. A post that fails with a timeout posts
    // nothing, so a retry cannot post the event twice. A post from the task that dispatches the
    // loop's events does not wait. It fails at once when the queue is full, and the tick count
    // does not change. A retry would not wait either, so that failure ends the retries. An attempt
    // of 0 ticks is the last attempt, so it does not read the tick count.
    template<typename Rep, typename Period>
    result<void> _post_for(
        esp_event_base_t base,
        int32_t id,
        const void* data,
        size_t size,
        const std::chrono::duration<Rep, Period>& timeout
    ) {
        TickType_t start = 0;
        return idfxx::detail::retry_result(
            timeout,
            [&](TickType_t ticks) {
                if (ticks != 0) {
                    start = xTaskGetTickCount();
                }
                return _post(base, id, data, size, ticks);
            },
            [&](TickType_t ticks) { return ticks != 0 && xTaskGetTickCount() == start; }
        );
    }

    esp_event_loop_handle_t _handle = nullptr;
    bool _system = false;
    // ESP-IDF keeps a pointer to the characters of the task's name, so they must stay at the same
    // address until the loop is deleted, also when this object is moved
    std::unique_ptr<const std::string> _task_name;
};

/**
 * @headerfile <idfxx/event>
 * @brief Handle to a registered event listener.
 *
 * Returned by listener registration methods. This handle does not provide
 * RAII semantics. Use unique_listener_handle for automatic cleanup.
 *
 * @note This handle can be copied freely. The listener remains registered
 *       until explicitly removed via try_listener_remove().
 */
class event_loop::listener_handle {
    friend class event_loop;
    friend class unique_listener_handle;

public:
    /** @brief Default constructor creates an invalid handle. */
    listener_handle() = default;

private:
    explicit listener_handle(uint64_t id)
        : _id(id) {}

    uint64_t _id = 0; // 0 means "no listener"
};

/**
 * @headerfile <idfxx/event>
 * @brief RAII handle for event listener registration.
 *
 * Automatically removes the listener when destroyed. Move-only.
 */
class event_loop::unique_listener_handle {
public:
    /**
     * @brief Constructs an empty handle.
     */
    unique_listener_handle() noexcept = default;

    /**
     * @brief Takes ownership of a listener_handle.
     * @param handle The handle to take ownership of.
     */
    explicit unique_listener_handle(listener_handle handle) noexcept
        : _handle(handle) {}

    /**
     * @brief Move constructor.
     */
    unique_listener_handle(unique_listener_handle&& other) noexcept
        : _handle(std::exchange(other._handle, listener_handle{})) {}

    /**
     * @brief Move assignment.
     */
    unique_listener_handle& operator=(unique_listener_handle&& other) noexcept {
        if (this != &other) {
            reset();
            _handle = std::exchange(other._handle, listener_handle{});
        }
        return *this;
    }

    unique_listener_handle(const unique_listener_handle&) = delete;
    unique_listener_handle& operator=(const unique_listener_handle&) = delete;

    /**
     * @brief Destructor. Removes the listener if owned.
     */
    ~unique_listener_handle() { reset(); }

    /**
     * @brief Releases ownership without removing the listener.
     * @return The underlying listener_handle.
     */
    [[nodiscard]] listener_handle release() noexcept {
        auto h = _handle;
        _handle = listener_handle{};
        return h;
    }

    /**
     * @brief Removes the listener and resets to empty.
     *
     * This has no effect on a listener that was already removed, or whose loop was destroyed.
     */
    void reset() noexcept;

    /**
     * @brief Checks if this handle owns a listener.
     * @return true if a listener is owned.
     */
    [[nodiscard]] explicit operator bool() const noexcept { return _handle._id != 0; }

private:
    listener_handle _handle;
};

/**
 * @headerfile <idfxx/event>
 * @brief User-created event loop with manual dispatch.
 *
 * Inherits all listener registration and event posting operations from
 * event_loop, and adds manual dispatch via run()/try_run(). Created
 * via user_event_loop::make() or its constructor.
 *
 * @code
 * // Create loop without task (manual dispatch)
 * inline constexpr event<my_event> started{my_event::started};
 * auto loop = user_event_loop(16);
 * loop.listener_add(started, callback);
 * loop.post(started);
 * loop.run(100ms);
 *
 * // Generic code accepts event_loop&
 * void register_handlers(event_loop& loop) {
 *     loop.listener_add(started, callback);
 * }
 * register_handlers(loop);
 * @endcode
 */
class user_event_loop : public event_loop {
public:
#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    /**
     * @brief Creates a user event loop without a dedicated task.
     *
     * Events must be dispatched manually via run().
     *
     * @param queue_size Maximum number of events in the queue. Must be at most `INT32_MAX`.
     *
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error with idfxx::errc::invalid_arg if @p queue_size is larger than
     *         `INT32_MAX`, or with the error from ESP-IDF on another failure.
     */
    [[nodiscard]] explicit user_event_loop(size_t queue_size);
#endif

    /**
     * @brief Creates a user event loop without a dedicated task.
     *
     * Events must be dispatched manually via try_run().
     *
     * @param queue_size Maximum number of events in the queue. Must be at most `INT32_MAX`.
     * @return A user event loop with manual dispatch support, or an error.
     * @retval invalid_arg @p queue_size is larger than `INT32_MAX`.
     */
    [[nodiscard]] static result<user_event_loop> make(size_t queue_size = 32);

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
    // =========================================================================
    // Manual dispatch (for loops without dedicated task)
    // =========================================================================

    /**
     * @brief Dispatches events for a duration.
     *
     * Call this to manually dispatch events from the queue. The call waits for
     * events and dispatches them until @p duration has passed, and returns after
     * it, not before. When a listener runs past the end of the duration, the call
     * returns after that listener has finished. A zero or negative duration
     * dispatches at most one pending event, without waiting.
     *
     * @tparam Rep The representation type of the duration.
     * @tparam Period The period type of the duration.
     * @param duration The time to spend dispatching events.
     * @note Only available when CONFIG_COMPILER_CXX_EXCEPTIONS is enabled.
     * @throws std::system_error on failure.
     */
    template<typename Rep, typename Period>
    void run(const std::chrono::duration<Rep, Period>& duration) {
        unwrap(try_run(duration));
    }
#endif

    /**
     * @brief Dispatches events for a duration.
     *
     * Call this to manually dispatch events from the queue. The call waits for
     * events and dispatches them until @p duration has passed, and returns after
     * it, not before. When a listener runs past the end of the duration, the call
     * returns after that listener has finished. A zero or negative duration
     * dispatches at most one pending event, without waiting.
     *
     * @tparam Rep The representation type of the duration.
     * @tparam Period The period type of the duration.
     * @param duration The time to spend dispatching events.
     * @return Success or an error.
     */
    template<typename Rep, typename Period>
    [[nodiscard]] result<void> try_run(const std::chrono::duration<Rep, Period>& duration) {
        if (idf_handle() == nullptr) {
            return error(errc::invalid_state);
        }
        // A run of n ticks can end almost one tick early, so the run repeats until the duration
        // has passed. A run that returns ESP_OK has used its time. Any other result ends the
        // runs.
        result<void> res;
        retry_for(duration, [&](TickType_t ticks) {
            res = wrap(esp_event_loop_run(idf_handle(), ticks));
            return !res.has_value();
        });
        return res;
    }

    user_event_loop(const user_event_loop&) = delete;
    user_event_loop& operator=(const user_event_loop&) = delete;
    user_event_loop(user_event_loop&&) noexcept = default;
    user_event_loop& operator=(user_event_loop&&) noexcept = default;

private:
    user_event_loop() = default;

    explicit user_event_loop(esp_event_loop_handle_t handle)
        : event_loop(handle) {}
};

// =============================================================================
// event_loop template implementations
// =============================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
template<typename IdEnum, typename DataType>
event_loop::listener_handle
event_loop::listener_add(event<IdEnum, DataType> event, event_handler<DataType> callback) {
    return unwrap(try_listener_add(event, std::move(callback)));
}

template<typename IdEnum>
event_loop::listener_handle event_loop::listener_add(
    event_base<IdEnum> base,
    opaque_event_handler<std::type_identity_t<IdEnum>> callback
) {
    return unwrap(try_listener_add(base, std::move(callback)));
}

inline void event_loop::listener_remove(listener_handle handle) {
    unwrap(try_listener_remove(handle));
}
#endif

template<typename IdEnum>
result<event_loop::listener_handle> event_loop::register_listener(
    esp_event_loop_handle_t loop,
    esp_event_base_t base,
    int32_t id,
    opaque_event_handler<IdEnum> callback
) {
    return register_listener(
        loop, base, id, [cb = std::move(callback)](esp_event_base_t b, int32_t i, void* data) {
            cb(event_base<IdEnum>{b}, static_cast<IdEnum>(i), data);
        }
    );
}

template<typename IdEnum, typename DataType>
result<event_loop::listener_handle>
event_loop::try_listener_add(event<IdEnum, DataType> event, event_handler<DataType> callback) {
    if (!_system && _handle == nullptr) {
        return error(errc::invalid_state);
    }
    if constexpr (std::is_void_v<DataType>) {
        return register_listener(
            _handle,
            event_base_lookup<IdEnum>().idf_base(),
            static_cast<int32_t>(event.id),
            [cb = std::move(callback)](esp_event_base_t, int32_t, void*) { cb(); }
        );
    } else {
        return register_listener(
            _handle,
            event_base_lookup<IdEnum>().idf_base(),
            static_cast<int32_t>(event.id),
            [cb = std::move(callback)](esp_event_base_t, int32_t, void* data) {
                cb(from_opaque_data<DataType>(data));
            }
        );
    }
}

template<typename IdEnum>
result<event_loop::listener_handle> event_loop::try_listener_add(
    event_base<IdEnum> base,
    opaque_event_handler<std::type_identity_t<IdEnum>> callback
) {
    if (!_system && _handle == nullptr) {
        return error(errc::invalid_state);
    }
    return register_listener<IdEnum>(
        _handle, base.idf_base(), ESP_EVENT_ANY_ID, std::move(callback)
    );
}

} // namespace idfxx

/** @} */ // end of idfxx_event
