#include "bcos-task/Channel.h"
#include "bcos-task/Wait.h"
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/test/unit_test.hpp>
#include <atomic>
#include <chrono>
#include <future>
#include <limits>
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

Task<void> sendIntWithPosterAndFuture(
    Channel<int>& ch, int value, Channel<int>::Poster poster, std::promise<bool>& out)
{
    out.set_value(co_await ch.send(value, std::move(poster)));
}

Task<void> recvStringWithFuture(Channel<std::string>& ch, std::promise<std::string>& out)
{
    out.set_value(co_await ch.recv());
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

BOOST_AUTO_TEST_CASE(cancelWakesParkedRecvWithError)
{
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
    parked.cancel(std::make_exception_ptr(std::runtime_error("stopped")));
    BOOST_CHECK_EQUAL(failure.get_future().get(), "stopped");
    BOOST_CHECK_EQUAL(parked.stats().count, 0U);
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

BOOST_AUTO_TEST_CASE(pushRejectsSizeOverflowWithoutWrappingByteBudget)
{
    Channel<std::string> channel(inlinePoster(), 2, 10, [](const std::string& value) {
        if (value == "huge")
        {
            return std::numeric_limits<std::size_t>::max();
        }
        return value.size();
    });
    BOOST_REQUIRE(channel.push("1"));
    auto huge = std::string("huge");

    BOOST_CHECK(!channel.push(huge));

    BOOST_CHECK_EQUAL(huge, "huge");
    BOOST_CHECK_EQUAL(channel.stats().count, 1U);
    BOOST_CHECK_EQUAL(channel.stats().bytes, 1U);
    BOOST_CHECK_EQUAL(syncWait(channel.recv()), "1");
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

BOOST_AUTO_TEST_CASE(pushAndSendRejectOversizedDirectHandoff)
{
    auto sizeOf = [](const std::string& value) { return value.size(); };
    auto oversized = std::string("1234");

    Channel<std::string> pushChannel(inlinePoster(), 1, 3, sizeOf);
    std::promise<std::string> pushResult;
    bcos::task::wait(recvStringWithFuture(pushChannel, pushResult));
    BOOST_CHECK(!pushChannel.push(oversized));
    BOOST_CHECK_EQUAL(oversized, "1234");
    BOOST_CHECK(pushChannel.push("ok"));
    BOOST_CHECK_EQUAL(pushResult.get_future().get(), "ok");

    Channel<std::string> sendChannel(inlinePoster(), 1, 3, sizeOf);
    std::promise<std::string> sendResult;
    bcos::task::wait(recvStringWithFuture(sendChannel, sendResult));
    BOOST_CHECK(!syncWait(sendChannel.send(oversized)));
    BOOST_CHECK(sendChannel.push("ok"));
    BOOST_CHECK_EQUAL(sendResult.get_future().get(), "ok");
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
    channel.push(11);
    channel.push(22);
    BOOST_CHECK_EQUAL(first.get_future().get(), 11);
    BOOST_CHECK_EQUAL(second.get_future().get(), 22);
}

namespace
{
Task<std::size_t> drainUntilSentinel(Channel<int>& ch, std::vector<std::atomic<int>>& seen)
{
    std::size_t count = 0;
    while (true)
    {
        int value = co_await ch.recv();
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
    // Sentinels enqueued after all producers joined sit behind every real item in the FIFO ring.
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

BOOST_AUTO_TEST_CASE(posterFailureFallsBackToInlineResumeForBothSides)
{
    auto throwingPoster = [](std::function<void()>) { throw std::runtime_error("poster failure"); };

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
        out.set_value(co_await ch.send(
            2, [](std::function<void()>) { throw std::runtime_error("producer poster failure"); }));
    }(producerSide, sent));
    BOOST_CHECK_EQUAL(syncWait(producerSide.recv()), 1);
    BOOST_CHECK(sent.get_future().get());
    BOOST_CHECK_EQUAL(syncWait(producerSide.recv()), 2);
}

BOOST_AUTO_TEST_CASE(cancelWakesAllProducersEvenWhenPosterThrows)
{
    for (bool throwFromPoster : {false, true})
    {
        int posterCalls = 0;
        Channel<int> channel(inlinePoster(), 1);
        channel.push(1);
        std::promise<bool> first;
        std::promise<bool> second;
        Channel<int>::Poster producerPoster = [throwFromPoster, &posterCalls](
                                                  std::function<void()> wake) {
            ++posterCalls;
            if (throwFromPoster)
            {
                throw std::runtime_error("poster failure");
            }
            wake();
        };
        bcos::task::wait(sendIntWithPosterAndFuture(channel, 2, producerPoster, first));
        bcos::task::wait(sendIntWithPosterAndFuture(channel, 3, producerPoster, second));
        BOOST_CHECK_NO_THROW(channel.cancel());
        BOOST_CHECK(!first.get_future().get());
        BOOST_CHECK(!second.get_future().get());
        BOOST_CHECK_EQUAL(posterCalls, 2);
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

BOOST_AUTO_TEST_CASE(channelDestructorCancelsParkedConsumer)
{
    auto channel = std::make_unique<Channel<int>>(inlinePoster(), 16);
    std::promise<std::string> failure;
    auto pump = [](Channel<int>& ch, std::promise<std::string>& out) -> Task<void> {
        try
        {
            (void)co_await ch.recv();
            out.set_value("unexpected");
        }
        catch (const std::exception& e)
        {
            out.set_value(e.what());
        }
    }(*channel, failure);
    pump.start();
    channel.reset();
    BOOST_CHECK_EQUAL(failure.get_future().get(), "channel closed");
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
Task<void> recvStoreValue(Channel<int>& ch, int& out, std::atomic<int>& done)
{
    out = co_await ch.recv();
    done.fetch_add(1, std::memory_order_relaxed);
}

Task<void> recvCatchRun(Channel<int>& ch, std::function<void()> onError, std::atomic<int>& caught)
{
    try
    {
        (void)co_await ch.recv();
    }
    catch (...)
    {
        caught.fetch_add(1, std::memory_order_relaxed);
        onError();
    }
}

Task<void> sendStoreResult(Channel<int>& ch, int v, Channel<int>::Poster poster,
    std::shared_ptr<Channel<int>::SendCancelState> token, std::atomic<int>& result)
{
    bool ok = co_await ch.send(v, std::move(poster), std::move(token));
    result.store(ok ? 1 : 0, std::memory_order_release);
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

struct ReentrantPayload
{
    std::function<void()> onDestroy;
    ~ReentrantPayload()
    {
        if (onDestroy)
        {
            onDestroy();
        }
    }
};

using ReentrantChannel = Channel<std::shared_ptr<ReentrantPayload>>;

Task<void> sendReentrantPayload(ReentrantChannel& ch, std::shared_ptr<ReentrantPayload> value,
    std::shared_ptr<ReentrantChannel::SendCancelState> token, std::atomic<int>& result)
{
    bool ok = co_await ch.send(std::move(value), {}, std::move(token));
    result.store(ok ? 1 : 0, std::memory_order_release);
}
}  // namespace

BOOST_AUTO_TEST_CASE(inlineConsumerDestroyingSenderRevokesInitiatorSelfWake)
{
    Channel<int> ch(inlinePoster(), 1);
    std::optional<Task<void>> sender;
    std::atomic<int> consumerDone{0};
    std::atomic<int> sendResult{99};

    auto consumer = recvAndResetTask(ch, sender, consumerDone);
    consumer.start();
    sender.emplace(sendStoreResult(ch, 42, nullptr, nullptr, sendResult));
    sender->start();

    BOOST_CHECK(!sender.has_value());
    BOOST_CHECK_EQUAL(consumerDone.load(), 1);
    BOOST_CHECK_EQUAL(sendResult.load(), 99);
}

BOOST_AUTO_TEST_CASE(inlineProducerDestroyingReceiverRevokesInitiatorSelfWake)
{
    Channel<int> ch(inlinePoster(), 1);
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
    BOOST_CHECK_EQUAL(syncWait(ch.recv()), 2);
}

BOOST_AUTO_TEST_CASE(cancelSkipsPosterForSiblingRevokedByEarlierWake)
{
    Channel<int> ch(inlinePoster(), 1);
    BOOST_REQUIRE(ch.push(1));
    std::optional<Task<void>> sibling;
    std::atomic<int> firstDone{0};
    std::atomic<int> siblingResult{99};
    int siblingPosterCalls = 0;

    auto first = sendAndResetTask(ch, 2, sibling, firstDone);
    first.start();
    sibling.emplace(sendStoreResult(
        ch, 3,
        [&](std::function<void()> wake) {
            ++siblingPosterCalls;
            wake();
        },
        nullptr, siblingResult));
    sibling->start();

    ch.cancel();

    BOOST_CHECK_EQUAL(firstDone.load(), 1);
    BOOST_CHECK(!sibling.has_value());
    BOOST_CHECK_EQUAL(siblingResult.load(), 99);
    BOOST_CHECK_EQUAL(siblingPosterCalls, 0);
}

BOOST_AUTO_TEST_CASE(closeDestroysQueuedPayloadOutsideChannelMutex)
{
    ReentrantChannel ch(inlinePoster(), 2);
    std::atomic<int> destroyed{0};
    auto payload = std::make_shared<ReentrantPayload>();
    payload->onDestroy = [&] {
        BOOST_CHECK(ch.closed());
        destroyed.fetch_add(1, std::memory_order_relaxed);
    };
    BOOST_REQUIRE(ch.push(payload));

    ch.cancel();

    BOOST_CHECK_EQUAL(destroyed.load(), 1);
}

BOOST_AUTO_TEST_CASE(targetedCancelDestroysProducerPayloadOutsideChannelMutex)
{
    ReentrantChannel ch(inlinePoster(), 1);
    BOOST_REQUIRE(ch.push(std::shared_ptr<ReentrantPayload>{}));
    auto token = std::make_shared<ReentrantChannel::SendCancelState>();
    std::atomic<int> destroyed{0};
    std::atomic<int> result{99};
    auto payload = std::make_shared<ReentrantPayload>();
    payload->onDestroy = [&] {
        BOOST_CHECK(!ch.closed());
        destroyed.fetch_add(1, std::memory_order_relaxed);
    };

    auto sender = sendReentrantPayload(ch, std::move(payload), token, result);
    sender.start();
    BOOST_REQUIRE_EQUAL(ch.stats().producerWaiters, 1U);
    token->cancel();

    BOOST_CHECK_EQUAL(result.load(), 0);
    BOOST_CHECK_EQUAL(destroyed.load(), 1);
}

BOOST_AUTO_TEST_CASE(cancelInlineReentrantSiblingDestroyDoesNotResumeFreedFrame)
{
    Channel<int> ch(inlinePoster(), 4);
    std::atomic<int> caughtA{0};
    std::atomic<int> doneB{0};
    int outB = -1;
    std::optional<Task<void>> tB;

    auto tA = recvCatchRun(ch, [&] { tB.reset(); }, caughtA);
    tA.start();
    tB.emplace(recvStoreValue(ch, outB, doneB));
    tB->start();

    BOOST_CHECK_NO_THROW(ch.cancel());
    BOOST_CHECK_EQUAL(caughtA.load(), 1);
    BOOST_CHECK(!tB.has_value());
    BOOST_CHECK_EQUAL(doneB.load(), 0);
    BOOST_CHECK_EQUAL(outB, -1);
}

BOOST_AUTO_TEST_CASE(deferredConsumerWakeIsRevokedWhenFrameDestroyedBeforeDispatch)
{
    std::vector<std::function<void()>> posted;
    Channel<int> ch([&](std::function<void()> f) { posted.push_back(std::move(f)); }, 4);

    int out = -1;
    std::atomic<int> done{0};
    std::optional<Task<void>> t;
    t.emplace(recvStoreValue(ch, out, done));
    t->start();

    BOOST_CHECK(ch.push(42));
    BOOST_CHECK_EQUAL(ch.stats().count, 0U);
    BOOST_REQUIRE_EQUAL(posted.size(), 1U);

    t.reset();
    for (auto& f : posted)
    {
        f();
    }
    posted.clear();

    BOOST_CHECK_EQUAL(done.load(), 0);
    BOOST_CHECK_EQUAL(out, -1);
    BOOST_CHECK_EQUAL(ch.stats().count, 0U);
}

BOOST_AUTO_TEST_CASE(deferredProducerWakeIsRevokedWhenFrameDestroyedBeforeDispatch)
{
    Channel<int> ch(inlinePoster(), 1);
    BOOST_CHECK(ch.push(1));

    std::vector<std::function<void()>> producerPosted;
    Channel<int>::Poster producerPoster = [&](std::function<void()> f) {
        producerPosted.push_back(std::move(f));
    };

    std::atomic<int> result{99};
    std::optional<Task<void>> t;
    t.emplace(sendStoreResult(ch, 2, producerPoster, nullptr, result));
    t->start();
    BOOST_REQUIRE_EQUAL(ch.stats().producerWaiters, 1U);

    BOOST_CHECK_EQUAL(syncWait(ch.recv()), 1);
    BOOST_CHECK_EQUAL(ch.stats().producerWaiters, 0U);
    BOOST_CHECK_EQUAL(ch.stats().count, 1U);
    BOOST_CHECK_EQUAL(result.load(), 99);
    BOOST_REQUIRE_EQUAL(producerPosted.size(), 1U);

    t.reset();
    for (auto& f : producerPosted)
    {
        f();
    }
    producerPosted.clear();

    BOOST_CHECK_EQUAL(result.load(), 99);
    BOOST_CHECK_EQUAL(syncWait(ch.recv()), 2);
    BOOST_CHECK_EQUAL(ch.stats().count, 0U);
}

BOOST_AUTO_TEST_CASE(unexecutedDroppedPosterWakeStillSettlesConsumerAndProducer)
{
    std::vector<std::function<void()>> consumerPosted;
    Channel<int> consumerCh(
        [&](std::function<void()> f) { consumerPosted.push_back(std::move(f)); }, 2);
    int out = -1;
    std::atomic<int> consumerDone{0};
    auto consumerTask = recvStoreValue(consumerCh, out, consumerDone);
    consumerTask.start();
    BOOST_CHECK(consumerCh.push(77));
    BOOST_REQUIRE_EQUAL(consumerPosted.size(), 1U);

    consumerPosted.clear();
    BOOST_CHECK_EQUAL(consumerDone.load(), 1);
    BOOST_CHECK_EQUAL(out, 77);

    Channel<int> producerCh(inlinePoster(), 1);
    BOOST_CHECK(producerCh.push(1));
    std::vector<std::function<void()>> producerPosted;
    std::atomic<int> producerResult{99};
    auto producerTask = sendStoreResult(
        producerCh, 2, [&](std::function<void()> f) { producerPosted.push_back(std::move(f)); },
        nullptr, producerResult);
    producerTask.start();
    BOOST_REQUIRE_EQUAL(producerCh.stats().producerWaiters, 1U);

    BOOST_CHECK_EQUAL(syncWait(producerCh.recv()), 1);
    BOOST_REQUIRE_EQUAL(producerPosted.size(), 1U);
    producerPosted.clear();

    BOOST_CHECK_EQUAL(producerResult.load(), 1);
    BOOST_CHECK_EQUAL(syncWait(producerCh.recv()), 2);
}

BOOST_AUTO_TEST_CASE(sendCancelStateAbortsOnlyTargetedProducerAndBlocksFutureParks)
{
    Channel<int> ch(inlinePoster(), 1, 100, [](const int&) { return 10; });
    BOOST_CHECK(ch.push(1));
    BOOST_CHECK_EQUAL(ch.stats().bytes, 10U);

    auto tokenA = std::make_shared<Channel<int>::SendCancelState>();
    std::atomic<int> resultA{99};
    std::atomic<int> resultB{99};
    std::optional<Task<void>> tA;
    std::optional<Task<void>> tB;
    tA.emplace(sendStoreResult(ch, 2, nullptr, tokenA, resultA));
    tB.emplace(sendStoreResult(ch, 3, nullptr, nullptr, resultB));
    tA->start();
    tB->start();
    BOOST_REQUIRE_EQUAL(ch.stats().producerWaiters, 2U);

    tokenA->cancel();
    BOOST_CHECK_EQUAL(resultA.load(), 0);
    BOOST_CHECK_EQUAL(resultB.load(), 99);
    BOOST_CHECK(!ch.closed());
    BOOST_CHECK_EQUAL(ch.stats().count, 1U);
    BOOST_CHECK_EQUAL(ch.stats().bytes, 10U);
    BOOST_CHECK_EQUAL(ch.stats().producerWaiters, 1U);

    BOOST_CHECK(!syncWait(ch.send(4, {}, tokenA)));
    BOOST_CHECK_EQUAL(ch.stats().producerWaiters, 1U);

    BOOST_CHECK_EQUAL(syncWait(ch.recv()), 1);
    BOOST_CHECK_EQUAL(resultB.load(), 1);
    BOOST_CHECK_EQUAL(syncWait(ch.recv()), 3);
}

BOOST_AUTO_TEST_CASE(sendCancelStateDoesNotRetainCompletedRecordOrPosterCycle)
{
    std::weak_ptr<Channel<int>::SendCancelState> weakToken;
    std::weak_ptr<int> weakPosterState;
    {
        Channel<int> ch(inlinePoster(), 1);
        BOOST_REQUIRE(ch.push(1));
        auto token = std::make_shared<Channel<int>::SendCancelState>();
        auto posterState = std::make_shared<int>(42);
        weakToken = token;
        weakPosterState = posterState;
        std::atomic<int> result{99};
        {
            auto sender = sendStoreResult(
                ch, 2,
                [token, posterState](std::function<void()> wake) {
                    (void)posterState;
                    wake();
                },
                token, result);
            sender.start();
            BOOST_CHECK_EQUAL(syncWait(ch.recv()), 1);
            BOOST_CHECK_EQUAL(result.load(), 1);
        }
        posterState.reset();
        token.reset();
        BOOST_CHECK(weakPosterState.expired());
        BOOST_CHECK(weakToken.expired());
    }
}

BOOST_AUTO_TEST_CASE(sendDirectHandoffCompletesSenderAndConsumer)
{
    Channel<int> ch(inlinePoster(), 1);
    std::promise<int> received;
    bcos::task::wait([](Channel<int>& channel, std::promise<int>& out) -> Task<void> {
        out.set_value(co_await channel.recv());
    }(ch, received));

    BOOST_CHECK(syncWait(ch.send(42)));
    BOOST_CHECK_EQUAL(received.get_future().get(), 42);
    BOOST_CHECK_EQUAL(ch.stats().count, 0U);
}

BOOST_AUTO_TEST_CASE(parkedConsumerHandoffBypassesRingAndKeepsQueueInvariant)
{
    std::vector<std::function<void()>> posted;
    Channel<int> ch([&](std::function<void()> f) { posted.push_back(std::move(f)); }, 1);

    int out = -1;
    std::atomic<int> done{0};
    auto t = recvStoreValue(ch, out, done);
    t.start();

    BOOST_CHECK(ch.push(7));
    BOOST_CHECK_EQUAL(ch.stats().count, 0U);
    BOOST_CHECK_EQUAL(ch.stats().producerWaiters, 0U);
    BOOST_CHECK_EQUAL(done.load(), 0);

    BOOST_REQUIRE_EQUAL(posted.size(), 1U);
    posted[0]();
    BOOST_CHECK_EQUAL(done.load(), 1);
    BOOST_CHECK_EQUAL(out, 7);
}

namespace
{
struct MoveBudget
{
    std::atomic<bool> active{false};
    std::atomic<int> movesBeforeThrow{0};
};

struct ThrowOnMoveItem
{
    int tag = 0;
    std::size_t bytes = 0;
    std::shared_ptr<MoveBudget> budget;

    ThrowOnMoveItem() = default;
    ThrowOnMoveItem(int _tag, std::size_t _bytes, std::shared_ptr<MoveBudget> _budget)
      : tag(_tag), bytes(_bytes), budget(std::move(_budget))
    {}

    ThrowOnMoveItem(const ThrowOnMoveItem&) = delete;
    ThrowOnMoveItem& operator=(const ThrowOnMoveItem&) = delete;

    ThrowOnMoveItem(ThrowOnMoveItem&& other)
      : tag(other.tag), bytes(other.bytes), budget(other.budget)
    {
        if (budget && budget->active.load(std::memory_order_relaxed))
        {
            int const prev = budget->movesBeforeThrow.fetch_sub(1, std::memory_order_relaxed);
            if (prev == 0)
            {
                budget->active.store(false, std::memory_order_relaxed);
                throw std::runtime_error("injected item move failure");
            }
        }
    }

    ThrowOnMoveItem& operator=(ThrowOnMoveItem&&) = delete;
};

Task<void> sendItemStoreResult(Channel<ThrowOnMoveItem>& ch, ThrowOnMoveItem value,
    Channel<ThrowOnMoveItem>::Poster poster,
    std::shared_ptr<Channel<ThrowOnMoveItem>::SendCancelState> token, std::atomic<int>& result)
{
    bool ok = co_await ch.send(std::move(value), std::move(poster), std::move(token));
    result.store(ok ? 1 : 0, std::memory_order_release);
}
}  // namespace

BOOST_AUTO_TEST_CASE(recvResultMoveFailureIsReportedAfterDequeue)
{
    auto budget = std::make_shared<MoveBudget>();
    Channel<ThrowOnMoveItem> ch(
        inlinePoster(), 1, 100, [](const ThrowOnMoveItem& item) { return item.bytes; });
    ThrowOnMoveItem item(7, 1, budget);
    BOOST_REQUIRE(ch.push(item));
    auto ra = ch.recv();
    BOOST_CHECK(!ra.await_suspend(std::noop_coroutine()));

    budget->movesBeforeThrow.store(0, std::memory_order_relaxed);
    budget->active.store(true, std::memory_order_release);
    BOOST_CHECK_THROW(ra.await_resume(), std::runtime_error);
    BOOST_CHECK_EQUAL(ch.stats().count, 0U);
    BOOST_CHECK_EQUAL(ch.stats().bytes, 0U);
}

BOOST_AUTO_TEST_CASE(cancelAdvancesEligibleProducersBehindCancelledHeadWithoutRecv)
{
    Channel<int> ch(
        inlinePoster(), 8, 100, [](const int& v) { return static_cast<std::size_t>(v); });
    BOOST_REQUIRE(ch.push(90));

    std::vector<std::function<void()>> postedA, postedB;
    auto tokenA = std::make_shared<Channel<int>::SendCancelState>();
    auto tokenB = std::make_shared<Channel<int>::SendCancelState>();
    std::atomic<int> resultA{99}, resultB{99};
    auto tA = sendStoreResult(
        ch, 20, [&](std::function<void()> f) { postedA.push_back(std::move(f)); }, tokenA, resultA);
    auto tB = sendStoreResult(
        ch, 10, [&](std::function<void()> f) { postedB.push_back(std::move(f)); }, tokenB, resultB);
    tA.start();
    tB.start();
    BOOST_REQUIRE_EQUAL(ch.stats().producerWaiters, 2U);
    BOOST_CHECK_EQUAL(ch.stats().bytes, 90U);
    BOOST_CHECK_EQUAL(ch.stats().parkedBytes, 30U);

    tokenA->cancel();

    // B (10B) now fits in the remaining byte budget without any recv; it is admitted into the
    // ring under the mutex before its wake is posted. Only A's cancellation wake is pending.
    BOOST_CHECK_EQUAL(ch.stats().producerWaiters, 0U);
    BOOST_CHECK_EQUAL(ch.stats().count, 2U);
    BOOST_CHECK_EQUAL(ch.stats().bytes, 100U);
    BOOST_CHECK_EQUAL(ch.stats().parkedBytes, 0U);
    BOOST_CHECK_EQUAL(postedA.size(), 1U);
    BOOST_CHECK_EQUAL(postedB.size(), 1U);
    BOOST_CHECK_EQUAL(resultA.load(), 99);
    BOOST_CHECK_EQUAL(resultB.load(), 99);

    postedA.front()();
    postedA.clear();
    BOOST_CHECK_EQUAL(resultA.load(), 0);
    BOOST_CHECK_EQUAL(resultB.load(), 99);

    postedB.front()();
    postedB.clear();
    BOOST_CHECK_EQUAL(resultB.load(), 1);

    BOOST_CHECK_EQUAL(syncWait(ch.recv()), 90);
    BOOST_CHECK_EQUAL(syncWait(ch.recv()), 10);
    BOOST_CHECK_EQUAL(ch.stats().count, 0U);
}

BOOST_AUTO_TEST_CASE(recvFulfillItemMoveFailureKeepsPoppedItemAndDispatchesAllCommittedWakes)
{
    auto budget = std::make_shared<MoveBudget>();
    std::vector<std::function<void()>> posted;
    Channel<ThrowOnMoveItem> ch(
        inlinePoster(), 64, 100, [](const ThrowOnMoveItem& item) { return item.bytes; });

    ThrowOnMoveItem filler(-1, 90, budget);
    BOOST_REQUIRE(ch.push(filler));

    std::vector<std::shared_ptr<Channel<ThrowOnMoveItem>::SendCancelState>> tokens(10);
    std::vector<std::shared_ptr<std::atomic<int>>> results(10);
    std::vector<std::optional<Task<void>>> tasks;
    tasks.reserve(10);
    for (int i = 0; i < 10; ++i)
    {
        tokens[i] = std::make_shared<Channel<ThrowOnMoveItem>::SendCancelState>();
        results[i] = std::make_shared<std::atomic<int>>(99);
        tasks.emplace_back(sendItemStoreResult(
            ch, ThrowOnMoveItem(100 + i, 20, budget),
            [&](std::function<void()> f) { posted.push_back(std::move(f)); }, tokens[i],
            *results[i]));
        tasks.back()->start();
    }
    BOOST_REQUIRE_EQUAL(ch.stats().producerWaiters, 10U);

    // Pop the 90B filler. Budget = 5 moves: pop filler (1) + 4 producers succeed, then the 5th
    // producer's move throws after those 4 are already committed into the local wake batch.
    budget->movesBeforeThrow.store(5, std::memory_order_relaxed);
    budget->active.store(true, std::memory_order_release);

    bool threw = false;
    int poppedTag = -999;
    {
        auto ra = ch.recv();
        try
        {
            BOOST_CHECK(!ra.await_suspend(std::noop_coroutine()));
            poppedTag = ra.await_resume().tag;
        }
        catch (...)
        {
            threw = true;
        }
    }

    BOOST_CHECK(!threw);
    BOOST_CHECK_EQUAL(poppedTag, -1);         // recv's own popped item was not lost
    BOOST_CHECK_EQUAL(ch.stats().count, 5U);  // 4 pre-failure + index 5 backfills freed budget
    BOOST_CHECK_EQUAL(ch.stats().bytes, 100U);
    BOOST_CHECK_EQUAL(ch.stats().producerWaiters, 4U);  // indices 6..9 still parked
    BOOST_CHECK_EQUAL(posted.size(), 6U);  // indices 0..5 (incl. rejected index 4) all dispatched

    for (auto& f : posted)
    {
        f();
    }
    posted.clear();

    for (int i = 0; i < 6; ++i)
    {
        int const expected = (i == 4) ? 0 : 1;
        BOOST_CHECK_EQUAL(results[i]->load(), expected);
    }
    for (int i = 6; i < 10; ++i)
    {
        BOOST_CHECK_EQUAL(results[i]->load(), 99);
    }

    ch.cancel();
    for (auto& f : posted)
    {
        f();
    }
    posted.clear();
    for (int i = 6; i < 10; ++i)
    {
        BOOST_CHECK_EQUAL(results[i]->load(), 0);
    }
}

BOOST_AUTO_TEST_CASE(frameDestroyFulfillMoveFailureStillDispatchesCollectedWakes)
{
    auto budget = std::make_shared<MoveBudget>();
    std::vector<std::function<void()>> posted;
    Channel<ThrowOnMoveItem> ch(
        inlinePoster(), 64, 100, [](const ThrowOnMoveItem& item) { return item.bytes; });

    ThrowOnMoveItem filler(-1, 80, budget);
    BOOST_REQUIRE(ch.push(filler));

    std::vector<std::shared_ptr<Channel<ThrowOnMoveItem>::SendCancelState>> tokens(10);
    std::vector<std::shared_ptr<std::atomic<int>>> results(10);
    std::vector<std::optional<Task<void>>> tasks;
    tasks.reserve(10);
    for (int i = 0; i < 10; ++i)
    {
        std::size_t const bytes = (i == 0) ? 30 : 4;
        tokens[i] = std::make_shared<Channel<ThrowOnMoveItem>::SendCancelState>();
        results[i] = std::make_shared<std::atomic<int>>(99);
        tasks.emplace_back(sendItemStoreResult(
            ch, ThrowOnMoveItem(100 + i, bytes, budget),
            [&](std::function<void()> f) { posted.push_back(std::move(f)); }, tokens[i],
            *results[i]));
        tasks.back()->start();
    }
    BOOST_REQUIRE_EQUAL(ch.stats().producerWaiters, 10U);

    // Destroy 30B head (index 0): its frame destructor reconsiders 4B followers (#1..#6 fit
    // byte budget). Two followers move fine, follower #3's move throws inside ~SendAwaitable.
    budget->movesBeforeThrow.store(2, std::memory_order_relaxed);
    budget->active.store(true, std::memory_order_release);
    tasks[0].reset();

    BOOST_CHECK_EQUAL(ch.stats().producerWaiters, 3U);  // indices 7..9 still linked
    BOOST_CHECK_EQUAL(posted.size(), 6U);               // indices 1..6 wakes all dispatched

    for (auto& f : posted)
    {
        f();
    }
    posted.clear();

    for (int i = 1; i <= 6; ++i)
    {
        int const expected = (i == 3) ? 0 : 1;
        BOOST_CHECK_EQUAL(results[i]->load(), expected);
    }
    for (int i = 7; i < 10; ++i)
    {
        BOOST_CHECK_EQUAL(results[i]->load(), 99);
    }

    ch.cancel();
    for (auto& f : posted)
    {
        f();
    }
    posted.clear();
    for (int i = 7; i < 10; ++i)
    {
        BOOST_CHECK_EQUAL(results[i]->load(), 0);
    }
}

namespace
{
struct MovedFromReentrant
{
    using ChannelType = Channel<MovedFromReentrant>;

    MovedFromReentrant(ChannelType* _channel, std::atomic<int>* _destroyed, int _tag)
      : channel(_channel), destroyed(_destroyed), tag(_tag)
    {}
    MovedFromReentrant(MovedFromReentrant&&) noexcept = default;
    MovedFromReentrant& operator=(MovedFromReentrant&&) noexcept = default;
    MovedFromReentrant(const MovedFromReentrant&) = delete;
    MovedFromReentrant& operator=(const MovedFromReentrant&) = delete;

    ~MovedFromReentrant()
    {
        if (channel)
        {
            (void)channel->closed();
        }
        if (destroyed)
        {
            destroyed->fetch_add(1, std::memory_order_relaxed);
        }
    }

    ChannelType* channel;
    std::atomic<int>* destroyed;
    int tag;
};

Task<void> sendMovedFromReentrant(
    MovedFromReentrant::ChannelType& ch, MovedFromReentrant value, std::atomic<int>& result)
{
    result.store(co_await ch.send(std::move(value)) ? 1 : 0, std::memory_order_release);
}

Task<void> sendSizeResult(Channel<std::size_t>& ch, std::size_t value, std::atomic<int>& result)
{
    result.store(co_await ch.send(value) ? 1 : 0, std::memory_order_release);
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
        if (co_await ch.recv() != i)
        {
            mismatches.fetch_add(1, std::memory_order_relaxed);
        }
        received.store(i + 1, std::memory_order_release);
    }
}
}  // namespace

BOOST_AUTO_TEST_CASE(recvRetiresMovedFromPayloadOutsideMutexBeforeProducerRefill)
{
    MovedFromReentrant::ChannelType ch(inlinePoster(), 1);
    std::atomic<int> destroyed{0};
    MovedFromReentrant filler(&ch, &destroyed, 1);
    BOOST_REQUIRE(ch.push(filler));
    filler.channel = nullptr;
    filler.destroyed = nullptr;

    std::atomic<int> producerResult{99};
    auto producer = sendMovedFromReentrant(ch, MovedFromReentrant(&ch, nullptr, 2), producerResult);
    producer.start();
    BOOST_REQUIRE_EQUAL(ch.stats().producerWaiters, 1U);

    auto first = ch.recv();
    (void)first.await_suspend(std::noop_coroutine());
    BOOST_CHECK_EQUAL(destroyed.load(), 1);
    BOOST_CHECK_EQUAL(producerResult.load(), 1);
    BOOST_CHECK_EQUAL(first.await_resume().tag, 1);
    BOOST_CHECK_EQUAL(ch.stats().count, 1U);

    auto second = ch.recv();
    (void)second.await_suspend(std::noop_coroutine());
    BOOST_CHECK_EQUAL(second.await_resume().tag, 2);
    BOOST_CHECK_EQUAL(ch.stats().count, 0U);
}

BOOST_AUTO_TEST_CASE(pushMeasuresOutsideMutexForRing)
{
    Channel<int>* self = nullptr;
    Channel<int> ch(
        inlinePoster(), 1, 100, [&self](const int&) { return self->stats().count + 1; });
    self = &ch;

    BOOST_CHECK(ch.push(7));
    BOOST_CHECK_EQUAL(syncWait(ch.recv()), 7);
}

BOOST_AUTO_TEST_CASE(pushMeasuresOutsideMutexForDirectHandoff)
{
    Channel<int>* self = nullptr;
    Channel<int> ch(
        inlinePoster(), 1, 100, [&self](const int&) { return self->stats().count + 1; });
    self = &ch;
    std::atomic<int> done{0};
    int out = -1;
    auto consumer = recvStoreValue(ch, out, done);
    consumer.start();

    BOOST_CHECK(ch.push(9));
    BOOST_CHECK_EQUAL(done.load(), 1);
    BOOST_CHECK_EQUAL(out, 9);
}

BOOST_AUTO_TEST_CASE(sendCancelStateRejectsOverlappingSendWithoutDisplacingFirst)
{
    Channel<int> ch(inlinePoster(), 1);
    BOOST_REQUIRE(ch.push(1));
    auto token = std::make_shared<Channel<int>::SendCancelState>();
    std::atomic<int> resultA{99}, resultB{99};
    std::optional<Task<void>> taskA, taskB;
    taskA.emplace(sendStoreResult(ch, 2, nullptr, token, resultA));
    taskB.emplace(sendStoreResult(ch, 3, nullptr, token, resultB));
    taskA->start();
    taskB->start();

    BOOST_CHECK_EQUAL(resultA.load(), 99);
    BOOST_CHECK_EQUAL(resultB.load(), 0);
    BOOST_CHECK_EQUAL(ch.stats().producerWaiters, 1U);
    taskB.reset();
    token->cancel();
    BOOST_CHECK_EQUAL(resultA.load(), 0);
    BOOST_CHECK_EQUAL(ch.stats().producerWaiters, 0U);
    BOOST_CHECK_EQUAL(syncWait(ch.recv()), 1);
    BOOST_CHECK_EQUAL(ch.stats().count, 0U);
}

BOOST_AUTO_TEST_CASE(sendCancelStateClearsCompletedRegistration)
{
    Channel<int> ch(inlinePoster(), 1);
    BOOST_REQUIRE(ch.push(1));
    auto token = std::make_shared<Channel<int>::SendCancelState>();
    std::atomic<int> resultA{99}, resultB{99};
    auto taskA = sendStoreResult(ch, 2, nullptr, token, resultA);
    taskA.start();
    BOOST_CHECK_EQUAL(syncWait(ch.recv()), 1);
    BOOST_CHECK_EQUAL(resultA.load(), 1);

    std::optional<Task<void>> taskB;
    taskB.emplace(sendStoreResult(ch, 3, nullptr, token, resultB));
    taskB->start();
    BOOST_CHECK_EQUAL(resultB.load(), 99);
    BOOST_CHECK_EQUAL(ch.stats().producerWaiters, 1U);
    taskB.reset();
    BOOST_CHECK_EQUAL(ch.stats().producerWaiters, 0U);
    BOOST_CHECK_EQUAL(syncWait(ch.recv()), 2);
}

BOOST_AUTO_TEST_CASE(parkedBytesSaturateAndRemainCorrectAfterUnlink)
{
    constexpr auto max = std::numeric_limits<std::size_t>::max();
    Channel<std::size_t> ch(inlinePoster(), 1, max, [](const std::size_t& value) { return value; });
    BOOST_REQUIRE(ch.push(0));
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

BOOST_AUTO_TEST_CASE(inlineDirectHandoffLoopHasBoundedNativeStack)
{
    constexpr int count = 100000;
    Channel<int> ch(inlinePoster(), 1);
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
    Channel<int> ch(inlinePoster(), 1);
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

BOOST_AUTO_TEST_CASE(asioDroppedWakesSettleConsumerAndProducer)
{
    auto consumerIO = std::make_unique<boost::asio::io_context>();
    Channel<int> consumerCh(
        [&consumerIO](std::function<void()> f) { boost::asio::post(*consumerIO, std::move(f)); },
        1);
    std::atomic<int> consumerDone{0};
    int out = -1;
    auto consumer = recvStoreValue(consumerCh, out, consumerDone);
    consumer.start();
    BOOST_REQUIRE(consumerCh.push(42));
    consumerIO->stop();
    consumerIO.reset();
    BOOST_CHECK_EQUAL(consumerDone.load(), 1);
    BOOST_CHECK_EQUAL(out, 42);
    consumerCh.cancel();

    auto producerIO = std::make_unique<boost::asio::io_context>();
    Channel<int> producerCh(inlinePoster(), 1);
    BOOST_REQUIRE(producerCh.push(1));
    std::atomic<int> producerResult{99};
    auto producer = sendStoreResult(
        producerCh, 2,
        [&producerIO](std::function<void()> f) { boost::asio::post(*producerIO, std::move(f)); },
        nullptr, producerResult);
    producer.start();
    BOOST_REQUIRE_EQUAL(syncWait(producerCh.recv()), 1);
    producerIO->stop();
    producerIO.reset();
    BOOST_CHECK_EQUAL(producerResult.load(), 1);
    BOOST_CHECK_EQUAL(syncWait(producerCh.recv()), 2);
    producerCh.cancel();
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

struct ReentrantMovePayload
{
    using ChannelType = Channel<ReentrantMovePayload>;

    ReentrantMovePayload(ChannelType* _channel, std::atomic<bool>* _armed, int _tag)
      : channel(_channel), armed(_armed), tag(_tag)
    {}
    ReentrantMovePayload(ReentrantMovePayload&& other)
      : channel(other.channel), armed(other.armed), tag(other.tag)
    {
        if (armed->load(std::memory_order_relaxed))
        {
            (void)channel->stats();
        }
    }
    ReentrantMovePayload& operator=(ReentrantMovePayload&&) = default;
    ReentrantMovePayload(const ReentrantMovePayload&) = delete;
    ReentrantMovePayload& operator=(const ReentrantMovePayload&) = delete;

    ChannelType* channel;
    std::atomic<bool>* armed;
    int tag;
};

struct ThrowingMovePayload
{
    ThrowingMovePayload(std::atomic<bool>* _throwOnMove, int _tag)
      : throwOnMove(_throwOnMove), tag(_tag)
    {}
    ThrowingMovePayload(ThrowingMovePayload&& other)
      : throwOnMove(other.throwOnMove), tag(other.tag)
    {
        if (throwOnMove->load(std::memory_order_relaxed))
        {
            other.tag = -1;
            throw std::runtime_error("injected receive move failure");
        }
    }
    ThrowingMovePayload& operator=(ThrowingMovePayload&&) = default;
    ThrowingMovePayload(const ThrowingMovePayload&) = delete;
    ThrowingMovePayload& operator=(const ThrowingMovePayload&) = delete;

    std::atomic<bool>* throwOnMove;
    int tag;
};
}  // namespace

BOOST_AUTO_TEST_CASE(receiverBehindRetiringSlotIsMatchedWithOldestProducer)
{
    RetirementControl control;
    RetirementPayload::ChannelType ch(inlinePoster(), 1);
    RetirementPayload firstValue(&control, 1);
    BOOST_REQUIRE(ch.push(firstValue));
    auto producer = ch.send(RetirementPayload(&control, 2));
    BOOST_REQUIRE(producer.await_suspend(std::noop_coroutine()));

    auto first = ch.recv();
    bool firstResult = true;
    std::thread firstThread([&] { firstResult = first.await_suspend(std::noop_coroutine()); });
    control.started.wait(false);
    auto second = ch.recv();
    BOOST_REQUIRE(second.await_suspend(std::noop_coroutine()));
    control.release.store(true);
    control.release.notify_one();
    firstThread.join();

    BOOST_CHECK(!firstResult);
    BOOST_CHECK(producer.await_resume());
    BOOST_CHECK_EQUAL(first.await_resume().tag, 1);
    BOOST_REQUIRE_EQUAL(ch.stats().count, 0U);
    BOOST_CHECK_EQUAL(second.await_resume().tag, 2);
}

BOOST_AUTO_TEST_CASE(pushKeepsStateAliveAcrossSizeCallback)
{
    std::shared_ptr<Channel<int>> owner;
    Channel<int>::Poster poster = [&owner](std::function<void()> f) {
        f();
        owner.reset();
    };
    owner = std::make_shared<Channel<int>>(poster, 1, 0, [&owner](const int&) {
        owner->cancel();
        return std::size_t{1};
    });
    auto parked = owner->recv();
    BOOST_REQUIRE(parked.await_suspend(std::noop_coroutine()));

    int value = 7;
    bool result = owner->push(value);
    BOOST_CHECK(!result);
    BOOST_CHECK(!owner);
    BOOST_CHECK_THROW(parked.await_resume(), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(recvMovesPayloadOutsideMutex)
{
    std::atomic<bool> armed{false};
    ReentrantMovePayload::ChannelType ch(inlinePoster(), 1);
    ReentrantMovePayload value(&ch, &armed, 11);
    BOOST_REQUIRE(ch.push(value));
    armed.store(true);

    auto receive = ch.recv();
    BOOST_CHECK(!receive.await_suspend(std::noop_coroutine()));
    BOOST_CHECK_EQUAL(receive.await_resume().tag, 11);
    BOOST_CHECK_EQUAL(ch.stats().count, 0U);
}

BOOST_AUTO_TEST_CASE(recvMoveFailureStillRetiresSlotAndAdmitsProducer)
{
    std::atomic<bool> throwFirst{false};
    std::atomic<bool> neverThrow{false};
    Channel<ThrowingMovePayload> ch(inlinePoster(), 1);
    ThrowingMovePayload firstValue(&throwFirst, 1);
    BOOST_REQUIRE(ch.push(firstValue));
    auto producer = ch.send(ThrowingMovePayload(&neverThrow, 2));
    BOOST_REQUIRE(producer.await_suspend(std::noop_coroutine()));
    throwFirst.store(true);

    auto first = ch.recv();
    BOOST_CHECK(!first.await_suspend(std::noop_coroutine()));
    BOOST_CHECK_THROW(first.await_resume(), std::runtime_error);
    BOOST_CHECK(producer.await_resume());
    BOOST_REQUIRE_EQUAL(ch.stats().count, 1U);

    auto second = ch.recv();
    BOOST_CHECK(!second.await_suspend(std::noop_coroutine()));
    BOOST_CHECK_EQUAL(second.await_resume().tag, 2);
    BOOST_CHECK_EQUAL(ch.stats().count, 0U);
}

BOOST_AUTO_TEST_CASE(queuedBytesSaturateAndRecoverInBothRemovalOrders)
{
    constexpr auto max = std::numeric_limits<std::size_t>::max();
    auto sizeOf = [](const std::size_t& value) { return value; };
    Channel<std::size_t> first(inlinePoster(), 2, 0, sizeOf);
    BOOST_REQUIRE(first.push(std::size_t{max}));
    BOOST_REQUIRE(first.push(std::size_t{1}));
    BOOST_CHECK_EQUAL(first.stats().bytes, max);
    BOOST_CHECK_EQUAL(syncWait(first.recv()), max);
    BOOST_CHECK_EQUAL(first.stats().bytes, 1U);
    BOOST_CHECK_EQUAL(syncWait(first.recv()), 1U);
    BOOST_CHECK_EQUAL(first.stats().bytes, 0U);

    Channel<std::size_t> second(inlinePoster(), 2, 0, sizeOf);
    BOOST_REQUIRE(second.push(std::size_t{1}));
    BOOST_REQUIRE(second.push(std::size_t{max}));
    BOOST_CHECK_EQUAL(second.stats().bytes, max);
    BOOST_CHECK_EQUAL(syncWait(second.recv()), 1U);
    BOOST_CHECK_EQUAL(second.stats().bytes, max);
    BOOST_CHECK_EQUAL(syncWait(second.recv()), max);
    BOOST_CHECK_EQUAL(second.stats().bytes, 0U);
}

BOOST_AUTO_TEST_CASE(saturatedParkedBacklogSupportsRepeatedRemoval)
{
    constexpr auto max = std::numeric_limits<std::size_t>::max();
    constexpr std::size_t count = 32;
    Channel<std::size_t> ch(inlinePoster(), 1, max, [](const std::size_t& value) { return value; });
    BOOST_REQUIRE(ch.push(0));
    std::vector<std::optional<Task<void>>> tasks;
    std::vector<std::shared_ptr<std::atomic<int>>> results;
    tasks.reserve(count);
    results.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        results.emplace_back(std::make_shared<std::atomic<int>>(99));
        tasks.emplace_back(sendSizeResult(ch, max, *results.back()));
        tasks.back()->start();
    }
    BOOST_REQUIRE_EQUAL(ch.stats().producerWaiters, count);
    BOOST_REQUIRE_EQUAL(ch.stats().parkedBytes, max);

    for (std::size_t i = 0; i + 1 < count; ++i)
    {
        tasks[i].reset();
        BOOST_CHECK_EQUAL(ch.stats().parkedBytes, max);
    }
    tasks.back().reset();
    BOOST_CHECK_EQUAL(ch.stats().producerWaiters, 0U);
    BOOST_CHECK_EQUAL(ch.stats().parkedBytes, 0U);
}

BOOST_AUTO_TEST_SUITE_END()
