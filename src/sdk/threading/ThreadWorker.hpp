#pragma once

#include <deque>
#include <mutex>
#include <functional>
#include <chrono>
#include <memory>

// Class that executes functions on a specific thread when inherited from
template<typename... Args>
class ThreadWorker {
public:
    using ConditionalJobFunc = std::function<bool(Args...)>;
    using ConditionalJobTimeoutFunc = std::function<void()>;

    template<typename... T>
    void execute(T... args) {
        std::scoped_lock _{m_mutex};
        m_thread_id = std::this_thread::get_id();

        if (!m_queue.empty()) {
            for (auto& func : m_queue) {
                func(args...);
            }
    
            m_queue.clear();
        }

        if (!m_conditional_queue.empty()) {
            auto it = m_conditional_queue.begin();
            while (it != m_conditional_queue.end()) {
                const auto now = std::chrono::high_resolution_clock::now();
                if ((*it)->func(args...)) {
                    // Job returned true, remove it
                    it = m_conditional_queue.erase(it);
                } else {
                    if ((*it)->end_time.has_value() && now > *(*it)->end_time) {
                        // Timeout reached, remove it
                        if ((*it)->on_timeout != nullptr) {
                            (*it)->on_timeout();
                        }
                        it = m_conditional_queue.erase(it);
                        continue;
                    }

                    // Job returned false, keep it and move to next
                    ++it;
                }
            }
        }
    }

    void enqueue(std::function<void(Args...)> func) {
        std::scoped_lock _{m_mutex};
        m_queue.emplace_back(std::move(func));
    }

    void enqueue_conditional(ConditionalJobFunc func, ConditionalJobTimeoutFunc on_timeout = nullptr, std::optional<std::chrono::high_resolution_clock::duration> timeout = std::nullopt) {
        std::scoped_lock _{m_mutex};
        const auto now = std::chrono::high_resolution_clock::now();
        std::optional<std::chrono::high_resolution_clock::time_point> end_time{};
        if (timeout.has_value()) {
            end_time = now + *timeout;
        }
        m_conditional_queue.emplace_back(new ConditionalJob{
            .func = std::move(func),
            .on_timeout = on_timeout != nullptr ? std::move(on_timeout) : nullptr,
            .start_time = now,
            .end_time = end_time
        });
    }

    std::thread::id get_thread_id() {
        return m_thread_id;
    }

    bool is_same_thread() const {
        return m_thread_id == std::this_thread::get_id();
    }

private:
    struct ConditionalJob {
        std::function<bool(Args...)> func{};
        std::function<void()> on_timeout{};
        std::chrono::high_resolution_clock::time_point start_time{};
        std::optional<std::chrono::high_resolution_clock::time_point> end_time{};
    };

    std::recursive_mutex m_mutex{};
    std::deque<std::function<void(Args...)>> m_queue{};
    std::deque<std::unique_ptr<ConditionalJob>> m_conditional_queue{};

    std::thread::id m_thread_id{};
};