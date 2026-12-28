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
#include <boost/container/small_vector.hpp>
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

// Poster follows the boost::asio::post contract: either schedule f, or throw without having
// executed or enqueued f. postOrRun is noexcept and falls back to inline resume on poster failure.
inline void postOrRun(const std::function<void(std::function<void()>)>& poster,
    std::coroutine_handle<> handle) noexcept
{
    if (!poster)
    {
        resumeChannelNoThrow(handle);
        return;
    }
    try
    {
        poster([handle]() { resumeChannelNoThrow(handle); });
    }
    catch (...)
    {
        resumeChannelNoThrow(handle);
    }
}
}  // namespace detail

// Bounded MPMC channel backed by a preallocated ring (zero container allocation per push/pop).
// Fast paths never suspend: await_suspend completes inline and returns false, so send()/recv() as
// non-coroutine factories allocate zero coroutine frames on the hot path. Only idle waiters park.
//
// Invariants maintained under mutex:
//  - consumerWaiters non-empty implies ring is empty and producerWaiters is empty.
//  - producerWaiters non-empty implies its head does not currently fit in remaining space.
//  - A producer woken by space availability is enqueued into the ring BEFORE its resume is
//    dispatched, so co_await send() returning true means the item is already accepted.
//
// Parked frames must only be destroyed before their wake is dispatched (guaranteed for task::wait
// detached roots and co_await parents). Destroying a frame concurrently with an in-flight resume is
// outside the contract.
template <typename T>
class Channel
{
public:
    using Poster = std::function<void(std::function<void()>)>;
    using Ptr = std::shared_ptr<Channel>;

    struct Stats
    {
        std::size_t count = 0;
        std::size_t bytes = 0;
        std::size_t producerWaiters = 0;
        std::uint64_t producerParks = 0;
        std::size_t consumerWaiters = 0;
    };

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
    // parked consumer when one is waiting (bypassing ring capacity without exceeding memory).
    bool push(T& value)
    {
        std::coroutine_handle<> consumerHandle{};
        {
            std::lock_guard lock(m_state->mutex);
            if (m_state->closed)
            {
                return false;
            }
            if (m_state->consHead != nullptr)
            {
                auto* consumer = m_state->consHead;
                m_state->unlinkCons(*consumer);
                consumerHandle = consumer->handle;
                if (consumer->value != nullptr)
                {
                    *consumer->value = std::move(value);
                }
                else
                {
                    auto bytes = m_state->measure(value);
                    if (!m_state->hasSpaceFor(bytes))
                    {
                        m_state->linkCons(*consumer);
                        return false;
                    }
                    m_state->slots[m_state->tail].emplace(std::move(value));
                    m_state->recordEnqueue(bytes);
                }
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
        if (consumerHandle)
        {
            detail::postOrRun(m_state->poster, consumerHandle);
        }
        return true;
    }

    bool push(T&& value) { return push(value); }

    bool tryPush(T& value) { return push(value); }
    bool tryPush(T&& value) { return push(value); }

    // Graceful close: no new items accepted; queued items remain drainable and the close error is
    // thrown once the ring is empty. Parked consumers see an empty ring and wake with closeError.
    void close(std::exception_ptr error = nullptr) { closeImpl(std::move(error), false); }

    // Abortive close: drops queued items immediately, resets byte usage and wakes everyone now.
    void cancel(std::exception_ptr error = nullptr) { closeImpl(std::move(error), true); }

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
            m_state->consCount};
    }

    auto recv() { return RecvAwaitable{m_state}; }
    // Batch pull: fills `out` (reusing its existing capacity; cleared on entry) with 1..maxItems
    // items in one critical section when data is available. Returns count; throws closeError once
    // closed and drained (cancel discards immediately).
    auto recvBatch(std::vector<T>& out, std::size_t maxItems)
    {
        return RecvBatchAwaitable{m_state, &out, maxItems == 0 ? std::size_t{1} : maxItems};
    }
    auto send(T value, Poster producerPoster = {})
    {
        return SendAwaitable{m_state, std::move(value), std::move(producerPoster)};
    }

private:
    struct ProducerSlot
    {
        ProducerSlot* prev = nullptr;
        ProducerSlot* next = nullptr;
        bool linked = false;
        std::coroutine_handle<> handle{};
        std::size_t bytes = 0;
        std::optional<T>* value = nullptr;
        bool* ok = nullptr;
        Poster poster;
    };

    struct ConsumerSlot
    {
        ConsumerSlot* prev = nullptr;
        ConsumerSlot* next = nullptr;
        bool linked = false;
        std::coroutine_handle<> handle{};
        std::optional<T>* value = nullptr;
        std::exception_ptr* error = nullptr;
    };

    using WakeList = boost::container::small_vector<std::pair<Poster, std::coroutine_handle<>>, 4>;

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
            return m_count < capacity() &&
                   (maxBytes == 0 || queuedBytes + bytes <= maxBytes);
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
            queuedBytes -= slotBytes[head];
            slotBytes[head] = 0;
            out.emplace(std::move(*slots[head]));
            slots[head].reset();
            head = (head + 1) % capacity();
            --m_count;
        }

        void popBatchInto(std::vector<T>& out, std::size_t maxItems)
        {
            out.clear();
            while (m_count != 0 && out.size() < maxItems)
            {
                queuedBytes -= slotBytes[head];
                slotBytes[head] = 0;
                out.emplace_back(std::move(*slots[head]));
                slots[head].reset();
                head = (head + 1) % capacity();
                --m_count;
            }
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
        // Never throws once called.
        void fulfillProducersLocked(WakeList& wakes)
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
                wakes.emplace_back(std::move(producer->poster), producer->handle);
                unlinkProd(*producer);
                slots[tail].emplace(std::move(producer->value->value()));
                producer->value->reset();
                recordEnqueue(producer->bytes);
                *producer->ok = true;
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
        ConsumerSlot* consHead = nullptr;
        ConsumerSlot* consTail = nullptr;
        std::size_t consCount = 0;
        std::uint64_t prodParks = 0;

        mutable std::mutex mutex;
    };

    struct RecvAwaitable
    {
        explicit RecvAwaitable(std::shared_ptr<State> state) : m_state(std::move(state)) {}

        RecvAwaitable(const RecvAwaitable&) = delete;
        RecvAwaitable& operator=(const RecvAwaitable&) = delete;
        RecvAwaitable& operator=(RecvAwaitable&&) = delete;

        RecvAwaitable(RecvAwaitable&& other)
          : m_state(std::move(other.m_state)),
            m_value(std::move(other.m_value)),
            m_error(std::move(other.m_error))
        {
            if (!other.m_node.linked)
            {
                return;
            }
            std::lock_guard lock(m_state->mutex);
            if (other.m_node.linked)
            {
                m_node.handle = other.m_node.handle;
                m_node.value = &m_value;
                m_node.error = &m_error;
                m_state->relinkCons(other.m_node, m_node);
            }
        }

        ~RecvAwaitable() noexcept
        {
            if (!m_node.linked)
            {
                return;
            }
            std::lock_guard lock(m_state->mutex);
            m_state->unlinkCons(m_node);
        }

        bool await_ready() const noexcept { return false; }

        bool await_suspend(std::coroutine_handle<> handle)
        {
            WakeList wakes;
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
                    m_node.handle = handle;
                    m_node.value = &m_value;
                    m_node.error = &m_error;
                    m_state->linkCons(m_node);
                    return true;
                }
            }
            for (auto& [poster, handleToWake] : wakes)
            {
                detail::postOrRun(poster, handleToWake);
            }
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
        ConsumerSlot m_node;
    };

    struct RecvBatchAwaitable
    {
        RecvBatchAwaitable(std::shared_ptr<State> state, std::vector<T>* out, std::size_t maxItems)
          : m_state(std::move(state)), m_out(out), m_maxItems(maxItems)
        {}

        RecvBatchAwaitable(const RecvBatchAwaitable&) = delete;
        RecvBatchAwaitable& operator=(const RecvBatchAwaitable&) = delete;
        RecvBatchAwaitable& operator=(RecvBatchAwaitable&&) = delete;

        RecvBatchAwaitable(RecvBatchAwaitable&& other)
          : m_state(std::move(other.m_state)),
            m_out(other.m_out),
            m_maxItems(other.m_maxItems),
            m_error(std::move(other.m_error)),
            m_filled(other.m_filled),
            m_readyCount(other.m_readyCount)
        {
            if (!other.m_node.linked)
            {
                return;
            }
            std::lock_guard lock(m_state->mutex);
            if (other.m_node.linked)
            {
                m_node.handle = other.m_node.handle;
                m_node.value = nullptr;  // batch marker
                m_node.error = &m_error;
                m_state->relinkCons(other.m_node, m_node);
            }
        }

        ~RecvBatchAwaitable() noexcept
        {
            if (!m_node.linked)
            {
                return;
            }
            std::lock_guard lock(m_state->mutex);
            m_state->unlinkCons(m_node);
        }

        bool await_ready() const noexcept { return false; }

        bool await_suspend(std::coroutine_handle<> handle)
        {
            WakeList wakes;
            {
                std::lock_guard lock(m_state->mutex);
                if (m_state->m_count != 0)
                {
                    m_state->popBatchInto(*m_out, m_maxItems);
                    m_readyCount = m_out->size();
                    m_filled = true;
                    m_state->fulfillProducersLocked(wakes);
                }
                else if (m_state->closed)
                {
                    m_error = m_state->closeError;
                }
                else
                {
                    m_node.handle = handle;
                    m_node.value = nullptr;
                    m_node.error = &m_error;
                    m_state->linkCons(m_node);
                    return true;
                }
            }
            for (auto& [poster, handleToWake] : wakes)
            {
                detail::postOrRun(poster, handleToWake);
            }
            return false;
        }

        std::size_t await_resume()
        {
            if (m_error)
            {
                std::rethrow_exception(m_error);
            }
            if (m_filled)
            {
                return m_readyCount;
            }
            // Resumed from park: producer placed the item(s) into ring for us. Drain up to
            // maxItems from ring under lock and wake fitting parked producers.
            WakeList wakes;
            std::size_t count = 0;
            {
                std::lock_guard lock(m_state->mutex);
                if (m_state->m_count != 0)
                {
                    m_state->popBatchInto(*m_out, m_maxItems);
                    count = m_out->size();
                    m_state->fulfillProducersLocked(wakes);
                }
                else
                {
                    m_out->clear();
                }
            }
            for (auto& [poster, handleToWake] : wakes)
            {
                detail::postOrRun(poster, handleToWake);
            }
            return count;
        }

    private:
        std::shared_ptr<State> m_state;
        std::vector<T>* m_out;
        std::size_t m_maxItems;
        std::exception_ptr m_error;
        bool m_filled = false;
        std::size_t m_readyCount = 0;
        ConsumerSlot m_node;
    };

    struct SendAwaitable
    {
        SendAwaitable(std::shared_ptr<State> state, T&& value, Poster producerPoster)
          : m_state(std::move(state))
        {
            m_value.emplace(std::move(value));
            m_node.bytes = m_state->measure(*m_value);
            m_node.value = &m_value;
            m_node.ok = &m_ok;
            m_node.poster = std::move(producerPoster);
        }

        SendAwaitable(const SendAwaitable&) = delete;
        SendAwaitable& operator=(const SendAwaitable&) = delete;
        SendAwaitable& operator=(SendAwaitable&&) = delete;

        SendAwaitable(SendAwaitable&& other)
          : m_state(std::move(other.m_state)), m_value(std::move(other.m_value)), m_ok(other.m_ok)
        {
            m_node.bytes = other.m_node.bytes;
            m_node.value = &m_value;
            m_node.ok = &m_ok;
            m_node.poster = std::move(other.m_node.poster);
            if (!other.m_node.linked)
            {
                return;
            }
            std::lock_guard lock(m_state->mutex);
            if (other.m_node.linked)
            {
                m_node.handle = other.m_node.handle;
                m_state->relinkProd(other.m_node, m_node);
            }
        }

        ~SendAwaitable() noexcept
        {
            try
            {
                if (!m_node.linked)
                {
                    return;
                }
                WakeList wakes;
                {
                    std::lock_guard lock(m_state->mutex);
                    m_state->unlinkProd(m_node);
                    m_state->fulfillProducersLocked(wakes);
                }
                for (auto& [poster, handle] : wakes)
                {
                    detail::postOrRun(poster, handle);
                }
            }
            catch (...)
            {
            }
        }

        bool await_ready() const noexcept { return false; }

        bool await_suspend(std::coroutine_handle<> handle)
        {
            std::coroutine_handle<> consumerToWake{};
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
                    m_state->unlinkCons(*consumer);
                    consumerToWake = consumer->handle;
                    if (consumer->value != nullptr)
                    {
                        *consumer->value = std::move(*m_value);
                    }
                    else
                    {
                        m_state->slots[m_state->tail].emplace(std::move(*m_value));
                        m_state->recordEnqueue(m_node.bytes);
                    }
                    m_value.reset();
                    m_ok = true;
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
                    m_node.handle = handle;
                    m_state->linkProd(m_node);
                    ++m_state->prodParks;
                    return true;
                }
            }
            detail::postOrRun(m_state->poster, consumerToWake);
            return false;
        }

        bool await_resume() const noexcept { return m_ok; }

    private:
        std::shared_ptr<State> m_state;
        std::optional<T> m_value;
        bool m_ok = false;
        ProducerSlot m_node;
    };

    void closeImpl(std::exception_ptr error, bool discard)
    {
        std::vector<std::coroutine_handle<>> consumers;
        WakeList producers;
        {
            std::lock_guard lock(m_state->mutex);
            if (m_state->closed)
            {
                return;
            }
            consumers.reserve(m_state->consCount);
            producers.reserve(m_state->prodCount);

            m_state->closed = true;
            m_state->closeError =
                error ? error : std::make_exception_ptr(std::runtime_error("channel closed"));

            if (discard)
            {
                for (std::size_t i = 0; i < m_state->m_count; ++i)
                {
                    m_state->slots[m_state->head].reset();
                    m_state->head = (m_state->head + 1) % m_state->capacity();
                }
                m_state->tail = 0;
                m_state->head = 0;
                m_state->m_count = 0;
                m_state->queuedBytes = 0;
            }

            while (m_state->consHead)
            {
                auto* consumer = m_state->consHead;
                *consumer->error = m_state->closeError;
                m_state->unlinkCons(*consumer);
                consumers.push_back(consumer->handle);
            }

            while (m_state->prodHead)
            {
                auto* producer = m_state->prodHead;
                m_state->unlinkProd(*producer);
                *producer->ok = false;
                producers.emplace_back(std::move(producer->poster), producer->handle);
            }
        }
        for (auto handle : consumers)
        {
            detail::postOrRun(m_state->poster, handle);
        }
        for (auto& [poster, handle] : producers)
        {
            detail::postOrRun(poster, handle);
        }
    }

    std::shared_ptr<State> m_state;
};
}  // namespace bcos::task
