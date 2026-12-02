#include "bcos-task/Channel.h"
#include "bcos-task/Wait.h"
#include <boost/test/unit_test.hpp>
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

BOOST_AUTO_TEST_CASE(failedPushPreservesValueAndByteBudget)
{
    Channel<std::string> channel(
        inlinePoster(), 2, 10, [](const std::string& value) { return value.size(); });
    BOOST_CHECK(channel.push(std::string("123456")));
    auto value = std::string("12345");
    BOOST_CHECK(!channel.push(value));
    BOOST_CHECK_EQUAL(value, "12345");
    BOOST_CHECK(channel.push(std::string("1234")));
    BOOST_CHECK(!syncWait(channel.waitWritable(11)));
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), "123456");
    BOOST_CHECK(channel.push(value));
}

BOOST_AUTO_TEST_CASE(parkedProducerWakesWhenItsBytesFit)
{
    Channel<std::string> channel(
        inlinePoster(), 16, 10, [](const std::string& value) { return value.size(); });
    channel.push("12345");
    channel.push("12345");
    std::promise<bool> writable;
    bcos::task::wait([](Channel<std::string>& ch, std::promise<bool>& out) -> Task<void> {
        out.set_value(co_await ch.waitWritable(6));
        BOOST_CHECK(ch.push(std::string("123456")));
    }(channel, writable));
    auto future = writable.get_future();
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), "12345");
    BOOST_CHECK(future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready);
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), "12345");
    BOOST_CHECK(future.get());
}

BOOST_AUTO_TEST_CASE(parkedProducersWakeInFifoOrder)
{
    Channel<int> channel(inlinePoster(), 1);
    channel.push(1);
    std::promise<bool> first;
    std::promise<bool> second;
    auto firstResult = first.get_future();
    auto secondResult = second.get_future();
    auto producer = [](Channel<int>& ch, int value, std::promise<bool>& out) -> Task<void> {
        while (!ch.push(value))
        {
            if (!co_await ch.waitWritable())
            {
                out.set_value(false);
                co_return;
            }
        }
        out.set_value(true);
    };
    bcos::task::wait(producer(channel, 2, first));
    bcos::task::wait(producer(channel, 3, second));
    BOOST_CHECK_EQUAL(channel.stats().producerWaiters, 2);
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), 1);
    BOOST_CHECK(firstResult.get());
    BOOST_CHECK(secondResult.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready);
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), 2);
    BOOST_CHECK(secondResult.get());
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), 3);
    BOOST_CHECK_EQUAL(channel.stats().producerWaiters, 0);
}

BOOST_AUTO_TEST_CASE(fifoProducerDoesNotSkipUnsatisfiedHead)
{
    Channel<int> channel(
        inlinePoster(), 8, 100, [](const int& value) { return static_cast<std::size_t>(value); });
    channel.push(10);
    channel.push(90);
    bool largeDone = false;
    bool smallDone = false;
    auto producer = [](Channel<int>& ch, int value, bool& done) -> Task<void> {
        while (!ch.push(value))
        {
            if (!co_await ch.waitWritable(static_cast<std::size_t>(value)))
            {
                co_return;
            }
        }
        done = true;
    };
    bcos::task::wait(producer(channel, 20, largeDone));
    bcos::task::wait(producer(channel, 10, smallDone));
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), 10);
    BOOST_CHECK(!largeDone);
    BOOST_CHECK(!smallDone);
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), 90);
    BOOST_CHECK(largeDone);
    BOOST_CHECK(!smallDone);
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), 20);
    BOOST_CHECK(smallDone);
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
        auto firstResult = first.get_future();
        auto secondResult = second.get_future();
        auto producer = [](Channel<int>& ch, std::promise<bool>& out) -> Task<void> {
            out.set_value(co_await ch.waitWritable());
        };
        bcos::task::wait(producer(channel, first));
        bcos::task::wait(producer(channel, second));
        BOOST_CHECK_NO_THROW(channel.close());
        BOOST_CHECK(!firstResult.get());
        BOOST_CHECK(!secondResult.get());
        BOOST_CHECK(!syncWait(channel.waitWritable()));
    }
}

BOOST_AUTO_TEST_CASE(secondRecvDisplacesFirstWaiter)
{
    Channel<int> channel(inlinePoster(), 16);
    std::promise<std::string> first;
    std::promise<int> second;
    bcos::task::wait([](Channel<int>& ch, std::promise<std::string>& out) -> Task<void> {
        try
        {
            co_await ch.recv();
        }
        catch (const std::exception& e)
        {
            out.set_value(e.what());
        }
    }(channel, first));
    bcos::task::wait([](Channel<int>& ch, std::promise<int>& out) -> Task<void> {
        out.set_value(co_await ch.recv());
    }(channel, second));
    BOOST_CHECK_EQUAL(first.get_future().get(), "channel waiter displaced by a second recv()");
    channel.push(7);
    BOOST_CHECK_EQUAL(second.get_future().get(), 7);
}

BOOST_AUTO_TEST_CASE(destroyedParkedConsumerUnregisters)
{
    Channel<int> channel(inlinePoster(), 16);
    {
        auto pump = [](Channel<int>& ch) -> Task<void> { (void)co_await ch.recv(); }(channel);
        pump.start();
    }
    BOOST_CHECK(channel.push(42));
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), 42);
}

BOOST_AUTO_TEST_CASE(destroyedParkedProducerUnregisters)
{
    Channel<int> channel(inlinePoster(), 1);
    channel.push(1);
    {
        auto producer = [](Channel<int>& ch) -> Task<void> { (void)co_await ch.waitWritable(); }(
                                                 channel);
        producer.start();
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

BOOST_AUTO_TEST_CASE(displacedWaiterThrowingInlineLeavesNoDanglingSlot)
{
    Channel<int> channel(inlinePoster(), 16);
    std::promise<std::string> observed;
    auto first = [](Channel<int>& ch) -> Task<void> { (void)co_await ch.recv(); }(channel);
    first.start();
    auto second = [](Channel<int>& ch, std::promise<std::string>& out) -> Task<void> {
        try
        {
            (void)co_await ch.recv();
        }
        catch (const std::exception& e)
        {
            out.set_value(e.what());
        }
    }(channel, observed);
    second.start();
    BOOST_CHECK_EQUAL(observed.get_future().get(), "channel waiter displaced by a second recv()");
    BOOST_CHECK(channel.push(7));
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), 7);
}

BOOST_AUTO_TEST_SUITE_END()
