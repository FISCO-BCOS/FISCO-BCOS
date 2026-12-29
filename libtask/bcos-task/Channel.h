/*
 *  Copyright (C) 2021 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */

#pragma once

#include "bcos-task/Task.h"
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace bcos::task
{
namespace detail
{
inline void resumeChannelNoThrow(std::coroutine_handle<> handle) noexcept
{
    if (!handle)
    {
        return;
    }
    try
    {
        detail::resumeDetached(handle);
    }
    catch (...)
    {
        detail::reclaimEscapedFrames();
    }
}
}  // namespace detail

// Bounded MPMC channel backed by a preallocated ring (zero container allocation per push/pop).
// Fast paths never suspend: await_suspend completes inline and returns false, so send()/recv() as
// non-coroutine factories allocate zero coroutine frames and zero per-wait records on the hot path.
// Only idle/full waiters allocate a shared WaitRecord and park.
//
// Invariants maintained under mutex:
//  - consumerWaiters non-empty implies ring is empty and producerWaiters is empty.
//  - producerWaiters non-empty implies its head does not currently fit in remaining space (or
//    low-watermark hysteresis is holding the burst threshold).
//  - A producer woken by space availability is enqueued into the ring BEFORE its resume is
//    dispatched, so co_await send() returning true means the item is already accepted.
//  - Wake batches use an intrusive shared_ptr chain (no heap allocation) and are dispatched outside
//    State::mutex, so allocation/move failure cannot strand already-unlinked Queued records.
//
// Wake lifetime protocol (shared WaitRecord, phase guarded by State::mutex):
//  - Parked: slot is linked in a wait list. Destroying the frame unlinks the slot and marks
//  Cancelled.
//  - Queued: slot was unlinked and a wake was handed to poster (or queued in a local WakeChain).
//    Destroying the frame while phase is still Queued marks Cancelled, so the queued wake no-ops.
//  - Resuming: a dispatcher claimed the wake under the mutex and is about to call (or is inside)
//    handle.resume(). Destroying the frame concurrently with an in-flight resume from ANOTHER
//    thread is outside the contract (same rule as task::Mutex / OneShot). A frame's own resumption
//    destroys its awaitable on the resuming stack and takes the lock-free/early-return path for
//    Resuming.
// Posted lambdas hold a WakeJob whose destructor calls resumeRecord idempotently: if an executor
// drops an unexecuted handler during teardown, the wake is still delivered once to a waiter that is
// still parked/queued; if the waiter already ran or was destroyed, phase != Queued makes it a
// no-op.
template <typename T>
class Channel
{
public:
    using Poster = std::function<void(std::function<void()>)>;
    using Ptr = std::shared_ptr<Channel>;

    struct Stats
    {
        std::size_t count = 0;
        std::size_t bytes = 0;  // ring queuedBytes only (excludes parked producers/handoffs)
        std::size_t producerWaiters = 0;
        std::uint64_t producerParks = 0;
        std::size_t consumerWaiters = 0;
        // Bytes held in parked producers' SendAwaitable slots (outside ring bytes above).
        std::size_t parkedBytes = 0;
    };

    // Per-sender cancellation for one channel's send(): cancel() aborts the currently parked send
    // (if any) without closing or cancelling the shared channel, and prevents any subsequent send
    // on this token from parking. Safe to trigger from any thread; exactly-once settled.
    struct SendCancelState;

    Channel(Poster consumerPoster, std::size_t maxCount, std::size_t maxBytes = 0,
        std::function<std::size_t(const T&)> sizeOf = nullptr)
      : m_state(std::make_shared<State>(
            std::move(consumerPoster), maxCount, maxBytes, std::move(sizeOf)))
    {}

    Channel(const Channel&) = delete;
    Channel(Channel&&) = delete;
    Channel& operator=(const Channel&) = delete;
    Channel& operator=(Channel&&) = delete;
    ~Channel() = default;

    // Non-blocking. On failure returns false and leaves value intact. Directly hands the item to a
    // parked consumer when one is waiting (into that consumer's own slot, bypassing the ring).
    bool push(T& value)
    {
        std::shared_ptr<WaitRecord> consumerWake;
        {
            std::lock_guard lock(m_state->mutex);
            if (m_state->closed)
            {
                return false;
            }
            if (m_state->consHead != nullptr)
            {
                auto* consumer = m_state->consHead;
                consumer->value->emplace(std::move(value));
                m_state->unlinkCons(*consumer);
                consumer->record->phase = WaitRecord::Phase::Queued;
                consumerWake = consumer->record;
            }
            else
            {
                auto bytes = m_state->measure(value);
                if (!m_state->hasSpaceFor(bytes) || m_state->prodCount != 0)
                {
                    return false;
                }
                m_state->slots[m_state->tail].emplace(std::move(value));
                m_state->recordEnqueue(bytes);
            }
        }
        if (consumerWake)
        {
            dispatchWake(consumerWake);
        }
        return true;
    }

    bool push(T&& value) { return push(value); }

    // Terminal close: drops queued items immediately, resets byte usage and wakes everyone now.
    void cancel(std::exception_ptr error = nullptr) noexcept { closeImpl(std::move(error)); }

    bool closed() const
    {
        std::lock_guard lock(m_state->mutex);
        return m_state->closed;
    }

    std::size_t size() const
    {
        std::lock_guard lock(m_state->mutex);
        return m_state->m_count;
    }

    Stats stats() const
    {
        std::lock_guard lock(m_state->mutex);
        return Stats{m_state->m_count, m_state->queuedBytes, m_state->prodCount, m_state->prodParks,
            m_state->consCount, m_state->parkedBytes};
    }

    auto recv() { return RecvAwaitable{m_state}; }
    auto send(
        T value, Poster producerPoster = {}, std::shared_ptr<SendCancelState> cancelState = nullptr)
    {
        return SendAwaitable{
            m_state, std::move(value), std::move(producerPoster), std::move(cancelState)};
    }

private:
    struct State;
    struct ProducerSlot;
    struct ConsumerSlot;

    struct WaitRecord
    {
        enum class Phase
        {
            Parked,
            Queued,
            Resuming,
            Cancelled,
        };

        WaitRecord(std::shared_ptr<State> _state, std::coroutine_handle<> _handle, Poster _poster,
            ProducerSlot* _prodSlot = nullptr)
          : state(std::move(_state)),
            handle(_handle),
            poster(std::move(_poster)),
            prodSlot(_prodSlot)
        {}

        std::shared_ptr<State> state;
        std::coroutine_handle<> handle{};
        Poster poster;
        Phase phase = Phase::Parked;  // guarded by state->mutex
        ProducerSlot* prodSlot =
            nullptr;  // non-null only while linked/parked; guarded by state->mutex
        // Next node in a local WakeChain. Owned solely by that chain once record is Queued.
        std::shared_ptr<WaitRecord> next;
    };

    // Allocation-free intrusive list of records whose wakes are about to be dispatched. Moving or
    // sharing shared_ptr never allocates, so collecting a batch after ring mutation is
    // non-throwing.
    struct WakeChain
    {
        void push(const std::shared_ptr<WaitRecord>& record) noexcept
        {
            if (!record)
            {
                return;
            }
            if (tail)
            {
                tail->next = record;
            }
            else
            {
                head = record;
            }
            tail = record;
        }

        std::shared_ptr<WaitRecord> pop() noexcept
        {
            auto current = std::move(head);
            if (!current)
            {
                tail.reset();
                return {};
            }
            head = std::move(current->next);
            if (!head)
            {
                tail.reset();
            }
            return current;
        }

        bool empty() const noexcept { return head == nullptr; }

    private:
        std::shared_ptr<WaitRecord> head;
        std::shared_ptr<WaitRecord> tail;
    };

    struct ProducerSlot
    {
        ProducerSlot* prev = nullptr;
        ProducerSlot* next = nullptr;
        bool linked = false;
        std::size_t bytes = 0;
        std::optional<T>* value = nullptr;
        bool* ok = nullptr;
        std::shared_ptr<WaitRecord> record;
    };

    struct ConsumerSlot
    {
        ConsumerSlot* prev = nullptr;
        ConsumerSlot* next = nullptr;
        bool linked = false;
        std::optional<T>* value = nullptr;
        std::exception_ptr* error = nullptr;
        std::shared_ptr<WaitRecord> record;
    };

    struct State
    {
        State(Poster consumerPoster, std::size_t maxCount, std::size_t maxBytes,
            std::function<std::size_t(const T&)> sizeOfFn)
          : poster(std::move(consumerPoster)),
            maxBytes(maxBytes),
            sizeOf(std::move(sizeOfFn)),
            slots(maxCount),
            slotBytes(maxCount, 0)
        {
            if (maxCount == 0)
            {
                throw std::invalid_argument("Channel maxCount must be greater than zero");
            }
        }

        std::size_t capacity() const { return slots.size(); }

        std::size_t measure(const T& value) const { return sizeOf ? sizeOf(value) : 1; }

        bool hasSpaceFor(std::size_t bytes) const
        {
            return m_count < capacity() && (maxBytes == 0 || queuedBytes + bytes <= maxBytes);
        }

        bool canEverFit(std::size_t bytes) const { return maxBytes == 0 || bytes <= maxBytes; }

        void recordEnqueue(std::size_t bytes)
        {
            slotBytes[tail] = bytes;
            queuedBytes += bytes;
            tail = (tail + 1) % capacity();
            ++m_count;
        }

        void popFrontInto(std::optional<T>& out)
        {
            // Construct into the receiver slot first: if T's move throws, ring and byte counters
            // still own the original item and remain consistent.
            out.emplace(std::move(*slots[head]));
            slots[head].reset();
            queuedBytes -= slotBytes[head];
            slotBytes[head] = 0;
            head = (head + 1) % capacity();
            --m_count;
        }

        void relinkProd(ProducerSlot& from, ProducerSlot& to)
        {
            to.prev = from.prev;
            to.next = from.next;
            to.linked = true;
            if (to.prev)
            {
                to.prev->next = &to;
            }
            else
            {
                prodHead = &to;
            }
            if (to.next)
            {
                to.next->prev = &to;
            }
            else
            {
                prodTail = &to;
            }
            from.linked = false;
            from.prev = nullptr;
            from.next = nullptr;
            if (to.record)
            {
                to.record->prodSlot = &to;
            }
        }

        void relinkCons(ConsumerSlot& from, ConsumerSlot& to)
        {
            to.prev = from.prev;
            to.next = from.next;
            to.linked = true;
            if (to.prev)
            {
                to.prev->next = &to;
            }
            else
            {
                consHead = &to;
            }
            if (to.next)
            {
                to.next->prev = &to;
            }
            else
            {
                consTail = &to;
            }
            from.linked = false;
            from.prev = nullptr;
            from.next = nullptr;
        }

        void linkProd(ProducerSlot& slot)
        {
            slot.prev = prodTail;
            slot.next = nullptr;
            slot.linked = true;
            if (prodTail)
            {
                prodTail->next = &slot;
            }
            else
            {
                prodHead = &slot;
            }
            prodTail = &slot;
            ++prodCount;
            parkedBytes += slot.bytes;
        }

        void unlinkProd(ProducerSlot& slot)
        {
            if (!slot.linked)
            {
                return;
            }
            if (slot.prev)
            {
                slot.prev->next = slot.next;
            }
            else
            {
                prodHead = slot.next;
            }
            if (slot.next)
            {
                slot.next->prev = slot.prev;
            }
            else
            {
                prodTail = slot.prev;
            }
            slot.prev = nullptr;
            slot.next = nullptr;
            slot.linked = false;
            --prodCount;
            parkedBytes -= slot.bytes;
            if (slot.record)
            {
                slot.record->prodSlot = nullptr;
            }
        }

        void linkCons(ConsumerSlot& slot)
        {
            slot.prev = consTail;
            slot.next = nullptr;
            slot.linked = true;
            if (consTail)
            {
                consTail->next = &slot;
            }
            else
            {
                consHead = &slot;
            }
            consTail = &slot;
            ++consCount;
        }

        void unlinkCons(ConsumerSlot& slot)
        {
            if (!slot.linked)
            {
                return;
            }
            if (slot.prev)
            {
                slot.prev->next = slot.next;
            }
            else
            {
                consHead = slot.next;
            }
            if (slot.next)
            {
                slot.next->prev = slot.prev;
            }
            else
            {
                consTail = slot.prev;
            }
            slot.prev = nullptr;
            slot.next = nullptr;
            slot.linked = false;
            --consCount;
        }

        // Move fitting parked producers' items into freed ring space before waking them. Strict
        // FIFO: stops at the first head that still does not fit. Low-watermark hysteresis: when
        // producers are parked, wait until at least capacity/8 slots are free before waking so a
        // woken producer refills in one burst instead of ping-ponging on every single pop. Since
        // capacity/8 < capacity, the threshold is always crossed before the ring drains empty.
        // noexcept once the mutex is held: WakeChain push never allocates, and a throwing T move
        // rejects only that producer (still linked until rejected) without losing earlier wakes.
        void fulfillProducersLocked(WakeChain& wakes) noexcept
        {
            if (prodHead == nullptr)
            {
                return;
            }
            std::size_t const wakeBatch = capacity() < 16 ? 1 : (capacity() / 8);
            if ((capacity() - m_count) < wakeBatch)
            {
                return;
            }
            while (prodHead && hasSpaceFor(prodHead->bytes))
            {
                auto* producer = prodHead;
                try
                {
                    slots[tail].emplace(std::move(producer->value->value()));
                }
                catch (...)
                {
                    producer->value->reset();
                    *producer->ok = false;
                    unlinkProd(*producer);
                    producer->record->phase = WaitRecord::Phase::Queued;
                    wakes.push(producer->record);
                    continue;
                }
                producer->value->reset();
                recordEnqueue(producer->bytes);
                *producer->ok = true;
                unlinkProd(*producer);
                producer->record->phase = WaitRecord::Phase::Queued;
                wakes.push(producer->record);
            }
        }

        Poster poster;
        std::size_t maxBytes;
        std::function<std::size_t(const T&)> sizeOf;
        std::vector<std::optional<T>> slots;
        std::vector<std::size_t> slotBytes;
        std::size_t head = 0;
        std::size_t tail = 0;
        std::size_t m_count = 0;
        std::size_t queuedBytes = 0;
        bool closed = false;
        std::exception_ptr closeError;

        ProducerSlot* prodHead = nullptr;
        ProducerSlot* prodTail = nullptr;
        std::size_t prodCount = 0;
        std::size_t parkedBytes = 0;
        ConsumerSlot* consHead = nullptr;
        ConsumerSlot* consTail = nullptr;
        std::size_t consCount = 0;
        std::uint64_t prodParks = 0;

        mutable std::mutex mutex;
    };

    // Claim a Queued wake under State::mutex, then resume outside the lock. Touches only record
    // (kept alive by the by-value shared_ptr parameter) and never record/frame after resume starts.
    static void resumeRecord(std::shared_ptr<WaitRecord> record) noexcept
    {
        std::coroutine_handle<> handle{};
        {
            std::lock_guard lock(record->state->mutex);
            if (record->phase != WaitRecord::Phase::Queued)
            {
                return;
            }
            record->phase = WaitRecord::Phase::Resuming;
            handle = record->handle;
        }
        detail::resumeChannelNoThrow(handle);
    }

    struct WakeJob
    {
        explicit WakeJob(std::shared_ptr<WaitRecord> _record) : record(std::move(_record)) {}
        void run() noexcept { resumeRecord(record); }
        ~WakeJob() noexcept { resumeRecord(record); }
        std::shared_ptr<WaitRecord> record;
    };

    static void dispatchWake(const std::shared_ptr<WaitRecord>& record) noexcept
    {
        if (!record)
        {
            return;
        }
        try
        {
            auto job = std::make_shared<WakeJob>(record);
            std::function<void()> task = [job]() mutable { job->run(); };
            if (record->poster)
            {
                try
                {
                    record->poster(std::move(task));
                    return;
                }
                catch (...)
                {
                    // poster threw: fall through to inline resumeRecord. If a misbehaving poster
                    // already ran task and then threw, resumeRecord's phase check makes this a
                    // no-op.
                }
            }
        }
        catch (...)
        {
            // allocation of job/task failed: fall through to inline resumeRecord
        }
        resumeRecord(record);
    }

    static void dispatchWakes(WakeChain& wakes) noexcept
    {
        while (auto record = wakes.pop())
        {
            dispatchWake(record);
        }
    }

public:
    struct SendCancelState
    {
        // Abort the currently parked send (if any) and refuse any later park on this token.
        // Never holds token mutex while acquiring State::mutex, so lock order State::mutex ->
        // token mutex on the sender side cannot deadlock with cancel().
        void cancel()
        {
            std::shared_ptr<State> st;
            std::shared_ptr<WaitRecord> rec;
            {
                std::lock_guard tokenLock(mutex);
                cancelled = true;
                st = state;
                rec = record;
            }
            if (!st || !rec)
            {
                return;
            }
            WakeChain wakes;
            {
                std::lock_guard stateLock(st->mutex);
                if (rec->phase != WaitRecord::Phase::Parked || !rec->prodSlot ||
                    !rec->prodSlot->linked)
                {
                    return;
                }
                auto* slot = rec->prodSlot;
                st->unlinkProd(*slot);
                if (slot->value)
                {
                    slot->value->reset();
                }
                *slot->ok = false;
                rec->phase = WaitRecord::Phase::Queued;
                wakes.push(rec);
                // Removing the FIFO head may make later, smaller senders eligible under the byte
                // budget without freeing a slot; reconsider them immediately like frame teardown.
                st->fulfillProducersLocked(wakes);
            }
            Channel::dispatchWakes(wakes);
        }

    private:
        friend class Channel;
        std::mutex mutex;
        bool cancelled = false;  // guarded by mutex
        std::shared_ptr<State> state;
        std::shared_ptr<WaitRecord> record;
    };

private:
    struct RecvAwaitable
    {
        explicit RecvAwaitable(std::shared_ptr<State> state) : m_state(std::move(state)) {}

        RecvAwaitable(const RecvAwaitable&) = delete;
        RecvAwaitable& operator=(const RecvAwaitable&) = delete;
        RecvAwaitable& operator=(RecvAwaitable&&) = delete;

        RecvAwaitable(RecvAwaitable&& other)
          : m_state(std::move(other.m_state)),
            m_value(std::move(other.m_value)),
            m_error(std::move(other.m_error)),
            m_node{}
        {
            m_node.value = &m_value;
            m_node.error = &m_error;
            m_node.record = std::move(other.m_node.record);
            if (!other.m_node.linked)
            {
                return;
            }
            std::lock_guard lock(m_state->mutex);
            if (other.m_node.linked)
            {
                m_state->relinkCons(other.m_node, m_node);
            }
        }

        ~RecvAwaitable() noexcept
        {
            try
            {
                if (!m_node.record)
                {
                    return;
                }
                std::lock_guard lock(m_state->mutex);
                if (m_node.record->phase == WaitRecord::Phase::Parked)
                {
                    if (m_node.linked)
                    {
                        m_state->unlinkCons(m_node);
                    }
                    m_node.record->phase = WaitRecord::Phase::Cancelled;
                }
                else if (m_node.record->phase == WaitRecord::Phase::Queued)
                {
                    m_node.record->phase = WaitRecord::Phase::Cancelled;
                }
            }
            catch (...)
            {}
        }

        bool await_ready() const noexcept { return false; }

        bool await_suspend(std::coroutine_handle<> handle)
        {
            WakeChain wakes;
            {
                std::lock_guard lock(m_state->mutex);
                if (m_state->m_count != 0)
                {
                    m_state->popFrontInto(m_value);
                    m_state->fulfillProducersLocked(wakes);
                }
                else if (m_state->closed)
                {
                    m_error = m_state->closeError;
                }
                else
                {
                    m_node.value = &m_value;
                    m_node.error = &m_error;
                    m_node.record = std::make_shared<WaitRecord>(m_state, handle, m_state->poster);
                    m_state->linkCons(m_node);
                    return true;
                }
            }
            dispatchWakes(wakes);
            return false;
        }

        T await_resume()
        {
            if (m_error)
            {
                std::rethrow_exception(m_error);
            }
            return std::move(*m_value);
        }

    private:
        std::shared_ptr<State> m_state;
        std::optional<T> m_value;
        std::exception_ptr m_error;
        ConsumerSlot m_node{};
    };

    struct SendAwaitable
    {
        SendAwaitable(std::shared_ptr<State> state, T&& value, Poster producerPoster,
            std::shared_ptr<SendCancelState> cancelState)
          : m_state(std::move(state)),
            m_poster(std::move(producerPoster)),
            m_cancelState(std::move(cancelState))
        {
            m_value.emplace(std::move(value));
            m_node.bytes = m_state->measure(*m_value);
            m_node.value = &m_value;
            m_node.ok = &m_ok;
        }

        SendAwaitable(const SendAwaitable&) = delete;
        SendAwaitable& operator=(const SendAwaitable&) = delete;
        SendAwaitable& operator=(SendAwaitable&&) = delete;

        SendAwaitable(SendAwaitable&& other)
          : m_state(std::move(other.m_state)),
            m_value(std::move(other.m_value)),
            m_ok(other.m_ok),
            m_poster(std::move(other.m_poster)),
            m_cancelState(std::move(other.m_cancelState))
        {
            m_node.bytes = other.m_node.bytes;
            m_node.value = &m_value;
            m_node.ok = &m_ok;
            m_node.record = std::move(other.m_node.record);
            if (!other.m_node.linked)
            {
                return;
            }
            std::lock_guard lock(m_state->mutex);
            if (other.m_node.linked)
            {
                m_state->relinkProd(other.m_node, m_node);
            }
        }

        ~SendAwaitable() noexcept
        {
            WakeChain wakes;
            try
            {
                if (!m_node.record)
                {
                    return;
                }
                std::lock_guard lock(m_state->mutex);
                if (m_node.record->phase == WaitRecord::Phase::Parked)
                {
                    if (m_node.linked)
                    {
                        m_state->unlinkProd(m_node);
                        m_state->fulfillProducersLocked(wakes);
                    }
                    m_node.record->phase = WaitRecord::Phase::Cancelled;
                }
                else if (m_node.record->phase == WaitRecord::Phase::Queued)
                {
                    m_node.record->phase = WaitRecord::Phase::Cancelled;
                }
            }
            catch (...)
            {}
            dispatchWakes(wakes);
        }

        bool await_ready() const noexcept { return false; }

        bool await_suspend(std::coroutine_handle<> handle)
        {
            std::shared_ptr<WaitRecord> consumerWake;
            {
                std::lock_guard lock(m_state->mutex);
                if (m_state->closed || !m_state->canEverFit(m_node.bytes))
                {
                    m_ok = false;
                    m_value.reset();
                    return false;
                }
                if (m_state->consHead != nullptr)
                {
                    auto* consumer = m_state->consHead;
                    consumer->value->emplace(std::move(*m_value));
                    m_state->unlinkCons(*consumer);
                    m_value.reset();
                    m_ok = true;
                    consumer->record->phase = WaitRecord::Phase::Queued;
                    consumerWake = consumer->record;
                }
                else if (m_state->prodCount == 0 && m_state->hasSpaceFor(m_node.bytes))
                {
                    m_state->slots[m_state->tail].emplace(std::move(*m_value));
                    m_state->recordEnqueue(m_node.bytes);
                    m_value.reset();
                    m_ok = true;
                    return false;
                }
                else
                {
                    if (m_cancelState)
                    {
                        std::lock_guard tokenLock(m_cancelState->mutex);
                        if (m_cancelState->cancelled)
                        {
                            m_ok = false;
                            m_value.reset();
                            return false;
                        }
                        m_node.record = std::make_shared<WaitRecord>(
                            m_state, handle, std::move(m_poster), &m_node);
                        m_cancelState->state = m_state;
                        m_cancelState->record = m_node.record;
                    }
                    else
                    {
                        m_node.record = std::make_shared<WaitRecord>(
                            m_state, handle, std::move(m_poster), &m_node);
                    }
                    m_state->linkProd(m_node);
                    ++m_state->prodParks;
                    return true;
                }
            }
            if (consumerWake)
            {
                dispatchWake(consumerWake);
            }
            return false;
        }

        bool await_resume() const noexcept { return m_ok; }

    private:
        std::shared_ptr<State> m_state;
        std::optional<T> m_value;
        bool m_ok = false;
        Poster m_poster;
        std::shared_ptr<SendCancelState> m_cancelState;
        ProducerSlot m_node{};
    };

    void closeImpl(std::exception_ptr error) noexcept
    {
        WakeChain wakes;
        {
            std::lock_guard lock(m_state->mutex);
            if (m_state->closed)
            {
                return;
            }

            m_state->closed = true;
            m_state->closeError =
                error ? error : std::make_exception_ptr(std::runtime_error("channel closed"));

            for (std::size_t i = 0; i < m_state->m_count; ++i)
            {
                m_state->slots[m_state->head].reset();
                m_state->head = (m_state->head + 1) % m_state->capacity();
            }
            m_state->tail = 0;
            m_state->head = 0;
            m_state->m_count = 0;
            m_state->queuedBytes = 0;

            while (m_state->consHead)
            {
                auto* consumer = m_state->consHead;
                *consumer->error = m_state->closeError;
                m_state->unlinkCons(*consumer);
                consumer->record->phase = WaitRecord::Phase::Queued;
                wakes.push(consumer->record);
            }

            while (m_state->prodHead)
            {
                auto* producer = m_state->prodHead;
                m_state->unlinkProd(*producer);
                *producer->ok = false;
                producer->value->reset();
                producer->record->phase = WaitRecord::Phase::Queued;
                wakes.push(producer->record);
            }
        }
        dispatchWakes(wakes);
    }

    std::shared_ptr<State> m_state;
};
}  // namespace bcos::task
