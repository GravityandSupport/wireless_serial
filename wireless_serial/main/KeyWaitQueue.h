#include <cstdint>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <unordered_map>

template <typename Key, typename Payload>
class KeyWaitQueue {
public:
    using Clock = std::chrono::steady_clock;
    using Milliseconds = std::chrono::milliseconds;

    struct Packet {
        Clock::time_point push_time;
        Milliseconds valid_time;
        Payload data;

        Packet(const Payload& value, Milliseconds validity)
            : push_time(Clock::now()), valid_time(validity), data(value) {}

        Packet(Payload&& value, Milliseconds validity)
            : push_time(Clock::now()), valid_time(validity), data(std::move(value)) {}
    };

    void push(const Key& key, const Payload& data,
              Milliseconds valid_time = Milliseconds::max()) {
        {
            std::lock_guard<std::mutex> lock(mtx_);

            if (closed_) return;

            queue_.erase(key);
            queue_.emplace(key, Packet(data, valid_time));
        }

        cv_.notify_all();
    }

    void push(const Key& key, Payload&& data,
              Milliseconds valid_time = Milliseconds::max()) {
        {
            std::lock_guard<std::mutex> lock(mtx_);

            if (closed_) return;

            queue_.erase(key);
            queue_.emplace(key, Packet(std::move(data), valid_time));
        }

        cv_.notify_all();
    }

    bool pop(const Key& key, Payload& output,
             bool exclusive = false,
             Milliseconds timeout = Milliseconds::max()) {
        std::unique_lock<std::mutex> lock(mtx_);

        const auto deadline = (timeout == Milliseconds::max())
                                        ? Clock::time_point::max() : Clock::now() + timeout;

        while (true) {
            if (closed_) return false;

            // 清理所有过期消息
            const auto now = Clock::now();

            for (auto it = queue_.begin(); it != queue_.end();) {
                const Packet& packet = it->second;

                if (packet.valid_time != Milliseconds::max() &&
                    now - packet.push_time >= packet.valid_time) {
                    it = queue_.erase(it);
                } else {
                    ++it;
                }
            }

            // 查找指定键值
            auto it = queue_.find(key);

            if (it != queue_.end()) {
                output = it->second.data;

                if (exclusive) {
                    queue_.erase(it);
                }

                return true;
            }

            // 检查等待时间
            if (timeout != Milliseconds::max() && Clock::now() >= deadline) {
                return false;
            }

            // 等待消息到达
            if (timeout == Milliseconds::max()) {
                cv_.wait(lock);
            } else {
                if (cv_.wait_until(lock, deadline) == std::cv_status::timeout) {
                    // 超时前可能刚好有消息到达，再检查一次
                    continue;
                }
            }
        }
    }

    void close() {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            closed_ = true;
        }

        cv_.notify_all();
    }

    void restart() {
        std::lock_guard<std::mutex> lock(mtx_);
        closed_ = false;
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mtx_);
        queue_.clear();
    }

private:
    std::unordered_map<Key, Packet> queue_;

    std::mutex mtx_;
    std::condition_variable cv_;

    bool closed_ = false;
};
