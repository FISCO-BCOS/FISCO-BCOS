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
#include <atomic>
#include <cassert>
#include <coroutine>
#include <cstddef>
#include <cstdint>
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

enum class ChannelError : std::uint8_t
{
    None,
    Closed,
    Cancelled,
};

// Bounded MPMC channel. Ring storage is allocated at construction; send/recv, parking and wakeups
// allocate nothing. Every waiter is its awaitable in the awaiting coroutine frame.
//
// A waiter stays linked in a State wait/ready list until a dispatcher claims it for resumption.
// Destroying a parked or ready awaitable unlinks it. Once the dispatcher changes it to Resuming,
// the dispatcher owns the resume and external owners must not destroy that frame until resume()
// returns. This is the same lifetime boundary as task::Mutex. Awaitables must not move after they
// have been linked; their move constructors are only for pre-park helpers such as syncWait().
//
// Resumption is inline and may therefore run on any producer, consumer or closer thread. State
// serializes dispatch so reentrant channel operations append to the ready list instead of growing
// the native stack. Initiating coroutines use a native-stack SelfRecord when peer dispatch can run
// before their await_suspend() returns; a peer that destroys the initiator revokes its self-resume.
//
// Payload contract: T is nothrow move-constructible and nothrow destructible. Payload moves and
// destruction must not call the Channel or directly/indirectly destroy a task/awaitable involved
// in the transfer. External owners must not destroy a coroutine frame during a payload transfer.
// Payload allocations, if any, belong to T and are outside this allocation-free guarantee.
template <typename T>
class Channel
{
    static_assert(std::is_nothrow_move_constructible_v<T>,
        "Channel<T> requires nothrow move-constructible payloads");
    static_assert(
        std::is_nothrow_destructible_v<T>, "Channel<T> requires nothrow destructible payloads");

public:
    using Ptr = std::shared_ptr<Channel>;

    struct RecvResult
    {
        std::optional<T> value;
        ChannelError error = ChannelError::None;

        bool hasValue() const noexcept { return value.has_value(); }
        explicit operator bool() const noexcept { return hasValue(); }
    };

    struct Stats
    {
        std::size_t count = 0;
        // Byte statistics saturate at SIZE_MAX when their exact total is not representable.
        std::size_t bytes = 0;  // ring queuedBytes only (excludes parked producers/handoffs)
        std::size_t producerWaiters = 0;
        // Bytes held in parked producers' SendAwaitable slots (outside ring bytes above).
        std::size_t parkedBytes = 0;
    };

    // Ring storage is reserved once. maxBytes == 0 means unlimited bytes; maxCount is still bound.
    Channel(std::size_t maxCount, std::size_t maxBytes = 0)
      : m_state(std::make_shared<State>(maxCount, maxBytes))
    {}

    Channel(const Channel&) = delete;
    Channel(Channel&&) = delete;
    Channel& operator=(const Channel&) = delete;
    Channel& operator=(Channel&&) = delete;
    ~Channel() noexcept { close(); }

    // Non-blocking. On failure returns false and leaves value intact. bytes defaults to one so a
    // channel without an explicit packet size remains count-bounded.
    bool push(T& value, std::size_t bytes = 1)
    {
        auto state = m_state;
        bool handoff = false;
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
                state->queueReady(*consumer);
                handoff = true;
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
        if (handoff)
        {
            dispatchReady(state);
        }
        return true;
    }

    bool push(T&& value, std::size_t bytes = 1) { return push(value, bytes); }

    // Terminal close: drops queued items, resets byte usage and wakes everyone. Buffered values are
    // destroyed outside the mutex. An already-dispatched receive may still return its claimed
    // value.
    void close(ChannelError error = ChannelError::Closed) noexcept
    {
        closeImpl(error == ChannelError::None ? ChannelError::Closed : error);
    }

    void cancel() noexcept { closeImpl(ChannelError::Cancelled); }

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

    auto recv() { return RecvAwaitable{m_state}; }
    auto send(T value, std::size_t bytes = 1)
    {
        return SendAwaitable{m_state, std::move(value), bytes};
    }

private:
    struct State;
    struct ProducerSlot;
    struct ConsumerSlot;
    struct SelfRecord;

    enum class Phase : std::uint8_t
    {
        Init,
        Parked,
        Queued,
        Resuming,
        Cancelled,
    };

    enum class SelfPhase : std::uint8_t
    {
        Queued,
        Resuming,
        Cancelled,
    };

    using SlotHook =
        boost::intrusive::list_base_hook<boost::intrusive::link_mode<boost::intrusive::safe_link>>;

    struct Waiter : SlotHook
    {
        std::coroutine_handle<> handle;
        // All writes are under State::mutex. The atomic load lets awaitable destruction skip the
        // mutex for Init/Resuming fast paths; Parked/Queued destruction rechecks under the mutex.
        std::atomic<Phase> phase{Phase::Init};
    };

    struct ProducerSlot : Waiter
    {
        std::size_t bytes = 0;
        std::optional<T>* value = nullptr;
        bool* ok = nullptr;
    };

    struct ConsumerSlot : Waiter
    {
        std::optional<T>* value = nullptr;
        ChannelError* error = nullptr;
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
            carry += static_cast<std::size_t>(low < previous);
        }

        void sub(std::size_t value) noexcept
        {
            carry -= static_cast<std::size_t>(low < value);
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
        using ReadyList =
            boost::intrusive::list<Waiter, boost::intrusive::constant_time_size<false>>;

        State(std::size_t maxCount, std::size_t maxBytes) : maxBytes(maxBytes), slots(maxCount)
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

        State(const State&) = delete;
        State(State&&) = delete;
        State& operator=(const State&) = delete;
        State& operator=(State&&) = delete;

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

        void unlinkProd(ProducerSlot& slot) noexcept
        {
            if (!slot.is_linked())
            {
                return;
            }
            producerWaiters.erase(ProducerList::s_iterator_to(slot));
            parkedBytes.sub(slot.bytes);
        }

        void queueReady(Waiter& waiter) noexcept
        {
            waiter.phase.store(Phase::Queued, std::memory_order_relaxed);
            readyWaiters.push_back(waiter);
        }

        void matchProducerLocked(std::optional<T>& out) noexcept
        {
            auto* producer = std::addressof(producerWaiters.front());
            out.emplace(std::move(producer->value->value()));
            *producer->ok = true;
            unlinkProd(*producer);
            queueReady(*producer);
        }

        // Waiting consumers receive the oldest parked producers first. Remaining producers enter
        // freed ring slots immediately and strictly in FIFO order; a head that does not fit blocks
        // later producers even when a later, smaller packet would fit.
        void fulfillProducersLocked() noexcept
        {
            while (!producerWaiters.empty() && !consumerWaiters.empty())
            {
                auto* consumer = std::addressof(consumerWaiters.front());
                matchProducerLocked(*consumer->value);
                consumerWaiters.pop_front();
                queueReady(*consumer);
            }
            while (!producerWaiters.empty() && hasSpaceFor(producerWaiters.front().bytes))
            {
                auto* producer = std::addressof(producerWaiters.front());
                enqueue(producer->value->value(), producer->bytes);
                *producer->ok = true;
                unlinkProd(*producer);
                queueReady(*producer);
            }
        }

        std::size_t maxBytes;
        std::vector<RingSlot> slots;
        RingList freeSlots;
        RingList queuedSlots;
        std::size_t m_count = 0;
        ByteTotal queuedBytes;
        bool closed = false;
        ChannelError closeError = ChannelError::Closed;

        ProducerList producerWaiters;
        ConsumerList consumerWaiters;
        ReadyList readyWaiters;
        ByteTotal parkedBytes;

        mutable std::mutex mutex;
        bool dispatching = false;  // guarded by mutex
    };

    struct SelfRecord
    {
        explicit SelfRecord(std::shared_ptr<State> _state) : state(std::move(_state)) {}

        std::shared_ptr<State> state;
        SelfPhase phase = SelfPhase::Queued;  // guarded by state->mutex
    };

    // Claim one waiter at a time. Unclaimed ready waiters remain State-linked, so an earlier
    // resumed coroutine may destroy a later one: its awaitable destructor unlinks it safely.
    static void dispatchReady(std::shared_ptr<State> state) noexcept
    {
        std::unique_lock lock(state->mutex);
        if (state->dispatching)
        {
            return;
        }
        state->dispatching = true;
        for (;;)
        {
            if (state->readyWaiters.empty())
            {
                state->dispatching = false;
                return;
            }
            auto* waiter = std::addressof(state->readyWaiters.front());
            state->readyWaiters.pop_front();
            if (waiter->phase.load(std::memory_order_relaxed) != Phase::Queued)
            {
                continue;
            }
            waiter->phase.store(Phase::Resuming, std::memory_order_relaxed);
            auto handle = waiter->handle;
            lock.unlock();
            detail::resumeChannelNoThrow(handle);
            lock.lock();
        }
    }

    static void armSelf(SelfRecord& self, SelfRecord*& slot) noexcept
    {
        self.phase = SelfPhase::Queued;
        slot = std::addressof(self);
    }

    static bool finishSelf(SelfRecord& self, SelfRecord*& slot) noexcept
    {
        std::lock_guard lock(self.state->mutex);
        if (self.phase == SelfPhase::Cancelled)
        {
            return true;
        }
        self.phase = SelfPhase::Resuming;
        slot = nullptr;
        return false;
    }

    struct RecvAwaitable
    {
        explicit RecvAwaitable(std::shared_ptr<State> state) : m_state(std::move(state))
        {
            m_node.value = std::addressof(m_value);
            m_node.error = std::addressof(m_error);
        }

        RecvAwaitable(const RecvAwaitable&) = delete;
        RecvAwaitable& operator=(const RecvAwaitable&) = delete;
        RecvAwaitable& operator=(RecvAwaitable&&) = delete;

        RecvAwaitable(RecvAwaitable&& other) noexcept
          : m_state(std::move(other.m_state)),
            m_value(std::move(other.m_value)),
            m_error(other.m_error),
            m_selfRecord(other.m_selfRecord)
        {
            assert(other.m_node.phase.load(std::memory_order_relaxed) == Phase::Init &&
                   !other.m_node.is_linked() && !other.m_selfRecord);
            m_node.value = std::addressof(m_value);
            m_node.error = std::addressof(m_error);
            m_node.handle = other.m_node.handle;
            m_node.phase.store(
                other.m_node.phase.load(std::memory_order_relaxed), std::memory_order_relaxed);
        }

        ~RecvAwaitable() noexcept
        {
            if (m_selfRecord)
            {
                std::lock_guard lock(m_selfRecord->state->mutex);
                if (m_selfRecord->phase == SelfPhase::Queued)
                {
                    m_selfRecord->phase = SelfPhase::Cancelled;
                }
                return;
            }
            auto phase = m_node.phase.load(std::memory_order_acquire);
            if (phase != Phase::Parked && phase != Phase::Queued)
            {
                return;
            }
            {
                std::lock_guard lock(m_state->mutex);
                phase = m_node.phase.load(std::memory_order_relaxed);
                if (phase == Phase::Parked)
                {
                    if (m_node.is_linked())
                    {
                        m_state->consumerWaiters.erase(State::ConsumerList::s_iterator_to(m_node));
                    }
                    m_node.phase.store(Phase::Cancelled, std::memory_order_relaxed);
                }
                else if (phase == Phase::Queued)
                {
                    if (m_node.is_linked())
                    {
                        m_state->readyWaiters.erase(State::ReadyList::s_iterator_to(m_node));
                    }
                    m_node.phase.store(Phase::Cancelled, std::memory_order_relaxed);
                }
            }
            dispatchReady(m_state);
        }

        bool await_ready() const noexcept { return false; }

        bool await_suspend(std::coroutine_handle<> handle)
        {
            SelfRecord selfRecord(m_state);
            RingSlot* retiredSlot = nullptr;
            {
                std::lock_guard lock(m_state->mutex);
                if (m_state->m_count != 0)
                {
                    retiredSlot = std::addressof(m_state->popFront());
                    armSelf(selfRecord, m_selfRecord);
                    m_state->fulfillProducersLocked();
                }
                else if (m_state->closed)
                {
                    m_error = m_state->closeError;
                    return false;
                }
                else if (!m_state->producerWaiters.empty())
                {
                    m_state->matchProducerLocked(m_value);
                    armSelf(selfRecord, m_selfRecord);
                    m_state->fulfillProducersLocked();
                }
                else
                {
                    m_node.handle = handle;
                    m_node.phase.store(Phase::Parked, std::memory_order_relaxed);
                    m_state->consumerWaiters.push_back(m_node);
                    return true;
                }
            }
            if (retiredSlot)
            {
                m_value.emplace(std::move(*retiredSlot->value));
                dispatchReady(selfRecord.state);
                retiredSlot->value.reset();
                {
                    std::lock_guard lock(selfRecord.state->mutex);
                    if (!selfRecord.state->closed)
                    {
                        selfRecord.state->freeSlots.push_back(*retiredSlot);
                        selfRecord.state->fulfillProducersLocked();
                    }
                }
            }
            dispatchReady(selfRecord.state);
            return finishSelf(selfRecord, m_selfRecord);
        }

        RecvResult await_resume() { return RecvResult{std::move(m_value), m_error}; }

    private:
        std::shared_ptr<State> m_state;
        std::optional<T> m_value;
        ChannelError m_error = ChannelError::None;
        SelfRecord* m_selfRecord = nullptr;
        ConsumerSlot m_node{};
    };

    struct SendAwaitable
    {
        SendAwaitable(std::shared_ptr<State> state, T&& value, std::size_t bytes)
          : m_state(std::move(state))
        {
            m_value.emplace(std::move(value));
            m_node.bytes = bytes;
            m_node.value = std::addressof(m_value);
            m_node.ok = std::addressof(m_ok);
        }

        SendAwaitable(const SendAwaitable&) = delete;
        SendAwaitable& operator=(const SendAwaitable&) = delete;
        SendAwaitable& operator=(SendAwaitable&&) = delete;

        SendAwaitable(SendAwaitable&& other) noexcept
          : m_state(std::move(other.m_state)),
            m_value(std::move(other.m_value)),
            m_ok(other.m_ok),
            m_selfRecord(other.m_selfRecord)
        {
            assert(other.m_node.phase.load(std::memory_order_relaxed) == Phase::Init &&
                   !other.m_node.is_linked() && !other.m_selfRecord);
            m_node.bytes = other.m_node.bytes;
            m_node.value = std::addressof(m_value);
            m_node.ok = std::addressof(m_ok);
            m_node.handle = other.m_node.handle;
            m_node.phase.store(
                other.m_node.phase.load(std::memory_order_relaxed), std::memory_order_relaxed);
        }

        ~SendAwaitable() noexcept
        {
            if (m_selfRecord)
            {
                std::lock_guard lock(m_selfRecord->state->mutex);
                if (m_selfRecord->phase == SelfPhase::Queued)
                {
                    m_selfRecord->phase = SelfPhase::Cancelled;
                }
                return;
            }
            auto phase = m_node.phase.load(std::memory_order_acquire);
            if (phase != Phase::Parked && phase != Phase::Queued)
            {
                return;
            }
            {
                std::lock_guard lock(m_state->mutex);
                phase = m_node.phase.load(std::memory_order_relaxed);
                if (phase == Phase::Parked)
                {
                    if (m_node.is_linked())
                    {
                        m_state->unlinkProd(m_node);
                    }
                    m_node.phase.store(Phase::Cancelled, std::memory_order_relaxed);
                    // Removing a large FIFO head may make later, smaller producers eligible.
                    m_state->fulfillProducersLocked();
                }
                else if (phase == Phase::Queued)
                {
                    if (m_node.is_linked())
                    {
                        m_state->readyWaiters.erase(State::ReadyList::s_iterator_to(m_node));
                    }
                    m_node.phase.store(Phase::Cancelled, std::memory_order_relaxed);
                }
            }
            dispatchReady(m_state);
        }

        bool await_ready() const noexcept { return false; }

        bool await_suspend(std::coroutine_handle<> handle)
        {
            enum class Action : std::uint8_t
            {
                Direct,
                Enqueue,
                Closed,
                Parked,
            };

            SelfRecord selfRecord(m_state);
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
                    auto* consumer = std::addressof(m_state->consumerWaiters.front());
                    consumer->value->emplace(std::move(*m_value));
                    m_state->consumerWaiters.pop_front();
                    m_state->queueReady(*consumer);
                    m_ok = true;
                    armSelf(selfRecord, m_selfRecord);
                    action = Action::Direct;
                }
                else if (m_state->producerWaiters.empty() && m_state->hasSpaceFor(m_node.bytes))
                {
                    m_state->enqueue(*m_value, m_node.bytes);
                    m_ok = true;
                    action = Action::Enqueue;
                }
                else
                {
                    m_node.handle = handle;
                    m_node.phase.store(Phase::Parked, std::memory_order_relaxed);
                    m_state->linkProd(m_node);
                    action = Action::Parked;
                }
            }
            if (action == Action::Direct)
            {
                dispatchReady(selfRecord.state);
                return finishSelf(selfRecord, m_selfRecord);
            }
            return action == Action::Parked;
        }

        bool await_resume() const noexcept { return m_ok; }

    private:
        std::shared_ptr<State> m_state;
        std::optional<T> m_value;
        bool m_ok = false;
        SelfRecord* m_selfRecord = nullptr;
        ProducerSlot m_node{};
    };

    void closeImpl(ChannelError error) noexcept
    {
        auto state = m_state;
        typename State::RingList retiredSlots;
        {
            std::lock_guard lock(state->mutex);
            if (state->closed)
            {
                return;
            }

            state->closed = true;
            state->closeError = error;
            retiredSlots.swap(state->queuedSlots);
            state->m_count = 0;
            state->queuedBytes.clear();

            while (!state->consumerWaiters.empty())
            {
                auto* consumer = std::addressof(state->consumerWaiters.front());
                *consumer->error = state->closeError;
                state->consumerWaiters.pop_front();
                state->queueReady(*consumer);
            }
            while (!state->producerWaiters.empty())
            {
                auto* producer = std::addressof(state->producerWaiters.front());
                state->unlinkProd(*producer);
                *producer->ok = false;
                state->queueReady(*producer);
            }
        }
        while (!retiredSlots.empty())
        {
            auto& slot = retiredSlots.front();
            retiredSlots.pop_front();
            slot.bytes = 0;
            slot.value.reset();
        }
        dispatchReady(state);
    }

    std::shared_ptr<State> m_state;
};
}  // namespace bcos::task
