/*
 *  Copyright (C) 2026 FISCO BCOS.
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
 *
 * @file Mutex.h
 * @brief FIFO mutex for coroutines: mutual exclusion that survives a thread change across
 *        co_await.
 */

#pragma once

#include "bcos-task/Task.h"
#include <boost/intrusive/list.hpp>
#include <atomic>
#include <cassert>
#include <coroutine>
#include <cstdint>
#include <mutex>
#include <utility>

namespace bcos::task
{
// A std::mutex is THREAD-AFFINE. Holding one across a co_await that really suspends is unsound:
// the awaiting coroutine may be resumed on another thread (a completion sink, oneTBB's
// task::suspend/resume — the TBB spec explicitly makes no promise that the resuming thread is the
// suspending one — or a thread-pool backend), and it then unlocks a mutex it does not own, which
// is undefined behavior ([thread.mutex.requirements.mutex]) and corrupts silently rather than
// crashing. It is also a deadlock hazard: the parked owner pins the lock while its thread is free
// to run other work that may want the same lock.
//
// It is NOT true that every co_await suspends. bcos::task::Task is lazy and hands the parent frame
// off to the child with a symmetric transfer, so a co_await chain whose leaves complete inline
// runs entirely on one thread. A std::mutex is therefore fine across such awaits — the point is
// that "inline" is a property of the callee, not of this call site, so it cannot be relied on.
//
// This mutex has no owning thread:
//  - lock() parks the awaiting coroutine in a FIFO queue (it does not block the thread);
//  - unlock() may be called from ANY thread — that includes the destructor of a Guard inside a
//    coroutine frame that is destroyed on an arbitrary thread;
//  - the waiter is resumed on the thread that unlocked it.
//
// It is NOT reentrant, and its internal std::mutex is held for a few instructions only, never
// across a suspension.
//
// No heap allocation, ever (same technique as async_simple::coro::Mutex and coro::mutex): the
// queue is an intrusive list whose nodes ARE the waiters, and a waiter is the awaitable that lives
// in the awaiting coroutine's frame. lock()/tryLock()/await_suspend/await_resume/unlock and the
// awaiter destructor are all noexcept.
//
// Contract and consequences (they follow from being a coroutine primitive, not from this
// implementation in particular — async_simple::coro::Mutex and coro::mutex behave the same way):
//  - The mutex must OUTLIVE every waiter and every guard. A parked waiter keeps a link in the
//    mutex's queue, so destroying the mutex first leaves the queue pointing at nothing; ~Mutex()
//    asserts the queue is empty so this shows up in a debug build.
//  - A parked waiter whose frame is destroyed is DEREGISTERED (see ~LockAwaitable), which the two
//    libraries above do not do. The one case still outside the contract is destroying a frame
//    while its grant is IN FLIGHT, i.e. the releaser has already claimed the resume and is about
//    to run it.
//  - unlock() resumes the next waiter INLINE, so the continuation runs on the unlocking thread,
//    inside the destructor that released the guard. If that waiter unlocks as well, the next
//    hand-off nests: the stack depth of a chain is the number of waiters that were suspended in
//    the queue at that moment (not a constant, and not something this class bounds).
//    async_simple::coro::Mutex and coro::mutex recurse the same way. Keep the number of
//    concurrent waiters small — this is a coarse-grained lock (a merge, a commit), not a
//    hot-path spinlock.
//  - An exception escaping a resumed DETACHED root task (task::Task with no continuation) is
//    rethrown by resumeDetached() out of unlock(); unlock() is noexcept and normally runs in a
//    destructor, so that case terminates. A normally awaited chain stores the exception in its
//    parent instead, so this only trips on an already-broken detached root.
//
// Usage:
//     task::Mutex mutex;
//     task::Task<void> operation()
//     {
//         auto guard = co_await mutex.lock();   // suspends until granted
//         ...
//     }   // guard releases on return, throw, or frame destruction
//
//     // Non-blocking variant, for the std::try_to_lock pattern:
//     auto guard = mutex.tryLock();
//     if (!guard) { ... }
class Mutex
{
private:
    enum class State : uint8_t
    {
        INIT,       // the awaitable never parked
        SUSPENDED,  // parked in the queue, the releaser owns the wake-up
        WOKEN,      // unlinked by a releaser; it owns the resume
    };

public:
    // Releases the mutex when destroyed: on normal return, on exception, and when the coroutine
    // frame itself is destroyed while the guard is alive (an abandoned task hands the mutex on to
    // the next waiter instead of leaking it).
    class Guard
    {
    public:
        Guard() noexcept = default;
        Guard(Guard&& other) noexcept : m_mutex(std::exchange(other.m_mutex, nullptr)) {}
        Guard& operator=(Guard&& other) noexcept
        {
            if (this != std::addressof(other))
            {
                release();
                m_mutex = std::exchange(other.m_mutex, nullptr);
            }
            return *this;
        }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
        ~Guard() { release(); }

        bool owns_lock() const noexcept { return m_mutex != nullptr; }
        explicit operator bool() const noexcept { return owns_lock(); }

    private:
        friend class Mutex;
        explicit Guard(Mutex& mutex) noexcept : m_mutex(std::addressof(mutex)) {}

        void release() noexcept
        {
            if (auto* mutex = std::exchange(m_mutex, nullptr))
            {
                mutex->unlock();
            }
        }

        Mutex* m_mutex = nullptr;
    };

    // The awaitable produced by lock(). It IS the queue node (it inherits the Boost.Intrusive
    // hook), so it must not be copied or moved: `co_await mutex.lock()` materializes it as a
    // temporary in the awaiting frame, which is exactly the lifetime the queue needs.
    class LockAwaitable : public boost::intrusive::list_base_hook<>
    {
    public:
        explicit LockAwaitable(Mutex& mutex) noexcept : m_mutex(std::addressof(mutex)) {}
        LockAwaitable(const LockAwaitable&) = delete;
        LockAwaitable(LockAwaitable&&) = delete;
        LockAwaitable& operator=(const LockAwaitable&) = delete;
        LockAwaitable& operator=(LockAwaitable&&) = delete;

        // Destroyed while still parked means the awaiting frame was abandoned before it was
        // granted (a dropped task, a cancelled merge): unlink, so a later unlock() can never
        // resume a freed frame. The lock-free load keeps the common path (never parked, or already
        // granted) free of the internal mutex. DESTROYING A FRAME WHILE A GRANT IS IN FLIGHT
        // (state WOKEN) is still outside the contract — the resuming thread owns the frame until
        // resume() returns.
        ~LockAwaitable() noexcept
        {
            if (m_state.load(std::memory_order_acquire) == State::SUSPENDED)
            {
                deregister();
            }
        }

        bool await_ready() const noexcept { return false; }

        // noexcept because the queue is intrusive: parking allocates nothing.
        bool await_suspend(std::coroutine_handle<> handle) noexcept
        {
            std::unique_lock lock(m_mutex->m_stateMutex);
            if (!m_mutex->m_locked)
            {
                // Free: take it without suspending. Returning false means the coroutine never
                // parks, so the fast path costs one internal lock, not a resume.
                m_mutex->m_locked = true;
                return false;
            }

            // Parked BEFORE the queue publishes this waiter (both under m_stateMutex): a releaser
            // that pops us finds a handle that is already valid.
            m_handle = handle;
            m_state.store(State::SUSPENDED, std::memory_order_relaxed);
            m_mutex->m_waiters.push_back(*this);
            return true;
        }

        Guard await_resume() noexcept { return Guard(*m_mutex); }

    private:
        friend class Mutex;

        void deregister() noexcept
        {
            std::unique_lock lock(m_mutex->m_stateMutex);
            if (m_state.load(std::memory_order_relaxed) != State::SUSPENDED)
            {
                // Already granted (the releaser owns the resume).
                return;
            }
            // s_iterator_to is O(1) and only valid for a linked node — guaranteed by the state
            // check above, which is on the same side of m_stateMutex as the link itself.
            m_mutex->m_waiters.erase(Mutex::WaiterList::s_iterator_to(*this));
            m_state.store(State::INIT, std::memory_order_relaxed);
        }

        Mutex* m_mutex;
        std::atomic<State> m_state{State::INIT};
        std::coroutine_handle<> m_handle;
    };

    Mutex() noexcept = default;
    Mutex(const Mutex&) = delete;
    Mutex(Mutex&&) = delete;
    Mutex& operator=(const Mutex&) = delete;
    Mutex& operator=(Mutex&&) = delete;
    ~Mutex()
    {
        // A mutex must outlive its waiters: a parked waiter is linked into m_waiters, and a live
        // Guard keeps a raw pointer to this object. Both are dangling from here on, so make the
        // mistake loud in a debug build instead of resuming a freed frame later.
        assert(m_waiters.empty());
        assert(!m_locked);
    }

    [[nodiscard]] LockAwaitable lock() noexcept { return LockAwaitable(*this); }

    // Non-blocking: an empty Guard when the mutex is already held.
    [[nodiscard]] Guard tryLock() noexcept
    {
        std::unique_lock lock(m_stateMutex);
        if (m_locked)
        {
            return {};
        }
        m_locked = true;
        return Guard(*this);
    }

private:
    friend class Guard;
    friend class LockAwaitable;

    // The waiters' FIFO queue. Intrusive: the nodes are the waiters themselves, so pushing and
    // unlinking allocate nothing. constant_time_size<false> drops the size counter that this
    // container never needs. Every operation on it is performed under m_stateMutex.
    using WaiterList = boost::intrusive::list<LockAwaitable,
        boost::intrusive::constant_time_size<false>>;
    WaiterList m_waiters;

    void unlock() noexcept
    {
        LockAwaitable* next = nullptr;
        {
            std::unique_lock lock(m_stateMutex);
            if (m_waiters.empty())
            {
                m_locked = false;
            }
            else
            {
                // Ownership is handed over directly: m_locked stays true, so no barging and no
                // thundering herd. FIFO is the queue order.
                next = std::addressof(m_waiters.front());
                m_waiters.pop_front();
                next->m_state.store(State::WOKEN, std::memory_order_release);
            }
        }

        if (next != nullptr)
        {
            // The handle is copied by value before the call and `next` is not touched afterwards:
            // the resumed coroutine may destroy its LockAwaitable — and its whole frame — before
            // resumeDetached() returns (a syncWait wrapper destroys the inner Task once the chain
            // completes). That is safe because WOKEN was published above, under the lock and
            // before the resume, so the awaiter's destructor takes its lock-free path.
            //
            // Resume OUTSIDE the internal lock: the woken coroutine runs arbitrary code, and it
            // may lock() (or unlock()) again immediately. It is resumed on THIS thread — which is
            // the whole point: the new owner need not be the thread that locked.
            detail::resumeDetached(next->m_handle);
        }
    }

    // Guards m_locked and m_waiters only: held for a handful of instructions, never across a
    // suspension.
    std::mutex m_stateMutex;
    bool m_locked = false;
};

}  // namespace bcos::task
