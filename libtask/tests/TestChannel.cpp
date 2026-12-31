#include "bcos-task/Channel.h"
#include "bcos-task/Wait.h"
#include <boost/test/unit_test.hpp>
#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

void taskTestFailAllocationAfter(std::size_t count);
void taskTestResetAllocationFailure();

namespace
{
struct AllocationFailureGuard
{
    explicit AllocationFailureGuard(std::size_t count) { taskTestFailAllocationAfter(count); }
    ~AllocationFailureGuard() { taskTestResetAllocationFailure(); }
};
}  // namespace

using namespace bcos::task;

namespace
{
Task<void> sendStringWithFuture(
    Channel<std::string>& ch, std::string value, std::size_t bytes, std::promise<bool>& out)
{
    out.set_value(co_await ch.send(std::move(value), bytes));
}

Task<void> sendIntWithFuture(
    Channel<int>& ch, int value, std::size_t bytes, std::promise<bool>& out)
{
    out.set_value(co_await ch.send(value, bytes));
}

Task<void> recvStringWithFuture(Channel<std::string>& ch, std::promise<std::string>& out)
{
    auto result = co_await ch.recv();
    if (result)
    {
        out.set_value(std::move(*result.value));
    }
    else
    {
        out.set_value({});
    }
}

Task<void> recvErrorWithFuture(Channel<int>& ch, std::promise<ChannelError>& out)
{
    auto result = co_await ch.recv();
    out.set_value(result.error);
}

Task<std::size_t> drainUntilSentinel(Channel<int>& ch, std::vector<std::atomic<int>>& seen)
{
    std::size_t count = 0;
    while (true)
    {
        auto result = co_await ch.recv();
        if (!result)
        {
            break;
        }
        int value = *result.value;
        if (value < 0)
        {
            break;
        }
        seen[static_cast<std::size_t>(value)].fetch_add(1, std::memory_order_relaxed);
        ++count;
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

Task<void> recvStoreValue(Channel<int>& ch, int& out, std::atomic<int>& done)
{
    auto result = co_await ch.recv();
    if (result)
    {
        out = *result.value;
        done.store(1, std::memory_order_relaxed);
    }
}

Task<void> recvAndResetTask(
    Channel<int>& ch, std::optional<Task<void>>& other, std::atomic<int>& done)
{
    (void)co_await ch.recv();
    other.reset();
    done.store(1, std::memory_order_release);
}

Task<void> sendAndResetTask(
    Channel<int>& ch, int value, std::optional<Task<void>>& other, std::atomic<int>& done)
{
    (void)co_await ch.send(value);
    other.reset();
    done.store(1, std::memory_order_release);
}

Task<void> sendStoreResult(Channel<int>& ch, int value, std::atomic<int>& result)
{
    bool ok = co_await ch.send(value);
    result.store(ok ? 1 : 0, std::memory_order_release);
}

Task<void> sendSizeResult(Channel<std::size_t>& ch, std::size_t value, std::atomic<int>& result)
{
    result.store(co_await ch.send(value, value) ? 1 : 0, std::memory_order_release);
}

Task<void> produceSequence(Channel<int>& ch, int count, std::atomic<int>& sent)
{
    for (int i = 0; i < count; ++i)
    {
        if (!co_await ch.send(i))
        {
            co_return;
        }
        sent.store(i + 1, std::memory_order_release);
    }
}

Task<void> consumeSequence(
    Channel<int>& ch, int count, std::atomic<int>& received, std::atomic<int>& mismatches)
{
    for (int i = 0; i < count; ++i)
    {
        auto result = co_await ch.recv();
        if (!result || *result.value != i)
        {
            mismatches.fetch_add(1, std::memory_order_relaxed);
        }
        received.store(i + 1, std::memory_order_release);
    }
}
}  // namespace

BOOST_AUTO_TEST_SUITE(ChannelTest)

BOOST_AUTO_TEST_CASE(pushThenRecvKeepsOrder)
{
    Channel<int> channel(16);
    channel.push(1);
    channel.push(2);
    channel.push(3);
    auto result = syncWait([](Channel<int>& ch) -> Task<std::vector<int>> {
        std::vector<int> values;
        for (int i = 0; i < 3; ++i)
        {
            auto received = co_await ch.recv();
            values.push_back(*received.value);
        }
        co_return values;
    }(channel));
    const std::vector<int> expected{1, 2, 3};
    BOOST_CHECK(result == expected);
}

BOOST_AUTO_TEST_CASE(parkedRecvIsWokenByPushFromAnotherThread)
{
    Channel<int> channel(16);
    std::promise<int> received;
    bcos::task::wait([](Channel<int>& ch, std::promise<int>& out) -> Task<void> {
        auto result = co_await ch.recv();
        out.set_value(*result.value);
    }(channel, received));
    std::thread producer([&channel]() { BOOST_CHECK(channel.push(42)); });
    BOOST_CHECK_EQUAL(received.get_future().get(), 42);
    producer.join();
}

BOOST_AUTO_TEST_CASE(closeAndCancelDropQueueAndWakeWaiters)
{
    Channel<std::string> channel(4, 100);
    channel.push(std::string("abc"), 3);
    channel.push(std::string("defgh"), 5);
    BOOST_CHECK_EQUAL(channel.stats().count, 2);
    BOOST_CHECK_EQUAL(channel.stats().bytes, 8);

    channel.close();
    BOOST_CHECK(channel.closed());
    BOOST_CHECK_EQUAL(channel.stats().count, 0);
    BOOST_CHECK_EQUAL(channel.stats().bytes, 0);
    auto closedResult = syncWait(channel.recv());
    BOOST_CHECK(!closedResult);
    BOOST_CHECK(closedResult.error == ChannelError::Closed);
    BOOST_CHECK(!channel.push(std::string("x"), 1));

    Channel<int> full(1);
    full.push(1);
    std::promise<bool> prodResult;
    bcos::task::wait(sendIntWithFuture(full, 2, 1, prodResult));
    full.cancel();
    BOOST_CHECK(!prodResult.get_future().get());

    Channel<int> parked(2);
    std::promise<ChannelError> receiveResult;
    bcos::task::wait(recvErrorWithFuture(parked, receiveResult));
    parked.cancel();
    BOOST_CHECK(receiveResult.get_future().get() == ChannelError::Cancelled);
}

BOOST_AUTO_TEST_CASE(failedPushPreservesValueAndByteBudget)
{
    Channel<std::string> channel(2, 10);
    BOOST_CHECK(channel.push(std::string("123456"), 6));
    auto value = std::string("12345");
    BOOST_CHECK(!channel.push(value, 5));
    BOOST_CHECK_EQUAL(value, "12345");
    BOOST_CHECK(channel.push(std::string("1234"), 4));
    BOOST_CHECK(!channel.push(value, 5));
    BOOST_CHECK_EQUAL(value, "12345");
    BOOST_CHECK_EQUAL(*syncWait(channel.recv()).value, "123456");
    BOOST_CHECK(channel.push(value, 5));
}

BOOST_AUTO_TEST_CASE(pushRejectsSizeOverflowWithoutWrappingByteBudget)
{
    Channel<std::string> channel(2, 10);
    BOOST_REQUIRE(channel.push("1", 1));
    auto huge = std::string("huge");
    BOOST_CHECK(!channel.push(huge, std::numeric_limits<std::size_t>::max()));
    BOOST_CHECK_EQUAL(huge, "huge");
    BOOST_CHECK_EQUAL(channel.stats().count, 1U);
    BOOST_CHECK_EQUAL(channel.stats().bytes, 1U);
    BOOST_CHECK_EQUAL(*syncWait(channel.recv()).value, "1");
}

BOOST_AUTO_TEST_CASE(sendCompletesEnqueueBeforeWakingParkedProducer)
{
    Channel<std::string> channel(16, 10);
    BOOST_CHECK(channel.push("12345", 5));
    BOOST_CHECK(channel.push("12345", 5));

    std::promise<bool> sent;
    auto future = sent.get_future();
    bcos::task::wait(sendStringWithFuture(channel, "123456", 6, sent));

    BOOST_CHECK_EQUAL(*syncWait(channel.recv()).value, "12345");
    BOOST_CHECK(future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready);
    BOOST_CHECK_EQUAL(*syncWait(channel.recv()).value, "12345");
    BOOST_CHECK(future.get());
    BOOST_CHECK_EQUAL(*syncWait(channel.recv()).value, "123456");
}

BOOST_AUTO_TEST_CASE(sendWakesAfterSingleSlotIsFreed)
{
    Channel<int> channel(16);
    for (int i = 0; i < 16; ++i)
    {
        BOOST_REQUIRE(channel.push(i));
    }
    std::promise<bool> sent;
    auto future = sent.get_future();
    bcos::task::wait(sendIntWithFuture(channel, 16, 1, sent));
    BOOST_REQUIRE_EQUAL(channel.stats().producerWaiters, 1U);

    BOOST_CHECK_EQUAL(*syncWait(channel.recv()).value, 0);

    BOOST_CHECK(future.get());
    BOOST_CHECK_EQUAL(channel.stats().producerWaiters, 0U);
    BOOST_CHECK_EQUAL(channel.stats().count, 16U);
}

BOOST_AUTO_TEST_CASE(sendOversizeReturnsFalseWithoutClosingOrParking)
{
    Channel<std::string> channel(16, 10);
    BOOST_CHECK(!syncWait(channel.send(std::string(20, 'x'), 20)));
    BOOST_CHECK(!channel.closed());
    BOOST_CHECK_EQUAL(channel.stats().producerWaiters, 0);
    BOOST_CHECK(channel.push("ok", 2));
    BOOST_CHECK_EQUAL(*syncWait(channel.recv()).value, "ok");
}

BOOST_AUTO_TEST_CASE(pushAndSendRejectOversizedDirectHandoff)
{
    auto oversized = std::string("1234");

    Channel<std::string> pushChannel(1, 3);
    std::promise<std::string> pushResult;
    bcos::task::wait(recvStringWithFuture(pushChannel, pushResult));
    BOOST_CHECK(!pushChannel.push(oversized, 4));
    BOOST_CHECK_EQUAL(oversized, "1234");
    BOOST_CHECK(pushChannel.push("ok", 2));
    BOOST_CHECK_EQUAL(pushResult.get_future().get(), "ok");

    Channel<std::string> sendChannel(1, 3);
    std::promise<std::string> sendResult;
    bcos::task::wait(recvStringWithFuture(sendChannel, sendResult));
    BOOST_CHECK(!syncWait(sendChannel.send(oversized, 4)));
    BOOST_CHECK(sendChannel.push("ok", 2));
    BOOST_CHECK_EQUAL(sendResult.get_future().get(), "ok");
}

BOOST_AUTO_TEST_CASE(producersNeverBargePastUnsatisfiedHead)
{
    Channel<int> channel(8, 100);
    channel.push(50, 50);
    channel.push(45, 45);

    std::promise<bool> firstSent;
    std::promise<bool> secondSent;
    auto firstFuture = firstSent.get_future();
    auto secondFuture = secondSent.get_future();
    bcos::task::wait(sendIntWithFuture(channel, 60, 60, firstSent));
    bcos::task::wait(sendIntWithFuture(channel, 5, 5, secondSent));
    BOOST_CHECK_EQUAL(channel.stats().producerWaiters, 2);

    BOOST_CHECK_EQUAL(*syncWait(channel.recv()).value, 50);
    BOOST_CHECK(firstFuture.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready);
    BOOST_CHECK(secondFuture.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready);

    BOOST_CHECK_EQUAL(*syncWait(channel.recv()).value, 45);
    BOOST_CHECK(firstFuture.get());
    BOOST_CHECK(secondFuture.get());
    BOOST_CHECK_EQUAL(*syncWait(channel.recv()).value, 60);
    BOOST_CHECK_EQUAL(*syncWait(channel.recv()).value, 5);
}

BOOST_AUTO_TEST_CASE(twoConsumersReceiveWithoutDisplacement)
{
    Channel<int> channel(16);
    std::promise<int> first;
    std::promise<int> second;
    bcos::task::wait([](Channel<int>& ch, std::promise<int>& out) -> Task<void> {
        auto result = co_await ch.recv();
        out.set_value(*result.value);
    }(channel, first));
    bcos::task::wait([](Channel<int>& ch, std::promise<int>& out) -> Task<void> {
        auto result = co_await ch.recv();
        out.set_value(*result.value);
    }(channel, second));
    channel.push(11);
    channel.push(22);
    BOOST_CHECK_EQUAL(first.get_future().get(), 11);
    BOOST_CHECK_EQUAL(second.get_future().get(), 22);
}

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

    auto channel = std::make_shared<Channel<int>>(64);
    std::vector<std::thread> consumers;
    std::vector<std::size_t> received(producerCount, 0);
    for (int i = 0; i < producerCount; ++i)
    {
        consumers.emplace_back([&, i]() {
            received[static_cast<std::size_t>(i)] =
                bcos::task::syncWait(drainUntilSentinel(*channel, seen));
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
    for (int i = 0; i < producerCount; ++i)
    {
        BOOST_CHECK(bcos::task::syncWait(channel->send(-1)));
    }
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

BOOST_AUTO_TEST_CASE(destroyedParkedConsumerUnregisters)
{
    Channel<int> channel(16);
    {
        auto pump = [](Channel<int>& ch) -> Task<void> { (void)co_await ch.recv(); }(channel);
        pump.start();
    }
    BOOST_CHECK(channel.push(42));
    BOOST_CHECK_EQUAL(*syncWait(channel.recv()).value, 42);
}

BOOST_AUTO_TEST_CASE(destroyedParkedProducerUnregisters)
{
    Channel<int> channel(1);
    channel.push(1);
    {
        auto producer = [](Channel<int>& ch) -> Task<void> { (void)co_await ch.send(2); }(channel);
        producer.start();
        BOOST_CHECK_EQUAL(channel.stats().producerWaiters, 1);
    }
    BOOST_CHECK_EQUAL(channel.stats().producerWaiters, 0);
    BOOST_CHECK_EQUAL(*syncWait(channel.recv()).value, 1);
    BOOST_CHECK(channel.push(2));
    BOOST_CHECK_EQUAL(*syncWait(channel.recv()).value, 2);
}

BOOST_AUTO_TEST_CASE(channelDestructorClosesParkedConsumer)
{
    auto channel = std::make_unique<Channel<int>>(16);
    std::promise<ChannelError> result;
    auto pump = recvErrorWithFuture(*channel, result);
    pump.start();
    channel.reset();
    BOOST_CHECK(result.get_future().get() == ChannelError::Closed);
}

BOOST_AUTO_TEST_CASE(inlineConsumerDestroyingSenderRevokesInitiatorSelfWake)
{
    Channel<int> ch(1);
    std::optional<Task<void>> sender;
    std::atomic<int> consumerDone{0};
    std::atomic<int> sendResult{99};

    auto consumer = recvAndResetTask(ch, sender, consumerDone);
    consumer.start();
    sender.emplace(sendStoreResult(ch, 42, sendResult));
    sender->start();

    BOOST_CHECK(!sender.has_value());
    BOOST_CHECK_EQUAL(consumerDone.load(), 1);
    BOOST_CHECK_EQUAL(sendResult.load(), 99);
}

BOOST_AUTO_TEST_CASE(inlineProducerDestroyingReceiverRevokesInitiatorSelfWake)
{
    Channel<int> ch(1);
    BOOST_REQUIRE(ch.push(1));
    std::optional<Task<void>> receiver;
    std::atomic<int> producerDone{0};
    std::atomic<int> receiveDone{0};
    int out = -1;

    auto producer = sendAndResetTask(ch, 2, receiver, producerDone);
    producer.start();
    receiver.emplace(recvStoreValue(ch, out, receiveDone));
    receiver->start();

    BOOST_CHECK(!receiver.has_value());
    BOOST_CHECK_EQUAL(producerDone.load(), 1);
    BOOST_CHECK_EQUAL(receiveDone.load(), 0);
    BOOST_CHECK_EQUAL(out, -1);
    BOOST_CHECK_EQUAL(*syncWait(ch.recv()).value, 2);
}

BOOST_AUTO_TEST_CASE(closeSkipsReadySiblingRevokedByEarlierWake)
{
    Channel<int> ch(4);
    std::optional<Task<void>> sibling;
    std::atomic<int> firstDone{0};
    std::atomic<int> siblingDone{0};
    int siblingValue = -1;

    auto first = recvAndResetTask(ch, sibling, firstDone);
    first.start();
    sibling.emplace(recvStoreValue(ch, siblingValue, siblingDone));
    sibling->start();

    ch.close();

    BOOST_CHECK_EQUAL(firstDone.load(), 1);
    BOOST_CHECK(!sibling.has_value());
    BOOST_CHECK_EQUAL(siblingDone.load(), 0);
    BOOST_CHECK_EQUAL(siblingValue, -1);
}

BOOST_AUTO_TEST_CASE(inlineDirectHandoffLoopHasBoundedNativeStack)
{
    constexpr int count = 100000;
    Channel<int> ch(1);
    std::atomic<int> sent{0}, received{0}, mismatches{0};
    auto consumer = consumeSequence(ch, count, received, mismatches);
    auto producer = produceSequence(ch, count, sent);
    consumer.start();
    producer.start();

    BOOST_CHECK_EQUAL(sent.load(), count);
    BOOST_CHECK_EQUAL(received.load(), count);
    BOOST_CHECK_EQUAL(mismatches.load(), 0);
}

BOOST_AUTO_TEST_CASE(inlineProducerRefillLoopHasBoundedNativeStack)
{
    constexpr int count = 100000;
    Channel<int> ch(1);
    std::atomic<int> sent{0}, received{0}, mismatches{0};
    auto producer = produceSequence(ch, count, sent);
    auto consumer = consumeSequence(ch, count, received, mismatches);
    producer.start();
    BOOST_REQUIRE_EQUAL(ch.stats().count, 1U);
    BOOST_REQUIRE_EQUAL(ch.stats().producerWaiters, 1U);
    consumer.start();

    BOOST_CHECK_EQUAL(sent.load(), count);
    BOOST_CHECK_EQUAL(received.load(), count);
    BOOST_CHECK_EQUAL(mismatches.load(), 0);
}

BOOST_AUTO_TEST_CASE(parkHandoffRefillAndCloseAllocateNothing)
{
    Channel<int> ch(1);
    AllocationFailureGuard guard(0);

    auto receive = ch.recv();
    BOOST_CHECK(receive.await_suspend(std::noop_coroutine()));
    BOOST_CHECK(ch.push(41));
    auto received = receive.await_resume();
    BOOST_REQUIRE(received);
    BOOST_CHECK_EQUAL(*received.value, 41);

    BOOST_REQUIRE(ch.push(1));
    auto send = ch.send(2);
    BOOST_CHECK(send.await_suspend(std::noop_coroutine()));
    BOOST_CHECK_EQUAL(ch.stats().producerWaiters, 1U);

    auto next = ch.recv();
    BOOST_CHECK(!next.await_suspend(std::noop_coroutine()));
    BOOST_CHECK(send.await_resume());
    BOOST_CHECK_EQUAL(*next.await_resume().value, 1);
    auto third = ch.recv();
    BOOST_CHECK(!third.await_suspend(std::noop_coroutine()));
    BOOST_CHECK_EQUAL(*third.await_resume().value, 2);

    auto parkedReceive = ch.recv();
    BOOST_CHECK(parkedReceive.await_suspend(std::noop_coroutine()));
    ch.cancel();
    BOOST_CHECK(parkedReceive.await_resume().error == ChannelError::Cancelled);
}

BOOST_AUTO_TEST_CASE(queuedBytesSaturateAndRecoverInBothRemovalOrders)
{
    constexpr auto max = std::numeric_limits<std::size_t>::max();
    Channel<std::size_t> first(2);
    BOOST_REQUIRE(first.push(std::size_t{max}, max));
    BOOST_REQUIRE(first.push(1, 1));
    BOOST_CHECK_EQUAL(first.stats().bytes, max);
    BOOST_CHECK_EQUAL(*syncWait(first.recv()).value, max);
    BOOST_CHECK_EQUAL(first.stats().bytes, 1U);
    BOOST_CHECK_EQUAL(*syncWait(first.recv()).value, 1U);
    BOOST_CHECK_EQUAL(first.stats().bytes, 0U);

    Channel<std::size_t> second(2);
    BOOST_REQUIRE(second.push(1, 1));
    BOOST_REQUIRE(second.push(std::size_t{max}, max));
    BOOST_CHECK_EQUAL(second.stats().bytes, max);
    BOOST_CHECK_EQUAL(*syncWait(second.recv()).value, 1U);
    BOOST_CHECK_EQUAL(second.stats().bytes, max);
    BOOST_CHECK_EQUAL(*syncWait(second.recv()).value, max);
    BOOST_CHECK_EQUAL(second.stats().bytes, 0U);
}

BOOST_AUTO_TEST_CASE(parkedBytesSaturateAndRemainCorrectAfterUnlink)
{
    constexpr auto max = std::numeric_limits<std::size_t>::max();
    Channel<std::size_t> ch(1, max);
    BOOST_REQUIRE(ch.push(0, 0));
    std::atomic<int> resultA{99}, resultB{99};
    std::optional<Task<void>> taskA, taskB;

    taskA.emplace(sendSizeResult(ch, max, resultA));
    taskB.emplace(sendSizeResult(ch, 1, resultB));
    taskA->start();
    taskB->start();
    BOOST_CHECK_EQUAL(ch.stats().producerWaiters, 2U);
    BOOST_CHECK_EQUAL(ch.stats().parkedBytes, max);

    taskB.reset();
    BOOST_CHECK_EQUAL(ch.stats().parkedBytes, max);
    taskA.reset();
    BOOST_CHECK_EQUAL(ch.stats().parkedBytes, 0U);

    taskA.emplace(sendSizeResult(ch, max, resultA));
    taskB.emplace(sendSizeResult(ch, 1, resultB));
    taskA->start();
    taskB->start();
    BOOST_CHECK_EQUAL(ch.stats().parkedBytes, max);
    taskA.reset();
    BOOST_CHECK_EQUAL(ch.stats().parkedBytes, 1U);
    taskB.reset();
    BOOST_CHECK_EQUAL(ch.stats().parkedBytes, 0U);
}

namespace
{
struct RetirementControl
{
    std::atomic<bool> started{false};
    std::atomic<bool> release{false};
};

struct RetirementPayload
{
    using ChannelType = Channel<RetirementPayload>;

    RetirementPayload(RetirementControl* _control, int _tag) : control(_control), tag(_tag) {}
    RetirementPayload(RetirementPayload&&) noexcept = default;
    RetirementPayload& operator=(RetirementPayload&&) noexcept = default;
    RetirementPayload(const RetirementPayload&) = delete;
    RetirementPayload& operator=(const RetirementPayload&) = delete;

    ~RetirementPayload()
    {
        if (tag == 1 && control && !control->started.exchange(true))
        {
            control->started.notify_one();
            control->release.wait(false);
        }
    }

    RetirementControl* control;
    int tag;
};

struct RetirementJoinGuard
{
    RetirementControl& control;
    std::thread& thread;

    void join()
    {
        control.release.store(true);
        control.release.notify_one();
        if (thread.joinable())
        {
            thread.join();
        }
    }

    ~RetirementJoinGuard() { join(); }
};

Task<void> receiveRetirementResult(RetirementPayload::ChannelType& ch, std::promise<int>& result)
{
    auto received = co_await ch.recv();
    result.set_value(received ? received.value->tag : -1);
}
}  // namespace

BOOST_AUTO_TEST_CASE(receiverBehindRetiringSlotIsMatchedWithOldestProducer)
{
    RetirementControl control;
    RetirementPayload::ChannelType ch(1);
    RetirementPayload firstValue(&control, 1);
    BOOST_REQUIRE(ch.push(firstValue));
    auto producer = ch.send(RetirementPayload(&control, 2));
    BOOST_REQUIRE(producer.await_suspend(std::noop_coroutine()));

    auto first = ch.recv();
    bool firstResult = true;
    std::thread firstThread([&] { firstResult = first.await_suspend(std::noop_coroutine()); });
    RetirementJoinGuard joinGuard(control, firstThread);
    control.started.wait(false);

    std::promise<int> secondResult;
    auto secondFuture = secondResult.get_future();
    auto secondTask = receiveRetirementResult(ch, secondResult);
    secondTask.start();
    bool secondCompletedBeforeRelease =
        secondFuture.wait_for(std::chrono::seconds(1)) == std::future_status::ready;

    RetirementPayload pushedValue(&control, 3);
    bool pushResult = ch.push(pushedValue);
    auto interveningProducer = ch.send(RetirementPayload(&control, 4));
    bool interveningParked = interveningProducer.await_suspend(std::noop_coroutine());
    joinGuard.join();

    BOOST_CHECK(!firstResult);
    BOOST_CHECK(secondCompletedBeforeRelease);
    BOOST_CHECK(!pushResult);
    BOOST_CHECK(interveningParked);
    BOOST_CHECK(producer.await_resume());
    BOOST_CHECK_EQUAL(first.await_resume().value->tag, 1);
    BOOST_REQUIRE(secondFuture.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    BOOST_CHECK_EQUAL(secondFuture.get(), 2);
    BOOST_REQUIRE(interveningProducer.await_resume());
    BOOST_CHECK_EQUAL(syncWait(ch.recv()).value->tag, 4);
    BOOST_CHECK_EQUAL(ch.stats().count, 0U);
}

BOOST_AUTO_TEST_SUITE_END()
