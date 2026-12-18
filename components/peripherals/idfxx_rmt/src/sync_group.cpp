// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/rmt.hpp>

#if IDFXX_RMT_SUPPORTS_SYNC_GROUP

#include <driver/rmt_tx.h>
#include <memory>
#include <utility>
#include <vector>

namespace idfxx::rmt {

struct sync_group::state {
    rmt_sync_manager_handle_t handle = nullptr;

    ~state() {
        if (handle) {
            (void)rmt_del_sync_manager(handle);
        }
    }
};

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
sync_group::sync_group(std::initializer_list<std::reference_wrapper<tx_channel>> channels)
    : sync_group(unwrap(make(channels))) {}

sync_group::sync_group(std::span<const std::reference_wrapper<tx_channel>> channels)
    : sync_group(unwrap(make(channels))) {}
#endif

sync_group::sync_group(std::unique_ptr<state> s) noexcept
    : _state(std::move(s)) {}

result<sync_group>
sync_group::make(std::initializer_list<std::reference_wrapper<tx_channel>> channels) {
    return make(
        std::span<const std::reference_wrapper<tx_channel>>{channels.begin(), channels.size()}
    );
}

result<sync_group> sync_group::make(std::span<const std::reference_wrapper<tx_channel>> channels) {
    if (channels.empty()) {
        return error(errc::invalid_arg);
    }
    std::vector<rmt_channel_handle_t> handles;
    handles.reserve(channels.size());
    for (const auto& c : channels) {
        if (!c.get().enabled()) {
            return error(errc::invalid_state);
        }
        handles.push_back(_handle_of(c.get()));
    }
    rmt_sync_manager_config_t cfg{};
    cfg.tx_channel_array = handles.data();
    cfg.array_size = handles.size();
    auto s = std::make_unique<state>();
    if (auto r = wrap(rmt_new_sync_manager(&cfg, &s->handle)); !r) {
        return error(r.error());
    }
    return sync_group{std::move(s)};
}

sync_group::~sync_group() = default;
sync_group::sync_group(sync_group&& other) noexcept = default;
sync_group& sync_group::operator=(sync_group&& other) noexcept = default;

result<void> sync_group::try_reset() {
    return wrap(rmt_sync_reset(_state->handle));
}

} // namespace idfxx::rmt

#endif // IDFXX_RMT_SUPPORTS_SYNC_GROUP
