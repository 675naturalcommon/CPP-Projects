// test_step1.cpp -- 基础数据结构单测
//
// 覆盖：
//   1. SizeClass 典型边界值（含 0、129、144、1024/1025、8192/8193、65536/65537、256KB）
//   2. SizeClass 全量扫描：正向 / 反向映射互逆，且桶大小单调、无空洞
//   3. NumMoveSize / NumMovePage 的上下界与覆盖关系
//   4. FreeList 的 Push/Pop/PushRange/PopRange 与计数器
//   5. Span / SpanList 的双向链表操作
//   6. PageMap 的 Set/Get/Erase、越界、跨层、随机 2 万条映射
//
// 编译（MSYS2 UCRT64）：
//   g++ -std=c++11 -Wall -Wextra -O2 -Iinclude tests/test_step1.cpp -o build/test_step1.exe
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <random>
#include <unordered_map>
#include <vector>

#include "common.h"
#include "free_list.h"
#include "page_map.h"
#include "size_class.h"
#include "span.h"

namespace
{

int g_checks = 0;
int g_failed = 0;

void CheckImpl(bool ok, const char *expr, const char *file, int line)
{
    ++g_checks;
    if (!ok)
    {
        ++g_failed;
        std::printf("  [FAIL] %s:%d  %s\n", file, line, expr);
    }
}

template <typename A, typename B>
void CheckEqImpl(const A &a, const B &b, const char *ea, const char *eb, const char *file, int line)
{
    ++g_checks;
    if (!(a == b))
    {
        ++g_failed;
        std::printf("  [FAIL] %s:%d  %s == %s  (left=%llu, right=%llu)\n", file, line, ea, eb,
                    static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
    }
}

#define CHECK(cond) CheckImpl((cond), #cond, __FILE__, __LINE__)
#define CHECK_EQ(a, b) CheckEqImpl((a), (b), #a, #b, __FILE__, __LINE__)

// ---------------------------------------------------------------------------
// 1. SizeClass 典型值
// ---------------------------------------------------------------------------
void TestSizeClassExamples()
{
    std::printf("[1] SizeClass boundary values\n");

    // size == 0：按 1 字节处理，落到 0 号桶（8 字节）
    CHECK_EQ(mp::SizeClass::RoundUp(0), 8u);
    CHECK_EQ(mp::SizeClass::Index(0), 0u);
    CHECK_EQ(mp::SizeClass::ClassSize(0), 8u);

    CHECK_EQ(mp::SizeClass::RoundUp(1), 8u);
    CHECK_EQ(mp::SizeClass::RoundUp(8), 8u);
    CHECK_EQ(mp::SizeClass::RoundUp(9), 16u);
    CHECK_EQ(mp::SizeClass::RoundUp(128), 128u);
    CHECK_EQ(mp::SizeClass::RoundUp(129), 144u); // 第二段：16 字节对齐
    CHECK_EQ(mp::SizeClass::RoundUp(1024), 1024u);
    CHECK_EQ(mp::SizeClass::RoundUp(1025), 1152u); // 第三段：128 字节对齐
    CHECK_EQ(mp::SizeClass::RoundUp(8192), 8192u);
    CHECK_EQ(mp::SizeClass::RoundUp(8193), 9216u); // 第四段：1024 字节对齐
    CHECK_EQ(mp::SizeClass::RoundUp(65536), 65536u);
    CHECK_EQ(mp::SizeClass::RoundUp(65537), 73728u); // 第五段：8192 字节对齐
    CHECK_EQ(mp::SizeClass::RoundUp(mp::MAX_BYTES), mp::MAX_BYTES);

    // 反向：Index(RoundUp(x)) 落在预期的桶
    CHECK_EQ(mp::SizeClass::Index(144), 16u);
    CHECK_EQ(mp::SizeClass::ClassSize(16), 144u);
    CHECK_EQ(mp::SizeClass::Index(8), 0u);
    CHECK_EQ(mp::SizeClass::Index(128), 15u);
    CHECK_EQ(mp::SizeClass::Index(1024), 71u);
    CHECK_EQ(mp::SizeClass::Index(1152), 72u);
    CHECK_EQ(mp::SizeClass::Index(8192), 127u);
    CHECK_EQ(mp::SizeClass::Index(9216), 128u);
    CHECK_EQ(mp::SizeClass::Index(65536), 183u);
    CHECK_EQ(mp::SizeClass::Index(73728), 184u);
    CHECK_EQ(mp::SizeClass::Index(mp::MAX_BYTES), 207u);

    // 大对象路由
    CHECK(!mp::SizeClass::IsLarge(mp::MAX_BYTES));
    CHECK(mp::SizeClass::IsLarge(mp::MAX_BYTES + 1));
    CHECK_EQ(mp::SizeClass::Index(mp::MAX_BYTES + 1), mp::NFREELISTS);
    CHECK_EQ(mp::SizeClass::ClassSize(mp::NFREELISTS), 0u);
}

// ---------------------------------------------------------------------------
// 2. 全量扫描：0 .. MAX_BYTES
// ---------------------------------------------------------------------------
void TestSizeClassSweep()
{
    std::printf("[2] SizeClass full sweep 0..%zu\n", mp::MAX_BYTES);

    std::size_t prev = 0;
    for (std::size_t c = 0; c < mp::NFREELISTS; ++c)
    {
        const std::size_t cs = mp::SizeClass::ClassSize(c);
        CHECK(cs > prev);                         // 严格单调递增
        CHECK_EQ(mp::SizeClass::Index(cs), c);    // 桶大小 -> 下标
        CHECK_EQ(mp::SizeClass::RoundUp(cs), cs); // 已经是档位值
        if (c > 0)
        {
            // 桶 c 覆盖 (size[c-1], size[c]]，所以 size[c]-1 仍属于桶 c
            CHECK_EQ(mp::SizeClass::Index(cs - 1), c);
            // 而上一档的档位值属于上一桶
            CHECK_EQ(mp::SizeClass::Index(prev), c - 1);
        }
        prev = cs;
    }
    CHECK_EQ(mp::SizeClass::ClassSize(mp::NFREELISTS - 1), mp::MAX_BYTES);

    std::size_t badRound = 0;
    std::size_t badMinimal = 0;
    for (std::size_t s = 0; s <= mp::MAX_BYTES; ++s)
    {
        const std::size_t up = mp::SizeClass::RoundUp(s);
        const std::size_t idx = mp::SizeClass::Index(s);

        // RoundUp 必须等于该下标的档位值，且不小于请求值
        if (idx >= mp::NFREELISTS || mp::SizeClass::ClassSize(idx) != up || up < s)
        {
            ++badRound;
        }
        // 必须是“最小可容纳档位”：前一个档位装不下 s
        if (idx > 0 && mp::SizeClass::ClassSize(idx - 1) >= s)
        {
            ++badMinimal;
        }
    }
    CHECK_EQ(badRound, 0u);
    CHECK_EQ(badMinimal, 0u);
}

// ---------------------------------------------------------------------------
// 3. 批量参数
// ---------------------------------------------------------------------------
void TestMoveParameters()
{
    std::printf("[3] NumMoveSize / NumMovePage\n");

    CHECK_EQ(mp::SizeClass::NumMoveSize(0), 512u);
    CHECK_EQ(mp::SizeClass::NumMoveSize(8), 512u);
    CHECK_EQ(mp::SizeClass::NumMoveSize(1024), 64u);
    CHECK_EQ(mp::SizeClass::NumMoveSize(2048), 32u);
    CHECK_EQ(mp::SizeClass::NumMoveSize(65536), 2u);
    CHECK_EQ(mp::SizeClass::NumMoveSize(262144), 2u);

    for (std::size_t c = 0; c < mp::NFREELISTS; ++c)
    {
        const std::size_t size = mp::SizeClass::ClassSize(c);
        const std::size_t batch = mp::SizeClass::NumMoveSize(size);
        const std::size_t k = mp::SizeClass::NumMovePage(size);

        CHECK(batch >= 1);
        CHECK(batch <= mp::MAX_BATCH);
        CHECK(k >= 1);
        CHECK(k <= mp::NPAGES);
        // 切出的页必须能装下一整批对象
        CHECK(k * mp::PAGE_SIZE >= batch * size);
    }
}

// ---------------------------------------------------------------------------
// 4. FreeList
// ---------------------------------------------------------------------------
void TestFreeList()
{
    std::printf("[4] FreeList push/pop/range\n");

    struct alignas(16) Block
    {
        unsigned char bytes[16];
    };
    Block blocks[64];
    void *p[64];
    for (int i = 0; i < 64; ++i)
        p[i] = &blocks[i];

    mp::FreeList fl;
    CHECK(fl.Empty());
    CHECK_EQ(fl.Size(), 0u);
    CHECK(fl.Pop() == nullptr);

    for (int i = 0; i < 10; ++i)
        fl.Push(p[i]);
    CHECK_EQ(fl.Size(), 10u);
    CHECK(fl.Pop() == p[9]); // LIFO
    CHECK_EQ(fl.Size(), 9u);

    // 内藏指针可见
    CHECK(mp::FreeList::Next(p[8]) == p[7]);

    // 批量头插 p[10..14]：先把这 5 个块自己串成一段（PushRange 的前提）
    for (int i = 10; i < 14; ++i)
    {
        mp::FreeList::Next(p[i]) = p[i + 1];
    }
    mp::FreeList::Next(p[14]) = nullptr;
    fl.PushRange(p[10], p[14], 5);
    CHECK_EQ(fl.Size(), 14u);

    void *start = nullptr;
    void *end = nullptr;
    std::size_t n = fl.PopRange(start, end, 3);
    CHECK_EQ(n, 3u);
    CHECK(start == p[10]);
    CHECK(end == p[12]);
    CHECK_EQ(fl.Size(), 11u);

    // 要得比库存多：全拿走，返回实际个数
    n = fl.PopRange(start, end, 100);
    CHECK_EQ(n, 11u);
    CHECK(start == p[13]);
    CHECK(end == p[0]);
    CHECK(fl.Empty());
    CHECK_EQ(fl.Size(), 0u);

    // n == 0 不应改变链表
    fl.Push(p[20]);
    n = fl.PopRange(start, end, 0);
    CHECK_EQ(n, 0u);
    CHECK(start == nullptr);
    CHECK(fl.Pop() == p[20]);

    // 慢启动阈值增长
    mp::FreeList grow;
    CHECK_EQ(grow.MaxSize(), 1u);
    grow.GrowMaxSize();
    CHECK_EQ(grow.MaxSize(), 2u);
    grow.GrowMaxSize();
    CHECK_EQ(grow.MaxSize(), 3u);
    grow.GrowMaxSize();
    CHECK_EQ(grow.MaxSize(), 4u);
    grow.GrowMaxSize();
    CHECK_EQ(grow.MaxSize(), 6u);
}

// ---------------------------------------------------------------------------
// 5. Span / SpanList
// ---------------------------------------------------------------------------
void TestSpanList()
{
    std::printf("[5] Span / SpanList\n");

    mp::Span s1;
    mp::Span s2;
    mp::Span s3;
    s1._pageId = 10;
    s2._pageId = 20;
    s3._pageId = 30;

    CHECK_EQ(s1.Bytes(), 0u);
    s1._n = 2;
    CHECK_EQ(s1.Bytes(), 2 * mp::PAGE_SIZE);
    CHECK(s1.PageStart() == reinterpret_cast<void *>(10 * mp::PAGE_SIZE));

    mp::SpanList list;
    CHECK(list.Empty());
    list.PushBack(&s1);
    list.PushBack(&s2);
    list.PushBack(&s3);
    CHECK(!list.Empty());
    CHECK(list.Head() == &s1);
    CHECK(list.Tail() == &s3);
    CHECK(s1._next == &s2);
    CHECK(s2._next == &s3);
    CHECK(s3._prev == &s2);

    list.Erase(&s2);
    CHECK(s1._next == &s3);
    CHECK(s3._prev == &s1);

    CHECK(list.PopFront() == &s1);
    CHECK(list.PopFront() == &s3);
    CHECK(list.Empty());
    CHECK(list.PopFront() == nullptr);

    // PushFront
    list.PushFront(&s1);
    list.PushFront(&s2);
    CHECK(list.Head() == &s2);
    CHECK(list.Tail() == &s1);
    CHECK(list.PopFront() == &s2);
    CHECK(list.PopFront() == &s1);
}

// ---------------------------------------------------------------------------
// 6. PageMap
// ---------------------------------------------------------------------------
void TestPageMapFixed()
{
    std::printf("[6] PageMap fixed ids / cross-level / erase\n");

    mp::PageMap pm;
    CHECK_EQ(pm.NodeCount(), 0u);
    CHECK(pm.Get(0) == nullptr);

    // 覆盖三层索引的边界：低位、12 位进位、24 位进位、36 位顶部
    const mp::PageID ids[] = {0,
                              1,
                              4095,
                              4096,
                              8191,
                              8192,
                              (static_cast<mp::PageID>(1) << 24),
                              (static_cast<mp::PageID>(1) << 24) + 1,
                              (static_cast<mp::PageID>(1) << 35) - 1,
                              mp::PageMap::kMaxPageId - 1};
    const std::size_t n = sizeof(ids) / sizeof(ids[0]);
    std::vector<mp::Span> pool(n);

    for (std::size_t i = 0; i < n; ++i)
    {
        CHECK(pm.Set(ids[i], &pool[i]));
        CHECK(pm.Get(ids[i]) == &pool[i]);
    }
    CHECK(pm.NodeCount() > 0);

    // 越界页号：Set 拒绝，Get 返回 nullptr
    CHECK(!pm.Set(mp::PageMap::kMaxPageId, &pool[0]));
    CHECK(pm.Get(mp::PageMap::kMaxPageId) == nullptr);

    // 删除中间一个，其余不受影响
    pm.Erase(ids[3]);
    CHECK(pm.Get(ids[3]) == nullptr);
    for (std::size_t i = 0; i < n; ++i)
    {
        if (i == 3) continue;
        CHECK(pm.Get(ids[i]) == &pool[i]);
    }

    // 删除不存在的映射是幂等的
    pm.Erase(mp::PageID(777777));
    CHECK(pm.Get(777777) == nullptr);

    // 同一地址重复 Set 覆盖旧值
    CHECK(pm.Set(ids[0], &pool[1]));
    CHECK(pm.Get(ids[0]) == &pool[1]);
}

void TestPageMapRandom()
{
    std::printf("[7] PageMap random 20000 mappings\n");

    const std::size_t kCount = 20000;
    std::mt19937_64 rng(20261211ULL);

    // 模拟真实堆：所有页号落在一个 4GB 的地址窗口内（而不是均匀撒满 512TB）。
    // 均匀撒满会让基数树为几乎每个页号分配一个 32KB 叶子节点，属于测试自身的
    // 人为最坏情况，不代表实际负载。
    const mp::PageID windowPages = static_cast<mp::PageID>(1) << 19; // 2^19 页 = 4GB
    const mp::PageID windowBase =
        static_cast<mp::PageID>(rng() % (mp::PageMap::kMaxPageId / windowPages)) * windowPages;

    mp::PageMap pm;
    std::vector<mp::Span> pool(kCount); // 预分配，保证 Span 地址稳定
    std::unordered_map<mp::PageID, mp::Span *> expected;
    expected.reserve(kCount * 2);

    std::size_t used = 0;
    for (std::size_t i = 0; i < kCount; ++i)
    {
        const mp::PageID id = windowBase + static_cast<mp::PageID>(rng() % windowPages);
        if (expected.find(id) != expected.end()) continue; // 跳过重复页号

        mp::Span *span = &pool[used++];
        expected[id] = span;
        CHECK(pm.Set(id, span));
    }

    for (std::unordered_map<mp::PageID, mp::Span *>::const_iterator it = expected.begin();
         it != expected.end(); ++it)
    {
        CHECK(pm.Get(it->first) == it->second);
    }

    // 擦除一半，再校验剩余的仍然正确
    std::vector<mp::PageID> keys;
    keys.reserve(expected.size());
    for (std::unordered_map<mp::PageID, mp::Span *>::const_iterator it = expected.begin();
         it != expected.end(); ++it)
    {
        keys.push_back(it->first);
    }

    std::size_t erased = 0;
    for (std::size_t i = 0; i < keys.size(); i += 2)
    {
        pm.Erase(keys[i]);
        ++erased;
    }
    for (std::size_t i = 0; i < keys.size(); ++i)
    {
        mp::Span *want = (i % 2 == 0) ? nullptr : expected[keys[i]];
        CHECK(pm.Get(keys[i]) == want);
    }

    std::printf("      mapped=%zu erased=%zu nodes=%zu\n", expected.size(), erased, pm.NodeCount());
}

// ---------------------------------------------------------------------------
// 8. PageMap 生命周期：析构必须释放所有节点
// ---------------------------------------------------------------------------
void TestPageMapLifecycle()
{
    std::printf("[8] PageMap lifecycle / no node leak\n");

    const std::size_t base = mp::PageMap::LiveNodeCount();

    {
        mp::PageMap pm;
        std::vector<mp::Span> pool(64);
        for (std::size_t i = 0; i < 64; ++i)
        {
            CHECK(pm.Set(static_cast<mp::PageID>(i * 5000), &pool[i]));
        }
        CHECK(mp::PageMap::LiveNodeCount() > base);
        CHECK_EQ(pm.NodeCount(), mp::PageMap::LiveNodeCount() - base);
    }
    CHECK_EQ(mp::PageMap::LiveNodeCount(), base); // 析构后节点全部归还

    // 反复创建/销毁，节点计数不应累积
    for (int round = 0; round < 50; ++round)
    {
        mp::PageMap pm;
        std::vector<mp::Span> pool(16);
        for (std::size_t i = 0; i < 16; ++i)
        {
            CHECK(pm.Set(static_cast<mp::PageID>(round * 100 + i), &pool[i]));
        }
    }
    CHECK_EQ(mp::PageMap::LiveNodeCount(), base);
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0); // 崩溃时也能看到已执行的步骤
    std::printf("=== memory_pool :: step 1 unit tests ===\n");
    std::printf("PAGE_SIZE=%zu  MAX_BYTES=%zu  NFREELISTS=%zu  NPAGES=%zu\n", mp::PAGE_SIZE,
                mp::MAX_BYTES, mp::NFREELISTS, mp::NPAGES);

    mp::SizeClass::WarmUp(); // 显式构建静态表

    TestSizeClassExamples();
    TestSizeClassSweep();
    TestMoveParameters();
    TestFreeList();
    TestSpanList();
    TestPageMapFixed();
    TestPageMapRandom();
    TestPageMapLifecycle();

    std::printf("\nchecks=%d  failed=%d  ->  %s\n", g_checks, g_failed,
                (g_failed == 0) ? "OK" : "FAILED");
    return (g_failed == 0) ? 0 : 1;
}
