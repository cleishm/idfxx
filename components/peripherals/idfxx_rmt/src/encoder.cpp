// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/rmt.hpp>

#include <cstdlib>
#include <driver/rmt_encoder.h>
#include <new>
#include <utility>

namespace idfxx::rmt {

static_assert(sizeof(symbol) == sizeof(rmt_symbol_word_t));
static_assert(alignof(symbol) == alignof(rmt_symbol_word_t));
static_assert(std::is_trivially_copyable_v<symbol>);
static_assert(std::is_standard_layout_v<symbol>);

// The driver calls a custom encoder through `base`, a C interface with a pointer back to the C++
// object. The state stays at one address when the encoder moves, so the driver's pointer stays
// valid. A built-in encoder keeps the driver's own encoder in `idf` instead.
struct encoder::state {
    rmt_encoder_t base{};
    encoder* owner = nullptr;
    rmt_encoder_t* idf = nullptr;
    rmt_channel_handle_t channel = nullptr; // the channel of the current encode() call

    state() = default;
    state(const state&) = delete;
    state& operator=(const state&) = delete;
    ~state() {
        if (idf) {
            (void)rmt_del_encoder(idf);
        }
    }

    // In internal RAM, as the driver needs for an encoder that runs while the flash cache is off.
    static void* operator new(size_t size) {
        void* p = rmt_alloc_encoder_mem(size);
        if (!p) {
            raise_no_mem();
        }
        return p;
    }
    static void operator delete(void* p) noexcept { std::free(p); }

    [[nodiscard]] rmt_encoder_t* handle() noexcept { return idf ? idf : &base; }

    static size_t encode(
        rmt_encoder_t* e,
        rmt_channel_handle_t channel,
        const void* data,
        size_t size,
        rmt_encode_state_t* ret_state
    );
    static esp_err_t reset(rmt_encoder_t* e);

    // The C++ object owns the state, so the driver never deletes it.
    static esp_err_t del(rmt_encoder_t*) { return ESP_OK; }
};

// The functions that the encoder runs are defined out of the class, so that they are not inline.
// An inline function with a section attribute keeps its literals in a separate section, which the
// linker can place in flash or out of the reach of the code.

RMT_ENCODER_FUNC_ATTR size_t encoder::state::encode(
    rmt_encoder_t* e,
    rmt_channel_handle_t channel,
    const void* data,
    size_t size,
    rmt_encode_state_t* ret_state
) {
    auto* s = reinterpret_cast<state*>(e);
    s->channel = channel;
    const auto r = s->owner->do_encode(byte_view{static_cast<const std::byte*>(data), size});
    int st = RMT_ENCODING_RESET;
    if (r.complete) {
        st |= RMT_ENCODING_COMPLETE;
    }
    if (r.memory_full) {
        st |= RMT_ENCODING_MEM_FULL;
    }
    *ret_state = static_cast<rmt_encode_state_t>(st);
    return r.symbols;
}

RMT_ENCODER_FUNC_ATTR esp_err_t encoder::state::reset(rmt_encoder_t* e) {
    reinterpret_cast<state*>(e)->owner->do_reset();
    return ESP_OK;
}

encoder::encoder()
    : _state(new state) {
    _state->base.encode = &state::encode;
    _state->base.reset = &state::reset;
    _state->base.del = &state::del;
    _state->owner = this;
}

encoder::encoder(_adopt, rmt_encoder_t* handle) noexcept
    : _state(new state) {
    _state->idf = handle;
    _state->owner = this;
}

encoder::~encoder() = default;

encoder::encoder(encoder&& other) noexcept
    : _state(std::move(other._state)) {
    if (_state) {
        _state->owner = this;
    }
}

encoder& encoder::operator=(encoder&& other) noexcept {
    _state = std::move(other._state);
    if (_state) {
        _state->owner = this;
    }
    return *this;
}

rmt_encoder_t* encoder::_handle() const noexcept {
    return _state->handle();
}

RMT_ENCODER_FUNC_ATTR encoder::encode_result
encoder::encode(encoder& inner, byte_view data) noexcept {
    rmt_encoder_t* h = inner._state->handle();
    rmt_encode_state_t st = RMT_ENCODING_RESET;
    const size_t n = h->encode(h, _state->channel, data.data(), data.size(), &st);
    // Not a helper function: the result is built here, so that no call leaves IRAM.
    return {
        .symbols = n,
        .complete = (st & RMT_ENCODING_COMPLETE) != 0,
        .memory_full = (st & RMT_ENCODING_MEM_FULL) != 0,
    };
}

RMT_ENCODER_FUNC_ATTR void encoder::reset(encoder& inner) noexcept {
    rmt_encoder_t* h = inner._state->handle();
    (void)h->reset(h);
}

// ======================================================================
// bytes_encoder
// ======================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
bytes_encoder::bytes_encoder(const config& cfg)
    : bytes_encoder(unwrap(make(cfg))) {}
#endif

bytes_encoder::bytes_encoder(rmt_encoder_t* handle) noexcept
    : encoder(_adopt{}, handle) {}

result<bytes_encoder> bytes_encoder::make(const config& cfg) {
    rmt_bytes_encoder_config_t c{};
    c.bit0.val = std::bit_cast<uint32_t>(cfg.bit0.get());
    c.bit1.val = std::bit_cast<uint32_t>(cfg.bit1.get());
    c.flags.msb_first = cfg.msb_first;
    rmt_encoder_handle_t h = nullptr;
    if (auto r = wrap(rmt_new_bytes_encoder(&c, &h)); !r) {
        return error(r.error());
    }
    return bytes_encoder{h};
}

bytes_encoder::~bytes_encoder() = default;
bytes_encoder::bytes_encoder(bytes_encoder&& other) noexcept = default;
bytes_encoder& bytes_encoder::operator=(bytes_encoder&& other) noexcept = default;

// The channel calls the driver's encoder directly, so these run only if a custom encoder's
// do_encode() is called through a bytes_encoder, which the API does not allow. They forward to the
// driver's encoder all the same.
encoder::encode_result bytes_encoder::do_encode(byte_view data) noexcept {
    return encode(*this, data);
}

void bytes_encoder::do_reset() noexcept {
    reset(*this);
}

// ======================================================================
// copy_encoder
// ======================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
copy_encoder::copy_encoder()
    : copy_encoder(unwrap(make())) {}
#endif

copy_encoder::copy_encoder(rmt_encoder_t* handle) noexcept
    : encoder(_adopt{}, handle) {}

result<copy_encoder> copy_encoder::make() {
    rmt_copy_encoder_config_t c{};
    rmt_encoder_handle_t h = nullptr;
    if (auto r = wrap(rmt_new_copy_encoder(&c, &h)); !r) {
        return error(r.error());
    }
    return copy_encoder{h};
}

copy_encoder::~copy_encoder() = default;
copy_encoder::copy_encoder(copy_encoder&& other) noexcept = default;
copy_encoder& copy_encoder::operator=(copy_encoder&& other) noexcept = default;

encoder::encode_result copy_encoder::do_encode(byte_view data) noexcept {
    return encode(*this, data);
}

void copy_encoder::do_reset() noexcept {
    reset(*this);
}

// ======================================================================
// simple_encoder
// ======================================================================

// Adapts the driver's callback to the C++ function of a simple_encoder.
struct simple_encoder::_access {
    static size_t callback(
        const void* data,
        size_t data_size,
        size_t symbols_written,
        size_t symbols_free,
        rmt_symbol_word_t* symbols,
        bool* done,
        void* arg
    );
};

RMT_ENCODER_FUNC_ATTR size_t simple_encoder::_access::callback(
    const void* data,
    size_t data_size,
    size_t symbols_written,
    size_t symbols_free,
    rmt_symbol_word_t* symbols,
    bool* done,
    void* arg
) {
    auto* t = static_cast<_target*>(arg);
    symbol_writer out{std::span<symbol>{reinterpret_cast<symbol*>(symbols), symbols_free}};
    return t->invoke(
        t, byte_view{static_cast<const std::byte*>(data), data_size}, symbols_written, out, *done
    );
}

simple_encoder::simple_encoder(
    rmt_encoder_t* handle,
    std::unique_ptr<_target, _target_deleter> target
) noexcept
    : encoder(_adopt{}, handle)
    , _target_ptr(std::move(target)) {}

result<simple_encoder>
simple_encoder::_make(std::unique_ptr<_target, _target_deleter> target, const config& cfg) {
    if (cfg.min_chunk_size && *cfg.min_chunk_size == 0) {
        return error(errc::invalid_arg);
    }
    rmt_simple_encoder_config_t c{};
    c.callback = &_access::callback;
    c.arg = target.get();
    c.min_chunk_size = cfg.min_chunk_size.value_or(0); // 0: the driver's default
    rmt_encoder_handle_t h = nullptr;
    if (auto r = wrap(rmt_new_simple_encoder(&c, &h)); !r) {
        return error(r.error());
    }
    return simple_encoder{h, std::move(target)};
}

simple_encoder::~simple_encoder() = default;
simple_encoder::simple_encoder(simple_encoder&& other) noexcept = default;
simple_encoder& simple_encoder::operator=(simple_encoder&& other) noexcept = default;

encoder::encode_result simple_encoder::do_encode(byte_view data) noexcept {
    return encode(*this, data);
}

void simple_encoder::do_reset() noexcept {
    reset(*this);
}

} // namespace idfxx::rmt
