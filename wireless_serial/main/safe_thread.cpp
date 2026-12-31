#include "safe_thread.h"
#include <chrono>
#include <exception>
#include <thread>
#include "outLog.h"

SafeThread::~SafeThread() {
#if defined(__linux__)
    {
        std::lock_guard<std::mutex> lock(mtx_);
        // 线程不能等待自身退出，也不能在回调尚未返回时销毁自身
        if ((thread_joinable_ || joining_) && pthread_equal(pthread_self(), thread_)) std::terminate();
    }
#endif
    stop(true);
}

void SafeThread::start(const std::string& name, bool wait, std::size_t stack_size) {
    std::unique_lock<std::mutex> lock(mtx_);

    if (state_ != State::Stopped || joining_) {
        LOG_DEBUG(name, "线程未停止，忽略 start()，当前状态:", (int)state_);
        return;
    }

    // 已停止的线程不会再获取锁，可以在锁内回收，避免并发启动
    if (thread_joinable_) {
        pthread_join(thread_, nullptr);
        thread_joinable_ = false;
    }

    thread_name_ = name;
    state_ = State::Starting;

    // 仅在指定栈大小时创建属性，0 时保持 pthread_create 的默认配置路径。
    pthread_attr_t attr;
    pthread_attr_t* attr_ptr = nullptr;
    int rc = 0;
    if (stack_size != 0) {
        rc = pthread_attr_init(&attr);
        if (rc == 0) {
            attr_ptr = &attr;
            rc = pthread_attr_setstacksize(&attr, stack_size);
        }
    }

    if (rc == 0) rc = pthread_create(&thread_, attr_ptr, [](void* arg) -> void* {
        static_cast<SafeThread*>(arg)->eventLoop();
        return nullptr;
    }, this);
    if (attr_ptr != nullptr) pthread_attr_destroy(attr_ptr);
    if (rc != 0) {
        state_ = State::Stopped;
        cv_.notify_all();
        LOG_ERROR(name, "线程属性设置或创建失败:", rc);
        return;
    }
    thread_joinable_ = true;

    if (wait) {
        cv_.wait(lock, [this] { return state_ != State::Starting; });
    }
}

void SafeThread::stop(bool wait) {
    std::unique_lock<std::mutex> lock(mtx_);

    if (state_ != State::Stopped) state_ = State::Stopping;
    cv_.notify_all();

    // 仅 Linux 查询当前线程 ID；其他平台在回调内须用 stop(false)，由外部等待退出。
    if (!wait) return;
#if defined(__linux__)
    if ((thread_joinable_ || joining_) && pthread_equal(pthread_self(), thread_)) return;
#endif

    // 同一时刻只允许一个调用者回收线程，其他调用者等待回收完成
    if (joining_) {
        cv_.wait(lock, [this] { return !joining_; });
        return;
    }

    if (!thread_joinable_) return;
    joining_ = true;
    pthread_t t = thread_;
    thread_joinable_ = false;
    lock.unlock();
    pthread_join(t, nullptr);
    lock.lock();
    joining_ = false;
    cv_.notify_all();
}

void SafeThread::suspend() {
    std::lock_guard<std::mutex> lock(mtx_);
    if (state_ == State::Running) state_ = State::Suspended;
}

void SafeThread::resume() {
    std::lock_guard<std::mutex> lock(mtx_);
    if (state_ == State::Suspended) {
        state_ = State::Running;
        cv_.notify_all();
    }
}

bool SafeThread::isRunning() {
    std::lock_guard<std::mutex> lock(mtx_);
    return (state_ == State::Running);
}

SafeThread::State SafeThread::getState() {
    std::lock_guard<std::mutex> lock(mtx_);
    return state_;
}

void SafeThread::eventLoop() {
    // ESP-IDF 不提供此 Linux 命名接口；调用会拉入 libnosys 的 pthread 占位实现，
    // 与 IDF 自身的 pthread 符号冲突，因此仅在 Linux 平台设置运行中线程的名称。
#if defined(__linux__)
    std::string tname = thread_name_.substr(0, 15);
    pthread_setname_np(pthread_self(), tname.c_str());
#endif

    std::unique_lock<std::mutex> lock(mtx_);
    // 非阻塞启动后可能立即收到停止请求，不覆盖停止状态
    if (state_ == State::Starting) state_ = State::Running;
    cv_.notify_all();

    while (state_ != State::Stopping) {
        cv_.wait(lock, [this] { return state_ != State::Suspended; });
        if (state_ == State::Stopping || !callback_) break;

        lock.unlock();
        // try {
            callback_();
        // } catch (...) {
        //     // 回调异常也必须进入线程退出和资源清理阶段
        //     lock.lock();
        //     state_ = State::Stopping;
        //     break;
        // }
        lock.lock();
    }

    // 退出时完成线程内资源清理，再发布停止状态
    LOG_DEBUG(thread_name_, "eventLoop 结束");
    state_ = State::Stopped;
    cv_.notify_all();
}

void SafeThread::set_callback(ThreadCallback cb) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (state_ != State::Stopped || joining_) {
        LOG_DEBUG(thread_name_, "线程未停止，不允许设置回调");
        return;
    }
    callback_ = std::move(cb);
}

void SafeThread::nsDelay(int ns) { if (ns > 0) std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }
void SafeThread::usDelay(int us) { if (us > 0) std::this_thread::sleep_for(std::chrono::microseconds(us)); }
void SafeThread::msDelay(int ms) { if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
void SafeThread::sDelay(int s)   { if (s  > 0) std::this_thread::sleep_for(std::chrono::seconds(s)); }
