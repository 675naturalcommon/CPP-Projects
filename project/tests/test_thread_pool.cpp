// test_step4? 命名沿用项目习惯：tests/test_thread_pool.cpp
// 线程池单测：返回值 / 并发正确性 / 异常传播 / 优雅关闭 / 压力测试
// 以及“线程池任务节点走内存池”的回收校验。
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "central_cache.h"
#include "concurrent_alloc.h"
#include "page_cache.h"
#include "thread_pool.h"

namespace
{

std::size_t g_checks = 0;
std::size_t g_failed = 0;

#define CHECK(cond)                                                                                \
    do                                                                                             \
    {                                                                                              \
        ++g_checks;                                                                                \
        if (!(cond))                                                                               \
        {                                                                                          \
            ++g_failed;                                                                            \
            std::printf("CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);                    \
        }                                                                                          \
    } while (0)

int Add(int a, int b)
{
    return a + b;
}

void TestFutureReturn()
{
    mp::ThreadPool pool(4);
    CHECK(pool.workerCount() == 4);

    std::future<int> f1 = pool.enqueue(Add, 20, 22);
    CHECK(f1.get() == 42);

    std::future<std::string> f2 = pool.enqueue([]() { return std::string("hello"); });
    CHECK(f2.get() == "hello");

    std::future<void> f3 = pool.enqueue([]() {});
    f3.get(); // void 也能正常取

    pool.shutdown();
    std::printf("-- TestFutureReturn done\n");
}

void TestConcurrentCounter()
{
    const std::size_t kTasks = 20000;
    mp::ThreadPool pool(8);
    std::atomic<std::size_t> counter(0);

    for (std::size_t i = 0; i < kTasks; ++i)
    {
        pool.enqueue([&counter]() { counter.fetch_add(1, std::memory_order_relaxed); });
    }
    pool.shutdown();
    CHECK(counter.load() == kTasks);
    std::printf("-- TestConcurrentCounter done (counter=%llu)\n",
                static_cast<unsigned long long>(counter.load()));
}

void TestExceptionPropagation()
{
    mp::ThreadPool pool(2);

    std::future<int> bad = pool.enqueue([]() -> int { throw std::runtime_error("boom"); });

    bool caught = false;
    try
    {
        bad.get();
    }
    catch (const std::runtime_error &e)
    {
        caught = (std::strcmp(e.what(), "boom") == 0);
    }
    CHECK(caught);

    // 异常之后线程池仍可正常工作
    CHECK(pool.enqueue([]() { return 7; }).get() == 7);
    pool.shutdown();
    std::printf("-- TestExceptionPropagation done\n");
}

void TestGracefulShutdown()
{
    mp::ThreadPool pool(4);
    std::atomic<std::size_t> counter(0);

    const std::size_t kTasks = 5000;
    for (std::size_t i = 0; i < kTasks; ++i)
    {
        pool.enqueue([&counter]() { counter.fetch_add(1, std::memory_order_relaxed); });
    }

    pool.shutdown(); // 立刻关闭：队列里剩余任务必须全部执行完
    CHECK(counter.load() == kTasks);
    CHECK(pool.pending() == 0);

    pool.shutdown(); // 幂等

    bool rejected = false;
    try
    {
        pool.enqueue([]() {});
    }
    catch (const std::runtime_error &)
    {
        rejected = true;
    }
    CHECK(rejected);
    std::printf("-- TestGracefulShutdown done (counter=%llu)\n",
                static_cast<unsigned long long>(counter.load()));
}

void TestDestructorDrains()
{
    std::atomic<std::size_t> counter(0);
    const std::size_t kTasks = 3000;
    {
        mp::ThreadPool pool(4);
        for (std::size_t i = 0; i < kTasks; ++i)
        {
            pool.enqueue([&counter]() { counter.fetch_add(1, std::memory_order_relaxed); });
        }
    } // 析构自动 shutdown
    CHECK(counter.load() == kTasks);
    std::printf("-- TestDestructorDrains done\n");
}

void TestStress()
{
    const std::size_t kWorkers = 8;
    const std::size_t kProducers = 8;
    const std::size_t kPerProducer = 12500; // 8 * 12500 = 100000
    const std::size_t kTotal = kProducers * kPerProducer;

    mp::ThreadPool pool(kWorkers);
    std::atomic<std::size_t> counter(0);

    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

    std::vector<std::thread> producers;
    producers.reserve(kProducers);
    for (std::size_t p = 0; p < kProducers; ++p)
    {
        producers.push_back(std::thread(
            [&pool, &counter, kPerProducer]()
            {
                for (std::size_t i = 0; i < kPerProducer; ++i)
                {
                    pool.enqueue([&counter]() { counter.fetch_add(1, std::memory_order_relaxed); });
                }
            }));
    }
    for (std::size_t p = 0; p < producers.size(); ++p)
    {
        producers[p].join();
    }

    pool.shutdown(); // 等队列清空、任务全部执行完

    const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now();
    const double ms =
        std::chrono::duration_cast<std::chrono::microseconds>(end - start).count() / 1000.0;

    CHECK(counter.load() == kTotal);
    std::printf(
        "-- TestStress done: tasks=%llu workers=%llu elapsed=%.1f ms throughput=%.0f tasks/s\n",
        static_cast<unsigned long long>(kTotal), static_cast<unsigned long long>(kWorkers), ms,
        kTotal * 1000.0 / (ms > 0.0 ? ms : 1.0));
}

// 线程池里的任务同时使用内存池：全部结束后小对象 Span 应全部归还并合并，
// 空闲页数 == PageMap 已映射页数，没有 Span 泄漏。
void TestTasksUseMemoryPool()
{
    const std::size_t kTasks = 4000;
    {
        mp::ThreadPool pool(8);
        for (std::size_t i = 0; i < kTasks; ++i)
        {
            pool.enqueue(
                []()
                {
                    void *p = mp::ConcurrentAlloc(64);
                    CHECK(p != nullptr);
                    std::memset(p, 0xAB, 64);
                    mp::ConcurrentFree(p, 64);
                });
        }
    }

    // 主线程在 enqueue 时也通过 ConcurrentAlloc 分配过 TaskNode，
    // 其 ThreadCache 里仍缓存着未归还的空闲对象；先清空再校验。
    mp::ThreadCache::Current().ReleaseAll();

    mp::PageCache &pc = mp::PageCache::GetInstance();
    const std::size_t freePages = pc.FreePageCount();
    const std::size_t mappedPages = pc.MappedPageCount();
    const std::size_t freeSpans = pc.FreeSpanCount();
    const std::size_t liveSpans = mp::PageCache::LiveSpanCount();

    CHECK(freeSpans == liveSpans);
    CHECK(freePages == mappedPages);
    CHECK(mp::CentralCache::GetInstance().TotalSpanCount() == 0);

    std::printf("-- TestTasksUseMemoryPool done: spans=%llu pages=%llu\n",
                static_cast<unsigned long long>(freeSpans),
                static_cast<unsigned long long>(freePages));
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("sizeof(TaskNode) via pool: threads=%u\n", std::thread::hardware_concurrency());

    TestFutureReturn();
    TestConcurrentCounter();
    TestExceptionPropagation();
    TestGracefulShutdown();
    TestDestructorDrains();
    TestStress();
    TestTasksUseMemoryPool();

    std::printf("[final] checks=%llu failed=%llu -> %s\n",
                static_cast<unsigned long long>(g_checks),
                static_cast<unsigned long long>(g_failed), g_failed == 0 ? "OK" : "FAILED");
    return g_failed == 0 ? 0 : 1;
}
