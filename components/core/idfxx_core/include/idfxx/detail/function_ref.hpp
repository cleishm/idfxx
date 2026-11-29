// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/// @cond INTERNAL

#include <concepts>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

namespace idfxx::detail {

// A reference to a callable, for non-template code that calls a caller's callable or byte source.
// It does not own the callable. Like C++26 std::function_ref, where bind() stands in for the
// constructor that takes std::nontype.
template<typename Signature>
class function_ref;

template<typename R, typename... Args>
class function_ref<R(Args...)> {
public:
    // Refers to f, which must outlive every call through this function_ref. A function is stored
    // as a pointer to it.
    template<typename F>
        requires(
            !std::same_as<std::remove_cvref_t<F>, function_ref> &&
            std::is_invocable_r_v<R, F&, Args...>
        )
    function_ref(F&& f) noexcept {
        using T = std::remove_reference_t<F>;
        if constexpr (std::is_function_v<T>) {
            _target.function = reinterpret_cast<void (*)()>(std::addressof(f));
            _call = [](target t, Args... args) -> R {
                return std::invoke_r<R>(
                    reinterpret_cast<T*>(t.function), std::forward<Args>(args)...
                );
            };
        } else {
            _target.object = const_cast<void*>(static_cast<const void*>(std::addressof(f)));
            _call = [](target t, Args... args) -> R {
                return std::invoke_r<R>(*static_cast<T*>(t.object), std::forward<Args>(args)...);
            };
        }
    }

    // Calls Fn(obj, args...). obj must outlive every call through this function_ref. obj may be
    // const.
    template<auto Fn, typename T>
        requires std::is_invocable_r_v<R, decltype(Fn), T&, Args...>
    [[nodiscard]] static function_ref bind(T& obj) noexcept {
        function_ref ref;
        ref._target.object = const_cast<void*>(static_cast<const void*>(std::addressof(obj)));
        ref._call = [](target t, Args... args) -> R {
            return std::invoke_r<R>(Fn, *static_cast<T*>(t.object), std::forward<Args>(args)...);
        };
        return ref;
    }

    R operator()(Args... args) const { return _call(_target, std::forward<Args>(args)...); }

private:
    // An object is stored as a void*. A plain function can't be stored as a void*, so it is stored
    // as a function pointer, as in std::function_ref.
    union target {
        void* object;
        void (*function)();
    };

    function_ref() noexcept = default;

    target _target;
    R (*_call)(target, Args...);
};

} // namespace idfxx::detail

/// @endcond
