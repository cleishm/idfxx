// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

// lwIP can free the control block of a connection that ends after its send side is shut down. The
// socket or channel must not use the control block then.

#include <idfxx/net/listener>
#include <idfxx/net/netconn/stream_channel>
#include <idfxx/net/stream_socket>
#include <idfxx/task>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <lwip/api.h>
#include <lwip/netif.h>
#include <lwip/priv/tcp_priv.h>
#include <lwip/priv/tcpip_priv.h>
#include <lwip/sockets.h>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unity.h>
#include <utility>
#include <vector>

// The header does not declare its functions as C functions.
extern "C" {
#include <lwip/priv/sockets_priv.h>
}

using namespace idfxx::net;
using namespace std::chrono_literals;

namespace {

template<typename F>
void in_tcpip_task(F f) {
    struct call_data {
        tcpip_api_call_data base{};
        F* f = nullptr;
    } data;
    data.f = &f;
    tcpip_api_call(
        [](tcpip_api_call_data* call) -> err_t {
            (*reinterpret_cast<call_data*>(call)->f)();
            return ERR_OK;
        },
        &data.base
    );
}

// Packets are lost while the loopback interface is down.
void set_loopback_up_in_tcpip_task(bool up) {
    for (netif* n = netif_list; n != nullptr; n = n->next) {
        if (n->name[0] == 'l' && n->name[1] == 'o') {
            up ? netif_set_up(n) : netif_set_down(n);
        }
    }
}

void set_loopback_up(bool up) {
    in_tcpip_task([up] { set_loopback_up_in_tcpip_task(up); });
}

// Frees the control block of every connection in TIME_WAIT, as lwIP does when their time ends or
// when it needs a control block for another connection.
void free_time_wait() {
    in_tcpip_task([] {
        while (tcp_tw_pcbs != nullptr) {
            tcp_abort(tcp_tw_pcbs);
        }
    });
}

// Waits until the condition is true for the control block of the netconn.
template<typename F>
bool wait_for_pcb(const ::netconn* conn, F condition) {
    for (int i = 0; i < 200; ++i) {
        bool result = false;
        in_tcpip_task([&] { result = condition(conn->pcb.tcp); });
        if (result) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return false;
}

// Waits until the netconn does not use a control block.
bool is_released(const ::netconn* conn) {
    return wait_for_pcb(conn, [](const tcp_pcb* pcb) { return pcb == nullptr; });
}

const ::netconn* conn_of(const stream_socket& s) {
    return lwip_socket_dbg_get_socket(s.idf_handle())->conn;
}

template<typename Client>
struct connection {
    Client client;
    stream_socket server;
};

template<typename Client = stream_socket>
connection<Client> make_connection() {
    auto srv = listener::make({ipv4_addr(127, 0, 0, 1), 0}, {.reuse_address = true});
    TEST_ASSERT_TRUE(srv.has_value());
    auto client = Client::make();
    TEST_ASSERT_TRUE(client.has_value());
    TEST_ASSERT_TRUE(client->try_connect(srv->local_endpoint().value()).has_value());
    auto server = srv->try_accept();
    TEST_ASSERT_TRUE(server.has_value());
    return {std::move(*client), std::move(*server)};
}

// Runs a function in another task.
template<typename F>
idfxx::task run_in_background(F f) {
    auto task = idfxx::task::make({.name = "background"}, [f = std::move(f)](idfxx::task::self&) {
        f();
    });
    TEST_ASSERT_TRUE(task.has_value());
    return std::move(*task);
}

template<typename Receiver>
bool is_eof(Receiver& receiver) {
    std::array<std::byte, 8> buf{};
    auto r = receiver.try_recv(buf);
    return r.has_value() && r->empty();
}

template<typename Receiver>
void expect_eof(Receiver& receiver) {
    TEST_ASSERT_TRUE(is_eof(receiver));
}

template<typename Receiver>
void expect_data(Receiver& receiver, std::string_view data) {
    std::array<std::byte, 16> buf{};
    auto r = receiver.try_recv(buf);
    TEST_ASSERT_TRUE(r.has_value());
    TEST_ASSERT_EQUAL_size_t(data.size(), r->size());
    TEST_ASSERT_EQUAL_MEMORY(data.data(), r->data(), data.size());
}

// Fills the receive queue of the peer. Each send takes one place in the queue.
void send_to_fill_receive_queue(stream_socket& sender) {
    sender.set_no_delay(true);
    for (int i = 0; i < CONFIG_LWIP_TCP_RECVMBOX_SIZE; ++i) {
        TEST_ASSERT_TRUE(sender.try_send("x").has_value());
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void fill_receive_queue(stream_socket& receiver, stream_socket& sender) {
    send_to_fill_receive_queue(sender);
    TEST_ASSERT_TRUE(receiver.try_wait_readable(1s).has_value());
}

// Sends the last data and the FIN in one segment.
void send_last_data_and_fin(stream_socket& sender) {
    // While the interface is down, a send fails, but lwIP keeps the data and sends it later. The
    // shutdown adds the FIN to it.
    set_loopback_up(false);
    const auto sent = sender.try_send("y");
    const auto shut = sender.try_shutdown(direction::send);
    set_loopback_up(true);
    TEST_ASSERT_FALSE(sent.has_value());
    TEST_ASSERT_TRUE(shut.has_value());
}

// Receives until the stream ends. Returns the size of the data, and the error if the end is not
// normal.
template<typename Receiver>
std::pair<size_t, std::error_code> recv_all(Receiver& receiver, size_t max_read = 512) {
    std::vector<std::byte> buf(max_read);
    size_t total = 0;
    while (true) {
        auto r = receiver.try_recv(buf);
        if (!r) {
            return {total, r.error()};
        }
        if (r->empty()) {
            return {total, {}};
        }
        total += r->size();
    }
}

} // namespace

TEST_CASE("tcp half-close: the peer closes last", "[net]") {
    auto [client, server] = make_connection();
    TEST_ASSERT_TRUE(client.try_shutdown(direction::send).has_value());
    expect_eof(server);
    // The connection is still open in the other direction.
    TEST_ASSERT_TRUE(client.try_peer_endpoint().has_value());
    TEST_ASSERT_TRUE(server.try_send("first").has_value());
    expect_data(client, "first");
    TEST_ASSERT_TRUE(server.try_send("second").has_value());
    server.close();

    TEST_ASSERT_TRUE(is_released(conn_of(client)));
    free_time_wait();
    TEST_ASSERT_FALSE(client.try_peer_endpoint().has_value());
    TEST_ASSERT_FALSE(client.local_endpoint().has_value());
    // The normal end of a connection is not an error, and does not hide the data or the end.
    TEST_ASSERT_FALSE(static_cast<bool>(client.get_last_error()));
    TEST_ASSERT_TRUE(client.try_wait_readable(1s).has_value());
    expect_data(client, "second");
    TEST_ASSERT_FALSE(static_cast<bool>(client.get_last_error()));
    expect_eof(client);
    TEST_ASSERT_TRUE(client.try_shutdown(direction::send).has_value());
    TEST_ASSERT_TRUE(client.try_shutdown().has_value());
    client.close();
}

TEST_CASE("tcp half-close: the peer closes first", "[net]") {
    auto [client, server] = make_connection();
    TEST_ASSERT_TRUE(server.try_send("data").has_value());
    TEST_ASSERT_TRUE(server.try_shutdown(direction::send).has_value());
    vTaskDelay(pdMS_TO_TICKS(100));

    // The end of the stream is read before the peer acknowledges the FIN.
    set_loopback_up(false);
    const auto shut = client.try_shutdown(direction::send);
    const bool released = conn_of(client)->pcb.tcp == nullptr;
    set_loopback_up(true);
    TEST_ASSERT_TRUE(shut.has_value());
    TEST_ASSERT_TRUE(released);
    expect_data(client, "data");
    expect_eof(client);
    // lwIP still completes the connection: the peer receives the FIN.
    expect_eof(server);
    TEST_ASSERT_TRUE(client.try_shutdown(direction::receive).has_value());
}

TEST_CASE("tcp half-close: a blocked receive in another task gets the end of the stream", "[net]") {
    auto [client, server] = make_connection();
    std::atomic<bool> eof = false;
    auto reader = run_in_background([&] { eof = is_eof(client); });
    TEST_ASSERT_FALSE(reader.try_join(50ms).has_value());
    TEST_ASSERT_TRUE(client.try_shutdown(direction::send).has_value());
    server.close();
    TEST_ASSERT_TRUE(reader.try_join(5s).has_value());
    TEST_ASSERT_TRUE(eof);
    free_time_wait();
}

TEST_CASE("tcp half-close: data that does not fit in the receive queue is an error", "[net]") {
    auto [client, server] = make_connection();
    TEST_ASSERT_TRUE(client.try_shutdown(direction::send).has_value());
    fill_receive_queue(client, server);
    send_last_data_and_fin(server);
    TEST_ASSERT_TRUE(is_released(conn_of(client)));

    auto [total, end] = recv_all(client, 1);
    TEST_ASSERT_EQUAL_size_t(CONFIG_LWIP_TCP_RECVMBOX_SIZE, total);
    TEST_ASSERT_TRUE(static_cast<bool>(end));
}

TEST_CASE("tcp half-close: the peer closes while data waits for the receive queue", "[net]") {
    for (bool space : {false, true}) {
        auto [client, server] = make_connection();
        fill_receive_queue(client, server);
        send_last_data_and_fin(server);
        TEST_ASSERT_TRUE(wait_for_pcb(conn_of(client), [](const tcp_pcb* pcb) {
            return pcb != nullptr && pcb->state == CLOSE_WAIT && pcb->refused_data != nullptr;
        }));
        // While the interface is down, the peer does not acknowledge the FIN of the client. lwIP
        // keeps the data until then, so the client can still make space for it.
        size_t total = 0;
        set_loopback_up(!space);
        const auto shut = client.try_shutdown(direction::send);
        if (space) {
            std::array<std::byte, 1> buf{};
            total = client.try_recv(buf).transform([](auto r) { return r.size(); }).value_or(0);
        }
        const bool released = is_released(conn_of(client));
        set_loopback_up(true);
        TEST_ASSERT_TRUE(shut.has_value());
        TEST_ASSERT_TRUE(released);
        // The peer gets the end of the stream, also if the client does not receive.
        expect_eof(server);

        // With a larger buffer, the receive of the last byte already uses up a pending error.
        auto [rest, end] = recv_all(client, 1);
        total += rest;
        TEST_ASSERT_EQUAL_size_t(CONFIG_LWIP_TCP_RECVMBOX_SIZE + (space ? 1 : 0), total);
        TEST_ASSERT_EQUAL(!space, static_cast<bool>(end));
    }
}

TEST_CASE("tcp half-close: the peer closes before it acknowledges the end", "[net]") {
    auto [client, server] = make_connection();
    // The receive window of the server is full, so the FIN of the client waits behind the data.
    const std::vector<std::byte> data(
        CONFIG_LWIP_TCP_WND_DEFAULT + CONFIG_LWIP_TCP_SND_BUF_DEFAULT / 2
    );
    TEST_ASSERT_TRUE(client.try_send_all(data).has_value());
    TEST_ASSERT_TRUE(client.try_shutdown(direction::send).has_value());
    fill_receive_queue(client, server);
    send_last_data_and_fin(server);
    TEST_ASSERT_TRUE(is_released(conn_of(client)));

    auto [total, end] = recv_all(client, 1);
    TEST_ASSERT_EQUAL_size_t(CONFIG_LWIP_TCP_RECVMBOX_SIZE, total);
    TEST_ASSERT_TRUE(static_cast<bool>(end));
    // The server still receives everything.
    auto [received, server_end] = recv_all(server);
    TEST_ASSERT_EQUAL_size_t(data.size(), received);
    TEST_ASSERT_FALSE(static_cast<bool>(server_end));
}

TEST_CASE("tcp half-close: the peer closes during the shutdown", "[net]") {
    for (bool full : {false, true}) {
        auto [client, server] = make_connection();
        if (full) {
            fill_receive_queue(client, server);
        }
        struct context {
            ::netconn* conn;
            bool send_data;
        } ctx{const_cast<::netconn*>(conn_of(server)), full};
        // The callback blocks the lwIP task until the shutdown below waits for it. Then the peer
        // closes. As a result, the FIN arrives after the first step of the shutdown and before the
        // next.
        const err_t rc = tcpip_callback(
            [](void* arg) {
                vTaskDelay(pdMS_TO_TICKS(100));
                auto* c = static_cast<context*>(arg);
                tcp_pcb* pcb = c->conn->pcb.tcp;
                c->conn->pcb.tcp = nullptr;
                tcp_arg(pcb, nullptr);
                tcp_recv(pcb, nullptr);
                tcp_sent(pcb, nullptr);
                tcp_poll(pcb, nullptr, 0);
                tcp_err(pcb, nullptr);
                if (c->send_data) {
                    tcp_write(pcb, "y", 1, TCP_WRITE_FLAG_COPY);
                }
                tcp_close(pcb);
                // Runs after the client has received the FIN. The peer cannot acknowledge the FIN
                // of the client then, so only the shutdown itself can release the control block.
                tcpip_try_callback([](void*) { set_loopback_up_in_tcpip_task(false); }, nullptr);
            },
            &ctx
        );
        TEST_ASSERT_EQUAL(ERR_OK, rc);
        const auto shut = client.try_shutdown(direction::send);
        const bool released = conn_of(client)->pcb.tcp == nullptr;
        auto [total, end] = recv_all(client);
        set_loopback_up(true);
        TEST_ASSERT_TRUE(shut.has_value());
        // With a full queue, lwIP delivers the last data after the client has made space for it.
        TEST_ASSERT_EQUAL(!full, released);
        TEST_ASSERT_TRUE(is_released(conn_of(client)));
        TEST_ASSERT_FALSE(client.local_endpoint().has_value());
        TEST_ASSERT_EQUAL_size_t(full ? CONFIG_LWIP_TCP_RECVMBOX_SIZE + 1 : 0, total);
        TEST_ASSERT_FALSE(static_cast<bool>(end));
        TEST_ASSERT_TRUE(client.try_shutdown().has_value());
    }
}

TEST_CASE("tcp half-close: a send after the end does not hide the data or the end", "[net]") {
    auto [client, server] = make_connection();
    TEST_ASSERT_TRUE(client.try_shutdown(direction::send).has_value());
    TEST_ASSERT_TRUE(client.try_send("x").error() == errc::not_connected);
    TEST_ASSERT_TRUE(server.try_send("data").has_value());
    server.close();
    TEST_ASSERT_TRUE(is_released(conn_of(client)));
    TEST_ASSERT_TRUE(client.try_send("x").error() == errc::not_connected);
    expect_data(client, "data");
    // A send through lwIP clears the state that marks the end, for example in another task during
    // the shutdown.
    TEST_ASSERT_EQUAL(-1, lwip_send(client.idf_handle(), "x", 1, 0));
    expect_eof(client);
}

TEST_CASE("tcp half-close: a shutdown ends a blocked send in another task", "[net]") {
    for (bool peer_first : {false, true}) {
        auto [client, server] = make_connection();
        // More than the send buffer and the receive window can hold
        const std::vector<std::byte> data(
            3 * (CONFIG_LWIP_TCP_SND_BUF_DEFAULT + CONFIG_LWIP_TCP_WND_DEFAULT)
        );
        if (peer_first) {
            TEST_ASSERT_TRUE(server.try_shutdown(direction::send).has_value());
        }
        std::atomic<bool> failed = false;
        auto sender = run_in_background([&] { failed = !client.try_send_all(data).has_value(); });
        TEST_ASSERT_FALSE(sender.try_join(200ms).has_value());
        TEST_ASSERT_TRUE(client.try_shutdown(direction::send).has_value());
        TEST_ASSERT_TRUE(sender.try_join(5s).has_value());
        TEST_ASSERT_TRUE(failed);

        // The peer still receives the data that was accepted before, and then the end.
        auto [total, end] = recv_all(server);
        TEST_ASSERT_GREATER_THAN(0, total);
        TEST_ASSERT_FALSE(static_cast<bool>(end));
        server.close();
        TEST_ASSERT_TRUE(is_released(conn_of(client)));
        expect_eof(client);
    }
}

TEST_CASE("tcp half-close: the receive queue has no space for the end of the stream", "[net]") {
    for (int i = 0; i < 4; ++i) {
        const bool acknowledged = (i & 1) != 0;
        const direction dir = (i & 2) != 0 ? direction::receive : direction::send;
        auto [client, server] = make_connection();
        fill_receive_queue(client, server);
        TEST_ASSERT_TRUE(server.try_shutdown(direction::send).has_value());
        vTaskDelay(pdMS_TO_TICKS(20));
        // ESP-IDF now shuts down the send side of the client itself. While the interface is down,
        // the server does not receive the FIN and the client stays in LAST_ACK.
        set_loopback_up(acknowledged);
        const bool reached = wait_for_pcb(conn_of(client), [&](const tcp_pcb* pcb) {
            return acknowledged ? pcb == nullptr : pcb != nullptr && pcb->state == LAST_ACK;
        });
        const auto shut = client.try_shutdown(dir);
        const bool released = conn_of(client)->pcb.tcp == nullptr;
        set_loopback_up(true);
        TEST_ASSERT_TRUE(reached);
        TEST_ASSERT_TRUE(shut.has_value());
        TEST_ASSERT_TRUE(released);
        auto [total, end] = recv_all(client);
        TEST_ASSERT_EQUAL_size_t(dir == direction::send ? CONFIG_LWIP_TCP_RECVMBOX_SIZE : 0, total);
        TEST_ASSERT_FALSE(static_cast<bool>(end));
        TEST_ASSERT_TRUE(client.try_shutdown().has_value());
    }
}

TEST_CASE("tcp half-close: a shutdown of the receive side discards the data", "[net]") {
    for (bool ended : {false, true}) {
        for (bool both : {false, true}) {
            auto [client, server] = make_connection();
            TEST_ASSERT_TRUE(server.try_send("data").has_value());
            if (ended) {
                TEST_ASSERT_TRUE(client.try_shutdown(direction::send).has_value());
                server.close();
                TEST_ASSERT_TRUE(is_released(conn_of(client)));
            }
            TEST_ASSERT_TRUE(client.try_wait_readable(1s).has_value());
            const auto shut =
                both ? client.try_shutdown() : client.try_shutdown(direction::receive);
            TEST_ASSERT_TRUE(shut.has_value());
            expect_eof(client);
            expect_eof(client);
        }
    }
}

TEST_CASE("tcp half-close: the socket stays readable after the end of the stream", "[net]") {
    for (bool peer_first : {false, true}) {
        auto [client, server] = make_connection();
        if (peer_first) {
            TEST_ASSERT_TRUE(server.try_shutdown(direction::send).has_value());
            TEST_ASSERT_TRUE(client.try_wait_readable(1s).has_value());
        }
        TEST_ASSERT_TRUE(client.try_shutdown(direction::send).has_value());
        server.close();
        for (int i = 0; i < 4; ++i) {
            TEST_ASSERT_TRUE(client.try_wait_readable(1s).has_value());
            expect_eof(client);
        }
    }
}

TEST_CASE("tcp half-close: the peer closes while the receive queue is full", "[net]") {
    for (bool send : {false, true}) {
        auto [client, server] = make_connection();
        fill_receive_queue(client, server);
        TEST_ASSERT_TRUE(server.try_shutdown(direction::send).has_value());
        TEST_ASSERT_TRUE(is_released(conn_of(client)));
        if (send) {
            // This clears the state that marks the end in lwIP.
            TEST_ASSERT_FALSE(client.try_send("x").has_value());
        }
        auto [total, end] = recv_all(client);
        TEST_ASSERT_EQUAL_size_t(CONFIG_LWIP_TCP_RECVMBOX_SIZE, total);
        TEST_ASSERT_FALSE(static_cast<bool>(end));
        TEST_ASSERT_TRUE(client.try_shutdown().has_value());
    }
}

TEST_CASE("tcp half-close: a shutdown ends a blocked receive with the end of the stream", "[net]") {
    // Runs the shutdown while a receive is blocked in another task.
    const auto check = [](auto& receiver, auto shutdown) {
        std::atomic<bool> eof = false;
        auto reader = run_in_background([&] { eof = is_eof(receiver); });
        TEST_ASSERT_FALSE(reader.try_join(50ms).has_value());
        TEST_ASSERT_TRUE(shutdown(receiver).has_value());
        TEST_ASSERT_TRUE(reader.try_join(5s).has_value());
        TEST_ASSERT_TRUE(eof);
    };
    const auto check_shutdowns = [&]<typename Client>(std::type_identity<Client>) {
        for (bool send_first : {false, true}) {
            auto [client, server] = make_connection<Client>();
            if (send_first) {
                TEST_ASSERT_TRUE(client.try_shutdown(direction::send).has_value());
            }
            check(client, [](auto& c) { return c.try_shutdown(direction::receive); });
        }
        auto [client, server] = make_connection<Client>();
        check(client, [](auto& c) { return c.try_shutdown(); });
    };
    check_shutdowns(std::type_identity<stream_socket>{});
    check_shutdowns(std::type_identity<netconn::stream_channel>{});

    auto [channel, server] = make_connection<netconn::stream_channel>();
    check(channel, [](auto& c) { return c.try_close(); });
}

TEST_CASE("tcp half-close: a close or a shutdown after a shutdown succeeds", "[net]") {
    const auto check = [](auto& client) {
        TEST_ASSERT_TRUE(client.try_shutdown().has_value());
        TEST_ASSERT_TRUE(client.try_shutdown().has_value());
        TEST_ASSERT_TRUE(client.try_shutdown(direction::send).has_value());
        TEST_ASSERT_TRUE(client.try_shutdown(direction::receive).has_value());
    };
    auto [client, server] = make_connection();
    check(client);

    auto [channel, channel_server] = make_connection<netconn::stream_channel>();
    check(channel);
    TEST_ASSERT_TRUE(channel.try_close().has_value());
    TEST_ASSERT_TRUE(channel.try_close().has_value());
}

TEST_CASE("tcp half-close: sends succeed after a shutdown of the receive side", "[net]") {
    // The receive queue has no space for the end of the stream. ESP-IDF shuts down the send side
    // from a timer that runs every 250 ms. Try again if that happens before the shutdown below.
    bool open = false;
    for (int i = 0; i < 10 && !open; ++i) {
        auto [client, server] = make_connection();
        fill_receive_queue(client, server);
        TEST_ASSERT_TRUE(server.try_shutdown(direction::send).has_value());
        vTaskDelay(pdMS_TO_TICKS(10));
        TEST_ASSERT_TRUE(client.try_shutdown(direction::receive).has_value());
        vTaskDelay(pdMS_TO_TICKS(500));
        in_tcpip_task([&, conn = conn_of(client)] {
            open = conn->pcb.tcp != nullptr && conn->pcb.tcp->state == CLOSE_WAIT;
        });
        if (open) {
            TEST_ASSERT_TRUE(client.try_send("data").has_value());
            expect_data(server, "data");
            expect_eof(client);
        }
        TEST_ASSERT_TRUE(client.try_shutdown().has_value());
    }
    TEST_ASSERT_TRUE(open);
}

TEST_CASE("tcp half-close: a shutdown ends a blocked receive while a send is blocked", "[net]") {
    auto [client, server] = make_connection();
    const std::vector<std::byte> data(
        3 * (CONFIG_LWIP_TCP_SND_BUF_DEFAULT + CONFIG_LWIP_TCP_WND_DEFAULT)
    );
    auto sender = run_in_background([&] { std::ignore = client.try_send_all(data); });
    std::atomic<bool> eof = false;
    auto reader = run_in_background([&] { eof = is_eof(client); });
    TEST_ASSERT_FALSE(sender.try_join(200ms).has_value());
    TEST_ASSERT_FALSE(reader.try_join(0ms).has_value());
    TEST_ASSERT_TRUE(client.try_shutdown(direction::receive).has_value());
    const bool receive_ended = reader.try_join(2s).has_value();
    // The send continues when the server receives the data.
    std::array<std::byte, 512> buf{};
    size_t received = 0;
    while (received < data.size()) {
        auto r = server.try_recv(buf);
        TEST_ASSERT_TRUE(r.has_value());
        received += r->size();
    }
    TEST_ASSERT_TRUE(sender.try_join(5s).has_value());
    TEST_ASSERT_TRUE(receive_ended);
    TEST_ASSERT_TRUE(eof);
}

TEST_CASE("tcp half-close: moving and destroying a socket after the end", "[net]") {
    for (int i = 0; i < 2; ++i) {
        auto [client, server] = make_connection();
        TEST_ASSERT_TRUE(client.try_shutdown(direction::send).has_value());
        server.close();
        TEST_ASSERT_TRUE(is_released(conn_of(client)));
        free_time_wait();
        stream_socket moved = std::move(client);
        if (i == 0) {
            moved = std::move(server);
            TEST_ASSERT_FALSE(moved.is_open());
        }
    }
}

TEST_CASE("tcp half-close: netconn channel", "[net]") {
    for (bool peer_first : {false, true}) {
        auto [channel, server] = make_connection<netconn::stream_channel>();
        TEST_ASSERT_TRUE(server.try_send("data").has_value());
        if (peer_first) {
            TEST_ASSERT_TRUE(server.try_shutdown(direction::send).has_value());
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        TEST_ASSERT_TRUE(channel.try_shutdown(direction::send).has_value());
        expect_eof(server);
        server.close();
        TEST_ASSERT_TRUE(is_released(channel.idf_handle()));
        free_time_wait();

        // A send clears the state that marks the end in lwIP.
        TEST_ASSERT_FALSE(channel.try_send("x").has_value());
        expect_data(channel, "data");
        expect_eof(channel);
        TEST_ASSERT_TRUE(channel.try_shutdown(direction::send).has_value());
        TEST_ASSERT_TRUE(channel.try_close().has_value());
    }
}

TEST_CASE("tcp half-close: a shutdown or a close of a netconn channel discards the data", "[net]") {
    for (int i = 0; i < 3; ++i) {
        auto [channel, server] = make_connection<netconn::stream_channel>();
        TEST_ASSERT_TRUE(server.try_send("data").has_value());
        TEST_ASSERT_TRUE(channel.try_shutdown(direction::send).has_value());
        server.close();
        TEST_ASSERT_TRUE(is_released(channel.idf_handle()));

        const auto shut = i == 0 ? channel.try_shutdown(direction::receive)
            : i == 1             ? channel.try_shutdown()
                                 : channel.try_close();
        TEST_ASSERT_TRUE(shut.has_value());
        expect_eof(channel);
    }
}

TEST_CASE("tcp half-close: the peer closes while the queue of a netconn channel is full", "[net]") {
    for (bool send : {false, true}) {
        auto [channel, server] = make_connection<netconn::stream_channel>();
        send_to_fill_receive_queue(server);
        TEST_ASSERT_TRUE(server.try_shutdown(direction::send).has_value());
        TEST_ASSERT_TRUE(is_released(channel.idf_handle()));
        if (send) {
            TEST_ASSERT_FALSE(channel.try_send("x").has_value());
            auto [total, end] = recv_all(channel);
            TEST_ASSERT_EQUAL_size_t(CONFIG_LWIP_TCP_RECVMBOX_SIZE, total);
            TEST_ASSERT_FALSE(static_cast<bool>(end));
        }
        TEST_ASSERT_TRUE(channel.try_close().has_value());
    }
}

#if LWIP_SO_LINGER
TEST_CASE("tcp linger: a non-blocking socket closes at once and still sends the data", "[net]") {
    // Closes the socket, or first shuts down both sides in one of three ways.
    for (int variant = 0; variant < 4; ++variant) {
        auto [client, server] = make_connection();
        const int fd = client.idf_handle();
        const ::linger on{.l_onoff = 1, .l_linger = 5};
        TEST_ASSERT_EQUAL(0, lwip_setsockopt(fd, SOL_SOCKET, SO_LINGER, &on, sizeof(on)));
        client.set_non_blocking(true);

        // The receive window of the server is full, so the last data is not acknowledged.
        const std::vector<std::byte> data(
            CONFIG_LWIP_TCP_WND_DEFAULT + CONFIG_LWIP_TCP_SND_BUF_DEFAULT / 2
        );
        size_t sent = 0;
        for (int i = 0; i < 200 && sent < data.size(); ++i) {
            sent += client.try_send(idfxx::byte_view(data).subspan(sent)).value_or(0);
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        TEST_ASSERT_EQUAL_size_t(data.size(), sent);

        if (variant == 1) {
            TEST_ASSERT_TRUE(client.try_shutdown().has_value());
        } else if (variant == 2) {
            TEST_ASSERT_TRUE(client.try_shutdown(direction::send).has_value());
            TEST_ASSERT_TRUE(client.try_shutdown(direction::receive).has_value());
        } else if (variant == 3) {
            TEST_ASSERT_TRUE(client.try_shutdown(direction::receive).has_value());
            TEST_ASSERT_TRUE(client.try_shutdown(direction::send).has_value());
        }
        if (variant != 0) {
            TEST_ASSERT_NULL(conn_of(client)->pcb.tcp);
        }
        client.close();
        TEST_ASSERT_NULL(lwip_socket_dbg_get_socket(fd)->conn);

        auto [received, end] = recv_all(server);
        TEST_ASSERT_EQUAL_size_t(data.size(), received);
        TEST_ASSERT_FALSE(static_cast<bool>(end));
    }
}

TEST_CASE("tcp linger: a linger time of 0 resets the connection of a non-blocking socket", "[net]") {
    auto [client, server] = make_connection();
    const ::linger on{.l_onoff = 1, .l_linger = 0};
    TEST_ASSERT_EQUAL(
        0, lwip_setsockopt(client.idf_handle(), SOL_SOCKET, SO_LINGER, &on, sizeof(on))
    );
    client.set_non_blocking(true);
    // While the interface is down, the data is not acknowledged.
    set_loopback_up(false);
    std::ignore = client.try_send("x");
    set_loopback_up(true);
    client.close();
    auto [received, end] = recv_all(server, 1);
    TEST_ASSERT_TRUE(static_cast<bool>(end));
}

TEST_CASE("tcp linger: a shutdown of one side keeps the linger time", "[net]") {
    for (direction dir : {direction::send, direction::receive}) {
        auto [client, server] = make_connection();
        ::linger value{.l_onoff = 1, .l_linger = 5};
        socklen_t len = sizeof(value);
        const int fd = client.idf_handle();
        TEST_ASSERT_EQUAL(0, lwip_setsockopt(fd, SOL_SOCKET, SO_LINGER, &value, len));
        client.set_non_blocking(true);
        TEST_ASSERT_TRUE(client.try_shutdown(dir).has_value());
        value = {};
        TEST_ASSERT_EQUAL(0, lwip_getsockopt(fd, SOL_SOCKET, SO_LINGER, &value, &len));
        TEST_ASSERT_EQUAL(5, value.l_linger);
    }
}
#endif
