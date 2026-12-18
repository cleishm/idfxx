// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

// Lets several tasks wait for a condition that an interrupt handler makes true.
//
// Each waiting task links a node into the list, with a binary semaphore in the node. The
// interrupt handler writes to the node. With InternalRam (CONFIG_RMT_TX_ISR_CACHE_SAFE for a TX
// channel, CONFIG_RMT_RX_ISR_CACHE_SAFE for an RX channel), the node is in internal RAM for the
// length of the wait, so that the handler never uses the waiting task's stack, which can be in
// PSRAM. Otherwise the node is on the waiting task's stack.
//
// notify() and notify_from_isr() unlink every node and give each semaphore once. A node is in the
// list exactly while it is linked. A woken task checks its condition again, and links its node
// again if the condition is still false.
//
// No wakeup is lost: a task links its node before it checks its condition, and the notifier
// changes the condition before it notifies. A notification that comes after the check finds the
// node in the list, and gives the semaphore that the task then takes.

#include "common.hpp"

#include <idfxx/sched>

#include <chrono>
#include <esp_attr.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <optional>

namespace idfxx::rmt::internal {

// The list itself, which does not depend on where the nodes are.
class wait_list_base {
public:
    // Wakes every waiting task. Call it from a task.
    void notify() {
        node* n = _detach();
        while (n) {
            node* next = n->next; // read before the give: the waiter can return right after it
            xSemaphoreGive(n->sem);
            n = next;
        }
    }

    // Wakes every waiting task. Call it from an interrupt handler. Returns true when a task with a
    // higher priority than the interrupted one was woken, as an RMT callback returns. It is in
    // IRAM, and not inline, so that its code and literals stay in IRAM (see wait_list.cpp).
    bool notify_from_isr();

protected:
    struct node : internal_ram {
        StaticSemaphore_t buf;
        SemaphoreHandle_t sem = nullptr;
        node* next = nullptr;
    };

    void _link(node& n) {
        portENTER_CRITICAL(&_lock);
        n.next = _head;
        _head = &n;
        portEXIT_CRITICAL(&_lock);
    }

    // Unlinks the node. If the node is not in the list, a notifier has unlinked it, and its give
    // is still to come or has come. This then takes that give: the node must not be freed before
    // the notifier is done with it, and the next wait must not see the give.
    void _unlink_or_wait(node& n) {
        bool found = false;
        portENTER_CRITICAL(&_lock);
        for (node** p = &_head; *p; p = &(*p)->next) {
            if (*p == &n) {
                *p = n.next;
                found = true;
                break;
            }
        }
        portEXIT_CRITICAL(&_lock);
        if (!found) {
            xSemaphoreTake(n.sem, portMAX_DELAY);
        }
    }

    node* _detach() {
        portENTER_CRITICAL(&_lock);
        node* n = _head;
        _head = nullptr;
        portEXIT_CRITICAL(&_lock);
        return n;
    }

    portMUX_TYPE _lock = portMUX_INITIALIZER_UNLOCKED;
    node* _head = nullptr;
};

template<bool InternalRam>
class wait_list : public wait_list_base {
public:
    // Waits until done() returns true or the timeout has passed. Without a timeout, waits without
    // a limit. The timeout follows idfxx::retry_for(): a zero or negative timeout checks done()
    // once more without waiting, a wait does not end before the timeout has passed, and a timeout
    // of portMAX_DELAY - 1 ticks or longer has no limit. Returns the last value of done().
    template<typename Done>
    bool wait(Done done, std::optional<std::chrono::milliseconds> timeout) {
        if (done()) {
            return true;
        }
        isr_object<node, InternalRam> storage;
        node& n = storage.get();
        n.sem = xSemaphoreCreateBinaryStatic(&n.buf);
        // Waits at most `ticks` ticks for a notification, and returns true when done() is true.
        const auto attempt = [&](TickType_t ticks) {
            _link(n);
            // Check again after linking, so that a notification between the last check and the
            // link is not lost.
            if (done()) {
                _unlink_or_wait(n);
                return true;
            }
            if (xSemaphoreTake(n.sem, ticks) != pdTRUE) {
                _unlink_or_wait(n);
            }
            return static_cast<bool>(done());
        };
        bool result = true;
        if (timeout) {
            result = idfxx::retry_for(*timeout, attempt);
        } else {
            while (!attempt(portMAX_DELAY)) {
            }
        }
        vSemaphoreDelete(n.sem);
        return result;
    }
};

} // namespace idfxx::rmt::internal
