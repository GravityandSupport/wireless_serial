
#pragma once

#include <queue>
#include <mutex>
#include <condition_variable>
#include <cstdint>
#include <atomic>
#include <chrono>
#include <limits>
#include <utility>

template<typename T>
class ThreadSafeBoundedQueue {
public:
    enum class FullPolicy {
        Drop,
        Overwrite
    };

    explicit ThreadSafeBoundedQueue(size_t max_size, FullPolicy policy = FullPolicy::Overwrite)
        : max_size_(max_size ? max_size : 1), policy_(policy) {}

    virtual ~ThreadSafeBoundedQueue() = default;

    ThreadSafeBoundedQueue(const ThreadSafeBoundedQueue&) = delete;
    ThreadSafeBoundedQueue& operator=(const ThreadSafeBoundedQueue&) = delete;
    ThreadSafeBoundedQueue(ThreadSafeBoundedQueue&&) = delete;
    ThreadSafeBoundedQueue& operator=(ThreadSafeBoundedQueue&&) = delete;

    // timeout_ms：0 不等待，UINT64_MAX 无限等待，其余为最大等待毫秒数
    bool push(const T& value, uint64_t timeout_ms = 0) {
        std::unique_lock<std::mutex> lk(mtx_);

        if (closed_) return false;

        if (timeout_ms > 0 && queue_.size() >= max_size_) { //如果配置了超时并且队列已满
            bool ready;

            if (timeout_ms == std::numeric_limits<uint64_t>::max()) { //无限等待
                not_full_cond_.wait(lk, [this] {
                    return queue_.size() < max_size_ || closed_;
                });
                ready = true;
            } else {
                ready = not_full_cond_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [this] {
                    return queue_.size() < max_size_ || closed_;
                });
            }

            if (!ready || closed_) return false;
        }

        if (closed_) return false;

        if (queue_.size() >= max_size_) {
            if (policy_ == FullPolicy::Drop) {
                ++dropped_;
                return false;
            }

            queue_.pop();
            ++dropped_;
        }

        queue_.push(value);
        lk.unlock();
        not_empty_cond_.notify_one();
        return true;
    }

    bool push(T&& value, uint64_t timeout_ms = 0) {
        std::unique_lock<std::mutex> lk(mtx_);

        if (closed_) return false;

        if (timeout_ms > 0 && queue_.size() >= max_size_) {
            bool ready;

            if (timeout_ms == std::numeric_limits<uint64_t>::max()) {
                not_full_cond_.wait(lk, [this] {
                    return queue_.size() < max_size_ || closed_;
                });
                ready = true;
            } else {
                ready = not_full_cond_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [this] {
                    return queue_.size() < max_size_ || closed_;
                });
            }

            if (!ready || closed_) return false;
        }

        if (closed_) return false;

        if (queue_.size() >= max_size_) {
            if (policy_ == FullPolicy::Drop) {
                ++dropped_;
                return false;
            }

            queue_.pop();
            ++dropped_;
        }

        queue_.push(std::move(value));
        lk.unlock();
        not_empty_cond_.notify_one();
        return true;
    }

    bool pop(T& value) {
        std::unique_lock<std::mutex> lk(mtx_);

        not_empty_cond_.wait(lk, [this] {
            return !queue_.empty() || closed_;
        });

        if (queue_.empty()) return false;

        value = std::move(queue_.front());
        queue_.pop();

        lk.unlock();
        not_full_cond_.notify_one();
        return true;
    }

    bool try_pop(T& value) {
        std::unique_lock<std::mutex> lk(mtx_);

        if (queue_.empty()) return false;

        value = std::move(queue_.front());
        queue_.pop();

        lk.unlock();
        not_full_cond_.notify_one();
        return true;
    }

    bool timed_pop(T& value, uint64_t timeout_ms) {
        std::unique_lock<std::mutex> lk(mtx_);

        bool ready = not_empty_cond_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [this] {
            return !queue_.empty() || closed_;
        });

        if (!ready || queue_.empty()) return false;

        value = std::move(queue_.front());
        queue_.pop();

        lk.unlock();
        not_full_cond_.notify_one();
        return true;
    }

    void close() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            closed_ = true;
            while (!queue_.empty()) queue_.pop();
        }

        not_empty_cond_.notify_all();
        not_full_cond_.notify_all();
    }

    // 生产者和消费者全部退出后，清空残留数据并重新开放静态队列。
    bool open() {
        std::lock_guard<std::mutex> lk(mtx_);
        while (!queue_.empty()) queue_.pop();
        closed_ = false;
        return true;
    }

    bool is_closed() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return closed_;
    }

    size_t size() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return queue_.size();
    }

    bool empty() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return queue_.empty();
    }

    size_t capacity() const { return max_size_; }

    // 获取被丢弃的数据数量（Drop 或 Overwrite 都会计数）
    uint64_t dropped_count() const { return dropped_.load(); }
    void reset_dropped() { dropped_ = 0; }

protected:
    std::queue<T> queue_;

    mutable std::mutex mtx_;
    std::condition_variable not_empty_cond_;
    std::condition_variable not_full_cond_;

    size_t max_size_;
    FullPolicy policy_;

    bool closed_{false};
    std::atomic<uint64_t> dropped_{0};
};
