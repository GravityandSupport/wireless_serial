#pragma once
#include <pthread.h>
#include <cstddef>
#include <functional>
#include <mutex>
#include <condition_variable>
#include <string>
#include <memory>
#include <utility>

class SafeThread {
public:
    using ThreadCallback = std::function<void()>;
    enum class State { Stopped, Starting, Running, Suspended, Stopping };

private:
    std::mutex mtx_;
    std::condition_variable cv_;
    State state_{State::Stopped};       // 唯一状态源，mtx_ 保护
    pthread_t thread_{};
    bool thread_joinable_{false};
    bool joining_{false};

    ThreadCallback callback_;
    std::string thread_name_;

    void eventLoop();

public:
    // 栈大小单位为字节；0 不设置，沿用平台或调用方的默认线程配置。
    void start(const std::string& name = "default", bool wait = true, std::size_t stack_size = 0);
    void stop(bool wait = true);
    void suspend();
    void resume();

    bool isRunning();
    State getState();

    void set_callback(ThreadCallback cb);

    // 参数按值保存，需要引用传参时使用 std::ref；恢复后会再次调用回调
    template<typename Function, typename... Args>
    void set_callback(Function&& fn, Args&&... args) {
        auto bound = std::bind(std::forward<Function>(fn), std::forward<Args>(args)...);
        auto cb = std::make_shared<decltype(bound)>(std::move(bound));
        set_callback(ThreadCallback([cb] { (*cb)(); }));
    }

    static void nsDelay(int ns);
    static void usDelay(int us);
    static void msDelay(int ms);
    static void sDelay(int s);

    SafeThread() = default;
    ~SafeThread();

    // 禁止拷贝和移动
    SafeThread(const SafeThread&) = delete;
    SafeThread& operator=(const SafeThread&) = delete;
};
