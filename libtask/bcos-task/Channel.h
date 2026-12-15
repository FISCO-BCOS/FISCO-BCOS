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
#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <deque>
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
// Single-consumer, multi-producer channel. A failed push leaves the value intact, so producers
// can retry after waitWritable(). Consumer and producer wakes are always delivered through Poster.
// Queued values remain drainable after close(); the first close error is delivered once drained.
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
    };

    Channel(Poster poster, std::size_t maxCount, std::size_t maxBytes = 0,
        std::function<std::size_t(const T&)> sizeOf = nullptr)
      : m_state(std::make_shared<State>(std::move(poster), maxCount, maxBytes, std::move(sizeOf)))
    {}

    Channel(const Channel&) = delete;
    Channel(Channel&&) = delete;
    Channel& operator=(const Channel&) = delete;
    Channel& operator=(Channel&&) = delete;
    ~Channel() = default;

    bool push(T& value)
    {
        std::function<void()> wake;
        {
            std::lock_guard lock(m_state->mutex);
            if (m_state->closed)
            {
                return false;
            }
            if (m_state->waiter)
            {
                *m_state->waiter->value = std::move(value);
                wake = m_state->takeWaiterLocked();
            }
            else
            {
                auto bytes = m_state->measure(value);
                if (m_state->queue.size() >= m_state->maxCount ||
                    (m_state->maxBytes != 0 && m_state->queuedBytes + bytes > m_state->maxBytes))
                {
                    return false;
                }
                m_state->queuedBytes += bytes;
                m_state->queue.push_back(std::move(value));
            }
        }
        if (wake)
        {
            m_state->poster(std::move(wake));
        }
        return true;
    }

    bool push(T&& value) { return push(value); }

    void close(std::exception_ptr error = nullptr)
    {
        std::vector<std::function<void()>> wakes;
        std::vector<std::function<void()>> producerWakes;
        {
            std::lock_guard lock(m_state->mutex);
            if (m_state->closed)
            {
                return;
            }
            m_state->closed = true;
            m_state->closeError =
                error ? error : std::make_exception_ptr(std::runtime_error("channel closed"));
            if (m_state->waiter)
            {
                *m_state->waiter->error = m_state->closeError;
                wakes.emplace_back(m_state->takeWaiterLocked());
            }
            producerWakes = m_state->takeAllWritableWaitersLocked();
        }
        for (auto& wake : producerWakes)
        {
            wakes.emplace_back(std::move(wake));
        }
        if (wakes.empty())
        {
            return;
        }

        auto sharedWakes = std::make_shared<std::vector<std::function<void()>>>(std::move(wakes));
        auto started = std::make_shared<std::atomic_bool>(false);
        std::function<void()> wakeAll = [sharedWakes, started] {
            if (started->exchange(true))
            {
                return;
            }
            for (auto& wake : *sharedWakes)
            {
                try
                {
                    wake();
                }
                catch (...)
                {
                    detail::reclaimEscapedFrames();
                }
            }
        };
        try
        {
            m_state->poster(wakeAll);
        }
        catch (...)
        {
            wakeAll();
        }
    }

    void cancel(std::exception_ptr error) { close(std::move(error)); }

    bool closed() const
    {
        std::lock_guard lock(m_state->mutex);
        return m_state->closed;
    }

    std::size_t size() const
    {
        std::lock_guard lock(m_state->mutex);
        return m_state->queue.size();
    }

    Stats stats() const
    {
        std::lock_guard lock(m_state->mutex);
        return Stats{m_state->queue.size(), m_state->queuedBytes, m_state->writableWaiters.size(),
            m_state->producerParks};
    }

    auto recv() { return RecvAwaitable{m_state}; }
    auto waitWritable(std::size_t bytes = 1) { return WritableAwaitable{m_state, bytes}; }

private:
    struct State
    {
        State(Poster poster, std::size_t maxCount, std::size_t maxBytes,
            std::function<std::size_t(const T&)> sizeOf)
          : poster(std::move(poster)),
            maxCount(maxCount),
            maxBytes(maxBytes),
            sizeOf(std::move(sizeOf))
        {}

        struct WaiterSlot
        {
            std::coroutine_handle<> handle;
            std::optional<T>* value;
            std::exception_ptr* error;
        };

        struct WritableWaiterSlot
        {
            std::coroutine_handle<> handle;
            std::size_t bytes;
            bool* result;
        };

        std::size_t measure(const T& value) const { return sizeOf ? sizeOf(value) : 1; }

        T popFrontLocked()
        {
            queuedBytes -= measure(queue.front());
            T value = std::move(queue.front());
            queue.pop_front();
            return value;
        }

        bool hasSpaceForLocked(std::size_t bytes) const
        {
            return queue.size() < maxCount && (maxBytes == 0 || queuedBytes + bytes <= maxBytes);
        }

        bool canEverFitLocked(std::size_t bytes) const
        {
            return maxCount != 0 && (maxBytes == 0 || bytes <= maxBytes);
        }

        std::function<void()> takeWaiterLocked()
        {
            auto handle = waiter->handle;
            waiter.reset();
            return [handle]() { handle.resume(); };
        }

        std::function<void()> takeWritableWaiterLocked()
        {
            auto handle = writableWaiters.front().handle;
            writableWaiters.pop_front();
            return [handle]() { handle.resume(); };
        }

        std::vector<std::function<void()>> takeAllWritableWaitersLocked()
        {
            std::vector<std::function<void()>> wakes;
            wakes.reserve(writableWaiters.size());
            while (!writableWaiters.empty())
            {
                wakes.emplace_back(takeWritableWaiterLocked());
            }
            return wakes;
        }

        std::function<void()> displaceWaiterLocked()
        {
            if (!waiter)
            {
                return nullptr;
            }
            *waiter->error = std::make_exception_ptr(
                std::runtime_error("channel waiter displaced by a second recv()"));
            return takeWaiterLocked();
        }

        // Strict FIFO: a non-fitting head blocks later producers, avoiding large-waiter starvation.
        std::function<void()> takeWritableWaiterIfSpaceLocked()
        {
            if (writableWaiters.empty() || !hasSpaceForLocked(writableWaiters.front().bytes))
            {
                return nullptr;
            }
            *writableWaiters.front().result = true;
            return takeWritableWaiterLocked();
        }

        Poster poster;
        std::size_t maxCount;
        std::size_t maxBytes;
        std::function<std::size_t(const T&)> sizeOf;

        mutable std::mutex mutex;
        std::deque<T> queue;
        std::size_t queuedBytes = 0;
        bool closed = false;
        std::exception_ptr closeError;
        std::optional<WaiterSlot> waiter;
        std::deque<WritableWaiterSlot> writableWaiters;
        std::uint64_t producerParks = 0;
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
            m_error(std::move(other.m_error)),
            m_registered(other.m_registered)
        {
            if (m_registered)
            {
                std::lock_guard lock(m_state->mutex);
                if (m_state->waiter && m_state->waiter->value == &other.m_value)
                {
                    m_state->waiter->value = &m_value;
                    m_state->waiter->error = &m_error;
                }
                other.m_registered = false;
            }
        }

        ~RecvAwaitable()
        {
            if (!m_registered)
            {
                return;
            }
            std::lock_guard lock(m_state->mutex);
            if (m_state->waiter && m_state->waiter->value == &m_value)
            {
                m_state->waiter.reset();
            }
        }

        std::shared_ptr<State> m_state;
        std::optional<T> m_value;
        std::exception_ptr m_error;
        bool m_registered = false;

        static bool await_ready() noexcept { return false; }
        bool await_suspend(std::coroutine_handle<> handle)
        {
            // No slot remains registered while a wake runs. This permits an inline poster even
            // when the resumed coroutine immediately re-enters the channel or throws.
            while (true)
            {
                std::function<void()> wake;
                {
                    std::lock_guard lock(m_state->mutex);
                    if (!m_state->queue.empty())
                    {
                        m_value.emplace(m_state->popFrontLocked());
                        wake = m_state->takeWritableWaiterIfSpaceLocked();
                    }
                    else if (m_state->closed)
                    {
                        m_error = m_state->closeError;
                    }
                    else if (m_state->waiter)
                    {
                        wake = m_state->displaceWaiterLocked();
                    }
                    else
                    {
                        m_state->waiter = typename State::WaiterSlot{handle, &m_value, &m_error};
                        m_registered = true;
                        return true;
                    }
                }
                if (wake)
                {
                    m_state->poster(std::move(wake));
                }
                if (m_value || m_error)
                {
                    return false;
                }
            }
        }

        T await_resume()
        {
            if (m_error)
            {
                std::rethrow_exception(m_error);
            }
            return std::move(*m_value);
        }
    };

    struct WritableAwaitable
    {
        WritableAwaitable(std::shared_ptr<State> state, std::size_t bytes)
          : m_state(std::move(state)), m_bytes(bytes)
        {}

        WritableAwaitable(const WritableAwaitable&) = delete;
        WritableAwaitable& operator=(const WritableAwaitable&) = delete;
        WritableAwaitable& operator=(WritableAwaitable&&) = delete;

        WritableAwaitable(WritableAwaitable&& other)
          : m_state(std::move(other.m_state)),
            m_bytes(other.m_bytes),
            m_result(other.m_result),
            m_registered(other.m_registered)
        {
            if (m_registered)
            {
                std::lock_guard lock(m_state->mutex);
                for (auto& waiter : m_state->writableWaiters)
                {
                    if (waiter.result == &other.m_result)
                    {
                        waiter.result = &m_result;
                        break;
                    }
                }
                other.m_registered = false;
            }
        }

        ~WritableAwaitable()
        {
            if (!m_registered)
            {
                return;
            }
            std::function<void()> wake;
            {
                std::lock_guard lock(m_state->mutex);
                for (auto it = m_state->writableWaiters.begin();
                    it != m_state->writableWaiters.end(); ++it)
                {
                    if (it->result == &m_result)
                    {
                        m_state->writableWaiters.erase(it);
                        wake = m_state->takeWritableWaiterIfSpaceLocked();
                        break;
                    }
                }
            }
            if (wake)
            {
                m_state->poster(std::move(wake));
            }
        }

        std::shared_ptr<State> m_state;
        std::size_t m_bytes;
        bool m_result = false;
        bool m_registered = false;

        static bool await_ready() noexcept { return false; }
        bool await_suspend(std::coroutine_handle<> handle)
        {
            std::lock_guard lock(m_state->mutex);
            if (m_state->closed)
            {
                return false;
            }
            if (m_state->hasSpaceForLocked(m_bytes))
            {
                m_result = true;
                return false;
            }
            if (!m_state->canEverFitLocked(m_bytes))
            {
                return false;
            }
            m_state->writableWaiters.push_back(
                typename State::WritableWaiterSlot{handle, m_bytes, &m_result});
            ++m_state->producerParks;
            m_registered = true;
            return true;
        }
        bool await_resume() const noexcept { return m_result; }
    };

    std::shared_ptr<State> m_state;
};
}  // namespace bcos::task
