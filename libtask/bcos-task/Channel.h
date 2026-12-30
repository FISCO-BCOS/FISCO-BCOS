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
#include <boost/intrusive/list.hpp>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <type_traits>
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

// Bounded MPMC channel backed by preallocated stable slots (zero allocation per push/pop).
// Paths without peer wakeups complete inline without allocating a coroutine frame or WaitRecord.
// A path that can run user code or dispatch peer continuations gives the initiating coroutine a
// revocable stack WaitRecord. After peer dispatch, a live initiator returns false for normal
// resumption and a destroyed initiator returns true, avoiding both stale and recursive self-resume.
// Idle/full waiters allocate a shared WaitRecord too.
//
// Invariants maintained under mutex:
//  - Non-empty consumer wait list implies ring is empty and producer wait list is empty.
//  - producerWaiters non-empty implies its head does not currently fit in remaining space (or
//    low-watermark hysteresis is holding the burst threshold).
//  - A producer woken by space availability is enqueued into the ring BEFORE its resume is
//    dispatched, so co_await send() returning true means the item is already accepted.
//  - Wake batches use an intrusive shared_ptr chain (no heap allocation) and are dispatched outside
//    State::mutex, so allocation failure cannot strand already-unlinked Queued records.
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
// Initiating fast paths instead use a stack WaitRecord that lives only while await_suspend() is on
// the native stack. The awaitable stores its raw pointer until normal resumption is committed; an
// inline peer destroying the frame marks that stack record Cancelled, and the suspended path
// returns true without touching the destroyed frame again. A live path marks Resuming and returns
// false. Posted lambdas hold a WakeJob whose destructor calls resumeRecord idempotently: if an
// executor drops an unexecuted handler during teardown, the wake is still delivered once to a
// waiter that is still parked/queued; if the waiter already ran or was destroyed, phase != Queued
// makes it a no-op.
// Payload contract: T must be nothrow move-constructible. Payload moves and destruction must not
// call the Channel or directly/indirectly destroy a task/awaitable participating in the transfer.
// While a payload transfer is executing, external owners must not destroy its coroutine frame;
// inline peers may still revoke the initiating frame during the later wake-dispatch protocol.
template <typename T>
class Channel
{
    static_assert(std::is_nothrow_move_constructible_v<T>,
        "Channel<T> requires nothrow move-constructible payloads");

public:
    // A poster owns its captured state independently of the waiting coroutine. Accepted handlers
    // may be invoked or destroyed on any thread; unexecuted handlers must be destroyed outside
    // executor-internal locks because their destructor can resume the waiter inline. Consumer
    // posters are copied privately for each dispatch outside State::mutex.
    using Poster = std::function<void(std::function<void()>)>;
    using Ptr = std::shared_ptr<Channel>;

    struct Stats
    {
        std::size_t count = 0;
        // Byte statistics saturate at SIZE_MAX when their exact total is not representable.
        std::size_t bytes = 0;  // ring queuedBytes only (excludes parked producers/handoffs)
        std::size_t producerWaiters = 0;
        // Bytes held in parked producers' SendAwaitable slots (outside ring bytes above).
        std::size_t parkedBytes = 0;
    };

    // Per-sender cancellation for one channel's send(): at most one parked send may be registered
    // on a token; an overlapping send returns false without displacing it. cancel() aborts the
    // current send (if any) without closing the shared channel, and prevents subsequent sends on
    // this token from parking. Safe to trigger from any thread; exactly-once settled.
    struct SendCancelState;

    // sizeOf may be invoked concurrently by multiple push/send calls and must be thread-safe.
    Channel(Poster consumerPoster, std::size_t maxCount, std::size_t maxBytes = 0,
        std::function<std::size_t(const T&)> sizeOf = nullptr)
      : m_state(std::make_shared<State>(
            std::move(consumerPoster), maxCount, maxBytes, std::move(sizeOf)))
    {}

    Channel(const Channel&) = delete;
    Channel(Channel&&) = delete;
    Channel& operator=(const Channel&) = delete;
    Channel& operator=(Channel&&) = delete;
    ~Channel() noexcept { cancel(); }

    // Non-blocking. On failure returns false and leaves value intact. Directly hands the item to a
    // parked consumer when one is waiting (into that consumer's own slot, bypassing the ring).
    bool push(T& value)
    {
        auto state = m_state;
        auto bytes = state->measure(value);
        std::shared_ptr<WaitRecord> consumerWake;
        {
            std::lock_guard lock(state->mutex);
            if (state->closed || !state->canEverFit(bytes))
            {
                return false;
            }
            if (!state->consumerWaiters.empty() && state->producerWaiters.empty())
            {
                auto* consumer = std::addressof(state->consumerWaiters.front());
                consumer->value->emplace(std::move(value));
                state->consumerWaiters.pop_front();
                consumer->record->phase = WaitRecord::Phase::Queued;
                consumerWake = consumer->record;
            }
            else
            {
                if (!state->hasSpaceFor(bytes) || !state->producerWaiters.empty())
                {
                    return false;
                }
                state->enqueue(value, bytes);
            }
        }
        dispatchWake(consumerWake);
        consumerWake.reset();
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

    Stats stats() const
    {
        std::lock_guard lock(m_state->mutex);
        return Stats{.count = m_state->m_count,
            .bytes = m_state->queuedBytes.saturated(),
            .producerWaiters = m_state->producerWaiters.size(),
            .parkedBytes = m_state->parkedBytes.saturated()};
    }

    // The occupied slot is detached before either receive-side move. Payload moves are nonthrowing
    // and non-reentrant under the payload contract above.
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

        enum class PosterKind
        {
            None,
            Consumer,
            Producer,
        };

        WaitRecord(std::shared_ptr<State> _state, std::coroutine_handle<> _handle,
            std::shared_ptr<Poster> _poster, ProducerSlot* _prodSlot = nullptr)
          : state(std::move(_state)),
            handle(_handle),
            poster(std::move(_poster)),
            posterKind(_prodSlot ? PosterKind::Producer :
                                   (poster ? PosterKind::Consumer : PosterKind::None)),
            prodSlot(_prodSlot)
        {}

        std::shared_ptr<State> state;
        std::coroutine_handle<> handle{};
        std::shared_ptr<Poster> poster;
        PosterKind posterKind = PosterKind::None;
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
        bool empty() const noexcept { return head == nullptr; }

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
            head = current ? std::move(current->next) : nullptr;
            if (!head)
            {
                tail.reset();
            }
            return current;
        }

    private:
        std::shared_ptr<WaitRecord> head;
        std::shared_ptr<WaitRecord> tail;
    };

    using SlotHook =
        boost::intrusive::list_base_hook<boost::intrusive::link_mode<boost::intrusive::safe_link>>;

    struct ProducerSlot : SlotHook
    {
        std::size_t bytes = 0;
        std::optional<T>* value = nullptr;
        bool* ok = nullptr;
        std::shared_ptr<WaitRecord> record;
        std::weak_ptr<SendCancelState> cancelState;
    };

    struct ConsumerSlot : SlotHook
    {
        std::optional<T>* value = nullptr;
        std::exception_ptr* error = nullptr;
        std::shared_ptr<WaitRecord> record;
    };

    struct RingSlot : SlotHook
    {
        std::optional<T> value;
        std::size_t bytes = 0;
    };

    // Exact base-2^word total; only the public statistic saturates.
    struct ByteTotal
    {
        void add(std::size_t value) noexcept
        {
            auto previous = low;
            low += value;
            carry += (low < previous);
        }

        void sub(std::size_t value) noexcept
        {
            carry -= (low < value);
            low -= value;
        }

        bool canAdd(std::size_t value, std::size_t limit) const noexcept
        {
            return carry == 0 && low <= limit && value <= limit - low;
        }

        std::size_t saturated() const noexcept
        {
            return carry != 0 ? std::numeric_limits<std::size_t>::max() : low;
        }

        void clear() noexcept
        {
            low = 0;
            carry = 0;
        }

        std::size_t low = 0;
        std::size_t carry = 0;
    };

    struct State
    {
        using RingList = boost::intrusive::list<RingSlot>;
        using ProducerList = boost::intrusive::list<ProducerSlot>;
        using ConsumerList =
            boost::intrusive::list<ConsumerSlot, boost::intrusive::constant_time_size<false>>;

        State(Poster consumerPoster, std::size_t maxCount, std::size_t maxBytes,
            std::function<std::size_t(const T&)> sizeOfFn)
          : poster(std::make_shared<Poster>(std::move(consumerPoster))),
            maxBytes(maxBytes),
            sizeOf(std::move(sizeOfFn)),
            slots(maxCount),
            closeError(std::make_exception_ptr(std::runtime_error("channel closed")))
        {
            if (maxCount == 0)
            {
                throw std::invalid_argument("Channel maxCount must be greater than zero");
            }
            for (auto& slot : slots)
            {
                freeSlots.push_back(slot);
            }
        }

        ~State()
        {
            queuedSlots.clear();
            freeSlots.clear();
        }

        std::size_t measure(const T& value) const { return sizeOf ? sizeOf(value) : 1; }

        bool hasSpaceFor(std::size_t bytes) const
        {
            return !freeSlots.empty() && (maxBytes == 0 || queuedBytes.canAdd(bytes, maxBytes));
        }

        bool canEverFit(std::size_t bytes) const { return maxBytes == 0 || bytes <= maxBytes; }

        void enqueue(T& value, std::size_t bytes) noexcept
        {
            auto& slot = freeSlots.front();
            freeSlots.pop_front();
            slot.value.emplace(std::move(value));
            slot.bytes = bytes;
            queuedBytes.add(bytes);
            queuedSlots.push_back(slot);
            ++m_count;
        }

        RingSlot& popFront() noexcept
        {
            auto& slot = queuedSlots.front();
            queuedSlots.pop_front();
            queuedBytes.sub(slot.bytes);
            slot.bytes = 0;
            --m_count;
            return slot;
        }

        void linkProd(ProducerSlot& slot) noexcept
        {
            producerWaiters.push_back(slot);
            parkedBytes.add(slot.bytes);
        }

        void unlinkProd(ProducerSlot& slot) noexcept;

        void matchProducerLocked(std::optional<T>& out, WakeChain& wakes) noexcept
        {
            auto* producer = std::addressof(producerWaiters.front());
            out.emplace(std::move(producer->value->value()));
            *producer->ok = true;
            unlinkProd(*producer);
            producer->record->phase = WaitRecord::Phase::Queued;
            wakes.push(producer->record);
        }

        // Match waiting consumers first so a receiver cannot park behind a producer during slot
        // retirement. Then move fitting producers into freed slots in FIFO order. Low-watermark
        // hysteresis applies only to ring admission: wait for capacity/8 free slots before waking
        // a refill burst.
        void fulfillProducersLocked(WakeChain& wakes) noexcept
        {
            if (producerWaiters.empty())
            {
                return;
            }
            while (!producerWaiters.empty() && !consumerWaiters.empty())
            {
                auto* consumer = std::addressof(consumerWaiters.front());
                matchProducerLocked(*consumer->value, wakes);
                consumerWaiters.pop_front();
                consumer->record->phase = WaitRecord::Phase::Queued;
                wakes.push(consumer->record);
            }
            std::size_t const wakeBatch = slots.size() < 16 ? 1 : (slots.size() / 8);
            if (freeSlots.size() < wakeBatch)
            {
                return;
            }
            while (!producerWaiters.empty() && hasSpaceFor(producerWaiters.front().bytes))
            {
                auto* producer = std::addressof(producerWaiters.front());
                enqueue(producer->value->value(), producer->bytes);
                *producer->ok = true;
                unlinkProd(*producer);
                producer->record->phase = WaitRecord::Phase::Queued;
                wakes.push(producer->record);
            }
        }

        std::shared_ptr<Poster> poster;
        std::size_t maxBytes;
        std::function<std::size_t(const T&)> sizeOf;
        std::vector<RingSlot> slots;
        RingList freeSlots;
        RingList queuedSlots;
        std::size_t m_count = 0;
        ByteTotal queuedBytes;
        bool closed = false;
        std::exception_ptr closeError;

        ProducerList producerWaiters;
        ConsumerList consumerWaiters;
        ByteTotal parkedBytes;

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
        std::shared_ptr<Poster> poster;
        typename WaitRecord::PosterKind posterKind;
        {
            std::lock_guard lock(record->state->mutex);
            if (record->phase != WaitRecord::Phase::Queued)
            {
                return;
            }
            poster = record->poster;
            posterKind = record->posterKind;
        }
        try
        {
            auto job = std::make_shared<WakeJob>(record);
            std::function<void()> task = [job]() mutable { job->run(); };
            if (poster && *poster)
            {
                try
                {
                    if (posterKind == WaitRecord::PosterKind::Consumer)
                    {
                        Poster privatePoster = *poster;
                        {
                            std::lock_guard lock(record->state->mutex);
                            if (record->phase != WaitRecord::Phase::Queued)
                            {
                                return;
                            }
                        }
                        privatePoster(std::move(task));
                        return;
                    }
                    {
                        std::lock_guard lock(record->state->mutex);
                        if (record->phase != WaitRecord::Phase::Queued)
                        {
                            return;
                        }
                    }
                    (*poster)(std::move(task));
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
            std::shared_ptr<WaitRecord> rec;
            {
                std::lock_guard tokenLock(mutex);
                cancelled = true;
                rec = record.lock();
            }
            if (!rec)
            {
                return;
            }
            auto st = rec->state;
            WakeChain wakes;
            {
                std::lock_guard stateLock(st->mutex);
                if (rec->phase != WaitRecord::Phase::Parked || !rec->prodSlot ||
                    !rec->prodSlot->is_linked())
                {
                    return;
                }
                auto* slot = rec->prodSlot;
                st->unlinkProd(*slot);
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
        std::weak_ptr<WaitRecord> record;
    };

private:
    struct RecvAwaitable
    {
        explicit RecvAwaitable(std::shared_ptr<State> state) : m_state(std::move(state)) {}

        RecvAwaitable(const RecvAwaitable&) = delete;
        RecvAwaitable& operator=(const RecvAwaitable&) = delete;
        RecvAwaitable& operator=(RecvAwaitable&&) = delete;

        // Only pre-park awaitables are moved (getAwaitable/syncWait); linked parked slots never
        // move.
        RecvAwaitable(RecvAwaitable&& other)
          : m_state(std::move(other.m_state)),
            m_value(std::move(other.m_value)),
            m_error(std::move(other.m_error)),
            m_selfRecord(other.m_selfRecord)
        {
            m_node.value = &m_value;
            m_node.error = &m_error;
            m_node.record = std::move(other.m_node.record);
        }

        ~RecvAwaitable() noexcept
        {
            try
            {
                if (m_selfRecord)
                {
                    std::lock_guard lock(m_state->mutex);
                    if (m_selfRecord->phase == WaitRecord::Phase::Queued)
                    {
                        m_selfRecord->phase = WaitRecord::Phase::Cancelled;
                    }
                    return;
                }
                if (!m_node.record)
                {
                    return;
                }
                std::lock_guard lock(m_state->mutex);
                auto phase = m_node.record->phase;
                if (phase == WaitRecord::Phase::Parked || phase == WaitRecord::Phase::Queued)
                {
                    if (m_node.is_linked())
                    {
                        m_state->consumerWaiters.erase(State::ConsumerList::s_iterator_to(m_node));
                    }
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
            WaitRecord selfRecord(m_state, handle, {});
            RingSlot* retiredSlot = nullptr;
            {
                std::lock_guard lock(m_state->mutex);
                if (m_state->m_count != 0)
                {
                    retiredSlot = std::addressof(m_state->popFront());
                    selfRecord.phase = WaitRecord::Phase::Queued;
                    m_selfRecord = std::addressof(selfRecord);
                    m_state->fulfillProducersLocked(wakes);
                }
                else if (m_state->closed)
                {
                    m_error = m_state->closeError;
                    return false;
                }
                else if (!m_state->producerWaiters.empty())
                {
                    m_state->matchProducerLocked(m_value, wakes);
                    selfRecord.phase = WaitRecord::Phase::Queued;
                    m_selfRecord = std::addressof(selfRecord);
                    m_state->fulfillProducersLocked(wakes);
                }
                else
                {
                    m_node.value = &m_value;
                    m_node.error = &m_error;
                    m_node.record = std::make_shared<WaitRecord>(m_state, handle, m_state->poster);
                    m_state->consumerWaiters.push_back(m_node);
                    return true;
                }
            }
            if (retiredSlot)
            {
                m_value.emplace(std::move(*retiredSlot->value));
                dispatchWakes(wakes);
                retiredSlot->value.reset();
                {
                    std::lock_guard lock(selfRecord.state->mutex);
                    if (!selfRecord.state->closed)
                    {
                        selfRecord.state->freeSlots.push_back(*retiredSlot);
                        selfRecord.state->fulfillProducersLocked(wakes);
                    }
                }
            }
            dispatchWakes(wakes);
            {
                std::lock_guard lock(selfRecord.state->mutex);
                if (selfRecord.phase == WaitRecord::Phase::Cancelled)
                {
                    return true;
                }
                selfRecord.phase = WaitRecord::Phase::Resuming;
            }
            m_selfRecord = nullptr;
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
        WaitRecord* m_selfRecord = nullptr;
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

        // Only pre-park awaitables are moved (getAwaitable/syncWait); linked parked slots never
        // move.
        SendAwaitable(SendAwaitable&& other)
          : m_state(std::move(other.m_state)),
            m_value(std::move(other.m_value)),
            m_ok(other.m_ok),
            m_poster(std::move(other.m_poster)),
            m_cancelState(std::move(other.m_cancelState)),
            m_selfRecord(other.m_selfRecord)
        {
            m_node.bytes = other.m_node.bytes;
            m_node.value = &m_value;
            m_node.ok = &m_ok;
            m_node.record = std::move(other.m_node.record);
            m_node.cancelState = other.m_node.cancelState;
        }

        ~SendAwaitable() noexcept
        {
            WakeChain wakes;
            try
            {
                if (m_selfRecord)
                {
                    std::lock_guard lock(m_state->mutex);
                    if (m_selfRecord->phase == WaitRecord::Phase::Queued)
                    {
                        m_selfRecord->phase = WaitRecord::Phase::Cancelled;
                    }
                }
                if (!m_node.record)
                {
                    return;
                }
                std::lock_guard lock(m_state->mutex);
                auto phase = m_node.record->phase;
                if (phase == WaitRecord::Phase::Parked || phase == WaitRecord::Phase::Queued)
                {
                    if (m_node.is_linked())
                    {
                        m_state->unlinkProd(m_node);
                        m_state->fulfillProducersLocked(wakes);
                    }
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
            enum class Action
            {
                Direct,
                Enqueue,
                Closed,
                Prepare,
                Parked,
            };

            WaitRecord selfRecord(m_state, handle, {});
            struct SelfCleanup
            {
                SendAwaitable& self;
                WaitRecord& record;
                ~SelfCleanup()
                {
                    std::lock_guard lock(record.state->mutex);
                    if (record.phase != WaitRecord::Phase::Cancelled)
                    {
                        self.m_selfRecord = nullptr;
                    }
                }
            } selfCleanup{*this, selfRecord};
            std::shared_ptr<WaitRecord> consumerWake;
            std::shared_ptr<Poster> preparedPoster;
            std::shared_ptr<WaitRecord> preparedRecord;
            auto handoff = [&] {
                auto* consumer = std::addressof(m_state->consumerWaiters.front());
                consumer->value->emplace(std::move(*m_value));
                m_state->consumerWaiters.pop_front();
                m_ok = true;
                consumer->record->phase = WaitRecord::Phase::Queued;
                consumerWake = consumer->record;
                selfRecord.phase = WaitRecord::Phase::Queued;
                m_selfRecord = std::addressof(selfRecord);
            };
            auto armSelf = [&] {
                selfRecord.phase = WaitRecord::Phase::Queued;
                m_selfRecord = std::addressof(selfRecord);
            };
            auto finishSelf = [&] {
                std::lock_guard lock(selfRecord.state->mutex);
                if (selfRecord.phase == WaitRecord::Phase::Cancelled)
                {
                    return true;
                }
                selfRecord.phase = WaitRecord::Phase::Resuming;
                m_selfRecord = nullptr;
                return false;
            };
            auto disarmSelf = [&] {
                std::lock_guard lock(selfRecord.state->mutex);
                if (selfRecord.phase == WaitRecord::Phase::Cancelled)
                {
                    return true;
                }
                selfRecord.phase = WaitRecord::Phase::Parked;
                m_selfRecord = nullptr;
                return false;
            };

            for (int attempt = 0; attempt < 2; ++attempt)
            {
                Action action = Action::Closed;
                {
                    std::lock_guard lock(m_state->mutex);
                    if (m_state->closed || !m_state->canEverFit(m_node.bytes))
                    {
                        m_ok = false;
                        action = Action::Closed;
                    }
                    else if (!m_state->consumerWaiters.empty() && m_state->producerWaiters.empty())
                    {
                        handoff();
                        action = Action::Direct;
                    }
                    else if (m_state->producerWaiters.empty() && m_state->hasSpaceFor(m_node.bytes))
                    {
                        m_state->enqueue(*m_value, m_node.bytes);
                        m_ok = true;
                        action = Action::Enqueue;
                    }
                    else if (attempt == 0)
                    {
                        action = Action::Prepare;
                    }
                    else
                    {
                        std::unique_lock<std::mutex> tokenLock;
                        if (m_cancelState)
                        {
                            tokenLock = std::unique_lock<std::mutex>(m_cancelState->mutex);
                        }
                        if (m_cancelState &&
                            (m_cancelState->cancelled || m_cancelState->record.lock()))
                        {
                            m_ok = false;
                            action = Action::Closed;
                        }
                        else
                        {
                            m_node.record = std::move(preparedRecord);
                            if (m_cancelState)
                            {
                                m_node.cancelState = m_cancelState;
                                m_cancelState->record = m_node.record;
                            }
                            m_state->linkProd(m_node);
                            action = Action::Parked;
                        }
                    }
                }
                if (attempt > 0 && (action == Action::Closed || action == Action::Enqueue))
                {
                    armSelf();
                }
                preparedRecord.reset();
                preparedPoster.reset();
                if (attempt > 0 && (action == Action::Closed || action == Action::Enqueue) &&
                    finishSelf())
                {
                    return true;
                }

                if (action == Action::Direct)
                {
                    break;
                }
                if (action == Action::Enqueue || action == Action::Closed)
                {
                    return false;
                }
                if (action == Action::Parked)
                {
                    return true;
                }
                try
                {
                    armSelf();
                    if (m_poster)
                    {
                        preparedPoster = std::make_shared<Poster>(std::move(m_poster));
                    }
                    preparedRecord = std::make_shared<WaitRecord>(
                        m_state, handle, std::move(preparedPoster), &m_node);
                }
                catch (...)
                {
                    if (finishSelf())
                    {
                        return true;
                    }
                    throw;
                }
                if (disarmSelf())
                {
                    return true;
                }
            }
            dispatchWake(consumerWake);
            consumerWake.reset();
            if (finishSelf())
            {
                return true;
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
        WaitRecord* m_selfRecord = nullptr;
        ProducerSlot m_node{};
    };

    void closeImpl(std::exception_ptr error) noexcept
    {
        auto state = m_state;
        typename State::RingList retiredSlots;
        WakeChain wakes;
        {
            std::lock_guard lock(state->mutex);
            if (state->closed)
            {
                return;
            }

            state->closed = true;
            if (error)
            {
                state->closeError = std::move(error);
            }

            retiredSlots.swap(state->queuedSlots);
            state->m_count = 0;
            state->queuedBytes.clear();

            while (!state->consumerWaiters.empty())
            {
                auto* consumer = std::addressof(state->consumerWaiters.front());
                *consumer->error = state->closeError;
                state->consumerWaiters.pop_front();
                consumer->record->phase = WaitRecord::Phase::Queued;
                wakes.push(consumer->record);
            }

            while (!state->producerWaiters.empty())
            {
                auto* producer = std::addressof(state->producerWaiters.front());
                state->unlinkProd(*producer);
                *producer->ok = false;
                producer->record->phase = WaitRecord::Phase::Queued;
                wakes.push(producer->record);
            }
        }
        while (!retiredSlots.empty())
        {
            auto& slot = retiredSlots.front();
            retiredSlots.pop_front();
            slot.bytes = 0;
            slot.value.reset();
        }
        dispatchWakes(wakes);
    }

    std::shared_ptr<State> m_state;
};

template <typename T>
void Channel<T>::State::unlinkProd(ProducerSlot& slot) noexcept
{
    if (!slot.is_linked())
    {
        return;
    }
    producerWaiters.erase(ProducerList::s_iterator_to(slot));
    parkedBytes.sub(slot.bytes);
    slot.record->prodSlot = nullptr;
    if (auto token = slot.cancelState.lock())
    {
        std::lock_guard tokenLock(token->mutex);
        if (token->record.lock() == slot.record)
        {
            token->record.reset();
        }
    }
    slot.cancelState.reset();
}
}  // namespace bcos::task
