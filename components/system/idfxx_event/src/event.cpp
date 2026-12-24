// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/event>

#include <cstdint>
#include <esp_log.h>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace {
const char* TAG = "idfxx::event";
}

namespace idfxx {
namespace {

using internal_callback = std::move_only_function<void(esp_event_base_t, int32_t, void*) const>;

// Context stored for each typed handler. The storage owns it while the listener is registered. The
// trampoline shares the ownership during a call, so a listener can remove itself.
struct handler_context : std::enable_shared_from_this<handler_context> {
    handler_context(esp_event_loop_handle_t l, esp_event_base_t b, int32_t i, internal_callback cb)
        : loop(l)
        , base(b)
        , event_id(i)
        , callback(std::move(cb)) {}

    esp_event_loop_handle_t loop; // null for the system loop
    esp_event_base_t base;
    int32_t event_id;
    esp_event_handler_instance_t instance = nullptr;
    internal_callback callback;
};

// Contexts by listener ID. The key is not the ESP-IDF instance, because ESP-IDF frees the instance
// when it unregisters a listener, and a later listener can then get the same instance pointer.
using context_map = std::map<uint64_t, std::shared_ptr<handler_context>>;

// Storage for typed handler contexts
struct handler_storage {
    std::mutex mutex;
    context_map contexts;
    uint64_t last_id = 0; // IDs start at 1 and are never reused. 0 means "no listener".
};

handler_storage storage;

// Trampoline function that ESP-IDF calls
void listener_trampoline(void* handler_arg, esp_event_base_t base, int32_t id, void* event_data) {
    // Keeps the context alive if the listener removes itself
    auto ctx = static_cast<handler_context*>(handler_arg)->shared_from_this();
    // An exception is logged and dispatch continues with the next listener
    invoke_guarded(TAG, "Event listener", [&] { ctx->callback(base, id, event_data); });
}

// Stores a context and returns the ID of its listener.
uint64_t store_handler_context(std::shared_ptr<handler_context> ctx) {
    std::lock_guard lock(storage.mutex);
    auto id = ++storage.last_id;
    storage.contexts.emplace(id, std::move(ctx));
    return id;
}

// Takes a listener's context out of the storage. Returns null if the listener was already removed
// or its loop was deleted. Call this BEFORE the listener is unregistered from ESP-IDF, and keep the
// result until afterward.
//
// The caller must not hold the storage mutex when it releases the result, because the destructor of
// a callback can remove other listeners.
std::shared_ptr<handler_context> take_handler_context(uint64_t id) {
    std::lock_guard lock(storage.mutex);
    auto node = storage.contexts.extract(id);
    return node ? std::move(node.mapped()) : nullptr;
}

// Takes the contexts of all of a loop's listeners out of the storage. The rules of
// take_handler_context() apply, with the deletion of the loop in place of the unregistration.
context_map take_loop_handler_contexts(esp_event_loop_handle_t loop) {
    context_map taken;
    std::lock_guard lock(storage.mutex);
    for (auto it = storage.contexts.begin(); it != storage.contexts.end();) {
        auto current = it++;
        if (current->second->loop == loop) {
            // Moving the node does not allocate memory
            taken.insert(storage.contexts.extract(current));
        }
    }
    return taken;
}

} // namespace

result<event_loop::listener_handle> event_loop::register_listener(
    esp_event_loop_handle_t loop,
    esp_event_base_t base,
    int32_t id,
    internal_callback callback
) {
    // The context is stored before ESP-IDF has a pointer to it. If the allocation fails, no
    // listener is registered.
    auto ctx = std::make_shared<handler_context>(loop, base, id, std::move(callback));
    auto listener_id = store_handler_context(ctx);

    esp_err_t err;
    if (loop == nullptr) {
        // Default event loop
        err = esp_event_handler_instance_register(
            base, id, listener_trampoline, ctx.get(), &ctx->instance
        );
    } else {
        err = esp_event_handler_instance_register_with(
            loop, base, id, listener_trampoline, ctx.get(), &ctx->instance
        );
    }

    if (err != ESP_OK) {
        take_handler_context(listener_id);
        return error(err);
    }

    return listener_handle{listener_id};
}

result<void> event_loop::unregister_listener(uint64_t id) {
    // The context stays alive until ESP-IDF no longer calls the trampoline with it. This is also
    // the case when the unregistration fails: ESP-IDF then has no such listener, or never calls it
    // again.
    auto ctx = take_handler_context(id);
    if (!ctx) {
        // The loop can be deleted, so ESP-IDF must not be called with it
        return error(errc::not_found);
    }

    esp_err_t err;
    if (ctx->loop == nullptr) {
        err = esp_event_handler_instance_unregister(ctx->base, ctx->event_id, ctx->instance);
    } else {
        err = esp_event_handler_instance_unregister_with(
            ctx->loop, ctx->base, ctx->event_id, ctx->instance
        );
    }

    // When a callback removes a listener of its own loop, ESP-IDF marks the listener as
    // unregistered, and then posts an event to the loop to free the listener's memory. These errors
    // mean only that the post failed, because the queue or the heap had no space. ESP-IDF never
    // calls the listener again, and frees the memory when the loop is deleted.
    if (err == ESP_ERR_TIMEOUT || err == ESP_ERR_NO_MEM) {
        return {};
    }
    return wrap(err);
}

// =============================================================================
// event_loop implementation
// =============================================================================

result<void> event_loop::try_create_system() {
    return wrap(esp_event_loop_create_default());
}

result<void> event_loop::try_destroy_system() {
    // Deleting the loop also unregisters its listeners. The deletion fails only if there is no
    // system loop, and then there are no listeners.
    auto contexts = take_loop_handler_contexts(nullptr);
    return wrap(esp_event_loop_delete_default());
}

event_loop& event_loop::system() {
    static event_loop instance{nullptr, true};
    return instance;
}

result<void> event_loop::try_listener_remove(listener_handle handle) {
    if (handle._id == 0) {
        return error(errc::invalid_arg);
    }

    return unregister_listener(handle._id);
}

event_loop::event_loop(event_loop&& other) noexcept
    : _handle(std::exchange(other._handle, nullptr))
    , _system(std::exchange(other._system, false))
    , _task_name(std::move(other._task_name)) {}

event_loop& event_loop::operator=(event_loop&& other) noexcept {
    if (this != &other) {
        _delete();
        _handle = std::exchange(other._handle, nullptr);
        _system = std::exchange(other._system, false);
        _task_name = std::move(other._task_name);
    }
    return *this;
}

event_loop::~event_loop() {
    _delete();
}

void event_loop::_delete() noexcept {
    if (_handle != nullptr) {
        // Deleting the loop also unregisters its listeners. The deletion always succeeds.
        auto contexts = take_loop_handler_contexts(_handle);
        esp_event_loop_delete(_handle);
        _handle = nullptr;
    }
}

result<void> event_loop::_post(
    esp_event_base_t base,
    int32_t id,
    const void* data,
    size_t size,
    TickType_t ticks
) {
    if (!_system && _handle == nullptr) {
        return error(errc::invalid_state);
    }
    if (_system) {
        return wrap(esp_event_post(base, id, data, size, ticks));
    }
    return wrap(esp_event_post_to(_handle, base, id, data, size, ticks));
}

// =============================================================================
// unique_listener_handle implementation
// =============================================================================

void event_loop::unique_listener_handle::reset() noexcept {
    // The handle is empty before the removal, because the destructor of the listener's callback can
    // destroy this object
    auto handle = std::exchange(_handle, listener_handle{});
    if (handle._id == 0) {
        return;
    }
    // A listener that is not found was already removed, for example with its loop
    auto result = unregister_listener(handle._id);
    if (!result && result.error() != errc::not_found) {
        auto msg = result.error().message();
        ESP_LOGE(TAG, "Failed to unregister event handler: %s", msg.c_str());
    }
}

// =============================================================================
// Event loop factory implementations
// =============================================================================

namespace {

result<esp_event_loop_handle_t> create_loop(size_t queue_size) {
    // The SDK takes the queue size as an int32_t.
    if (!std::in_range<int32_t>(queue_size)) {
        return error(errc::invalid_arg);
    }
    esp_event_loop_args_t args{
        .queue_size = static_cast<int32_t>(queue_size),
        .task_name = nullptr,
        .task_priority = 0,
        .task_stack_size = 0,
        .task_core_id = 0,
    };

    esp_event_loop_handle_t handle = nullptr;
    if (auto err = esp_event_loop_create(&args, &handle); err != ESP_OK) {
        return error(err);
    }
    return handle;
}

// The SDK keeps the pointer to the name, so the name must live as long as the loop.
result<esp_event_loop_handle_t>
create_loop(const event_loop::task_config& task, const std::string& name, size_t queue_size) {
    // The SDK takes the queue size as an int32_t.
    if (!std::in_range<int32_t>(queue_size)) {
        return error(errc::invalid_arg);
    }
    auto core_id_to_freertos = [](std::optional<core_id> affinity) -> BaseType_t {
        return affinity.has_value() ? static_cast<BaseType_t>(*affinity) : tskNO_AFFINITY;
    };

    esp_event_loop_args_t args{
        .queue_size = static_cast<int32_t>(queue_size),
        .task_name = name.c_str(),
        .task_priority = static_cast<UBaseType_t>(task.priority.value()),
        .task_stack_size = task.stack_size,
        .task_core_id = core_id_to_freertos(task.core_affinity),
    };

    esp_event_loop_handle_t handle = nullptr;
    if (auto err = esp_event_loop_create(&args, &handle); err != ESP_OK) {
        return error(err);
    }
    return handle;
}

} // namespace

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
event_loop::event_loop(task_config task, size_t queue_size)
    : event_loop(unwrap(make(std::move(task), queue_size))) {}
#endif

result<event_loop> event_loop::make(task_config task, size_t queue_size) {
    auto name = std::make_unique<const std::string>(task.name);
    return create_loop(task, *name, queue_size).transform([&](auto h) {
        event_loop loop(h);
        loop._task_name = std::move(name);
        return loop;
    });
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
user_event_loop::user_event_loop(size_t queue_size)
    : event_loop(unwrap(create_loop(queue_size))) {}
#endif

result<user_event_loop> user_event_loop::make(size_t queue_size) {
    return create_loop(queue_size).transform([](auto h) { return user_event_loop(h); });
}

} // namespace idfxx
