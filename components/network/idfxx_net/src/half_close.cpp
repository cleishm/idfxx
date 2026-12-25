// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include "detail/half_close.hpp"

#include <lwip/api.h>
#include <lwip/priv/tcp_priv.h>
#include <lwip/priv/tcpip_priv.h>
#include <lwip/sockets.h>
#include <lwip/sys.h>

// The header does not declare its functions as C functions.
extern "C" {
#include <lwip/priv/sockets_priv.h>
}

namespace idfxx::net::detail {

namespace {

struct netconn_call {
    ::tcpip_api_call_data base; // must be first: lwIP passes a pointer to it
    ::netconn* conn;
    int fd;
};

// Marks a netconn whose connection ended normally. lwIP uses this flag only for UDP netconns, as
// NETCONN_FLAG_PKTINFO.
constexpr u8_t ended_normally_flag = 0x40;

// lwIP's callbacks for a netconn. Only used in the lwIP task.
tcp_recv_fn netconn_recv_callback = nullptr;
tcp_err_fn netconn_err_callback = nullptr;

// Holds lwIP's lock for sockets and netconns. While it is held, the netconn of a socket is not
// freed: lwIP first removes the netconn from the socket, and takes the lock for that.
class lock {
public:
    lock() noexcept
        : _level(sys_arch_protect()) {}
    ~lock() { sys_arch_unprotect(_level); }

    lock(const lock&) = delete;
    lock& operator=(const lock&) = delete;

private:
    sys_prot_t _level;
};

// Returns the netconn of a TCP socket, or nullptr. The caller holds the lock.
[[nodiscard]] ::netconn* tcp_netconn(int fd) noexcept {
    const auto* sock = lwip_socket_dbg_get_socket(fd);
    ::netconn* conn = sock != nullptr ? sock->conn : nullptr;
    return conn != nullptr && NETCONNTYPE_GROUP(conn->type) == NETCONN_TCP ? conn : nullptr;
}

// Returns whether the connection of a netconn ended normally. The caller holds the lock. If ESP-IDF
// shuts down the send side itself, only the pending error shows the normal end. The next receive
// can clear that error, so the netconn is marked here.
[[nodiscard]] bool check_ended_normally(::netconn* conn) noexcept {
    if (conn->pcb.tcp == nullptr && conn->pending_err == ERR_CLSD) {
        conn->flags |= ended_normally_flag;
    }
    return (conn->flags & ended_normally_flag) != 0;
}

// Separates the control block from its netconn. lwIP completes the connection and then frees the
// control block. For the netconn, the connection ends now.
void release(::tcp_pcb* pcb, err_t reason) noexcept {
    auto* conn = static_cast<::netconn*>(pcb->callback_arg);
    tcp_arg(pcb, nullptr);
    tcp_recv(pcb, nullptr);
    tcp_sent(pcb, nullptr);
    tcp_poll(pcb, nullptr, 0);
    tcp_err(pcb, nullptr);
    if (reason == ERR_CLSD) {
        lock guard;
        conn->flags |= ended_normally_flag;
    }
    netconn_err_callback(conn, reason);
    // The read of the end of the stream uses up one receive event. This one keeps the socket
    // readable after it.
    API_EVENT(conn, NETCONN_EVT_RCVPLUS, 0);
}

// Replaces lwIP's receive callback when the send side is shut down.
err_t on_recv(void* arg, ::tcp_pcb* pcb, ::pbuf* p, err_t err) noexcept {
    if (p == nullptr) {
        // The peer has closed too, and the netconn has all the data. If the shutdown of the send
        // side is still in progress, complete it now. Otherwise, tcp_shutdown() has no effect.
        tcp_shutdown(pcb, 0, 1);
        release(pcb, ERR_CLSD);
        return ERR_OK;
    }
    const err_t rc = netconn_recv_callback(arg, pcb, p, err);
    if (rc != ERR_OK && (pcb->state == CLOSING || pcb->state == TIME_WAIT)) {
        // The netconn has no space for the last data. In TIME_WAIT, lwIP does not offer refused
        // data again, and it does not report the change from CLOSING to TIME_WAIT. Report an error
        // and not a normal end.
        pbuf_free(p);
        release(pcb, ERR_ABRT);
        return ERR_OK;
    }
    return rc;
}

// Replaces lwIP's error callback when the send side is shut down.
void on_err(void* arg, err_t err) noexcept {
    // on_recv() releases the control block at a normal end. lwIP reports ERR_CLSD here only if the
    // peer acknowledges the FIN while refused data still waits. lwIP then drops the data. Report an
    // error and not a normal end.
    netconn_err_callback(arg, err == ERR_CLSD ? static_cast<err_t>(ERR_ABRT) : err);
}

// Returns the control block of the connection if it uses lwIP's callbacks for a netconn or the ones
// above, or nullptr.
[[nodiscard]] ::tcp_pcb* find_pcb(netconn_call& call) noexcept {
    lock guard;
    if (call.conn == nullptr) {
        call.conn = tcp_netconn(call.fd);
    }
    ::netconn* conn = call.conn;
    if (conn == nullptr) {
        return nullptr;
    }
    ::tcp_pcb* pcb = conn->pcb.tcp;
    if (pcb == nullptr) {
        return nullptr;
    }
    // The netconn stays valid after the lock is released. Before lwIP frees a netconn that has a
    // control block, it closes the connection in the lwIP task.
    if (pcb->state != ESTABLISHED && pcb->state != FIN_WAIT_1 && pcb->state != FIN_WAIT_2 &&
        pcb->state != CLOSE_WAIT && pcb->state != LAST_ACK) {
        return nullptr;
    }
    // lwIP removes its callbacks when SO_LINGER makes a close fail.
    return pcb->callback_arg == conn && pcb->errf != nullptr && pcb->recv != nullptr ? pcb
                                                                                     : nullptr;
}

void install_callbacks(::tcp_pcb* pcb) noexcept {
    if (pcb->recv != on_recv) {
        netconn_recv_callback = pcb->recv;
        netconn_err_callback = pcb->errf;
        tcp_recv(pcb, on_recv);
        tcp_err(pcb, on_err);
    }
}

// Runs in the lwIP task (or with the lwIP core lock).
err_t prepare_shutdown_send(::tcpip_api_call_data* data) noexcept {
    auto* call = reinterpret_cast<netconn_call*>(data);
    ::tcp_pcb* pcb = find_pcb(*call);
    if (pcb == nullptr || pcb->state == FIN_WAIT_1 || pcb->state == FIN_WAIT_2 ||
        (pcb->flags & TF_RXCLOSED) != 0) {
        // Not connected, or the send side is shut down already, or lwIP closes both sides now and
        // releases the control block.
        return ERR_OK;
    }
    install_callbacks(pcb);
    if (pcb->state != ESTABLISHED && pcb->refused_data == nullptr) {
        // The peer has closed already.
        on_recv(call->conn, pcb, nullptr, ERR_OK);
    }
    return ERR_OK;
}

// Runs in the lwIP task (or with the lwIP core lock).
err_t prepare_shutdown_recv(::tcpip_api_call_data* data) noexcept {
    auto* call = reinterpret_cast<netconn_call*>(data);
    ::tcp_pcb* pcb = find_pcb(*call);
    if (pcb == nullptr) {
        return ERR_OK;
    }
    if (pcb->state == LAST_ACK) {
        // The netconn has no space for the end of the stream, and ESP-IDF has shut down the send
        // side itself. Both sides have closed.
        install_callbacks(pcb);
        release(pcb, ERR_CLSD);
    } else if (pcb->recv != on_recv) {
        // End the stream for a receive that is blocked in another task. lwIP does not do that while
        // a send is in progress. Then remove the callback, as the shutdown of the receive side also
        // does. After that, ESP-IDF does not shut down the send side itself.
        pcb->recv(call->conn, pcb, nullptr, ERR_OK);
        tcp_recv(pcb, nullptr);
        if (pcb->state == CLOSE_WAIT) {
            tcp_clear_flags(pcb, TF_CLOSEPEND);
        }
    }
    return ERR_OK;
}

} // namespace

err_t shutdown_send(::netconn* conn) noexcept {
    netconn_call call{.base = {}, .conn = conn, .fd = -1};
    tcpip_api_call(prepare_shutdown_send, &call.base);
    return netconn_shutdown(conn, 0, 1);
}

int shutdown_send(int fd) noexcept {
    netconn_call call{.base = {}, .conn = nullptr, .fd = fd};
    tcpip_api_call(prepare_shutdown_send, &call.base);
    return lwip_shutdown(fd, SHUT_WR);
}

err_t shutdown_recv(::netconn* conn) noexcept {
    netconn_call call{.base = {}, .conn = conn, .fd = -1};
    tcpip_api_call(prepare_shutdown_recv, &call.base);
    return netconn_shutdown(conn, 1, 0);
}

int shutdown_recv(int fd) noexcept {
    netconn_call call{.base = {}, .conn = nullptr, .fd = fd};
    tcpip_api_call(prepare_shutdown_recv, &call.base);
    return lwip_shutdown(fd, SHUT_RD);
}

bool ended_normally(::netconn* conn) noexcept {
    lock guard;
    return check_ended_normally(conn);
}

bool ended_normally(int fd) noexcept {
    lock guard;
    ::netconn* conn = tcp_netconn(fd);
    return conn != nullptr && check_ended_normally(conn);
}

int take_last_error(int fd) noexcept {
    lock guard;
    const auto* sock = lwip_socket_dbg_get_socket(fd);
    ::netconn* conn = sock != nullptr ? sock->conn : nullptr;
    if (conn == nullptr || conn->pending_err == ERR_CLSD) {
        return 0;
    }
    const err_t err = conn->pending_err;
    conn->pending_err = ERR_OK;
    return err_to_errno(err);
}

} // namespace idfxx::net::detail
