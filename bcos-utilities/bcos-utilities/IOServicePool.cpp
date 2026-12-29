/*
 *  Copyright (C) 2026 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 */

#include "bcos-utilities/IOServicePool.h"
#include "bcos-utilities/Common.h"
#include <algorithm>
#include <condition_variable>
#include <future>

// windows.h (via <boost/asio.hpp>) defines ERROR as 0 after BoostLog.h's one-time #undef, which
// would turn BCOS_LOG(ERROR) into bcos::LogLevel::0. Undo it after all includes (see Worker.cpp).
#ifdef ERROR
#undef ERROR
#endif

using namespace bcos;

namespace
{
// Joins worker threads handed over because ~IOServicePool ran on one of those workers itself.
// One process-lifetime reaper owns these std::thread handles and joins them from a NON-pool thread
// once the worker exits run(), so ~IOServicePool never self-joins, never detaches a live worker and
// never destroys joinable std::thread members on its own thread. Static storage root keeps the
// singleton and its queue alive until process exit (never destructed during static teardown).
class ThreadJoinReaper
{
public:
    static ThreadJoinReaper& instance()
    {
        static auto* reaper = new ThreadJoinReaper();
        return *reaper;
    }

    void add(std::thread thread)
    {
        if (!thread.joinable())
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_threads.push_back(std::move(thread));
        }
        m_cv.notify_one();
    }

private:
    ThreadJoinReaper()
    {
        m_worker = std::thread([this]() { run(); });
    }

    void run()
    {
        while (true)
        {
            std::thread thread;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [this] { return !m_threads.empty(); });
                thread = std::move(m_threads.front());
                m_threads.pop_front();
            }
            if (thread.joinable())
            {
                thread.join();
            }
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::thread> m_threads;
    std::thread m_worker;
};
}  // namespace

IOServicePool::IOServicePool(size_t _workerNum, std::string_view _threadName)
  : m_threadName(_threadName.substr(0, 15))
{
    m_contexts.reserve(_workerNum);
    for (size_t i = 0; i < _workerNum; i++)
    {
        m_contexts.emplace_back(std::make_shared<IOService>(1));
    }

    for (auto& ctx : m_contexts)
    {
        ctx.thread = std::thread([ioService = ctx.ioService, name = m_threadName]() {
            bcos::pthread_setThreadName(name);
            // Asio allows re-entering run() after a handler throws. Keep the worker alive instead
            // of letting an unexpected exception escape run() and terminate the process.
            while (!ioService->stopped())
            {
                try
                {
                    ioService->run();
                    break;
                }
                catch (const std::exception& e)
                {
                    BCOS_LOG(ERROR)
                        << LOG_DESC("IOServicePool run exception") << LOG_KV("what", e.what());
                }
                catch (...)
                {
                    BCOS_LOG(ERROR) << LOG_DESC("IOServicePool run unknown exception");
                }
            }
        });
    }

    // Collect and sort thread IDs for binary search in dispatch()
    m_threadIds.reserve(m_contexts.size());
    for (auto& ctx : m_contexts)
    {
        m_threadIds.push_back(ctx.thread.get_id());
    }
    std::ranges::sort(m_threadIds);
}

IOServicePool::~IOServicePool()
{
    // Drain handlers queued before pool destruction (e.g. Session::drop's posted closeSocket)
    // on every context NOT serviced by this thread, BEFORE calling io_context::stop() (which
    // would otherwise discard them unexecuted). This is the shutdown barrier that settles posted
    // teardown work before pool destruction. Bounded deadline, and self context skipped so a
    // pool worker running ~IOServicePool never waits on its own queue.
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    std::vector<std::shared_future<void>> drains;
    drains.reserve(m_contexts.size());
    auto const selfId = std::this_thread::get_id();
    for (auto& ctx : m_contexts)
    {
        if (ctx.thread.get_id() == selfId)
        {
            continue;
        }
        auto p = std::make_shared<std::promise<void>>();
        drains.push_back(p->get_future());
        try
        {
            boost::asio::post(ctx.ioService->get_executor(), [p]() {
                try
                {
                    p->set_value();
                }
                catch (...)
                {}
            });
        }
        catch (...)
        {}
    }
    for (auto& future : drains)
    {
        try
        {
            (void)future.wait_until(deadline);
        }
        catch (...)
        {}
    }

    for (auto& ctx : m_contexts)
    {
        ctx.ioService->stop();
    }
    // Move ALL std::thread handles out of m_contexts before joining anything: after this step no
    // IOServiceContext owns a joinable std::thread, so member teardown is safe even when this
    // destructor itself runs on one of the pool's own worker threads.
    std::vector<std::thread> threads;
    threads.reserve(m_contexts.size());
    for (auto& ctx : m_contexts)
    {
        if (ctx.thread.joinable())
        {
            threads.emplace_back(std::move(ctx.thread));
        }
    }

    for (auto& thread : threads)
    {
        if (!thread.joinable())
        {
            continue;
        }
        if (thread.get_id() == selfId)
        {
            try
            {
                ThreadJoinReaper::instance().add(std::move(thread));
            }
            catch (...)
            {
                // Only reachable on catastrophic reaper thread creation failure: never leave a
                // joinable std::thread member to terminate during unwinding.
                if (thread.joinable())
                {
                    thread.detach();
                }
            }
        }
        else
        {
            try
            {
                thread.join();
            }
            catch (...)
            {}
        }
    }
}

bool IOServicePool::isPoolThread(std::thread::id id) const noexcept
{
    return std::ranges::binary_search(m_threadIds, id);
}

std::shared_ptr<IOServicePool::IOService>& IOServicePool::getIOService()
{
    auto idx = (m_nextIOService.fetch_add(1) % m_contexts.size());
    return m_contexts[idx].ioService;
}

bcos::IOServicePool::IOServiceContext::IOServiceContext(std::shared_ptr<IOService> _ioService)
  : ioService(std::move(_ioService)), work(this->ioService->get_executor())
{}

void Strand::Impl::kick()
{
    auto self = pool.lock();
    if (!self)
    {
        // Pool is gone — clear queue and reset count.
        std::lock_guard<std::mutex> lock(mutex);
        queue.clear();
        count_.store(0, std::memory_order_release);
        return;
    }
    // Capture a shared_ptr to Impl so that the queue / mutex / count_ stay
    // alive even if the owning Strand is destroyed before this handler runs.
    std::shared_ptr<Impl> impl = shared_from_this();
    self->post([impl]() { impl->drain(); });
}

void Strand::Impl::drain()
{
    std::function<void()> task;
    {
        std::lock_guard<std::mutex> lock(mutex);
        // Defensive: queue could be empty if kick() was called after
        // the pool expired and cleared everything.  ~Strand() no longer
        // clears the queue, so under normal operation this guard never
        // triggers; it only protects against pool-lifetime edge cases.
        if (queue.empty())
        {
            return;
        }
        task = std::move(queue.front());
        queue.pop_front();
    }
    IOServicePool::safeExecute(std::move(task));

    // Atomically release our "running" slot.  fetch_sub returns the value
    // *before* subtraction.
    if (auto prev = count_.fetch_sub(1, std::memory_order_acq_rel); prev == 1)
    {
        // Only our running slot existed — no new tasks were posted during
        // execution.  If a post() snuck in between fetch_sub and this
        // return, its fetch_add will see prev==0 and kick() a new drain
        // itself, so we don't need to re-check the queue under lock.
        // (The lock-based re-check with fetch_add(1) restore had a race:
        //  post()'s lock+enqueue could land between our fetch_sub and lock,
        //  but its fetch_add could land after our fetch_add(1), causing
        //  neither side to kick — permanently stalling the strand.)
        return;
    }
    // prev > 1: more tasks were definitely enqueued during our execution.
    // No lock needed here — just kick the next drain.
    kick();
}
