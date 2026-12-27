/*
 *  Copyright (C) 2021 FISCO BCOS.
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

#pragma once

#include <concepts>
#include <coroutine>
#include <memory>
#include <type_traits>
#include <utility>

namespace bcos::task
{

template <class Task>
concept HasADLCoAwait = requires(Task&& task) { operator co_await(std::forward<Task>(task)); };
template <class Task>
concept HasMemberCoAwait = requires(Task&& task) { std::forward<Task>(task).operator co_await(); };

namespace detail
{
template <class Type>
consteval bool isCoroutineHandle(std::type_identity<Type>)
{
    return false;
}
template <class Promise>
consteval bool isCoroutineHandle(std::type_identity<std::coroutine_handle<Promise>>)
{
    return true;
}

template <class Type>
concept IsCoroutineHandle = isCoroutineHandle(std::type_identity<Type>{});

template <class Type>
concept AwaitSuspendResult =
    std::same_as<Type, void> || std::same_as<Type, bool> || IsCoroutineHandle<Type>;

template <class Awaitable, class Promise>
concept HasAwaitTransform = requires(Awaitable&& awaitable, Promise& promise) {
    promise.await_transform(std::forward<Awaitable>(awaitable));
};

template <class Awaitable>
constexpr decltype(auto) getAwaitable(Awaitable&& awaitable) noexcept
{
    return std::forward<Awaitable>(awaitable);
}

template <class Awaitable, class Promise>
    requires HasAwaitTransform<Awaitable, Promise>
constexpr decltype(auto) getAwaitable(Awaitable&& awaitable, Promise& promise)
{
    return promise.await_transform(std::forward<Awaitable>(awaitable));
}

// Deterministic selection: member operator co_await, then ADL, then the object itself.
// C++ forbids co_await in unevaluated contexts, so combined member/ADL overload resolution
// cannot be reproduced losslessly here; callers must co_await the selected awaiter rather
// than re-running co_await on the original operand.
template <class Awaitable>
constexpr decltype(auto) getAwaiter(Awaitable&& awaitable)
{
    if constexpr (HasMemberCoAwait<Awaitable>)
    {
        return std::forward<Awaitable>(awaitable).operator co_await();
    }
    else if constexpr (HasADLCoAwait<Awaitable>)
    {
        return operator co_await(std::forward<Awaitable>(awaitable));
    }
    else
    {
        return std::forward<Awaitable>(awaitable);
    }
}

// Exposes only the awaiter interface (no operator co_await) so co_await on a view uses the
// selected awaiter directly without re-querying operator co_await on the original operand.
template <class Awaiter, class Promise>
struct AwaiterView
{
    Awaiter* m_awaiter;

    bool await_ready() { return static_cast<bool>(m_awaiter->await_ready()); }

    decltype(auto) await_suspend(std::coroutine_handle<Promise> handle)
    {
        return m_awaiter->await_suspend(std::move(handle));
    }

    decltype(auto) await_resume() { return m_awaiter->await_resume(); }
};

template <class Promise, class Awaiter>
AwaiterView<Awaiter, Promise> makeAwaiterView(Awaiter& awaiter)
{
    return AwaiterView<Awaiter, Promise>{std::addressof(awaiter)};
}

template <class Awaiter>
auto asLvalue(Awaiter&&) -> Awaiter&;
}  // namespace detail

template <class Awaiter, class... Promise>
concept IsAwaiter = requires(Awaiter& awaiter) {
    awaiter.await_ready() ? 1 : 0;
    { awaiter.await_suspend(std::coroutine_handle<Promise...>{}) } -> detail::AwaitSuspendResult;
    awaiter.await_resume();
};

template <class Awaitable>
concept HasAwaitable = IsAwaiter<Awaitable>;

template <class Task>
constexpr decltype(auto) getAwaiter(Task&& task)
{
    return detail::getAwaiter(detail::getAwaitable(std::forward<Task>(task)));
}

template <class Task>
constexpr decltype(auto) getAwaitable(Task&& task)
{
    using AwaiterRef = decltype(getAwaiter(std::forward<Task>(task)));
    if constexpr (std::is_lvalue_reference_v<Task> || !std::is_reference_v<AwaiterRef>)
    {
        return getAwaiter(std::forward<Task>(task));
    }
    else
    {
        // Materialize an owned prvalue so binding a local reference to it extends lifetime
        // instead of referring into a temporary operand.
        using OwnedAwaiter = std::remove_cvref_t<AwaiterRef>;
        return OwnedAwaiter(getAwaiter(std::forward<Task>(task)));
    }
}

template <class Task, class... Promise>
using AwaiterType = decltype(detail::getAwaiter(
    detail::getAwaitable(std::declval<Task>(), std::declval<Promise&>()...)));

template <class Task, class... Promise>
concept IsAwaitable = requires(Task&& task, Promise&... promise) {
    {
        detail::getAwaiter(detail::getAwaitable(std::forward<Task>(task), promise...))
    } -> IsAwaiter<Promise...>;
};

template <class Task>
using AwaiterWithoutTransformType = decltype(detail::getAwaiter(std::declval<Task>()));
template <class Task, class... Promise>
concept IsAwaitableWithoutTransform = requires(Task&& task) {
    { detail::getAwaiter(std::forward<Task>(task)) } -> IsAwaiter<Promise...>;
};
template <class Task, class... Promise>
    requires IsAwaitableWithoutTransform<Task, Promise...>
using AwaitableReturnTypeWithoutTransform =
    decltype(detail::asLvalue(std::declval<AwaiterWithoutTransformType<Task>>()).await_resume());

namespace detail
{
// A reference result may only escape as a reference when the awaiter itself is a reference
// (its storage is not a temporary materialized for co_await). Otherwise syncWait materializes
// an owned value within the co_await full-expression and returns that value.
template <class Task, class... Promise>
concept PreservesAwaitReference =
    std::is_reference_v<AwaitableReturnTypeWithoutTransform<Task, Promise...>> &&
    std::is_reference_v<AwaiterWithoutTransformType<Task>>;

template <class Task, class... Promise>
using SyncWaitReturnType = std::conditional_t<PreservesAwaitReference<Task, Promise...>,
    AwaitableReturnTypeWithoutTransform<Task, Promise...>,
    std::remove_cvref_t<AwaitableReturnTypeWithoutTransform<Task, Promise...>>>;
}  // namespace detail

template <class Task, class... Promise>
    requires IsAwaitable<Task, Promise...>
using AwaitableTrait = std::type_identity<AwaiterType<Task, Promise...>>;
template <class Task, class... Promise>
using AwaitableType = typename AwaitableTrait<Task, Promise...>::type;

template <class Task, class... Promise>
    requires IsAwaitable<Task, Promise...>
using AwaitableReturnTrait = std::type_identity<
    decltype(detail::asLvalue(std::declval<AwaitableType<Task, Promise...>>()).await_resume())>;
template <class Task, class... Promise>
using AwaitableReturnType = typename AwaitableReturnTrait<Task, Promise...>::type;

template <class ReturnValue, class ValueType, class... Promise>
concept IsAwaitableReturnValue =
    IsAwaitable<ReturnValue, Promise...> &&
    std::same_as<AwaitableReturnType<ReturnValue, Promise...>, ValueType>;

template <class Return, class... Args>
concept IsCoroutineReturnObject =
    requires { typename std::coroutine_traits<Return, Args...>::promise_type; };

}  // namespace bcos::task
