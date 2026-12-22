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
 */

#include "bcos-task/Immediate.h"
#include "bcos-task/TBBWait.h"
#include "bcos-task/Task.h"
#include "bcos-task/Trait.h"
#include "bcos-task/Wait.h"
#include <boost/test/unit_test.hpp>
#include <concepts>
#include <coroutine>
#include <exception>
#include <type_traits>
#include <utility>

namespace
{
using namespace bcos::task;

template <class Value>
struct ReadyAwaiter
{
    Value value;

    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    Value await_resume() { return value; }
};

struct ResumeOnly
{
    int await_resume();
};
struct BadOperator
{
    int operator co_await() { return 0; }
};
struct BadReady
{
    void await_ready();
    void await_suspend(std::coroutine_handle<>);
    void await_resume();
};
struct BadSuspend
{
    bool await_ready();
    int await_suspend(std::coroutine_handle<>);
    void await_resume();
};
struct ExplicitBool
{
    explicit operator bool() const;
};
struct ExplicitReady
{
    ExplicitBool await_ready();
    void await_suspend(std::coroutine_handle<>);
    void await_resume();
};
struct HandleSuspend
{
    bool await_ready();
    std::coroutine_handle<> await_suspend(std::coroutine_handle<>);
    void await_resume();
};
struct RefHandleSuspend
{
    bool await_ready();
    std::coroutine_handle<>& await_suspend(std::coroutine_handle<>);
    void await_resume();
};

static_assert(detail::IsCoroutineHandle<std::coroutine_handle<>>);
static_assert(!detail::IsCoroutineHandle<std::coroutine_handle<>&>);
static_assert(!detail::IsCoroutineHandle<int>);
static_assert(!IsAwaitable<int>);
static_assert(!IsAwaitable<ResumeOnly>);
static_assert(!IsAwaitable<BadOperator>);
static_assert(!IsAwaitable<BadReady>);
static_assert(!IsAwaitable<BadSuspend>);
static_assert(!IsAwaitableReturnValue<int, int>);
static_assert(!IsAwaitableReturnValue<ResumeOnly, int>);
static_assert(!IsAwaitableReturnValue<BadOperator, int>);
static_assert(IsAwaiter<ExplicitReady>);
static_assert(IsAwaitable<ExplicitReady>);
static_assert(IsAwaiter<HandleSuspend>);
static_assert(IsAwaitable<HandleSuspend>);
static_assert(!IsAwaitable<RefHandleSuspend>);

struct RvalueAdl
{
};
ReadyAwaiter<int> operator co_await(RvalueAdl&&)
{
    return {42};
}

static_assert(IsAwaitable<RvalueAdl>);
static_assert(!IsAwaitable<RvalueAdl&>);
static_assert(std::same_as<AwaitableReturnType<RvalueAdl>, int>);
static_assert(IsAwaitableReturnValue<RvalueAdl, int>);

struct BothOperators
{
    ReadyAwaiter<short> operator co_await() && { return {1}; }
};
ReadyAwaiter<int> operator co_await(BothOperators&)
{
    return {2};
}

static_assert(std::same_as<AwaitableReturnType<BothOperators>, short>);
static_assert(std::same_as<AwaitableReturnType<BothOperators&>, int>);
static_assert(std::same_as<decltype(syncWait(std::declval<BothOperators>())), short>);
static_assert(std::same_as<decltype(syncWait(std::declval<BothOperators&>())), int>);

struct OverloadedOperators
{
    ReadyAwaiter<short> operator co_await() const& { return {1}; }
};
ReadyAwaiter<int> operator co_await(OverloadedOperators&)
{
    return {2};
}
struct AmbiguousOperators
{
    ReadyAwaiter<short> operator co_await() & { return {3}; }
};
ReadyAwaiter<int> operator co_await(AmbiguousOperators&)
{
    return {4};
}

Task<int> overloadedOperatorsResult(OverloadedOperators& value)
{
    co_return co_await value;
}

static_assert(IsAwaitable<OverloadedOperators&>);
static_assert(std::same_as<AwaitableReturnType<OverloadedOperators>, short>);
static_assert(std::same_as<AwaitableReturnType<OverloadedOperators&>, int>);
static_assert(std::same_as<decltype(syncWait(std::declval<OverloadedOperators&>())), int>);
static_assert(!IsAwaitable<AmbiguousOperators&>);
static_assert(!IsAwaitableReturnValue<AmbiguousOperators&, int>);

struct TemplateMemberOperators
{
    template <class = void>
    ReadyAwaiter<short> operator co_await() &
    {
        return {3};
    }
};
ReadyAwaiter<int> operator co_await(TemplateMemberOperators&)
{
    return {4};
}

struct NonTemplateMemberOperators
{
    ReadyAwaiter<short> operator co_await() & { return {3}; }
};
template <class = void>
ReadyAwaiter<int> operator co_await(NonTemplateMemberOperators&)
{
    return {4};
}

struct ConstAmbiguousOperators
{
    ReadyAwaiter<short> operator co_await() const& { return {3}; }
};
ReadyAwaiter<int> operator co_await(const ConstAmbiguousOperators&)
{
    return {4};
}

Task<int> templateMemberOperatorsResult(TemplateMemberOperators& value)
{
    co_return co_await value;
}

template <class T>
concept CanSyncWait = requires(T&& t) { syncWait(std::forward<T>(t)); };
template <class T>
concept CanTbbSyncWait = requires(T&& t) { bcos::task::tbb::syncWait(std::forward<T>(t)); };

static_assert(IsAwaitable<TemplateMemberOperators&>);
static_assert(!IsAwaitable<TemplateMemberOperators>);
static_assert(!IsAwaitable<const TemplateMemberOperators&>);
static_assert(std::same_as<AwaitableReturnType<TemplateMemberOperators&>, int>);
static_assert(IsAwaitableReturnValue<TemplateMemberOperators&, int>);
static_assert(std::same_as<decltype(syncWait(std::declval<TemplateMemberOperators&>())), int>);
static_assert(
    std::same_as<decltype(bcos::task::tbb::syncWait(std::declval<TemplateMemberOperators&>())),
        int>);

Task<int> nonTemplateMemberOperatorsResult(NonTemplateMemberOperators& value)
{
    co_return co_await value;
}

static_assert(IsAwaitable<NonTemplateMemberOperators&>);
static_assert(!IsAwaitable<NonTemplateMemberOperators>);
static_assert(!IsAwaitable<const NonTemplateMemberOperators&>);
static_assert(std::same_as<AwaitableReturnType<NonTemplateMemberOperators&>, short>);
static_assert(IsAwaitableReturnValue<NonTemplateMemberOperators&, short>);
static_assert(std::same_as<decltype(syncWait(std::declval<NonTemplateMemberOperators&>())), short>);
static_assert(
    std::same_as<decltype(bcos::task::tbb::syncWait(std::declval<NonTemplateMemberOperators&>())),
        short>);

static_assert(!IsAwaitable<ConstAmbiguousOperators&>);
static_assert(!IsAwaitable<const ConstAmbiguousOperators&>);
static_assert(!IsAwaitableReturnValue<ConstAmbiguousOperators&, int>);
static_assert(!CanSyncWait<ConstAmbiguousOperators&>);
static_assert(!CanTbbSyncWait<ConstAmbiguousOperators&>);

struct LvalueAwaiter
{
    LvalueAwaiter() = default;
    LvalueAwaiter(const LvalueAwaiter&) = delete;
    LvalueAwaiter(LvalueAwaiter&&) = default;

    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    int await_resume() & { return 42; }
};
struct LvalueOperator
{
    LvalueAwaiter awaiter;
    LvalueAwaiter& operator co_await() & { return awaiter; }
};

static_assert(IsAwaitable<LvalueAwaiter>);
static_assert(std::same_as<AwaitableReturnType<LvalueAwaiter>, int>);
static_assert(IsAwaitable<LvalueOperator&>);
static_assert(!IsAwaitable<LvalueOperator>);
static_assert(std::same_as<AwaitableType<LvalueOperator&>, LvalueAwaiter&>);
static_assert(std::same_as<AwaitableReturnType<LvalueOperator&>, int>);
static_assert(std::same_as<decltype(syncWait(std::declval<LvalueOperator&>())), int>);

struct SpecificPromise
{
};
struct SpecificAwaiter
{
    bool await_ready();
    void await_suspend(std::coroutine_handle<SpecificPromise>);
    int await_resume();
};

static_assert(!IsAwaitable<SpecificAwaiter>);
static_assert(IsAwaitableWithoutTransform<SpecificAwaiter, SpecificPromise>);
static_assert(
    std::same_as<AwaitableReturnTypeWithoutTransform<SpecificAwaiter, SpecificPromise>, int>);

struct TransformInput
{
};
class TransformTask
{
public:
    struct promise_type
    {
        int value;

        TransformTask get_return_object()
        {
            return TransformTask{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int result) { value = result; }
        void unhandled_exception() { std::terminate(); }
        ReadyAwaiter<int> await_transform(TransformInput) { return {7}; }
    };

    explicit TransformTask(std::coroutine_handle<promise_type> handle) : m_handle(handle) {}
    TransformTask(const TransformTask&) = delete;
    TransformTask(TransformTask&&) = delete;
    ~TransformTask() { m_handle.destroy(); }

    int start()
    {
        m_handle.resume();
        return m_handle.promise().value;
    }

private:
    std::coroutine_handle<promise_type> m_handle;
};

TransformTask transformedCoroutine()
{
    co_return co_await TransformInput{};
}

static_assert(!IsAwaitable<TransformInput>);
static_assert(IsAwaitable<TransformInput, TransformTask::promise_type>);
static_assert(std::same_as<AwaitableReturnType<TransformInput, TransformTask::promise_type>, int>);
static_assert(IsAwaitableReturnValue<TransformInput, int, TransformTask::promise_type>);
static_assert(!IsAwaitable<ReadyAwaiter<int>, TransformTask::promise_type>);
static_assert(!IsAwaitableReturnValue<ReadyAwaiter<int>, int, TransformTask::promise_type>);

static_assert(IsCoroutineReturnObject<Task<int>>);
static_assert(IsCoroutineReturnObject<TaskPure>);
static_assert(!IsCoroutineReturnObject<Immediate<int>>);
static_assert(!IsCoroutineReturnObject<int>);

BOOST_AUTO_TEST_SUITE(TraitTest)

BOOST_AUTO_TEST_CASE(OperatorSelectionFollowsValueCategory)
{
    BothOperators value;
    BOOST_CHECK_EQUAL(syncWait(value), 2);
    BOOST_CHECK_EQUAL(syncWait(BothOperators{}), 1);
    BOOST_CHECK_EQUAL(syncWait(RvalueAdl{}), 42);

    OverloadedOperators overloaded;
    BOOST_CHECK_EQUAL(syncWait(overloaded), 2);
    BOOST_CHECK_EQUAL(syncWait(OverloadedOperators{}), 1);
    BOOST_CHECK_EQUAL(syncWait(overloadedOperatorsResult(overloaded)), 2);
}

BOOST_AUTO_TEST_CASE(OperatorSelectionFollowsTemplateTieBreaking)
{
    TemplateMemberOperators tmplMember;
    BOOST_CHECK_EQUAL(syncWait(tmplMember), 4);
    BOOST_CHECK_EQUAL(syncWait(templateMemberOperatorsResult(tmplMember)), 4);
    BOOST_CHECK_EQUAL(bcos::task::tbb::syncWait(tmplMember), 4);

    NonTemplateMemberOperators ntMember;
    BOOST_CHECK_EQUAL(syncWait(ntMember), 3);
    BOOST_CHECK_EQUAL(syncWait(nonTemplateMemberOperatorsResult(ntMember)), 3);
    BOOST_CHECK_EQUAL(bcos::task::tbb::syncWait(ntMember), 3);
}

BOOST_AUTO_TEST_CASE(LvalueAwaiterDoesNotRequireCopy)
{
    LvalueOperator value;
    BOOST_CHECK_EQUAL(syncWait(value), 42);
    BOOST_CHECK_EQUAL(syncWait(LvalueAwaiter{}), 42);
}

BOOST_AUTO_TEST_CASE(AwaitTransformParticipatesInAwaiterSelection)
{
    auto task = transformedCoroutine();
    BOOST_CHECK_EQUAL(task.start(), 7);
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace
