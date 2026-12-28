#ifndef DISCORD_JOINEDTASK_H
#define DISCORD_JOINEDTASK_H
#include <atomic>
#include <coroutine>
#include <exception>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

namespace detail {
	template<typename Awaitable>
	auto awaitable_type_helper(Awaitable&& aw) {
		if constexpr (requires { operator co_await(std::forward<Awaitable>(aw)); }) {
			return awaitable_type_helper(operator co_await(std::forward<Awaitable>(aw)));
		} else if constexpr (requires { std::forward<Awaitable>(aw).operator co_await(); }) {
			return awaitable_type_helper(std::forward<Awaitable>(aw).operator co_await());
		} else {
			return std::forward<Awaitable>(aw).await_resume();
		}
	}
} // detail

template<typename Awaitable>
using cAwaitableReturnType = decltype(detail::awaitable_type_helper(std::declval<Awaitable>()));

struct cJoinedTaskResultBase {
	operator bool(this auto& self) noexcept { return self.HasValue(); }
	bool operator!(this auto& self) noexcept { return !self.HasValue(); }
};

template<typename T>
class cJoinedTaskResult : public cJoinedTaskResultBase {
	std::variant<std::exception_ptr, T> m_value;

public:
	template<typename U = T>
	void SetValue(U&& value) noexcept try {
		m_value.template emplace<1>(std::forward<U>(value));
	} catch (...) {
		m_value.template emplace<0>(std::current_exception());
	}
	void SetException(std::exception_ptr ex) noexcept {
		m_value.template emplace<0>(ex);
	}

	template<typename Self>
	auto&& GetValue(this Self&& self) {
		if (auto* p = std::get_if<1>(&self.m_value))
			return std::forward_like<Self>(*p);
		std::rethrow_exception(std::get<0>(self.m_value));
	}

	bool HasValue() const noexcept {
		return m_value.index() != 0;
	}
};

template<typename T> requires(std::is_void_v<T>)
class cJoinedTaskResult<T> : public cJoinedTaskResultBase {
	std::exception_ptr m_ex;

public:
	void SetValue() noexcept {
		m_ex = nullptr;
	}
	void SetException(std::exception_ptr ex) noexcept {
		m_ex = ex;
	}
	void GetValue() const {
		if (m_ex) std::rethrow_exception(m_ex);
	}

	bool HasValue() const noexcept {
		return !m_ex;
	}
};

// Add support for references
template<typename RefT> requires(std::is_reference_v<RefT>)
class cJoinedTaskResult<RefT> : public cJoinedTaskResultBase {
	std::variant<std::exception_ptr, std::add_pointer_t<RefT>> m_value;

public:
	void SetValue(RefT ref) noexcept {
		m_value = std::addressof(ref);
	}
	void SetException(std::exception_ptr ex) noexcept {
		m_value = ex;
	}
	auto&& GetValue(this auto&& self) {
		return std::forward_like<RefT>(std::visit([]<typename V>(V value) {
			if constexpr (std::is_pointer_v<V>) {
				return value;
			} else {
				std::rethrow_exception(value);
			}
		}, self.m_value));
	}

	bool HasValue() const noexcept {
		return m_value.index() != 0;
	}
};

template<typename... Tasks>
class cJoinedTask {
	std::tuple<cJoinedTaskResult<cAwaitableReturnType<Tasks>>...> m_result;
	std::coroutine_handle<> m_tasks[sizeof...(Tasks)];
	std::coroutine_handle<> m_caller;
	std::atomic_size_t m_ref_count;

	template<std::size_t I>
	struct promise_base;

	template<std::size_t I, bool IsVoid>
	struct promise;

	template<std::size_t Index>
	struct task {
		using awaitable_type = std::tuple_element_t<Index, std::tuple<Tasks...>>;
		using promise_type = promise<Index, std::is_void_v<cAwaitableReturnType<awaitable_type>>>;
		using handle_type = std::coroutine_handle<promise_type>;

		handle_type handle;
	};

	template<std::size_t I, typename Task>
	task<I> spawn(Task&& task) {
		co_return co_await std::forward<Task>(task);
	}

	void destroy_tasks() noexcept {
		for (auto coro : m_tasks) {
			if (coro)
				coro.destroy();
		}
	}

public:
	explicit cJoinedTask(Tasks&&... awaitables) {
		try {
			[&, this]<std::size_t... Is>(std::index_sequence<Is...>) {
				((m_tasks[Is] = spawn<Is>(std::forward<Tasks>(awaitables)).handle), ...);
			} (std::index_sequence_for<Tasks...>{});
		} catch (...) {
			destroy_tasks();
			throw;
		}
	}

	cJoinedTask(const cJoinedTask&) = delete;
	cJoinedTask& operator=(const cJoinedTask&) = delete;

	~cJoinedTask() {
		destroy_tasks();
	}

	bool await_ready() noexcept { return false; }
	bool await_suspend(std::coroutine_handle<> h) noexcept {
		m_caller = h;
		m_ref_count.store(std::size(m_tasks) + 1, std::memory_order_relaxed);
		for (auto child : m_tasks) {
			child.resume();
		}
		return m_ref_count.fetch_sub(1, std::memory_order_acq_rel) != 1;
	}
	auto await_resume() {
		return std::move(m_result);
	}
};

// Specialization for an empty joined task
template<>
class cJoinedTask<> {
public:
	constexpr bool await_ready() const noexcept { return true; }
	constexpr void await_suspend(std::coroutine_handle<>) const noexcept {}
	constexpr auto await_resume() const noexcept { return std::tuple{}; }
};

template<typename... Tasks>
template<std::size_t I>
struct cJoinedTask<Tasks...>::promise_base {
	using promise_type = task<I>::promise_type;
	using handle_type = task<I>::handle_type;

	cJoinedTask& parent;

	explicit promise_base(cJoinedTask& join, auto&&) noexcept : parent(join) {}

	auto get_return_object(this auto& self) noexcept { return task<I>{ handle_type::from_promise(self) }; }
	auto initial_suspend() noexcept { return std::suspend_always{}; }
	auto& final_suspend(this auto& self) noexcept { return self; }

	void unhandled_exception() noexcept {
		std::get<I>(parent.m_result).SetException(std::current_exception());
	}

	bool await_ready() const noexcept { return false; }
	void await_resume() const noexcept {}
	auto await_suspend(std::coroutine_handle<>) const noexcept {
		// Update reference count and resume the caller when it goes down to 0
		return parent.m_ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1 ? parent.m_caller
																		       : std::noop_coroutine();
	}
};

template<typename... Tasks>
template<std::size_t I>
struct cJoinedTask<Tasks...>::promise<I, true> : promise_base<I> {
	using promise_base<I>::promise_base;

	void return_void() noexcept {
		std::get<I>(this->parent.m_result).SetValue();
	}
};

template<typename... Tasks>
template<std::size_t I>
struct cJoinedTask<Tasks...>::promise<I, false> : promise_base<I> {
	using promise_base<I>::promise_base;

	template<typename T>
	void return_value(T&& value) noexcept {
		std::get<I>(this->parent.m_result).SetValue(std::forward<T>(value));
	}
};

#endif //DISCORD_JOINEDTASK_H
