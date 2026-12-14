// test_step3.cpp -- CentralCache + ThreadCache + 对外接口的单测与压测
//
// 覆盖：
//   1. 208 个 size class 逐个分配/写读/释放，校验 _objSize、地址对齐与 PageMap 映射；
//   2. MAX_BYTES 边界：等于 256KB 走小对象，多 1 字节走大对象；
//   3. 大对象路径：262145 / 300000 / 1MB / 4MB；
//   4. 批量补货与 ListTooLong：3000 个 32B 对象分配后全部释放，桶内 Span 应清零；
//   5. 线程退出回收：子线程分配后不释放，thread_local 析构应把对象还给 CentralCache；
//   6. 8 线程 × 10 万次随机大小分配/释放压测，校验用户数据未被踩坏；
//   7. 全部结束后：空闲页合并回完整 Span、PageMap 无悬挂/多余映射、无 Span 描述符泄漏。
//
// 编译：
//   g++ -std=c++11 -pedantic -Wshadow -Wall -Wextra -O2 -Iinclude tests/test_step3.cpp -o
//   build/test_step3.exe
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "concurrent_alloc.h"

namespace
{

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond)                                                                                \
    do                                                                                             \
    {                                                                                              \
        ++g_checks;                                                                                \
        if (!(cond))                                                                               \
        {                                                                                          \
            ++g_failed;                                                                            \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
        }                                                                                          \
    } while (0)

#define CHECK_EQ(a, b)                                                                             \
    do                                                                                             \
    {                                                                                              \
        ++g_checks;                                                                                \
        const unsigned long long va_ = static_cast<unsigned long long>(a);                         \
        const unsigned long long vb_ = static_cast<unsigned long long>(b);                         \
        if (va_ != vb_)                                                                            \
        {                                                                                          \
            ++g_failed;                                                                            \
            std::printf("FAIL %s:%d: %s(%llu) == %s(%llu)\n", __FILE__, __LINE__, #a, va_, #b,     \
                        vb_);                                                                      \
        }                                                                                          \
    } while (0)

std::size_t PageOf(const void *p)
{
    return static_cast<std::size_t>(reinterpret_cast<std::uintptr_t>(p) >> mp::PAGE_SHIFT);
}

mp::Span *SpanOf(const void *p)
{
    return mp::PageCache::GetInstance().Lookup(PageOf(p));
}

void FillPattern(void *p, std::size_t n, unsigned char v)
{
    if (n == 0) return;
    unsigned char *q = static_cast<unsigned char *>(p);
    q[0] = v;
    if (n > 1) q[n - 1] = v;
    if (n > 2) q[n / 2] = v;
}

bool CheckPattern(const void *p, std::size_t n, unsigned char v)
{
    if (n == 0) return true;
    const unsigned char *q = static_cast<const unsigned char *>(p);
    if (q[0] != v) return false;
    if (n > 1 && q[n - 1] != v) return false;
    if (n > 2 && q[n / 2] != v) return false;
    return true;
}

// ---------------------------------------------------------------------------
// 1. 208 个 size class 全覆盖
// ---------------------------------------------------------------------------
void TestAllSizeClasses()
{
    for (std::size_t i = 0; i < mp::NFREELISTS; ++i)
    {
        const std::size_t size = mp::SizeClass::ClassSize(i);
        CHECK(size > 0);
        CHECK_EQ(size % 8, 0u);

        void *p = mp::ConcurrentAlloc(size);
        CHECK(p != nullptr);

        const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(p);
        CHECK_EQ(addr % 8, 0u);

        const unsigned char tag = static_cast<unsigned char>((i * 37 + 11) & 0xFF);
        FillPattern(p, size, tag);

        mp::Span *span = SpanOf(p);
        CHECK(span != nullptr);
        if (span != nullptr)
        {
            CHECK(span->_isUse);
            CHECK_EQ(span->_objSize, size);
            const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(span->PageStart());
            CHECK(addr >= base);
            CHECK(addr < base + span->Bytes());
        }
        CHECK(CheckPattern(p, size, tag));

        mp::ConcurrentFree(p, size);
    }
    // 每个桶只借出 1 个对象，释放后应全部还给 PageCache。
    mp::ThreadCache::Current().ReleaseAll();
}

// ---------------------------------------------------------------------------
// 2. 256KB 边界
// ---------------------------------------------------------------------------
void TestSizeBoundary()
{
    // 恰好 256KB：小对象路径，_objSize == 256KB。
    void *small = mp::ConcurrentAlloc(mp::MAX_BYTES);
    CHECK(small != nullptr);
    FillPattern(small, mp::MAX_BYTES, 0x33);
    mp::Span *sspan = SpanOf(small);
    CHECK(sspan != nullptr && sspan->_isUse);
    CHECK_EQ(sspan->_objSize, mp::MAX_BYTES);
    CHECK(CheckPattern(small, mp::MAX_BYTES, 0x33));
    mp::ConcurrentFree(small, mp::MAX_BYTES);

    // 256KB + 1：大对象路径，33 页。
    const std::size_t bigSize = mp::MAX_BYTES + 1;
    void *big = mp::ConcurrentAlloc(bigSize);
    CHECK(big != nullptr);
    FillPattern(big, bigSize, 0x44);
    mp::Span *bspan = SpanOf(big);
    CHECK(bspan != nullptr && bspan->_isUse);
    CHECK_EQ(bspan->_objSize, bigSize);
    CHECK_EQ(bspan->_n, (bigSize + mp::PAGE_SIZE - 1) / mp::PAGE_SIZE);
    CHECK(CheckPattern(big, bigSize, 0x44));
    mp::ConcurrentFree(big, bigSize);
}

// ---------------------------------------------------------------------------
// 3. 大对象路径（未超过 NPAGES，仍由 PageCache 的 arena 管理并参与合并）
// ---------------------------------------------------------------------------
void TestLargeObjects()
{
    const std::size_t sizes[] = {mp::MAX_BYTES + 1, 300000, 1u << 20, 4u << 20};
    const std::size_t n = sizeof(sizes) / sizeof(sizes[0]);

    std::vector<void *> ptrs(n, nullptr);
    for (std::size_t i = 0; i < n; ++i)
    {
        ptrs[i] = mp::ConcurrentAlloc(sizes[i]);
        CHECK(ptrs[i] != nullptr);
        FillPattern(ptrs[i], sizes[i], static_cast<unsigned char>(0x60 + i));

        mp::Span *span = SpanOf(ptrs[i]);
        CHECK(span != nullptr && span->_isUse);
        CHECK_EQ(span->_objSize, sizes[i]);
        CHECK_EQ(span->_n, (sizes[i] + mp::PAGE_SIZE - 1) / mp::PAGE_SIZE);
    }
    for (std::size_t i = 0; i < n; ++i)
    {
        CHECK(CheckPattern(ptrs[i], sizes[i], static_cast<unsigned char>(0x60 + i)));
        mp::ConcurrentFree(ptrs[i], sizes[i]);
        ptrs[i] = nullptr;
    }

    mp::PageCache &pc = mp::PageCache::GetInstance();
    mp::ThreadCache::Current().ReleaseAll();
    CHECK_EQ(pc.LargeBlockCount(), 0u); // 4MB < 256MB，没有走 huge 路径
}

// ---------------------------------------------------------------------------
// 4. 批量补货 + ListTooLong + 空 Span 释放
// ---------------------------------------------------------------------------
void TestBatchingAndListTooLong()
{
    const std::size_t size = 32; // 512 个对象/Span 的常见档位
    const std::size_t count = 3000;
    std::vector<void *> ptrs(count, nullptr);

    for (std::size_t i = 0; i < count; ++i)
    {
        ptrs[i] = mp::ConcurrentAlloc(size);
        CHECK(ptrs[i] != nullptr);
        FillPattern(ptrs[i], size, static_cast<unsigned char>(i & 0xFF));
    }
    for (std::size_t i = 0; i < count; ++i)
    {
        CHECK(CheckPattern(ptrs[i], size, static_cast<unsigned char>(i & 0xFF)));
        mp::ConcurrentFree(ptrs[i], size);
        ptrs[i] = nullptr;
    }

    // 归还线程私有链表里的残留，再检查该桶的所有 Span 都已还给 PageCache。
    mp::ThreadCache::Current().ReleaseAll();
    const std::size_t index = mp::SizeClass::Index(size);
    CHECK_EQ(mp::CentralCache::GetInstance().SpanCount(index), 0u);
}

// ---------------------------------------------------------------------------
// 5. 子线程退出：thread_local ThreadCache 析构时必须归还所有对象
// ---------------------------------------------------------------------------
void TestThreadExitReclaims()
{
    std::thread worker(
        []()
        {
            // 固定 64B 一档：Span 容量 512，私有链表 MaxSize 最终也是 512。
            // 分配 3000 个再全部释放，3000 % 512 == 440，这 440 个会留在
            // 线程私有链表里，只能靠 thread_local 析构函数回收。
            const std::size_t size = 64;
            const std::size_t count = 3000;
            std::vector<void *> objs(count, nullptr);
            for (std::size_t i = 0; i < count; ++i)
            {
                objs[i] = mp::ConcurrentAlloc(size);
                CHECK(objs[i] != nullptr);
                FillPattern(objs[i], size, 0x5A);
            }
            for (std::size_t i = 0; i < count; ++i)
            {
                CHECK(CheckPattern(objs[i], size, 0x5A));
                mp::ConcurrentFree(objs[i], size);
                objs[i] = nullptr;
            }
            // 故意不手动 ReleaseAll：剩余对象应由线程退出时的析构回收。
        });
    worker.join();

    mp::ThreadCache::Current().ReleaseAll(); // 清掉主线程自己的残留

    mp::PageCache &pc = mp::PageCache::GetInstance();
    CHECK_EQ(pc.FreePageCount(), pc.MappedPageCount());
    CHECK_EQ(pc.MappedPageCount(), pc.ArenaCount() * mp::NPAGES);
    CHECK_EQ(mp::CentralCache::GetInstance().TotalSpanCount(), 0u);
}

// ---------------------------------------------------------------------------
// 6. 8 线程 × 10 万次随机分配/释放
// ---------------------------------------------------------------------------
void TestMultithreadStress()
{
    const int kThreads = 8;
    const int kIters = 100000;
    const int kSlots = 128;

    std::atomic<int> errors(0);
    std::atomic<int> ready(0);

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back(
            [&errors, &ready, t]()
            {
                struct Slot
                {
                    void *p;
                    std::size_t size;
                    unsigned char tag;
                };
                Slot slots[kSlots];
                std::memset(slots, 0, sizeof(slots));

                std::uint32_t state = 0x9E3779B9u + static_cast<std::uint32_t>(t) * 0x85EBCA6Bu;
                auto rnd = [&state]() -> std::uint32_t
                {
                    state ^= state << 13;
                    state ^= state >> 17;
                    state ^= state << 5;
                    return state;
                };

                ready.fetch_add(1);
                for (int i = 0; i < kIters; ++i)
                {
                    Slot &s = slots[rnd() % kSlots];
                    if (s.p == nullptr)
                    {
                        const std::size_t size = 8 + (rnd() % 2041); // 8..2048
                        void *p = mp::ConcurrentAlloc(size);
                        if (p == nullptr)
                        {
                            errors.fetch_add(1);
                            continue;
                        }
                        s.p = p;
                        s.size = size;
                        s.tag = static_cast<unsigned char>((rnd() & 0xFF) | 1);
                        static_cast<unsigned char *>(p)[0] = s.tag;
                        static_cast<unsigned char *>(p)[size - 1] = s.tag;
                    }
                    else
                    {
                        const unsigned char *q = static_cast<const unsigned char *>(s.p);
                        if (q[0] != s.tag || q[s.size - 1] != s.tag)
                        {
                            errors.fetch_add(1);
                        }
                        mp::ConcurrentFree(s.p, s.size);
                        s.p = nullptr;
                    }
                }

                for (int i = 0; i < kSlots; ++i)
                {
                    if (slots[i].p != nullptr)
                    {
                        mp::ConcurrentFree(slots[i].p, slots[i].size);
                        slots[i].p = nullptr;
                    }
                }
            });
    }

    for (std::size_t i = 0; i < threads.size(); ++i)
    {
        threads[i].join();
    }

    CHECK_EQ(ready.load(), kThreads);
    CHECK_EQ(errors.load(), 0);
    mp::ThreadCache::Current().ReleaseAll();
}

// ---------------------------------------------------------------------------
// 7. 终局校验：全部对象已归还，空闲页合并，PageMap 无泄漏
// ---------------------------------------------------------------------------
void ValidateAllFreed(const char *tag)
{
    mp::PageCache &pc = mp::PageCache::GetInstance();

    std::size_t pages = 0;
    std::size_t spans = 0;
    std::size_t badMapping = 0;

    for (std::size_t n = 1; n <= mp::NPAGES; ++n)
    {
        for (mp::Span *s = pc.FreeListHead(n); s != nullptr; s = s->_next)
        {
            ++spans;
            pages += s->_n;
            CHECK_EQ(s->_n, n);
            CHECK(!s->_isUse);
            CHECK(s->_freeList.Empty());
            for (std::size_t i = 0; i < s->_n; ++i)
            {
                if (pc.Lookup(s->_pageId + i) != s)
                {
                    ++badMapping;
                    break;
                }
            }
        }
    }

    std::printf("[%s] arenas=%llu spans=%llu pages=%llu mapped=%llu nodes=%llu\n", tag,
                static_cast<unsigned long long>(pc.ArenaCount()),
                static_cast<unsigned long long>(spans), static_cast<unsigned long long>(pages),
                static_cast<unsigned long long>(pc.MappedPageCount()),
                static_cast<unsigned long long>(mp::PageMap::LiveNodeCount()));

    CHECK_EQ(badMapping, 0u);
    CHECK_EQ(pages, pc.MappedPageCount());
    CHECK_EQ(pages, pc.ArenaCount() * mp::NPAGES);
    CHECK_EQ(pc.LiveSpanCount(), spans); // 没有游离的 Span 描述符
    CHECK_EQ(pc.LargeBlockCount(), 0u);
    CHECK_EQ(mp::CentralCache::GetInstance().TotalSpanCount(), 0u);

    // 单个 arena 时，全部空闲页应合并成唯一一个 NPAGES 页的 Span。
    if (pc.ArenaCount() == 1)
    {
        CHECK_EQ(pc.FreeListLength(mp::NPAGES), 1u);
        mp::Span *big = pc.FreeListHead(mp::NPAGES);
        CHECK(big != nullptr && big->_n == mp::NPAGES && !big->_isUse);
    }
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::printf("sizeof(Span)=%llu sizeof(FreeList)=%llu sizeof(Bucket)>=64\n",
                static_cast<unsigned long long>(sizeof(mp::Span)),
                static_cast<unsigned long long>(sizeof(mp::FreeList)));

    TestAllSizeClasses();
    std::printf("-- TestAllSizeClasses done\n");
    TestSizeBoundary();
    std::printf("-- TestSizeBoundary done\n");
    TestLargeObjects();
    std::printf("-- TestLargeObjects done\n");
    TestBatchingAndListTooLong();
    std::printf("-- TestBatchingAndListTooLong done\n");
    TestThreadExitReclaims();
    std::printf("-- TestThreadExitReclaims done\n");
    TestMultithreadStress();
    std::printf("-- TestMultithreadStress done\n");
    ValidateAllFreed("final");

    std::printf("checks=%d failed=%d -> %s\n", g_checks, g_failed, g_failed == 0 ? "OK" : "FAILED");
    return g_failed == 0 ? 0 : 1;
}
