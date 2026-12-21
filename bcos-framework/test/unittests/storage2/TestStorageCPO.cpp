#include "bcos-framework/storage2/MemoryStorage.h"
#include "bcos-framework/storage2/Storage.h"
#include "bcos-task/OneShot.h"
#include "bcos-task/Wait.h"
#include <boost/test/unit_test.hpp>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

using namespace bcos;

namespace
{
template <class T>
task::Task<void> storeResult(task::Task<T> pending, std::shared_ptr<std::optional<T>> output)
{
    output->emplace(co_await std::move(pending));
}

template <class T>
T runDelayed(task::Task<T> pending, task::OneShot<>::Ptr gate)
{
    auto output = std::make_shared<std::optional<T>>();
    auto waiter = storeResult(std::move(pending), output);
    waiter.start();
    BOOST_CHECK(!output->has_value());
    gate->complete();
    BOOST_REQUIRE(output->has_value());
    return std::move(output->value());
}

inline task::Task<void> markCompletion(task::Task<void> pending, std::shared_ptr<bool> completed)
{
    co_await std::move(pending);
    *completed = true;
}

void runDelayed(task::Task<void> pending, task::OneShot<>::Ptr gate)
{
    auto completed = std::make_shared<bool>(false);
    auto waiter = markCompletion(std::move(pending), completed);
    waiter.start();
    BOOST_CHECK(!*completed);
    gate->complete();
    BOOST_CHECK(*completed);
}

struct TestTag
{
    std::string text;
};

struct CountingRange
{
    explicit CountingRange(std::vector<std::string> input)
      : keys(std::move(input)),
        copies(std::make_shared<size_t>(0)),
        moves(std::make_shared<size_t>(0))
    {}
    CountingRange(const CountingRange& other)
      : keys(other.keys), copies(other.copies), moves(other.moves)
    {
        ++*copies;
    }
    CountingRange(CountingRange&& other) noexcept
      : keys(std::move(other.keys)), copies(other.copies), moves(other.moves)
    {
        ++*moves;
    }
    CountingRange& operator=(const CountingRange&) = delete;
    CountingRange& operator=(CountingRange&&) = delete;

    auto begin() const { return keys.begin(); }
    auto end() const { return keys.end(); }
    auto size() const { return keys.size(); }

    std::vector<std::string> keys;
    std::shared_ptr<size_t> copies;
    std::shared_ptr<size_t> moves;
};

class AsyncStorage
{
public:
    using Key = std::string;
    using Value = std::string;

    task::OneShot<>::Ptr resetGate()
    {
        m_gate = std::make_shared<task::OneShot<>>();
        return m_gate;
    }

    task::Task<std::optional<Value>> readOne(Key key)
    {
        co_await *m_gate;
        if (auto it = values.find(key); it != values.end())
        {
            co_return it->second;
        }
        co_return std::nullopt;
    }

    task::Task<std::vector<std::optional<Value>>> readSome(std::ranges::input_range auto keys)
    {
        co_await *m_gate;
        std::vector<std::optional<Value>> result;
        if constexpr (std::ranges::sized_range<decltype(keys)>)
        {
            result.reserve(keys.size());
        }
        for (auto const& key : keys)
        {
            if (auto it = values.find(key); it != values.end())
            {
                result.emplace_back(it->second);
            }
            else
            {
                result.emplace_back(std::nullopt);
            }
        }
        co_return result;
    }

    task::Task<void> writeOne(Key key, Value value)
    {
        co_await *m_gate;
        values.insert_or_assign(std::move(key), std::move(value));
    }

    task::Task<void> writeSome(std::vector<std::pair<Key, Value>> keyValues)
    {
        co_await *m_gate;
        for (auto& [key, value] : keyValues)
        {
            values.insert_or_assign(std::move(key), std::move(value));
        }
    }

    task::Task<void> removeOne(Key key, TestTag tag)
    {
        co_await *m_gate;
        lastTag = std::move(tag.text);
        values.erase(key);
    }

    task::Task<void> removeSome(std::vector<Key> keys)
    {
        co_await *m_gate;
        for (auto const& key : keys)
        {
            values.erase(key);
        }
    }

    struct Iterator
    {
        std::vector<std::tuple<Key, storage2::StorageValueType<Value>>> items;
        size_t index = 0;

        auto next()
        {
            std::optional<std::tuple<Key, storage2::StorageValueType<Value>>> result;
            if (index < items.size())
            {
                result.emplace(std::move(items[index++]));
            }
            return task::Immediate(std::move(result));
        }
    };

    task::Task<Iterator> range(storage2::RANGE_SEEK_TYPE, Key start)
    {
        co_await *m_gate;
        Iterator iterator;
        for (auto it = values.lower_bound(start); it != values.end(); ++it)
        {
            iterator.items.emplace_back(it->first, storage2::StorageValueType<Value>{it->second});
        }
        co_return iterator;
    }

    std::map<Key, Value> values;
    std::string lastTag;

private:
    task::OneShot<>::Ptr m_gate;
};

class TagInvokeStorage
{
public:
    task::OneShot<>::Ptr resetGate()
    {
        m_gate = std::make_shared<task::OneShot<>>();
        return m_gate;
    }

    task::OneShot<>& gate() { return *m_gate; }

    std::map<std::string, std::string> values;

private:
    task::OneShot<>::Ptr m_gate;
};

task::Task<std::optional<std::string>> tag_invoke(
    storage2::tag_t<storage2::readOne>, TagInvokeStorage& storage, std::string key)
{
    co_await storage.gate();
    if (auto it = storage.values.find(key); it != storage.values.end())
    {
        co_return it->second;
    }
    co_return std::nullopt;
}

task::Task<std::vector<std::optional<std::string>>> tag_invoke(
    storage2::tag_t<storage2::readSome>, TagInvokeStorage& storage, std::vector<std::string> keys)
{
    co_await storage.gate();
    std::vector<std::optional<std::string>> result;
    result.reserve(keys.size());
    for (auto const& key : keys)
    {
        if (auto it = storage.values.find(key); it != storage.values.end())
        {
            result.emplace_back(it->second);
        }
        else
        {
            result.emplace_back(std::nullopt);
        }
    }
    co_return result;
}

task::Task<void> tag_invoke(storage2::tag_t<storage2::writeOne>, TagInvokeStorage& storage,
    std::string key, std::string value)
{
    co_await storage.gate();
    storage.values.insert_or_assign(std::move(key), std::move(value));
}

task::Task<void> tag_invoke(storage2::tag_t<storage2::writeSome>, TagInvokeStorage& storage,
    std::vector<std::pair<std::string, std::string>> keyValues)
{
    co_await storage.gate();
    for (auto& [key, value] : keyValues)
    {
        storage.values.insert_or_assign(std::move(key), std::move(value));
    }
}

struct ImmediateReadOneStorage
{
    auto readOne(int key) -> task::Immediate<std::optional<int>>
    {
        if (key == 1)
        {
            return {std::make_optional(1)};
        }
        return {std::nullopt};
    }
};
}  // namespace

BOOST_AUTO_TEST_SUITE(TestStorageCPO)

BOOST_AUTO_TEST_CASE(asyncMembersOwnArgumentsAfterCpoReturns)
{
    AsyncStorage storage;
    storage.values.emplace("a", "A");

    auto value = runDelayed(storage2::readOne(storage, std::string{"a"}), storage.resetGate());
    BOOST_REQUIRE(value.has_value());
    BOOST_CHECK_EQUAL(*value, "A");

    auto values = runDelayed(
        storage2::readSome(storage, std::vector<std::string>{"a", "missing"}), storage.resetGate());
    BOOST_REQUIRE_EQUAL(values.size(), 2);
    BOOST_CHECK_EQUAL(values[0].value(), "A");
    BOOST_CHECK(!values[1].has_value());

    runDelayed(
        storage2::writeOne(storage, std::string{"b"}, std::string{"B"}), storage.resetGate());
    BOOST_CHECK_EQUAL(storage.values["b"], "B");

    runDelayed(storage2::writeSome(storage,
                   std::vector<std::pair<std::string, std::string>>{{"c", "C"}, {"d", "D"}}),
        storage.resetGate());
    BOOST_CHECK_EQUAL(storage.values["c"], "C");
    BOOST_CHECK_EQUAL(storage.values["d"], "D");

    runDelayed(
        storage2::removeOne(storage, std::string{"d"}, TestTag{"physical"}), storage.resetGate());
    BOOST_CHECK(!storage.values.contains("d"));
    BOOST_CHECK_EQUAL(storage.lastTag, "physical");

    runDelayed(
        storage2::removeSome(storage, std::vector<std::string>{"b", "c"}), storage.resetGate());
    BOOST_CHECK(!storage.values.contains("b"));
    BOOST_CHECK(!storage.values.contains("c"));

    storage.values.emplace("b", "B");
    storage.values.emplace("c", "C");
    auto iterator = runDelayed(
        storage2::range(storage, storage2::RANGE_SEEK, std::string{"b"}), storage.resetGate());
    auto first = task::syncWait(iterator.next());
    BOOST_REQUIRE(first.has_value());
    BOOST_CHECK_EQUAL(std::get<0>(*first), "b");
}

BOOST_AUTO_TEST_CASE(tagInvokeAdaptersOwnArgumentsAfterCpoReturns)
{
    TagInvokeStorage storage;
    storage.values.emplace("a", "A");

    auto value = runDelayed(storage2::readOne(storage, std::string{"a"}), storage.resetGate());
    BOOST_REQUIRE(value.has_value());
    BOOST_CHECK_EQUAL(*value, "A");

    auto values = runDelayed(
        storage2::readSome(storage, std::vector<std::string>{"a", "missing"}), storage.resetGate());
    BOOST_REQUIRE_EQUAL(values.size(), 2);
    BOOST_CHECK_EQUAL(values[0].value(), "A");
    BOOST_CHECK(!values[1].has_value());

    runDelayed(
        storage2::writeOne(storage, std::string{"b"}, std::string{"B"}), storage.resetGate());
    BOOST_CHECK_EQUAL(storage.values["b"], "B");

    runDelayed(storage2::writeSome(storage,
                   std::vector<std::pair<std::string, std::string>>{{"c", "C"}, {"d", "D"}}),
        storage.resetGate());
    BOOST_CHECK_EQUAL(storage.values["c"], "C");
    BOOST_CHECK_EQUAL(storage.values["d"], "D");
}

BOOST_AUTO_TEST_CASE(existsOneSupportsBothFallbackAwaitables)
{
    static_assert(
        std::same_as<decltype(storage2::existsOne(std::declval<ImmediateReadOneStorage&>(), 1)),
            task::Immediate<bool>>);
    static_assert(
        std::same_as<decltype(storage2::existsOne(std::declval<AsyncStorage&>(), std::string{})),
            task::Task<bool>>);

    ImmediateReadOneStorage immediate;
    BOOST_CHECK(task::syncWait(storage2::existsOne(immediate, 1)));
    BOOST_CHECK(!task::syncWait(storage2::existsOne(immediate, 2)));

    AsyncStorage async;
    async.values.emplace("a", "A");
    BOOST_CHECK(runDelayed(storage2::existsOne(async, std::string{"a"}), async.resetGate()));
    BOOST_CHECK(!runDelayed(storage2::existsOne(async, std::string{"missing"}), async.resetGate()));
}

BOOST_AUTO_TEST_CASE(batchCpoForwardsSyncRangesAndOwnsAsyncRanges)
{
    using SyncStorage = storage2::memory_storage::MemoryStorage<std::string, int>;
    SyncStorage sync;
    CountingRange syncLvalue{std::vector<std::string>{"a", "b"}};
    auto syncValues = storage2::readSome(sync, syncLvalue);
    BOOST_CHECK_EQUAL(*syncLvalue.copies, 0);
    BOOST_CHECK_EQUAL(*syncLvalue.moves, 0);
    task::syncWait(std::move(syncValues));

    CountingRange syncRvalue{std::vector<std::string>{"a", "b"}};
    auto syncRvalueValues = storage2::readSome(sync, std::move(syncRvalue));
    BOOST_CHECK_EQUAL(*syncRvalue.copies, 0);
    BOOST_CHECK_EQUAL(*syncRvalue.moves, 0);
    task::syncWait(std::move(syncRvalueValues));

    AsyncStorage async;
    async.values.emplace("a", "A");
    CountingRange asyncLvalue{std::vector<std::string>{"a"}};
    auto asyncLvalueValues = runDelayed(storage2::readSome(async, asyncLvalue), async.resetGate());
    BOOST_REQUIRE_EQUAL(asyncLvalueValues.size(), 1);
    BOOST_CHECK_EQUAL(*asyncLvalue.copies, 1);
    BOOST_CHECK_LE(*asyncLvalue.moves, 1);

    CountingRange asyncRvalue{std::vector<std::string>{"a"}};
    auto asyncRvalueValues =
        runDelayed(storage2::readSome(async, std::move(asyncRvalue)), async.resetGate());
    BOOST_REQUIRE_EQUAL(asyncRvalueValues.size(), 1);
    BOOST_CHECK_EQUAL(*asyncRvalue.copies, 0);
    BOOST_CHECK_GT(*asyncRvalue.moves, 0);
    BOOST_CHECK_LE(*asyncRvalue.moves, 2);
}

BOOST_AUTO_TEST_CASE(writeSomePreservesLvalueBatch)
{
    using Storage = storage2::memory_storage::MemoryStorage<std::string, std::string>;
    Storage first;
    Storage second;
    std::vector<std::pair<std::string, std::string>> rows{
        {"key-alpha-with-a-long-value", "value-alpha-with-a-long-value"},
        {"key-beta-with-a-long-value", "value-beta-with-a-long-value"}};
    const auto expected = rows;

    task::syncWait(storage2::writeSome(first, rows));
    BOOST_CHECK(rows == expected);

    task::syncWait(storage2::writeSome(second, rows));
    BOOST_CHECK(rows == expected);

    for (auto* storage : {&first, &second})
    {
        for (const auto& [key, value] : expected)
        {
            auto stored = task::syncWait(storage2::readOne(*storage, key));
            BOOST_REQUIRE(stored.has_value());
            BOOST_CHECK_EQUAL(*stored, value);
        }
    }
}

BOOST_AUTO_TEST_CASE(immediateWriteExecutesBeforeAwait)
{
    using Storage = storage2::memory_storage::MemoryStorage<int, int>;
    Storage storage;
    auto pending = storage2::writeOne(storage, 1, 42);
    static_assert(std::same_as<decltype(pending), task::Immediate<void>>);

    auto value = storage2::readOne(storage, 1);
    BOOST_REQUIRE(value.value().has_value());
    BOOST_CHECK_EQUAL(*value.value(), 42);
    task::syncWait(std::move(pending));
}

BOOST_AUTO_TEST_SUITE_END()
