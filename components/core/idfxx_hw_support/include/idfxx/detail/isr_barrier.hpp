// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#pragma once

/** @cond INTERNAL */
namespace idfxx::detail {

// Waits until every interrupt handler that was running on another core at the time of the call has
// returned. A busy task on another core does not delay it for longer than a tick, whatever the
// priority of that task. No handler runs on the core of the calling task while that task runs. As a
// result, with one core, the call does nothing.
//
// Handlers can start again on the other cores during the call. The caller must first make sure
// that a new handler does not use the state that the caller wants to change or free.
//
// Call it from a task that can block. Before the scheduler starts, it does nothing.
void isr_barrier();

} // namespace idfxx::detail
/** @endcond */
