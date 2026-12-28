#include "bcos-task/Channel.h"
#include "bcos-task/Wait.h"
#include <boost/test/unit_test.hpp>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace bcos::task;

namespace
{
Channel<int>::Poster inlinePoster()
{
    return [](std::function<void()> f) { f(); };
}

Task<void> sendOne(Channel<std::string>& ch, std::string value, std::promise<bool>& out)
{
    out.set_value(co_await ch.send(std::move(value)));
}

Task<void> sendIntWithFuture(Channel<int>& ch, int value, std::promise<bool>& out)
{
    out.set_value(co_await ch.send(value));
}
}  // namespace

BOOST_AUTO_TEST_SUITE(ChannelTest)

BOOST_AUTO_TEST_CASE(pushThenRecvKeepsOrder)
{
    Channel<int> channel(inlinePoster(), 16);
    channel.push(1);
    channel.push(2);
    channel.push(3);
    auto result = syncWait([](Channel<int>& ch) -> Task<std::vector<int>> {
        std::vector<int> values;
        for (int i = 0; i < 3; ++i)
        {
            values.push_back(co_await ch.recv());
        }
        co_return values;
    }(channel));
    const std::vector<int> expected{1, 2, 3};
    BOOST_CHECK(result == expected);
}

BOOST_AUTO_TEST_CASE(parkedRecvIsWokenByPushFromAnotherThread)
{
    Channel<int> channel(inlinePoster(), 16);
    std::promise<int> received;
    bcos::task::wait([](Channel<int>& ch, std::promise<int>& out) -> Task<void> {
        out.set_value(co_await ch.recv());
    }(channel, received));
    std::thread producer([&channel]() { BOOST_CHECK(channel.push(42)); });
    BOOST_CHECK_EQUAL(received.get_future().get(), 42);
    producer.join();
}

BOOST_AUTO_TEST_CASE(closeWakesParkedRecvAndQueuedValuesDrain)
{
    Channel<int> channel(inlinePoster(), 16);
    channel.push(7);
    channel.push(8);
    channel.close(std::make_exception_ptr(std::runtime_error("peer gone")));
    BOOST_CHECK(!channel.push(9));

    auto result = syncWait([](Channel<int>& ch) -> Task<std::vector<int>> {
        std::vector<int> values;
        try
        {
            while (true)
            {
                values.push_back(co_await ch.recv());
            }
        }
        catch (const std::exception& e)
        {
            BOOST_CHECK_EQUAL(e.what(), std::string("peer gone"));
        }
        co_return values;
    }(channel));
    const std::vector<int> expected{7, 8};
    BOOST_CHECK(result == expected);

    std::promise<std::string> failure;
    Channel<int> parked(inlinePoster(), 1);
    bcos::task::wait([](Channel<int>& ch, std::promise<std::string>& out) -> Task<void> {
        try
        {
            co_await ch.recv();
        }
        catch (const std::exception& e)
        {
            out.set_value(e.what());
        }
    }(parked, failure));
    parked.close(std::make_exception_ptr(std::runtime_error("stopped")));
    BOOST_CHECK_EQUAL(failure.get_future().get(), "stopped");
}

BOOST_AUTO_TEST_CASE(cancelDropsQueueAndWakesParkedConsumersAndProducersImmediately)
{
    auto sizeOf = [](const std::string& v) { return v.size(); };
    Channel<std::string> channel(inlinePoster(), 4, 100, sizeOf);
    channel.push(std::string("abc"));
    channel.push(std::string("defgh"));
    BOOST_CHECK_EQUAL(channel.stats().count, 2);
    BOOST_CHECK_GT(channel.stats().bytes, 0);

    channel.cancel(std::make_exception_ptr(std::runtime_error("cancelled")));
    BOOST_CHECK(channel.closed());
    BOOST_CHECK_EQUAL(channel.stats().count, 0);
    BOOST_CHECK_EQUAL(channel.stats().bytes, 0);

    bool threw = false;
    try
    {
        (void)syncWait(channel.recv());
    }
    catch (const std::exception& e)
    {
        threw = std::string(e.what()) == "cancelled";
    }
    BOOST_CHECK(threw);
    BOOST_CHECK(!channel.push(std::string("x")));

    Channel<int> full(inlinePoster(), 1);
    full.push(1);
    std::promise<bool> prodResult;
    bcos::task::wait([](Channel<int>& ch, std::promise<bool>& out) -> Task<void> {
        out.set_value(co_await ch.send(2));
    }(full, prodResult));
    full.cancel(std::make_exception_ptr(std::runtime_error("stop")));
    BOOST_CHECK(!prodResult.get_future().get());

    std::promise<std::string> parkedRecvErr;
    Channel<int> emptyOpen(inlinePoster(), 2);
    bcos::task::wait([](Channel<int>& ch, std::promise<std::string>& out) -> Task<void> {
        try
        {
            (void)co_await ch.recv();
            out.set_value("unexpected");
        }
        catch (const std::exception& e)
        {
            out.set_value(e.what());
        }
    }(emptyOpen, parkedRecvErr));
    emptyOpen.cancel(std::make_exception_ptr(std::runtime_error("stop now")));
    BOOST_CHECK_EQUAL(parkedRecvErr.get_future().get(), "stop now");
}

BOOST_AUTO_TEST_CASE(failedPushPreservesValueAndByteBudget)
{
    Channel<std::string> channel(
        inlinePoster(), 2, 10, [](const std::string& value) { return value.size(); });
    BOOST_CHECK(channel.push(std::string("123456")));
    auto value = std::string("12345");
    BOOST_CHECK(!channel.push(value));
    BOOST_CHECK_EQUAL(value, "12345");
    BOOST_CHECK(channel.push(std::string("1234")));
    BOOST_CHECK(!channel.push(value));
    BOOST_CHECK_EQUAL(value, "12345");
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), "123456");
    BOOST_CHECK(channel.push(value));
}

BOOST_AUTO_TEST_CASE(sendCompletesEnqueueBeforeWakingParkedProducer)
{
    Channel<std::string> channel(
        inlinePoster(), 16, 10, [](const std::string& value) { return value.size(); });
    BOOST_CHECK(channel.push("12345"));
    BOOST_CHECK(channel.push("12345"));

    std::promise<bool> sent;
    auto future = sent.get_future();
    bcos::task::wait(sendOne(channel, std::string("123456"), sent));

    BOOST_CHECK_EQUAL(syncWait(channel.recv()), "12345");
    BOOST_CHECK(future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready);

    BOOST_CHECK_EQUAL(syncWait(channel.recv()), "12345");
    BOOST_CHECK(future.get());
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), "123456");
}

BOOST_AUTO_TEST_CASE(sendOversizeReturnsFalseWithoutClosingOrParking)
{
    Channel<std::string> channel(
        inlinePoster(), 16, 10, [](const std::string& value) { return value.size(); });
    BOOST_CHECK(!syncWait(channel.send(std::string(20, 'x'))));
    BOOST_CHECK(!channel.closed());
    BOOST_CHECK_EQUAL(channel.stats().producerWaiters, 0);
    BOOST_CHECK(channel.push("ok"));
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), "ok");
}

BOOST_AUTO_TEST_CASE(producersNeverBargePastUnsatisfiedHead)
{
    Channel<int> channel(
        inlinePoster(), 8, 100, [](const int& value) { return static_cast<std::size_t>(value); });
    channel.push(50);
    channel.push(45);

    std::promise<bool> firstSent;
    std::promise<bool> secondSent;
    auto firstFuture = firstSent.get_future();
    auto secondFuture = secondSent.get_future();
    bcos::task::wait(sendIntWithFuture(channel, 60, firstSent));
    bcos::task::wait(sendIntWithFuture(channel, 5, secondSent));
    BOOST_CHECK_EQUAL(channel.stats().producerWaiters, 2);

    BOOST_CHECK_EQUAL(syncWait(channel.recv()), 50);
    BOOST_CHECK(firstFuture.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready);
    BOOST_CHECK(secondFuture.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready);

    BOOST_CHECK_EQUAL(syncWait(channel.recv()), 45);
    BOOST_CHECK(firstFuture.get());
    BOOST_CHECK(secondFuture.get());
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), 60);
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), 5);
}

BOOST_AUTO_TEST_CASE(twoConsumersReceiveWithoutDisplacement)
{
    Channel<int> channel(inlinePoster(), 16);
    std::promise<int> first;
    std::promise<int> second;
    bcos::task::wait([](Channel<int>& ch, std::promise<int>& out) -> Task<void> {
        out.set_value(co_await ch.recv());
    }(channel, first));
    bcos::task::wait([](Channel<int>& ch, std::promise<int>& out) -> Task<void> {
        out.set_value(co_await ch.recv());
    }(channel, second));
    BOOST_CHECK_EQUAL(channel.stats().consumerWaiters, 2);
    channel.push(11);
    channel.push(22);
    BOOST_CHECK_EQUAL(first.get_future().get(), 11);
    BOOST_CHECK_EQUAL(second.get_future().get(), 22);
    BOOST_CHECK_EQUAL(channel.stats().consumerWaiters, 0);
}

namespace
{
Task<std::size_t> drainUntilClosed(Channel<int>& ch, std::vector<std::atomic<int>>& seen)
{
    std::size_t count = 0;
    try
    {
        while (true)
        {
            int value = co_await ch.recv();
            seen[static_cast<std::size_t>(value)].fetch_add(1, std::memory_order_relaxed);
            ++count;
        }
    }
    catch (const std::exception&)
    {
    }
    co_return count;
}

Task<void> produceMany(Channel<int>& ch, int begin, int end)
{
    for (int i = begin; i < end; ++i)
    {
        if (!co_await ch.send(i))
        {
            co_return;
        }
    }
}
}  // namespace

BOOST_AUTO_TEST_CASE(mpmcStressDeliversEveryItemExactlyOnce)
{
    constexpr int producerCount = 4;
    constexpr int perProducer = 3000;
    constexpr int total = producerCount * perProducer;
    std::vector<std::atomic<int>> seen(total);
    for (auto& entry : seen)
    {
        entry.store(0);
    }

    auto channel = std::make_shared<Channel<int>>(inlinePoster(), 64);
    std::vector<std::thread> consumers;
    std::vector<std::size_t> received(producerCount, 0);
    for (int i = 0; i < producerCount; ++i)
    {
        consumers.emplace_back([&, i]() {
            received[static_cast<std::size_t>(i)] =
                bcos::task::syncWait(drainUntilClosed(*channel, seen));
        });
    }

    std::vector<std::thread> producers;
    for (int p = 0; p < producerCount; ++p)
    {
        producers.emplace_back([&, p]() {
            bcos::task::syncWait(produceMany(*channel, p * perProducer, (p + 1) * perProducer));
        });
    }
    for (auto& t : producers)
    {
        t.join();
    }
    channel->close();
    for (auto& t : consumers)
    {
        t.join();
    }

    std::size_t sum = 0;
    for (auto count : received)
    {
        sum += count;
    }
    BOOST_CHECK_EQUAL(sum, static_cast<std::size_t>(total));
    for (int i = 0; i < total; ++i)
    {
        BOOST_CHECK_EQUAL(seen[static_cast<std::size_t>(i)].load(), 1);
    }
}

BOOST_AUTO_TEST_CASE(posterFailureFallsBackToInlineResumeForBothSides)
{
    auto throwingPoster = [](std::function<void()>) {
        throw std::runtime_error("poster failure");
    };

    Channel<int> consumerSide(throwingPoster, 4);
    std::promise<int> got;
    bcos::task::wait([](Channel<int>& ch, std::promise<int>& out) -> Task<void> {
        out.set_value(co_await ch.recv());
    }(consumerSide, got));
    BOOST_CHECK_NO_THROW(consumerSide.push(77));
    BOOST_CHECK_EQUAL(got.get_future().get(), 77);

    Channel<int> producerSide(throwingPoster, 1);
    producerSide.push(1);
    std::promise<bool> sent;
    bcos::task::wait([](Channel<int>& ch, std::promise<bool>& out) -> Task<void> {
        out.set_value(co_await ch.send(2, [](std::function<void()>) {
            throw std::runtime_error("producer poster failure");
        }));
    }(producerSide, sent));
    BOOST_CHECK_EQUAL(syncWait(producerSide.recv()), 1);
    BOOST_CHECK(sent.get_future().get());
    BOOST_CHECK_EQUAL(syncWait(producerSide.recv()), 2);
}

BOOST_AUTO_TEST_CASE(closeWakesAllProducersEvenWhenPosterThrows)
{
    for (bool throwFromPoster : {false, true})
    {
        Channel<int> channel(
            [throwFromPoster](std::function<void()> wake) {
                if (throwFromPoster)
                {
                    throw std::runtime_error("poster failure");
                }
                wake();
            },
            1);
        channel.push(1);
        std::promise<bool> first;
        std::promise<bool> second;
        bcos::task::wait([](Channel<int>& ch, std::promise<bool>& out) -> Task<void> {
            out.set_value(co_await ch.send(2));
        }(channel, first));
        bcos::task::wait([](Channel<int>& ch, std::promise<bool>& out) -> Task<void> {
            out.set_value(co_await ch.send(3));
        }(channel, second));
        BOOST_CHECK_NO_THROW(channel.close());
        BOOST_CHECK(!first.get_future().get());
        BOOST_CHECK(!second.get_future().get());
        BOOST_CHECK(!syncWait(channel.send(4)));
    }
}

BOOST_AUTO_TEST_CASE(escapingDetachedConsumerExceptionIsContainedAndFramesReclaimed)
{
    Channel<int> channel(inlinePoster(), 16);
    bcos::task::wait([](Channel<int>& ch) -> Task<void> {
        int v = co_await ch.recv();
        if (v == 42)
        {
            throw std::runtime_error("consumer escaped");
        }
    }(channel));
    BOOST_CHECK_NO_THROW(channel.push(42));
    BOOST_CHECK(detail::escapedFrameRegistry().frames.empty());
    BOOST_CHECK(channel.push(43));
}

BOOST_AUTO_TEST_CASE(destroyedParkedConsumerUnregisters)
{
    Channel<int> channel(inlinePoster(), 16);
    {
        auto pump = [](Channel<int>& ch) -> Task<void> { (void)co_await ch.recv(); }(channel);
        pump.start();
    }
    BOOST_CHECK_EQUAL(channel.stats().consumerWaiters, 0);
    BOOST_CHECK(channel.push(42));
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), 42);
}

BOOST_AUTO_TEST_CASE(destroyedParkedProducerUnregisters)
{
    Channel<int> channel(inlinePoster(), 1);
    channel.push(1);
    {
        auto producer = [](Channel<int>& ch) -> Task<void> { (void)co_await ch.send(2); }(channel);
        producer.start();
        BOOST_CHECK_EQUAL(channel.stats().producerWaiters, 1);
    }
    BOOST_CHECK_EQUAL(channel.stats().producerWaiters, 0);
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), 1);
    BOOST_CHECK(channel.push(2));
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), 2);
}

BOOST_AUTO_TEST_CASE(channelCanBeDestroyedWhileConsumerParked)
{
    auto channel = std::make_unique<Channel<int>>(inlinePoster(), 16);
    auto pump = [](Channel<int>& ch) -> Task<void> { (void)co_await ch.recv(); }(*channel);
    pump.start();
    channel.reset();
}

BOOST_AUTO_TEST_CASE(fastPathSendRecvDoesNotInvokePoster)
{
    std::atomic<int> posterCalls{0};
    Channel<int> channel(
        [&posterCalls](std::function<void()> f) {
            posterCalls.fetch_add(1);
            f();
        },
        128);
    BOOST_CHECK(channel.push(0));
    BOOST_CHECK_EQUAL(posterCalls.load(), 0);

    auto result = syncWait([](Channel<int>& ch) -> Task<std::pair<int, int>> {
        int sum = 0;
        int count = 0;
        for (int i = 1; i <= 10000; ++i)
        {
            sum += co_await ch.recv();
            if (!co_await ch.send(i))
            {
                co_return std::make_pair(sum, -1);
            }
            ++count;
        }
        co_return std::make_pair(sum, count);
    }(channel));
    BOOST_CHECK_EQUAL(result.second, 10000);
    BOOST_CHECK_EQUAL(result.first, (10000 * 9999) / 2);
    BOOST_CHECK_EQUAL(posterCalls.load(), 0);
}


namespace
{
Task<std::size_t> batchOnce(Channel<int>& ch, std::size_t maxItems, std::promise<std::vector<int>>& out)
{
    std::vector<int> batch;
    batch.reserve(maxItems);
    std::size_t count = co_await ch.recvBatch(batch, maxItems);
    std::vector<int> copy(batch.begin(), batch.end());
    out.set_value(std::move(copy));
    co_return count;
}
}  // namespace

BOOST_AUTO_TEST_CASE(recvBatchReturnsUpToMaxAndReusesBuffer)
{
    Channel<int> channel(inlinePoster(), 16);
    for (int i = 1; i <= 10; ++i)
    {
        channel.push(i);
    }
    auto result = syncWait([](Channel<int>& ch) -> Task<std::vector<std::vector<int>>> {
        std::vector<int> buf;
        buf.reserve(4);
        std::vector<std::vector<int>> all;
        for (int round = 0; round < 3; ++round)
        {
            std::size_t n = co_await ch.recvBatch(buf, 4);
            BOOST_CHECK_EQUAL(n, buf.size());
            all.push_back(buf);
        }
        co_return all;
    }(channel));
    BOOST_REQUIRE_EQUAL(result.size(), 3U);
    BOOST_CHECK_EQUAL(result[0][0], 1);
    BOOST_CHECK_EQUAL(result[0].size(), 4U);
    BOOST_CHECK_EQUAL(result[1][0], 5);
    BOOST_CHECK_EQUAL(result[2].size(), 2U);
    BOOST_CHECK_EQUAL(result[2][0], 9);
    BOOST_CHECK_EQUAL(result[2][1], 10);
}

BOOST_AUTO_TEST_CASE(recvBatchAccumulatesItemsQueuedBeforeAsyncWakeRuns)
{
    std::vector<std::function<void()>> posted;
    Channel<int> channel([&posted](std::function<void()> f) { posted.push_back(std::move(f)); }, 16);
    std::promise<std::vector<int>> got;
    bcos::task::wait(batchOnce(channel, 8, got));
    BOOST_CHECK_EQUAL(channel.stats().consumerWaiters, 1);

    // Producer items must all land in ring and batch consumer drains all of them on resume.
    BOOST_CHECK(channel.push(1));
    BOOST_CHECK(channel.push(2));
    BOOST_CHECK(channel.push(3));
    BOOST_CHECK_EQUAL(channel.stats().consumerWaiters, 0);
    BOOST_REQUIRE(!posted.empty());
    auto wake = posted.front();
    wake();
    auto values = got.get_future().get();
    BOOST_CHECK_EQUAL(values.size(), 3U);
    BOOST_CHECK(values[0] == 1 && values[1] == 2 && values[2] == 3);
    BOOST_CHECK_EQUAL(channel.size(), 0);
}

BOOST_AUTO_TEST_CASE(recvBatchCloseDrainsThenThrowsAndCancelDrops)
{
    Channel<int> channel(inlinePoster(), 16);
    for (int i = 0; i < 5; ++i)
    {
        channel.push(i);
    }
    channel.close(std::make_exception_ptr(std::runtime_error("closed")));

    auto drain = syncWait([](Channel<int>& ch) -> Task<std::vector<int>> {
        std::vector<int> buf;
        std::vector<int> all;
        while (true)
        {
            try
            {
                std::size_t n = co_await ch.recvBatch(buf, 2);
                all.insert(all.end(), buf.begin(), buf.end());
                if (n == 0)
                {
                    break;
                }
            }
            catch (const std::exception& e)
            {
                BOOST_CHECK_EQUAL(std::string(e.what()), "closed");
                break;
            }
        }
        co_return all;
    }(channel));
    BOOST_REQUIRE_EQUAL(drain.size(), 5U);
    for (int i = 0; i < 5; ++i)
    {
        BOOST_CHECK_EQUAL(drain[i], i);
    }

    Channel<int> cancellable(inlinePoster(), 16);
    cancellable.push(1);
    cancellable.push(2);
    cancellable.cancel(std::make_exception_ptr(std::runtime_error("cancel")));
    bool threw = false;
    try
    {
        std::vector<int> buf;
        (void)syncWait([](Channel<int>& ch, std::vector<int>& out) -> Task<std::size_t> {
            co_return co_await ch.recvBatch(out, 4);
        }(cancellable, buf));
    }
    catch (const std::exception& e)
    {
        threw = std::string(e.what()) == "cancel";
    }
    BOOST_CHECK(threw);
    BOOST_CHECK_EQUAL(cancellable.size(), 0);
}

BOOST_AUTO_TEST_CASE(destroyedParkedBatchConsumerUnregisters)
{
    Channel<int> channel(inlinePoster(), 16);
    {
        std::vector<int> buf;
        auto pump = [](Channel<int>& ch, std::vector<int>& out) -> Task<void> {
            (void)co_await ch.recvBatch(out, 4);
        }(channel, buf);
        pump.start();
        BOOST_CHECK_EQUAL(channel.stats().consumerWaiters, 1);
    }
    BOOST_CHECK_EQUAL(channel.stats().consumerWaiters, 0);
    BOOST_CHECK(channel.push(1));
}

BOOST_AUTO_TEST_CASE(mixedSingleAndBatchConsumersExactOnce)
{
    constexpr int total = 6000;
    std::vector<std::atomic<int>> seen(total);
    for (auto& s : seen)
    {
        s.store(0);
    }
    auto channel = std::make_shared<Channel<int>>(inlinePoster(), 32);

    std::vector<std::thread> consumers;
    for (int c = 0; c < 4; ++c)
    {
        consumers.emplace_back([&, c]() {
            if (c % 2 == 0)
            {
                bcos::task::syncWait(drainUntilClosed(*channel, seen));
            }
            else
            {
                auto batchDrain = [](Channel<int>& ch, std::vector<std::atomic<int>>& s) -> Task<void> {
                    std::vector<int> buf;
                    buf.reserve(8);
                    try
                    {
                        while (true)
                        {
                            (void)co_await ch.recvBatch(buf, 8);
                            for (int v : buf)
                            {
                                s[static_cast<std::size_t>(v)].fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                    }
                    catch (...)
                    {
                    }
                    co_return;
                };
                bcos::task::syncWait(batchDrain(*channel, seen));
            }
        });
    }

    std::vector<std::thread> producers;
    for (int p = 0; p < 2; ++p)
    {
        producers.emplace_back([&, p]() {
            bcos::task::syncWait(produceMany(*channel, p * 3000, (p + 1) * 3000));
        });
    }
    for (auto& t : producers)
    {
        t.join();
    }
    channel->close();
    for (auto& t : consumers)
    {
        t.join();
    }
    for (int i = 0; i < total; ++i)
    {
        BOOST_CHECK_EQUAL(seen[static_cast<std::size_t>(i)].load(), 1);
    }
}

BOOST_AUTO_TEST_SUITE_END()
