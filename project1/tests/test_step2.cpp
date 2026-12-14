// test_step2.cpp -- PageCache 单元测试
//
// 覆盖：
//   1. SystemAlloc / SystemRelease：8KB 对齐、可读写、正确归还 OS；
//   2. NewSpan 三级策略：精确命中、切分更大的空闲 Span、arena 耗尽后向 OS 申请；
//   3. 切分 / 合并时 PageMap 的更新（每一页都能反查到正确的 Span）；
//   4. 用户指定的合并场景：申请 1 页、2 页，先释放 1 页、再释放 2 页 -> 合并成 3 页；
//   5. 向前 + 向后同时合并；
//   6. 大对象路径（k > NPAGES）；
//   7. 全部释放后能合并回一个整 arena 的 Span；
//   8. 生命周期：PageCache 析构后 OS 内存、Span 描述符、PageMap 节点全部归还。
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "page_cache.h"

static int g_checks = 0;
static int g_failed = 0;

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
        const unsigned long long va = static_cast<unsigned long long>(a);                          \
        const unsigned long long vb = static_cast<unsigned long long>(b);                          \
        if (va != vb)                                                                              \
        {                                                                                          \
            ++g_failed;                                                                            \
            std::printf("FAIL %s:%d: %s == %s (%llu vs %llu)\n", __FILE__, __LINE__, #a, #b, va,   \
                        vb);                                                                       \
        }                                                                                          \
    } while (0)

namespace
{

// 检查 span 覆盖的每一页在 PageMap 中都映射回 span 自己。
void CheckMapping(mp::PageCache &pc, mp::Span *span)
{
    for (std::size_t i = 0; i < span->_n; ++i)
    {
        const mp::PageID id = span->_pageId + i;
        if (pc.Lookup(id) != span)
        {
            ++g_failed;
            std::printf("FAIL mapping: page %llu does not map to span\n",
                        static_cast<unsigned long long>(id));
            return;
        }
    }
    ++g_checks;
}

bool IsPageAligned(const void *p)
{
    return reinterpret_cast<std::uintptr_t>(p) % mp::PAGE_SIZE == 0;
}

// ---------------------------------------------------------------------------
// 1. 系统调用封装
// ---------------------------------------------------------------------------
void TestSystemAlloc()
{
    std::printf("[1] SystemAlloc alignment / release\n");
    const std::size_t base = mp::LiveOsBlocks();

    void *p = mp::SystemAlloc(1);
    CHECK(p != nullptr);
    CHECK(IsPageAligned(p));
    std::memset(p, 0x5A, mp::PAGE_SIZE);
    CHECK_EQ(*static_cast<unsigned char *>(p), 0x5Au);
    mp::SystemRelease(p, mp::PAGE_SIZE);

    void *q = mp::SystemAlloc(3);
    CHECK(q != nullptr);
    CHECK(IsPageAligned(q));
    std::memset(q, 0xA5, 3 * mp::PAGE_SIZE);
    CHECK_EQ(static_cast<unsigned char *>(q)[3 * mp::PAGE_SIZE - 1], 0xA5u);
    mp::SystemRelease(q, 3 * mp::PAGE_SIZE);

    CHECK_EQ(mp::LiveOsBlocks(), base);
}

// ---------------------------------------------------------------------------
// 2. 第一次 NewSpan：申请 arena + 从头部切分
// ---------------------------------------------------------------------------
void TestGrowAndSplit()
{
    std::printf("[2] grow arena + split, PageMap on every page\n");
    const std::size_t blocks0 = mp::LiveOsBlocks();
    std::unique_ptr<mp::PageCache> pc(new mp::PageCache);

    mp::Span *a = pc->NewSpan(1);
    CHECK(a != nullptr);
    CHECK(a->_isUse);
    CHECK_EQ(a->_n, 1u);
    CHECK(IsPageAligned(a->PageStart()));
    CHECK_EQ(mp::LiveOsBlocks(), blocks0 + 1);

    std::memset(a->PageStart(), 0x11, mp::PAGE_SIZE); // 内存确实可写
    CHECK(mp::PageCache::LiveSpanCount() > 0u);

    CheckMapping(*pc, a);
    CHECK(pc->Lookup(a->_pageId + 1) != a); // 下一段不属于 a

    CHECK_EQ(pc->FreeListLength(mp::NPAGES - 1), 1u);
    mp::Span *rest = pc->FreeListHead(mp::NPAGES - 1);
    CHECK(rest != nullptr);
    CHECK(!rest->_isUse);
    CHECK_EQ(rest->_n, mp::NPAGES - 1);
    CHECK_EQ(rest->_pageId, a->_pageId + 1);
    CHECK_EQ(reinterpret_cast<std::uintptr_t>(rest->PageStart()),
             reinterpret_cast<std::uintptr_t>(a->PageStart()) + mp::PAGE_SIZE);
    CheckMapping(*pc, rest);
    CHECK(pc->Lookup(a->_pageId + mp::NPAGES) == nullptr); // arena 之外未映射
}

// ---------------------------------------------------------------------------
// 3. 精确命中：释放后同尺寸再次申请应拿到同一个 Span
// ---------------------------------------------------------------------------
void TestExactHit()
{
    std::printf("[3] exact-hit allocation\n");
    std::unique_ptr<mp::PageCache> pc(new mp::PageCache);

    mp::Span *a = pc->NewSpan(1);
    mp::Span *rest = pc->FreeListHead(mp::NPAGES - 1);
    mp::Span *guard = pc->NewSpan(mp::NPAGES - 1); // 把剩余大块占住
    CHECK(guard == rest);
    CHECK(guard->_isUse);

    pc->ReleaseSpanToPageCache(a);
    CHECK(!a->_isUse);
    CHECK_EQ(pc->FreeListLength(1), 1u);
    CHECK(pc->FreeListHead(1) == a);

    mp::Span *again = pc->NewSpan(1);
    CHECK(again == a); // 精确命中
    CHECK(again->_isUse);
    CHECK(pc->FreeListLength(1) == 0u);
    CHECK(a->_freeList.Empty()); // 释放时已清空
}

// ---------------------------------------------------------------------------
// 4. 切分更大的空闲 Span，且 PageMap 跟着更新
// ---------------------------------------------------------------------------
void TestSplitLarger()
{
    std::printf("[4] split a larger free span\n");
    std::unique_ptr<mp::PageCache> pc(new mp::PageCache);

    mp::Span *a = pc->NewSpan(8);
    CHECK_EQ(a->_n, 8u);
    CheckMapping(*pc, a);
    mp::Span *rest = pc->FreeListHead(mp::NPAGES - 8);
    CHECK(rest != nullptr);

    mp::Span *b = pc->NewSpan(4); // 没有 4 页的空闲 Span，切分 rest
    CHECK(b != nullptr);
    CHECK_EQ(b->_n, 4u);
    CHECK_EQ(b->_pageId, a->_pageId + 8);
    CHECK(pc->Lookup(b->_pageId) == b);
    CHECK(pc->Lookup(b->_pageId + 3) == b);
    CheckMapping(*pc, b);

    CHECK_EQ(pc->FreeListLength(mp::NPAGES - 12), 1u);
    mp::Span *tail = pc->FreeListHead(mp::NPAGES - 12);
    CHECK_EQ(tail->_pageId, b->_pageId + 4);
    CHECK_EQ(tail->_n, mp::NPAGES - 12);
    CheckMapping(*pc, tail);

    // 切分后 a 的映射不受影响
    CHECK(pc->Lookup(a->_pageId + 7) == a);
    std::memset(a->PageStart(), 0x22, a->_n * mp::PAGE_SIZE); // 8 页都可写
}

// ---------------------------------------------------------------------------
// 5. 用户指定场景：申请 1 页、2 页；先释放 1 页，再释放 2 页 -> 合并成 3 页
// ---------------------------------------------------------------------------
void TestMerge1Plus2()
{
    std::printf("[5] merge 1 + 2 -> 3 pages\n");
    std::unique_ptr<mp::PageCache> pc(new mp::PageCache);

    mp::Span *a = pc->NewSpan(1);
    mp::Span *b = pc->NewSpan(2);
    // 把剩余页也占住，保证 b 的后面没有空闲 Span，从而只测 1+2 的合并
    mp::Span *c = pc->NewSpan(mp::NPAGES - 3);
    CHECK(c != nullptr);
    CHECK_EQ(a->_pageId + 1, b->_pageId);
    CHECK_EQ(b->_pageId + 2, c->_pageId);

    pc->ReleaseSpanToPageCache(a);
    CHECK(!a->_isUse);
    CHECK_EQ(pc->FreeListLength(1), 1u);
    CHECK(pc->FreeListHead(1) == a);

    pc->ReleaseSpanToPageCache(b); // 前向是 c（占用），后向是 a（空闲）
    CHECK(!a->_isUse);
    CHECK_EQ(a->_n, 3u);
    CHECK_EQ(pc->FreeListLength(3), 1u);
    CHECK(pc->FreeListHead(3) == a);
    CHECK_EQ(pc->FreeListLength(1), 0u);
    CHECK_EQ(pc->FreeListLength(2), 0u);
    CheckMapping(*pc, a); // 合并后 3 页都映射到 a

    // 再把 c 释放：整块合并回一个 arena
    pc->ReleaseSpanToPageCache(c);
    CHECK_EQ(pc->FreeListLength(mp::NPAGES), 1u);
    mp::Span *whole = pc->FreeListHead(mp::NPAGES);
    CHECK(whole == a);
    CHECK_EQ(whole->_n, mp::NPAGES);
    CheckMapping(*pc, whole);
}

// ---------------------------------------------------------------------------
// 6. 同时向前、向后合并
// ---------------------------------------------------------------------------
void TestMergeBothSides()
{
    std::printf("[6] merge with both neighbours\n");
    std::unique_ptr<mp::PageCache> pc(new mp::PageCache);

    mp::Span *a = pc->NewSpan(1);
    mp::Span *b = pc->NewSpan(1);
    mp::Span *c = pc->NewSpan(1);
    mp::Span *rest = pc->FreeListHead(mp::NPAGES - 3);
    CHECK(rest != nullptr);

    pc->ReleaseSpanToPageCache(a);
    pc->ReleaseSpanToPageCache(c); // c 与 tail 合并
    CHECK_EQ(pc->FreeListLength(mp::NPAGES - 2), 1u);
    mp::Span *big = pc->FreeListHead(mp::NPAGES - 2);
    CHECK_EQ(big->_pageId, c->_pageId);
    CHECK_EQ(big->_n, mp::NPAGES - 2);

    pc->ReleaseSpanToPageCache(b); // 前后都空闲 -> 三方合并
    CHECK_EQ(pc->FreeListLength(mp::NPAGES), 1u);
    mp::Span *whole = pc->FreeListHead(mp::NPAGES);
    CHECK_EQ(whole->_pageId, a->_pageId);
    CHECK_EQ(whole->_n, mp::NPAGES);
    CHECK(whole == a);
    CheckMapping(*pc, whole);
}

// ---------------------------------------------------------------------------
// 7. 大对象路径：k > NPAGES 直接向 OS 申请，释放时直接归还
// ---------------------------------------------------------------------------
void TestHugeSpan()
{
    std::printf("[7] huge span (> NPAGES) direct OS allocation\n");
    const std::size_t blocks0 = mp::LiveOsBlocks();
    std::unique_ptr<mp::PageCache> pc(new mp::PageCache);

    const std::size_t k = mp::NPAGES + 10;
    mp::Span *span = pc->NewSpan(k);
    CHECK(span != nullptr);
    CHECK(span->_isUse);
    CHECK_EQ(span->_n, k);
    CHECK(IsPageAligned(span->PageStart()));
    CHECK_EQ(mp::LiveOsBlocks(), blocks0 + 1);
    CheckMapping(*pc, span);

    std::memset(span->PageStart(), 0x33, mp::PAGE_SIZE); // 首尾都真实可写
    std::memset(static_cast<unsigned char *>(span->PageStart()) + (k - 1) * mp::PAGE_SIZE, 0x33,
                mp::PAGE_SIZE);

    const mp::PageID id = span->_pageId;
    pc->ReleaseSpanToPageCache(span);
    CHECK_EQ(mp::LiveOsBlocks(), blocks0); // 直接还给 OS
    CHECK(pc->Lookup(id) == nullptr);      // 映射已注销
    CHECK(pc->Lookup(id + k - 1) == nullptr);
}

// ---------------------------------------------------------------------------
// 8. 64 个单页 Span 全部释放，应合并成一个整 arena 的 Span
// ---------------------------------------------------------------------------
void TestFullCoalesce()
{
    std::printf("[8] coalesce 64 one-page spans back to one arena-span\n");
    std::unique_ptr<mp::PageCache> pc(new mp::PageCache);

    std::vector<mp::Span *> spans;
    for (int i = 0; i < 64; ++i)
    {
        spans.push_back(pc->NewSpan(1));
    }
    for (std::size_t i = 0; i < spans.size(); ++i)
    {
        CHECK_EQ(spans[i]->_pageId, spans[0]->_pageId + i);
    }
    for (std::size_t i = spans.size(); i-- > 0;)
    {
        pc->ReleaseSpanToPageCache(spans[i]);
    }
    CHECK_EQ(pc->FreeListLength(mp::NPAGES), 1u);
    mp::Span *whole = pc->FreeListHead(mp::NPAGES);
    CHECK_EQ(whole->_n, mp::NPAGES);
    CheckMapping(*pc, whole);
}

// ---------------------------------------------------------------------------
// 9. 生命周期：OS 内存、Span 描述符、PageMap 节点全部回收
// ---------------------------------------------------------------------------
void TestLifecycleNoLeak()
{
    std::printf("[11] lifecycle: OS blocks / spans / map nodes all reclaimed\n");
    const std::size_t nodes0 = mp::PageMap::LiveNodeCount();
    const std::size_t blocks0 = mp::LiveOsBlocks();

    {
        std::unique_ptr<mp::PageCache> pc(new mp::PageCache);
        CHECK_EQ(mp::PageCache::LiveSpanCount(), 0u);
        mp::Span *s1 = pc->NewSpan(1);
        mp::Span *s2 = pc->NewSpan(5);
        mp::Span *s3 = pc->NewSpan(mp::NPAGES - 6);
        (void)s1;
        (void)s2;
        (void)s3;
        CHECK(mp::PageCache::LiveSpanCount() > 0u);
        CHECK_EQ(mp::LiveOsBlocks(), blocks0 + 1);
        // 故意不释放，验证析构时也能把整个 arena 还给 OS
    }

    CHECK_EQ(mp::LiveOsBlocks(), blocks0);
    CHECK_EQ(mp::PageMap::LiveNodeCount(), nodes0);
    CHECK_EQ(mp::PageCache::LiveSpanCount(), 0u);
}

// 遍历所有空闲链表：桶号与 _n 一致、Span 确实空闲、双向指针一致。
// 返回空闲页总数（用于验证“空闲页 + 在用页 == arena 总页数”）。
std::size_t CheckAllFreeLists(mp::PageCache &pc)
{
    std::size_t freePages = 0;
    for (std::size_t n = 1; n <= mp::NPAGES; ++n)
    {
        mp::Span *prev = nullptr;
        for (mp::Span *s = pc.FreeListHead(n); s != nullptr; s = s->_next)
        {
            ++g_checks;
            if (s->_n != n || s->_isUse || s->_prev != prev)
            {
                ++g_failed;
                std::printf("FAIL free list: bucket=%llu _n=%llu isUse=%d\n",
                            static_cast<unsigned long long>(n),
                            static_cast<unsigned long long>(s->_n), static_cast<int>(s->_isUse));
                return freePages;
            }
            prev = s;
            freePages += s->_n;
        }
    }
    return freePages;
}

// 当前最大的空闲 Span 是多少页（0 表示没有空闲页）。
std::size_t LargestFreeSpan(mp::PageCache &pc)
{
    for (std::size_t n = mp::NPAGES; n > 0; --n)
    {
        if (pc.FreeListHead(n) != nullptr) return n;
    }
    return 0;
}

// 已有空闲页但最大空闲 Span 不够时，NewSpan 必须向 OS 再申请一个 arena。
void TestFragmentedGrow()
{
    std::printf("[9] grow a second arena when free spans are too small\n");
    const std::size_t blocks0 = mp::LiveOsBlocks();
    std::unique_ptr<mp::PageCache> pc(new mp::PageCache);

    mp::Span *small = pc->NewSpan(1); // arena1：占 1 页，其余 NPAGES-1 页空闲
    CHECK(small != nullptr);
    CHECK_EQ(mp::LiveOsBlocks(), blocks0 + 1);

    // 请求 NPAGES 页：现成的最大空闲 Span 只有 NPAGES-1 页 -> 走第三级策略
    mp::Span *big = pc->NewSpan(mp::NPAGES);
    CHECK(big != nullptr);
    CHECK_EQ(big->_n, mp::NPAGES);
    CHECK_EQ(mp::LiveOsBlocks(), blocks0 + 2);
    CHECK(IsPageAligned(big->PageStart()));
    CHECK(big->_pageId != small->_pageId);
    std::memset(big->PageStart(), 0x5A, mp::PAGE_SIZE); // 新 arena 可写
    CheckMapping(*pc, big);

    // 释放后独立成 NPAGES 页整块（合并上限 NPAGES，不会跨 arena 并成更大块）
    pc->ReleaseSpanToPageCache(big);
    CHECK_EQ(pc->FreeListLength(mp::NPAGES), 1u);
    CHECK_EQ(pc->FreeListHead(mp::NPAGES)->_n, mp::NPAGES);
    CHECK_EQ(pc->FreeListLength(1), 0u); // 1 页的只可能是 small，仍在用
    CheckAllFreeLists(*pc);              // 链表结构一致
}

// 随机分配 / 释放 400 次，每一步都校验映射、链表结构与页数守恒。
void TestRandomStress()
{
    std::printf("[10] randomized alloc/release invariants\n");
    const std::size_t blocks0 = mp::LiveOsBlocks();
    std::unique_ptr<mp::PageCache> pc(new mp::PageCache);

    // 先分配一次整 arena 再放回，让后续随机分配全部落在同一个 arena 内，
    // 这样“空闲页 + 在用页 == NPAGES”的守恒关系才成立。
    mp::Span *seed = pc->NewSpan(mp::NPAGES);
    CHECK(seed != nullptr);
    pc->ReleaseSpanToPageCache(seed);
    CHECK_EQ(mp::LiveOsBlocks(), blocks0 + 1);

    std::vector<mp::Span *> live;
    std::size_t livePages = 0;
    unsigned state = 0x2545F491u;
    // 确定性 LCG，失败可复现
    auto rnd = [&state]()
    {
        state = state * 1103515245u + 12345u;
        return (state >> 16) & 0x7FFFu;
    };

    for (int it = 0; it < 400; ++it)
    {
        const bool doAlloc = live.empty() || (rnd() % 3u != 0u);
        if (doAlloc)
        {
            const std::size_t k = 1u + rnd() % 16u;
            if (livePages + k > mp::NPAGES - 1024) continue; // 始终留 1024 页余量
            if (LargestFreeSpan(*pc) < k) continue;          // 不为了测试额外 grow
            mp::Span *s = pc->NewSpan(k);
            CHECK_EQ(s->_n, k);
            CHECK(s->_isUse);
            CheckMapping(*pc, s);
            live.push_back(s);
            livePages += k;
        }
        else
        {
            const std::size_t idx = rnd() % live.size();
            mp::Span *s = live[idx];
            live[idx] = live.back();
            live.pop_back();
            livePages -= s->_n;
            pc->ReleaseSpanToPageCache(s);
        }
        if (it % 50 == 0)
        {
            CHECK_EQ(mp::LiveOsBlocks(), blocks0 + 1); // 始终只有一个 arena
        }
    }

    CHECK_EQ(CheckAllFreeLists(*pc) + livePages, mp::NPAGES); // 页数守恒

    for (std::size_t i = 0; i < live.size(); ++i)
        pc->ReleaseSpanToPageCache(live[i]);
    CHECK_EQ(mp::LiveOsBlocks(), blocks0 + 1);
    const std::size_t freePages = CheckAllFreeLists(*pc);
    CHECK_EQ(freePages, mp::NPAGES);
    CHECK_EQ(pc->FreeListLength(mp::NPAGES), 1u); // 全部合并回一个整 arena
    mp::Span *full = pc->FreeListHead(mp::NPAGES);
    if (full != nullptr) CHECK_EQ(full->_n, mp::NPAGES);
    std::printf("  freePages=%llu largest=%llu list[NPAGES]=%llu\n",
                static_cast<unsigned long long>(freePages),
                static_cast<unsigned long long>(LargestFreeSpan(*pc)),
                static_cast<unsigned long long>(pc->FreeListLength(mp::NPAGES)));
}

} // namespace

int main()
{
    std::printf("=== memory_pool :: step 2 unit tests ===\n");
    std::printf("PAGE_SIZE=%zu  NPAGES=%zu  ARENA_BYTES=%zu\n", mp::PAGE_SIZE, mp::NPAGES,
                mp::NPAGES * mp::PAGE_SIZE);

    TestSystemAlloc();
    TestGrowAndSplit();
    TestExactHit();
    TestSplitLarger();
    TestMerge1Plus2();
    TestMergeBothSides();
    TestHugeSpan();
    TestFullCoalesce();
    TestFragmentedGrow();
    TestRandomStress();
    TestLifecycleNoLeak();

    std::printf("\nchecks=%d  failed=%d  ->  %s\n", g_checks, g_failed,
                g_failed == 0 ? "OK" : "FAILED");
    return g_failed == 0 ? 0 : 1;
}
