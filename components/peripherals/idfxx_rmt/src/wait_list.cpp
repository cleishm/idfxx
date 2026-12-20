// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include "wait_list.hpp"

namespace idfxx::rmt::internal {

// Defined here, out of line, so that the function is not inline. An inline function with a
// section attribute keeps its literals in a separate section, which the linker can place in flash
// or out of the reach of the code.
bool IRAM_ATTR wait_list_base::notify_from_isr() {
    portENTER_CRITICAL_ISR(&_lock);
    node* n = _head;
    _head = nullptr;
    portEXIT_CRITICAL_ISR(&_lock);
    BaseType_t woken = pdFALSE;
    while (n) {
        node* next = n->next; // read before the give: the waiter can return right after it
        xSemaphoreGiveFromISR(n->sem, &woken);
        n = next;
    }
    return woken == pdTRUE;
}

} // namespace idfxx::rmt::internal
