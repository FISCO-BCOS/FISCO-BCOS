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

struct LvalueHandleParamAwaiter
{
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>&) const noexcept {}
    int await_resume() const noexcept { return 11; }
};
struct RvalueHandleParamAwaiter
{
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>&&) const noexcept {}
    int await_resume() const noexcept { return 12; }
};

static_assert(!IsAwaiter<LvalueHandleParamAwaiter>);
static_assert(!IsAwaitable<LvalueHandleParamAwaiter>);
static_assert(!IsAwaitableWithoutTransform<LvalueHandleParamAwaiter, SyncTask::promise_type>);
static_assert(IsAwaiter<RvalueHandleParamAwaiter>);
static_assert(IsAwaitableWithoutTransform<RvalueHandleParamAwaiter, SyncTask::promise_type>);

Task<int> rvalueHandleCoroutine()
{
    co_return co_await RvalueHandleParamAwaiter{};
}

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

// getAwaiter uses a deterministic member -> ADL -> self rule, and syncWait co_awaits that
// selected awaiter. AwaitableReturnType and syncWait therefore always describe the same awaiter,
// independent of language co_await overload resolution on dual-operator overload sets.
struct OverloadedOperators
{
    ReadyAwaiter<short> operator co_await() const& { return {1}; }
};
[[maybe_unused]] ReadyAwaiter<int> operator co_await(OverloadedOperators&)
{
    return {2};
}
struct AmbiguousOperators
{
    ReadyAwaiter<short> operator co_await() & { return {3}; }
};
[[maybe_unused]] ReadyAwaiter<int> operator co_await(AmbiguousOperators&)
{
    return {4};
}

static_assert(IsAwaitable<OverloadedOperators&>);
static_assert(std::same_as<AwaitableReturnType<OverloadedOperators>, short>);
static_assert(std::same_as<AwaitableReturnType<OverloadedOperators&>, short>);
static_assert(std::same_as<decltype(syncWait(std::declval<OverloadedOperators&>())), short>);

static_assert(IsAwaitable<AmbiguousOperators&>);
static_assert(!IsAwaitable<AmbiguousOperators>);
static_assert(IsAwaitableReturnValue<AmbiguousOperators&, short>);
static_assert(std::same_as<decltype(syncWait(std::declval<AmbiguousOperators&>())), short>);

struct TemplateMemberOperators
{
    template <class = void>
    ReadyAwaiter<short> operator co_await() &
    {
        return {3};
    }
};
[[maybe_unused]] ReadyAwaiter<int> operator co_await(TemplateMemberOperators&)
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
[[maybe_unused]] ReadyAwaiter<int> operator co_await(const ConstAmbiguousOperators&)
{
    return {4};
}

Task<int> nonTemplateMemberOperatorsResult(NonTemplateMemberOperators& value)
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
static_assert(std::same_as<AwaitableReturnType<TemplateMemberOperators&>, short>);
static_assert(IsAwaitableReturnValue<TemplateMemberOperators&, short>);
static_assert(std::same_as<decltype(syncWait(std::declval<TemplateMemberOperators&>())), short>);
static_assert(
    std::same_as<decltype(bcos::task::tbb::syncWait(std::declval<TemplateMemberOperators&>())),
        short>);

static_assert(IsAwaitable<NonTemplateMemberOperators&>);
static_assert(!IsAwaitable<NonTemplateMemberOperators>);
static_assert(!IsAwaitable<const NonTemplateMemberOperators&>);
static_assert(std::same_as<AwaitableReturnType<NonTemplateMemberOperators&>, short>);
static_assert(IsAwaitableReturnValue<NonTemplateMemberOperators&, short>);
static_assert(std::same_as<decltype(syncWait(std::declval<NonTemplateMemberOperators&>())), short>);
static_assert(
    std::same_as<decltype(bcos::task::tbb::syncWait(std::declval<NonTemplateMemberOperators&>())),
        short>);

static_assert(IsAwaitable<ConstAmbiguousOperators&>);
static_assert(IsAwaitable<const ConstAmbiguousOperators&>);
static_assert(IsAwaitableReturnValue<ConstAmbiguousOperators&, short>);
static_assert(CanSyncWait<ConstAmbiguousOperators&>);
static_assert(CanTbbSyncWait<ConstAmbiguousOperators&>);

// Reviewer F1 cases: const& member vs non-const lvalue ADL template, with and without a
// deleted rvalue member. The ADL result (70000/80000) is outside short's range, and must
// never be stored into short.
struct ConstMemberDeletedRvalueOperators
{
    ReadyAwaiter<short> operator co_await() const& { return {7}; }
    ReadyAwaiter<short> operator co_await() && = delete;
};
template <class = void>
ReadyAwaiter<int> operator co_await(ConstMemberDeletedRvalueOperators&)
{
    return {70000};
}

struct ConstMemberOperators
{
    ReadyAwaiter<short> operator co_await() const& { return {8}; }
};
template <class = void>
ReadyAwaiter<int> operator co_await(ConstMemberOperators&)
{
    return {80000};
}

static_assert(IsAwaitable<ConstMemberDeletedRvalueOperators&>);
static_assert(!IsAwaitable<ConstMemberDeletedRvalueOperators>);
static_assert(!CanSyncWait<ConstMemberDeletedRvalueOperators>);
static_assert(std::same_as<AwaitableReturnType<ConstMemberDeletedRvalueOperators&>, short>);
static_assert(
    std::same_as<decltype(syncWait(std::declval<ConstMemberDeletedRvalueOperators&>())), short>);
static_assert(std::same_as<decltype(bcos::task::tbb::syncWait(
                               std::declval<ConstMemberDeletedRvalueOperators&>())),
    short>);

static_assert(IsAwaitable<ConstMemberOperators&>);
static_assert(CanSyncWait<ConstMemberOperators>);
static_assert(std::same_as<decltype(syncWait(std::declval<ConstMemberOperators>())), short>);
static_assert(std::same_as<AwaitableReturnType<ConstMemberOperators&>, short>);
static_assert(std::same_as<decltype(syncWait(std::declval<ConstMemberOperators&>())), short>);
static_assert(
    std::same_as<decltype(bcos::task::tbb::syncWait(std::declval<ConstMemberOperators&>())),
        short>);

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

static_assert(
    std::same_as<decltype(getAwaitable(std::declval<ReadyAwaiter<int>&>())), ReadyAwaiter<int>&>);
static_assert(std::same_as<decltype(getAwaitable(std::declval<const ReadyAwaiter<int>&>())),
    const ReadyAwaiter<int>&>);
static_assert(
    std::same_as<decltype(getAwaitable(std::declval<ReadyAwaiter<int>>())), ReadyAwaiter<int>>);
static_assert(
    std::same_as<decltype(getAwaitable(std::declval<ReadyAwaiter<int>&&>())), ReadyAwaiter<int>>);
static_assert(
    std::same_as<decltype(getAwaitable(std::declval<LvalueOperator&>())), LvalueAwaiter&>);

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

struct SyncSpecificAwaiter
{
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<SyncTask::promise_type>) const noexcept {}
    int await_resume() const noexcept { return 4242; }
};
struct TbbSpecificAwaiter
{
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<bcos::task::Task<void>::promise_type>) const noexcept
    {}
    int await_resume() const noexcept { return 4343; }
};
struct SyncSpecificRvalueHandleAwaiter
{
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<SyncTask::promise_type>&&) const noexcept {}
    int await_resume() const noexcept { return 4545; }
};

static_assert(!IsAwaitable<SyncSpecificAwaiter>);
static_assert(IsAwaitableWithoutTransform<SyncSpecificAwaiter, SyncTask::promise_type>);
static_assert(CanSyncWait<SyncSpecificAwaiter>);
static_assert(!CanTbbSyncWait<SyncSpecificAwaiter>);
static_assert(!CanSyncWait<SpecificAwaiter>);

static_assert(
    IsAwaitableWithoutTransform<TbbSpecificAwaiter, bcos::task::Task<void>::promise_type>);
static_assert(!IsAwaitableWithoutTransform<TbbSpecificAwaiter, SyncTask::promise_type>);
static_assert(!CanSyncWait<TbbSpecificAwaiter>);
static_assert(CanTbbSyncWait<TbbSpecificAwaiter>);
static_assert(CanSyncWait<SyncSpecificRvalueHandleAwaiter>);

struct LvalueMemberRefAwaiter
{
    int member = 111;
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    int& await_resume() noexcept { return member; }
};
struct FreshMemberRefAwaiter
{
    int member = 777;
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    int& await_resume() noexcept { return member; }
};
struct DualRefOperand
{
    LvalueMemberRefAwaiter lvalueAwaiter;
    LvalueMemberRefAwaiter& operator co_await() & { return lvalueAwaiter; }
    FreshMemberRefAwaiter operator co_await() && { return {}; }
};

static_assert(std::same_as<decltype(syncWait(std::declval<DualRefOperand&>())), int&>);
static_assert(std::same_as<decltype(syncWait(std::declval<DualRefOperand>())), int>);
static_assert(
    std::same_as<decltype(bcos::task::tbb::syncWait(std::declval<DualRefOperand&>())), int&>);
static_assert(
    std::same_as<decltype(bcos::task::tbb::syncWait(std::declval<DualRefOperand>())), int>);

struct RvalueRefAwaiter
{
    int* ptr;
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    int&& await_resume() noexcept { return std::move(*ptr); }
};
struct ValueResumeAwaiter
{
    int value;
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return value; }
};
struct TempRvalueRefOperand
{
    int storage = 70000;
    RvalueRefAwaiter operator co_await() & { return RvalueRefAwaiter{&storage}; }
    ValueResumeAwaiter operator co_await() && { return ValueResumeAwaiter{54321}; }
};

static_assert(
    std::same_as<AwaitableReturnTypeWithoutTransform<TempRvalueRefOperand&, SyncTask::promise_type>,
        int&&>);
static_assert(std::same_as<decltype(syncWait(std::declval<TempRvalueRefOperand&>())), int>);
static_assert(
    std::same_as<decltype(bcos::task::tbb::syncWait(std::declval<TempRvalueRefOperand&>())), int>);

struct StoredRvalueRefAwaiter
{
    int storage = 80000;
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    int&& await_resume() noexcept { return std::move(storage); }
};
struct StoredRvalueRefOperand
{
    StoredRvalueRefAwaiter awaiter;
    StoredRvalueRefAwaiter& operator co_await() & { return awaiter; }
};

static_assert(std::same_as<decltype(syncWait(std::declval<StoredRvalueRefOperand&>())), int&&>);
static_assert(
    std::same_as<decltype(bcos::task::tbb::syncWait(std::declval<StoredRvalueRefOperand&>())),
        int&&>);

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
}

BOOST_AUTO_TEST_CASE(DeterministicMemberFirstOperatorSelection)
{
    OverloadedOperators overloaded;
    static_assert(std::same_as<decltype(syncWait(overloaded)), short>);
    BOOST_CHECK_EQUAL(syncWait(overloaded), 1);
    BOOST_CHECK_EQUAL(bcos::task::tbb::syncWait(overloaded), 1);
    BOOST_CHECK_EQUAL(syncWait(OverloadedOperators{}), 1);

    AmbiguousOperators ambiguous;
    BOOST_CHECK_EQUAL(syncWait(ambiguous), 3);
    BOOST_CHECK_EQUAL(bcos::task::tbb::syncWait(ambiguous), 3);

    TemplateMemberOperators tmplMember;
    BOOST_CHECK_EQUAL(syncWait(tmplMember), 3);
    BOOST_CHECK_EQUAL(bcos::task::tbb::syncWait(tmplMember), 3);

    NonTemplateMemberOperators ntMember;
    BOOST_CHECK_EQUAL(syncWait(ntMember), 3);
    BOOST_CHECK_EQUAL(syncWait(nonTemplateMemberOperatorsResult(ntMember)), 3);
    BOOST_CHECK_EQUAL(bcos::task::tbb::syncWait(ntMember), 3);

    ConstAmbiguousOperators constAmbiguous;
    BOOST_CHECK_EQUAL(syncWait(constAmbiguous), 3);
    BOOST_CHECK_EQUAL(bcos::task::tbb::syncWait(constAmbiguous), 3);
}

BOOST_AUTO_TEST_CASE(ConversionPrecedesMemberChoiceDoesNotNarrow)
{
    // syncWait awaits the selected member awaiter directly, so the ADL int result (70000/80000)
    // is never narrowed into short, and both wrappers agree with AwaitableReturnType.
    ConstMemberDeletedRvalueOperators deletedRvalue;
    static_assert(std::same_as<decltype(syncWait(deletedRvalue)), short>);
    BOOST_CHECK_EQUAL(syncWait(deletedRvalue), 7);
    BOOST_CHECK_EQUAL(bcos::task::tbb::syncWait(deletedRvalue), 7);

    ConstMemberOperators constMember;
    static_assert(std::same_as<decltype(syncWait(constMember)), short>);
    BOOST_CHECK_EQUAL(syncWait(constMember), 8);
    BOOST_CHECK_EQUAL(bcos::task::tbb::syncWait(constMember), 8);
}

BOOST_AUTO_TEST_CASE(AwaitSuspendUsesPrvalueHandle)
{
    BOOST_CHECK_EQUAL(syncWait(RvalueHandleParamAwaiter{}), 12);
    BOOST_CHECK_EQUAL(syncWait(rvalueHandleCoroutine()), 12);
}

BOOST_AUTO_TEST_CASE(GetAwaitableOwnership)
{
    auto&& saved = getAwaitable(ReadyAwaiter<int>{42});
    static_assert(std::is_rvalue_reference_v<decltype(saved)>);
    BOOST_CHECK_EQUAL(saved.value, 42);

    ReadyAwaiter<int> lvalue{7};
    BOOST_CHECK_EQUAL(&getAwaitable(lvalue), &lvalue);
    BOOST_CHECK_EQUAL(getAwaitable(lvalue).value, 7);

    LvalueOperator lvalueOperator;
    static_assert(std::same_as<decltype(getAwaitable(lvalueOperator)), LvalueAwaiter&>);
    BOOST_CHECK_EQUAL(&getAwaitable(lvalueOperator), &lvalueOperator.awaiter);
}

BOOST_AUTO_TEST_CASE(SyncWaitUsesConcretePromiseHandle)
{
    BOOST_CHECK_EQUAL(syncWait(SyncSpecificAwaiter{}), 4242);
    BOOST_CHECK_EQUAL(bcos::task::tbb::syncWait(TbbSpecificAwaiter{}), 4343);
    BOOST_CHECK_EQUAL(syncWait(SyncSpecificRvalueHandleAwaiter{}), 4545);
    syncWait(Immediate<void>{});
    BOOST_CHECK_EQUAL(syncWait(Immediate<int>{99}), 99);
}

BOOST_AUTO_TEST_CASE(ReferenceResultsRespectAwaiterLifetime)
{
    DualRefOperand dual;
    static_assert(std::same_as<decltype(syncWait(dual)), int&>);
    int& lref = syncWait(dual);
    BOOST_CHECK_EQUAL(&lref, &dual.lvalueAwaiter.member);
    BOOST_CHECK_EQUAL(lref, 111);
    lref = 222;
    BOOST_CHECK_EQUAL(dual.lvalueAwaiter.member, 222);

    static_assert(std::same_as<decltype(syncWait(std::move(dual))), int>);
    int owned = syncWait(std::move(dual));
    BOOST_CHECK_EQUAL(owned, 777);
    owned = 888;
    BOOST_CHECK_EQUAL(dual.lvalueAwaiter.member, 222);

    int& tlref = bcos::task::tbb::syncWait(dual);
    BOOST_CHECK_EQUAL(&tlref, &dual.lvalueAwaiter.member);
    BOOST_CHECK_EQUAL(bcos::task::tbb::syncWait(std::move(dual)), 777);

    TempRvalueRefOperand tempRvalueRef;
    BOOST_CHECK_EQUAL(syncWait(tempRvalueRef), 70000);
    BOOST_CHECK_EQUAL(bcos::task::tbb::syncWait(tempRvalueRef), 70000);

    StoredRvalueRefOperand storedRvalueRef;
    static_assert(std::same_as<decltype(syncWait(storedRvalueRef)), int&&>);
    int&& rref = syncWait(storedRvalueRef);
    BOOST_CHECK_EQUAL(&rref, &storedRvalueRef.awaiter.storage);
    BOOST_CHECK_EQUAL(rref, 80000);

    int&& trref = bcos::task::tbb::syncWait(storedRvalueRef);
    BOOST_CHECK_EQUAL(&trref, &storedRvalueRef.awaiter.storage);
    BOOST_CHECK_EQUAL(trref, 80000);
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
