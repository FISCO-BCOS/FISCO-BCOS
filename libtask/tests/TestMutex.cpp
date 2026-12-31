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
 * @brief Unit tests for task::Mutex: FIFO handoff, release on every exit path, release from a
 *        thread other than the one that locked, and deregistration of an abandoned waiter.
 * @file TestMutex.cpp
 */
#include "bcos-task/Mutex.h"
#include "bcos-task/OneShot.h"
#include "bcos-task/Task.h"
#include "bcos-task/Wait.h"
#include <boost/test/unit_test.hpp>
#include <atomic>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace bcos::task;

namespace
{
// Global allocation hook, armed for exactly one test: it counts allocations while the flag is set
// and forwards to malloc otherwise. Replacing operator new is safe here because libstdc++'s own
// implementation is malloc-based too, so memory crosses the boundary without an allocator
// mismatch. (ASan still instruments the malloc/free underneath.)
std::atomic<std::size_t> g_allocations{0};
std::atomic<bool> g_countAllocations{false};
thread_local std::size_t g_allocationsBeforeFailure = std::numeric_limits<std::size_t>::max();
}  // namespace

void taskTestFailAllocationAfter(std::size_t count)
{
    g_allocationsBeforeFailure = count;
}
void taskTestResetAllocationFailure()
{
    g_allocationsBeforeFailure = std::numeric_limits<std::size_t>::max();
}

void* operator new(std::size_t size)
{
    if (g_allocationsBeforeFailure == 0)
    {
        g_allocationsBeforeFailure = std::numeric_limits<std::size_t>::max();
        throw std::bad_alloc();
    }
    if (g_allocationsBeforeFailure != std::numeric_limits<std::size_t>::max())
    {
        --g_allocationsBeforeFailure;
    }
    if (g_countAllocations.load(std::memory_order_relaxed))
    {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* pointer = std::malloc(size == 0 ? 1 : size))
    {
        return pointer;
    }
    throw std::bad_alloc{};
}

void* operator new[](std::size_t size)
{
    return ::operator new(size);
}

void operator delete(void* pointer) noexcept
{
    std::free(pointer);
}

void operator delete[](void* pointer) noexcept
{
    std::free(pointer);
}

void operator delete(void* pointer, std::size_t) noexcept
{
    std::free(pointer);
}

void operator delete[](void* pointer, std::size_t) noexcept
{
    std::free(pointer);
}

BOOST_AUTO_TEST_SUITE(MutexTest)

namespace
{
// Every task below is a FREE FUNCTION, never a capturing lambda: a lambda coroutine's frame refers
// to the closure through `this`, and a lambda temporary dies at the end of the statement that
// started it — long before a parked frame resumes. Coroutine parameters are copied into the frame,
// so by-value payloads and by-reference shared state are both safe.

// Parks while holding the mutex, until the slot is settled.
Task<void> holdUntil(Mutex& mutex, OneShot<int>::Ptr release)
{
    auto guard = co_await mutex.lock();
    co_await *release;
}

Task<void> lockAndRecord(Mutex& mutex, std::vector<int>& order, int id)
{
    auto guard = co_await mutex.lock();
    order.push_back(id);
}

Task<void> lockAndMark(Mutex& mutex, std::atomic<bool>& acquired)
{
    auto guard = co_await mutex.lock();
    acquired = true;
}

Task<void> lockAndCount(Mutex& mutex, std::atomic<int>& granted)
{
    auto guard = co_await mutex.lock();
    granted.fetch_add(1, std::memory_order_relaxed);
}

Task<void> lockParkAndReport(Mutex& mutex, OneShot<int>::Ptr release, std::thread::id& lockThread,
    std::thread::id& resumeThread)
{
    auto guard = co_await mutex.lock();
    lockThread = std::this_thread::get_id();
    co_await *release;  // resumes on whichever thread settles the slot
    resumeThread = std::this_thread::get_id();
}

Task<int> lockThrowThenLock(Mutex& mutex)
{
    try
    {
        auto guard = co_await mutex.lock();
        throw std::runtime_error("boom");
    }
    catch (std::runtime_error const&)
    {}

    auto guard = co_await mutex.lock();
    co_return 42;
}
}  // namespace

// The fast path and the parked path must agree on who runs next: waiters are granted the mutex in
// the order they parked, not in the order their threads happen to wake up.
BOOST_AUTO_TEST_CASE(FifoHandoff)
{
    Mutex mutex;
    auto releaseHolder = std::make_shared<OneShot<int>>();
    std::vector<int> order;

    auto holder = holdUntil(mutex, releaseHolder);
    holder.start();  // runs until it parks holding the mutex

    // Started one at a time on this thread: each start() runs until it parks on lock(), so the
    // queue order is deterministic.
    auto first = lockAndRecord(mutex, order, 1);
    auto second = lockAndRecord(mutex, order, 2);
    auto third = lockAndRecord(mutex, order, 3);
    first.start();
    second.start();
    third.start();
    BOOST_CHECK(order.empty());

    releaseHolder->complete(0);  // releases the holder; the queue drains inline, in FIFO order
    auto const expected = std::vector<int>{1, 2, 3};
    BOOST_CHECK_EQUAL_COLLECTIONS(order.begin(), order.end(), expected.begin(), expected.end());
}

// A parked waiter whose frame is destroyed (a dropped task) must deregister: a later unlock() may
// not resume a freed frame.
BOOST_AUTO_TEST_CASE(AbandonedWaiterIsDeregistered)
{
    Mutex mutex;
    auto releaseHolder = std::make_shared<OneShot<int>>();
    std::atomic<bool> acquired{false};

    auto holder = holdUntil(mutex, releaseHolder);
    holder.start();

    {
        auto abandoned = lockAndMark(mutex, acquired);
        abandoned.start();  // parks behind the holder
    }  // frame destroyed while parked: the waiter is deregistered

    releaseHolder->complete(0);  // must not resume the destroyed frame
    BOOST_CHECK(!acquired.load());

    // The abandoned waiter must not have been counted as a grant, so the mutex is free again.
    auto guard = mutex.tryLock();
    BOOST_CHECK(guard.owns_lock());
}

// Releasing from a thread other than the locking one. This is the property a std::mutex does not
// have: with one, the guard below would be destroyed on the main thread after having been locked
// on the worker thread (undefined behavior).
//
// The handshake matters. "start() has returned" is the only proof that the coroutine really
// suspended, so the slot is settled only after that. A flag set in the body BEFORE the co_await
// would let the main thread complete the slot first, and OneShot would then take its
// completed-value fast path (await_ready() == DONE): the coroutine would never suspend, the
// asserted thread change would silently not happen, and the test would fail nondeterministically.
BOOST_AUTO_TEST_CASE(ReleasedFromAnotherThread)
{
    Mutex mutex;
    auto releaseHolder = std::make_shared<OneShot<int>>();
    std::thread::id lockThread;
    std::thread::id resumeThread;
    auto const mainThread = std::this_thread::get_id();
    std::binary_semaphore parked{0};
    std::binary_semaphore done{0};

    std::thread worker([&] {
        auto task = lockParkAndReport(mutex, releaseHolder, lockThread, resumeThread);
        task.start();      // runs until the coroutine parks on *release
        parked.release();  // suspended for real: only now may the main thread settle the slot
        done.acquire();    // keep the frame alive until the whole resume has finished
    });

    parked.acquire();
    BOOST_CHECK(lockThread != mainThread);

    releaseHolder->complete(0);  // main thread: resumes the holder and releases the guard here
    done.release();
    worker.join();

    BOOST_CHECK(resumeThread == mainThread);
    BOOST_CHECK(resumeThread != lockThread);

    // Proof the guard was released: the mutex is free again, on the main thread.
    auto guard = mutex.tryLock();
    BOOST_CHECK(guard.owns_lock());
}

// A guard releases on every exit path, including an exception. If the mutex stayed held the second
// lock would park forever (the test would hang rather than fail, which is the point).
BOOST_AUTO_TEST_CASE(ReleasedOnException)
{
    Mutex mutex;
    BOOST_CHECK_EQUAL(syncWait(lockThrowThenLock(mutex)), 42);
}

// Destroying the frame of the OWNER (not a waiter) must release the mutex instead of leaking it.
BOOST_AUTO_TEST_CASE(GuardReleasedWhenOwnerFrameDestroyed)
{
    Mutex mutex;
    auto neverReleased = std::make_shared<OneShot<int>>();

    {
        auto owner = holdUntil(mutex, neverReleased);
        owner.start();
    }  // frame destroyed while holding the mutex

    auto guard = mutex.tryLock();
    BOOST_CHECK(guard.owns_lock());
}

// The whole point of the intrusive queue: parking, handing off and deregistering a waiter must
// never allocate. The window armed below covers three parks plus the full hand-off chain (each
// unlock resumes the next waiter inline), so any heap use by the queue would be counted here.
BOOST_AUTO_TEST_CASE(NoAllocationWhileParkingAndHandingOff)
{
    Mutex mutex;
    auto releaseHolder = std::make_shared<OneShot<int>>();
    std::atomic<int> granted{0};

    auto holder = holdUntil(mutex, releaseHolder);
    holder.start();  // holds the mutex and parks

    // Self-check: the hook is live and counting, otherwise "0 allocations" below proves nothing.
    g_allocations.store(0);
    g_countAllocations.store(true);
    std::string probe(64, 'x');  // too long for SSO: goes through operator new
    g_countAllocations.store(false);
    BOOST_CHECK_GE(g_allocations.load(), 1U);
    BOOST_CHECK_EQUAL(probe.size(), 64U);

    auto first = lockAndCount(mutex, granted);
    auto second = lockAndCount(mutex, granted);
    auto third = lockAndCount(mutex, granted);

    g_allocations.store(0);
    g_countAllocations.store(true);
    first.start();  // parks: the queue node IS this awaiter, no allocation
    second.start();
    third.start();
    releaseHolder->complete(0);  // holder finishes, then unlock hands off three times inline
    g_countAllocations.store(false);

    BOOST_CHECK_EQUAL(g_allocations.load(), 0);
    BOOST_CHECK_EQUAL(granted.load(), 3);
}

BOOST_AUTO_TEST_CASE(TryLockDoesNotBlock)
{
    Mutex mutex;
    auto first = mutex.tryLock();
    BOOST_CHECK(first.owns_lock());
    auto second = mutex.tryLock();
    BOOST_CHECK(!second.owns_lock());

    first = Mutex::Guard{};
    BOOST_CHECK(!first.owns_lock());
    auto third = mutex.tryLock();
    BOOST_CHECK(third.owns_lock());
}

BOOST_AUTO_TEST_CASE(GuardMovesTransferOwnership)
{
    Mutex mutex;
    {
        auto first = mutex.tryLock();
        BOOST_REQUIRE(first.owns_lock());
        auto second = std::move(first);
        BOOST_CHECK(!first.owns_lock());
        BOOST_CHECK(second.owns_lock());

        auto blocked = mutex.tryLock();
        BOOST_CHECK(!blocked.owns_lock());
    }

    auto guard = mutex.tryLock();
    BOOST_CHECK(guard.owns_lock());
}

BOOST_AUTO_TEST_SUITE_END()
