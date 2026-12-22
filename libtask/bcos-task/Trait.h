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

template <class Task>
concept HasMemberTplCoAwait =
    requires(Task&& task) { std::forward<Task>(task).template operator co_await <>(); };
template <class Task>
concept HasADLTplCoAwait =
    requires(Task&& task) { operator co_await <>(std::forward<Task>(task)); };

template <class Type>
using ConstLike = std::conditional_t<std::is_lvalue_reference_v<Type>,
    std::add_lvalue_reference_t<const std::remove_reference_t<Type>>,
    const std::remove_reference_t<Type>>;

template <class Awaitable>
constexpr decltype(auto) getAwaiter(Awaitable&& awaitable)
{
    if constexpr (HasMemberCoAwait<Awaitable> && HasADLCoAwait<Awaitable>)
    {
        // When a call has no viable "<>" template overload yet succeeds, its selected winner
        // is non-template. Use template-only probes and cv/ref probes to spot common tie-break
        // and cv/ref ranking cases; conservatively reject ambiguous or unclear combinations.
        using Raw = std::remove_cvref_t<Awaitable>;
        if constexpr (!HasMemberTplCoAwait<Awaitable> && !HasADLTplCoAwait<Awaitable>)
        {
            if constexpr (HasMemberCoAwait<ConstLike<Awaitable>> &&
                          !HasADLCoAwait<ConstLike<Awaitable>>)
            {
                return operator co_await(std::forward<Awaitable>(awaitable));
            }
            else
            {
                return;
            }
        }
        else if constexpr (HasMemberTplCoAwait<Awaitable> && !HasADLTplCoAwait<Awaitable>)
        {
            if constexpr (!HasADLCoAwait<ConstLike<Awaitable>> && !HasMemberCoAwait<Raw&&>)
            {
                return operator co_await(std::forward<Awaitable>(awaitable));
            }
            else
            {
                return;
            }
        }
        else if constexpr (!HasMemberTplCoAwait<Awaitable> && HasADLTplCoAwait<Awaitable>)
        {
            if constexpr (!HasADLCoAwait<ConstLike<Awaitable>> && !HasMemberCoAwait<Raw&&>)
            {
                return std::forward<Awaitable>(awaitable).operator co_await();
            }
            else
            {
                return;
            }
        }
        else
        {
            return;
        }
    }
    else if constexpr (HasMemberCoAwait<Awaitable>)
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

template <class Awaiter>
auto asLvalue(Awaiter&&) -> Awaiter&;
}  // namespace detail

template <class Awaiter, class... Promise>
concept IsAwaiter = requires(Awaiter& awaiter, std::coroutine_handle<Promise...> handle) {
    awaiter.await_ready() ? 1 : 0;
    { awaiter.await_suspend(handle) } -> detail::AwaitSuspendResult;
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
    return getAwaiter(std::forward<Task>(task));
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
