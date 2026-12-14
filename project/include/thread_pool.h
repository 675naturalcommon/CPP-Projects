// thread_pool.h -- C++11 工业级线程池（任务队列节点由内存池分配）
//
// 设计要点：
//   * 固定 worker 线程 + 单链表任务队列 + mutex/condition_variable；
//   * enqueue 模板支持任意可调用对象与参数，返回 std::future（自动传播返回值/异常）；
//   * shutdown 优雅关闭：拒绝新任务，但队列中已有任务会全部执行完再 join；
//   * 【与内存池联动】TaskNode 重载 operator new/delete，节点内存来自
//     ConcurrentAlloc/ConcurrentFree，任务队列本身跑在内存池之上。
//
// 用法：
//   mp::ThreadPool pool(8);
//   std::future<int> f = pool.enqueue([](int a, int b) { return a + b; }, 1, 2);
//   int r = f.get();      // 3
//   pool.shutdown();      // 或者等析构自动调用
#ifndef MP_THREAD_POOL_H
#define MP_THREAD_POOL_H

#include <cassert>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "common.h"
#include "concurrent_alloc.h"

namespace mp
{

class ThreadPool
{
public:
    // threadCount == 0 时使用 hardware_concurrency()（最少 4 个）。
    explicit ThreadPool(std::size_t threadCount = 0);
    ~ThreadPool();

    ThreadPool(const ThreadPool &) = delete;
    ThreadPool &operator=(const ThreadPool &) = delete;

    // 提交任务：f 及其参数会被绑定并异步执行，返回值通过 future 取回。
    template <typename F, typename... Args>
    auto enqueue(F &&f, Args &&...args) -> std::future<typename std::result_of<F(Args...)>::type>;

    // 优雅关闭：停止接收新任务，等待队列中所有任务执行完，再 join 所有 worker。
    // 可重复调用。
    void shutdown();

    std::size_t workerCount() const
    {
        return _workers.size();
    }
    std::size_t pending() const;

private:
    // 任务节点：内存由内存池提供，而不是全局 new。
    struct TaskNode
    {
        TaskNode *_next;
        std::function<void()> _fn;

        TaskNode() : _next(nullptr), _fn() {}

        static void *operator new(std::size_t bytes)
        {
            return ConcurrentAlloc(bytes);
        }
        static void operator delete(void *ptr)
        {
            ConcurrentFree(ptr, sizeof(TaskNode));
        }
    };

    void WorkerLoop();

    mutable std::mutex _mtx;
    std::condition_variable _cv;
    TaskNode *_head;
    TaskNode *_tail;
    std::size_t _pending;
    bool _stop;    // 不再接收新任务
    bool _joining; // 已有线程在 join
    bool _joined;  // 已完成 join
    std::vector<std::thread> _workers;
};

inline ThreadPool::ThreadPool(std::size_t threadCount)
    : _head(nullptr), _tail(nullptr), _pending(0), _stop(false), _joining(false), _joined(false)
{
    if (threadCount == 0)
    {
        threadCount = std::thread::hardware_concurrency();
        if (threadCount == 0)
        {
            threadCount = 4;
        }
    }
    _workers.reserve(threadCount);
    for (std::size_t i = 0; i < threadCount; ++i)
    {
        _workers.push_back(std::thread(&ThreadPool::WorkerLoop, this));
    }
}

inline ThreadPool::~ThreadPool()
{
    shutdown();
}

template <typename F, typename... Args>
auto ThreadPool::enqueue(F &&f, Args &&...args)
    -> std::future<typename std::result_of<F(Args...)>::type>
{
    typedef typename std::result_of<F(Args...)>::type Result;

    std::shared_ptr<std::packaged_task<Result()>> task(new std::packaged_task<Result()>(
        std::bind(std::forward<F>(f), std::forward<Args>(args)...)));
    std::future<Result> future = task->get_future();

    TaskNode *node = new TaskNode();
    try
    {
        node->_fn = [task]() { (*task)(); };
    }
    catch (...)
    {
        delete node;
        throw;
    }

    {
        std::lock_guard<std::mutex> lock(_mtx);
        if (_stop)
        {
            delete node;
            throw std::runtime_error("ThreadPool::enqueue: pool is stopped");
        }
        node->_next = nullptr;
        if (_tail != nullptr)
        {
            _tail->_next = node;
        }
        else
        {
            _head = node;
        }
        _tail = node;
        ++_pending;
    }
    _cv.notify_one();
    return future;
}

inline void ThreadPool::WorkerLoop()
{
    for (;;)
    {
        TaskNode *node = nullptr;
        {
            std::unique_lock<std::mutex> lock(_mtx);
            _cv.wait(lock, [this]() { return _stop || _head != nullptr; });
            if (_head == nullptr)
            {
                return; // stop && 队列空：优雅退出
            }
            node = _head;
            _head = node->_next;
            if (_head == nullptr)
            {
                _tail = nullptr;
            }
            --_pending;
        }

        // packaged_task 会把任务异常存进 future；这里再兜底一次，
        // 防止任何漏网异常让 worker 线程 std::terminate。
        try
        {
            node->_fn();
        }
        catch (...)
        {
        }
        delete node;
    }
}

inline void ThreadPool::shutdown()
{
    std::unique_lock<std::mutex> lock(_mtx);
    if (_joined)
    {
        return;
    }
    if (_joining)
    {
        _cv.wait(lock, [this]() { return _joined; });
        return;
    }
    _joining = true;
    _stop = true;
    lock.unlock();

    _cv.notify_all();
    for (std::size_t i = 0; i < _workers.size(); ++i)
    {
        if (_workers[i].joinable())
        {
            _workers[i].join();
        }
    }

    lock.lock();
    _joined = true;
    _joining = false;
    _cv.notify_all();
}

inline std::size_t ThreadPool::pending() const
{
    std::lock_guard<std::mutex> lock(_mtx);
    return _pending;
}

} // namespace mp

#endif // MP_THREAD_POOL_H
