/**
 *  Copyright (C) 2026 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 */
#include <bcos-framework/testutils/faker/FakeLedger.h>
#include <bcos-single-consensus/SingleNodeConsensus.h>
#include <bcos-task/OneShot.h>
#include <boost/test/unit_test.hpp>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace
{
class PendingLedger : public bcos::test::FakeLedger
{
public:
    bcos::task::OneShot<bcos::protocol::BlockNumber>::Ptr numberGate =
        std::make_shared<bcos::task::OneShot<bcos::protocol::BlockNumber>>();
    bcos::task::OneShot<bcos::protocol::Block::Ptr>::Ptr blockGate =
        std::make_shared<bcos::task::OneShot<bcos::protocol::Block::Ptr>>();
    std::promise<void> numberStarted;
    std::promise<void> blockStarted;

    bcos::task::Task<bcos::protocol::BlockNumber> getBlockNumber() override
    {
        numberStarted.set_value();
        auto [blockNumber] = co_await *numberGate;
        co_return blockNumber;
    }

    bcos::task::Task<bcos::crypto::HashType> getBlockHashByNumber(
        bcos::protocol::BlockNumber) override
    {
        co_return bcos::crypto::HashType{};
    }

    bcos::task::Task<bcos::protocol::Block::Ptr> getBlockDataByNumber(
        bcos::protocol::BlockNumber, int32_t) override
    {
        blockStarted.set_value();
        auto [block] = co_await *blockGate;
        co_return block;
    }
};

void checkStopReturns(bcos::single_consensus::SingleNodeConsensus& consensus,
    std::future<void>& started, std::function<void()> completePending)
{
    BOOST_REQUIRE(started.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    auto stop = std::async(std::launch::async, [&consensus] { consensus.stop(); });
    auto status = stop.wait_for(std::chrono::seconds(1));
    completePending();
    if (status != std::future_status::ready)
    {
        stop.wait();
    }
    BOOST_REQUIRE(status == std::future_status::ready);
    stop.get();
}
}  // namespace

BOOST_AUTO_TEST_SUITE(SingleNodeConsensusShutdownTest)

BOOST_AUTO_TEST_CASE(stopInterruptsPendingBlockNumberRead)
{
    bcos::engine::AnyEngineService engine;
    auto ledger = std::make_shared<PendingLedger>();
    auto started = ledger->numberStarted.get_future();
    bcos::single_consensus::SingleNodeConsensus consensus(engine, ledger);
    consensus.start();
    checkStopReturns(consensus, started, [&ledger] { ledger->numberGate->complete(0); });
}

BOOST_AUTO_TEST_CASE(stopInterruptsPendingHeadBlockRead)
{
    bcos::engine::AnyEngineService engine;
    auto ledger = std::make_shared<PendingLedger>();
    ledger->numberGate->complete(0);
    auto started = ledger->blockStarted.get_future();
    bcos::single_consensus::SingleNodeConsensus consensus(engine, ledger);
    consensus.start();
    checkStopReturns(consensus, started, [&ledger] { ledger->blockGate->complete(nullptr); });
}

BOOST_AUTO_TEST_CASE(notifiesOnCommittedEmptyAndTxBlocksAndSkipsUncommitted)
{
    struct ReadyLedger : public bcos::test::FakeLedger
    {
        bcos::task::Task<bcos::protocol::BlockNumber> getBlockNumber() override { co_return 0; }
        bcos::task::Task<bcos::crypto::HashType> getBlockHashByNumber(
            bcos::protocol::BlockNumber) override
        {
            co_return bcos::crypto::HashType(1);
        }
        bcos::task::Task<bcos::protocol::Block::Ptr> getBlockDataByNumber(
            bcos::protocol::BlockNumber, int32_t) override
        {
            co_return nullptr;
        }
    };

    struct ScriptedEngine
    {
        struct Step
        {
            bool hasTx = false;
            bcos::engine::PayloadValidationStatus newPayloadStatus =
                bcos::engine::PayloadValidationStatus::Valid;
        };
        struct State
        {
            std::vector<Step> steps;
            std::size_t index = 0;
            Step lastStep{};
            bcos::protocol::BlockNumber nextNumber = 1;
        };
        std::shared_ptr<State> state;

        bcos::task::Task<std::vector<std::string>> exchangeCapabilities(std::vector<std::string>)
        {
            co_return {};
        }
        bcos::task::Task<bcos::engine::ForkchoiceUpdatedResult> updateForkchoice(
            const bcos::engine::ForkchoiceState&, const bcos::engine::PayloadAttributes*,
            std::uint32_t)
        {
            co_return bcos::engine::ForkchoiceUpdatedResult{
                .payloadStatus = {.latestValidHash = std::nullopt,
                    .validationError = std::nullopt,
                    .status = bcos::engine::PayloadValidationStatus::Valid},
                .payloadId = std::string("payload-1"),
            };
        }
        bcos::task::Task<bcos::engine::GetPayloadResult> getPayload(
            const bcos::engine::PayloadID&, std::uint32_t)
        {
            auto data = std::make_unique<bcos::engine::GetPayloadData>();
            auto step = state->index < state->steps.size() ?
                            state->steps[state->index++] :
                            Step{.hasTx = false,
                                .newPayloadStatus = bcos::engine::PayloadValidationStatus::Invalid};
            state->lastStep = step;
            data->executionPayload.blockNumber = state->nextNumber;
            data->executionPayload.blockHash =
                bcos::crypto::HashType(static_cast<bcos::u256>(state->nextNumber + 10));
            if (step.hasTx)
            {
                data->executionPayload.transactions.push_back(
                    bcos::engine::EngineTransaction{.raw = bcos::bytes{0x01}, .decoded = nullptr});
            }
            co_return data;
        }
        bcos::task::Task<bcos::engine::PayloadStatus> newPayload(
            const bcos::engine::NewPayloadRequest&, std::uint32_t)
        {
            auto step = state->lastStep;
            if (step.newPayloadStatus == bcos::engine::PayloadValidationStatus::Valid)
            {
                ++state->nextNumber;
            }
            co_return bcos::engine::PayloadStatus{.latestValidHash = std::nullopt,
                .validationError = std::nullopt,
                .status = step.newPayloadStatus};
        }
        std::optional<bcos::protocol::BlockNumber> getSafeBlockNumber() const
        {
            return std::nullopt;
        }
        std::optional<bcos::protocol::BlockNumber> getFinalizedBlockNumber() const
        {
            return std::nullopt;
        }
        std::optional<bcos::protocol::BlockNumber> getHeadBlockNumber() const
        {
            return std::nullopt;
        }
    };

    // Sub-case A: produceEmptyBlocks=true notifies on committed empty block, skips failed
    // newPayload, and survives a throwing notifier to deliver the next committed block.
    {
        auto state = std::make_shared<ScriptedEngine::State>();
        state->steps = {
            {.hasTx = false, .newPayloadStatus = bcos::engine::PayloadValidationStatus::Valid},
            {.hasTx = false, .newPayloadStatus = bcos::engine::PayloadValidationStatus::Invalid},
            {.hasTx = false, .newPayloadStatus = bcos::engine::PayloadValidationStatus::Valid},
            {.hasTx = false, .newPayloadStatus = bcos::engine::PayloadValidationStatus::Valid},
        };
        std::mutex mutex;
        std::condition_variable cv;
        std::vector<bcos::protocol::BlockNumber> notified;
        bcos::engine::AnyEngineService engine(std::in_place_type<ScriptedEngine>, state);
        auto ledger = std::make_shared<ReadyLedger>();
        bcos::single_consensus::SingleNodeConsensus consensus(engine, ledger, 5, true);

        consensus.setBlockNumberNotifier([&](bcos::protocol::BlockNumber number) {
            std::lock_guard lock(mutex);
            notified.push_back(number);
            cv.notify_all();
            if (number == 2)
            {
                throw std::runtime_error("injected notifier failure");
            }
        });
        consensus.start();
        {
            std::unique_lock lock(mutex);
            BOOST_REQUIRE(
                cv.wait_for(lock, std::chrono::seconds(2), [&] { return notified.size() >= 3U; }));
        }
        consensus.stop();
        BOOST_REQUIRE_EQUAL(notified.size(), 3U);
        BOOST_CHECK_EQUAL(notified[0], 1);
        BOOST_CHECK_EQUAL(notified[1], 2);
        BOOST_CHECK_EQUAL(notified[2], 3);
    }

    // Sub-case B: produceEmptyBlocks=false skips empty blocks and notifies only when a tx commits.
    {
        auto state = std::make_shared<ScriptedEngine::State>();
        state->steps = {
            {.hasTx = false, .newPayloadStatus = bcos::engine::PayloadValidationStatus::Valid},
            {.hasTx = true, .newPayloadStatus = bcos::engine::PayloadValidationStatus::Valid},
        };
        std::mutex mutex;
        std::condition_variable cv;
        std::vector<bcos::protocol::BlockNumber> notified;
        bcos::engine::AnyEngineService engine(std::in_place_type<ScriptedEngine>, state);
        auto ledger = std::make_shared<ReadyLedger>();
        bcos::single_consensus::SingleNodeConsensus consensus(engine, ledger, 5, false);

        consensus.setBlockNumberNotifier([&](bcos::protocol::BlockNumber number) {
            std::lock_guard lock(mutex);
            notified.push_back(number);
            cv.notify_all();
        });
        consensus.start();
        {
            std::unique_lock lock(mutex);
            BOOST_REQUIRE(
                cv.wait_for(lock, std::chrono::seconds(2), [&] { return !notified.empty(); }));
        }
        consensus.stop();
        BOOST_REQUIRE_EQUAL(notified.size(), 1U);
        BOOST_CHECK_EQUAL(notified[0], 1);
    }
}

BOOST_AUTO_TEST_SUITE_END()
