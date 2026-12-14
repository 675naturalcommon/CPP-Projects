// page_cache.h -- PageCache（页缓存）：PageCache 是内存池的“页级批发商”
//
// 职责：
//   1. 维护 NPAGES + 1 条空闲 Span 链表：_freeLists[n] 挂长度为 n 页的空闲 Span；
//   2. NewSpan(k)：按“精确命中 -> 切分更大的空闲 Span -> 向 OS 申请 arena 再切分”
//      三级策略分配 k 页；
//   3. ReleaseSpanToPageCache(span)：把 Span 归还并和前后相邻的空闲 Span 合并，
//      减少外部碎片；
//   4. 用 PageMap（三层基数树）维护 PageID -> Span* 的映射，供释放路径 O(1) 反查。
//
// 语义约定：
//   - 页号是“绝对页号”：PageID = (uintptr_t)地址 >> PAGE_SHIFT，与 Span::PageStart()
//     的“页号左移”互为逆运算，也与 ConcurrentFree 里由对象指针反查 Span 一致。
//   - 每个 Span 覆盖的**每一页**都在 PageMap 中注册到该 Span，
//     这样对象落在 Span 的任意一页都能被反查。
//   - 长度 n 的 Span 只会在 _freeLists[n] 里；切分/合并时必须先改链表归属。
//   - 本类不做任何与 ThreadCache/CentralCache 的交互；锁只保护页级操作。
#ifndef MP_PAGE_CACHE_H
#define MP_PAGE_CACHE_H

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include "common.h"
#include "free_list.h"
#include "page_map.h"
#include "span.h"
#include "system_alloc.h"

namespace mp
{

class PageCache
{
public:
    PageCache() {}

    ~PageCache();

    // 不允许拷贝
    PageCache(const PageCache &) = delete;
    PageCache &operator=(const PageCache &) = delete;

    // 进程级单例。故意 new 出去不释放（leaky singleton）：
    // 线程退出时 thread_local ThreadCache 的析构函数仍可能调用本对象，
    // 若依赖静态析构顺序，可能在 PageCache 已销毁后再访问它。
    static PageCache &GetInstance()
    {
        static PageCache *instance = new PageCache();
        return *instance;
    }

    // 分配 k 页（k == 0 视为 1 页）。
    Span *NewSpan(std::size_t k);

    // 归还 Span；会尝试与相邻空闲 Span 合并后挂入对应空闲链表。
    void ReleaseSpanToPageCache(Span *span);

    // ---- 诊断接口（单测/调试用；不参与内存池主流程） ----
    Span *Lookup(PageID id) const
    {
        return _pageMap.Get(id);
    }
    std::size_t FreeListLength(std::size_t n) const;
    Span *FreeListHead(std::size_t n) const
    {
        return _freeLists[n].Head();
    }

    // 以下诊断只应在没有并发分配/释放时调用（例如所有线程 join 之后）。
    std::size_t ArenaCount() const
    {
        return _arenas.size();
    }
    void *ArenaBase(std::size_t i) const
    {
        return _arenas[i];
    }
    std::size_t FreeSpanCount() const; // 空闲链表里 Span 描述符总数
    std::size_t FreePageCount() const; // 空闲页总数
    std::size_t MappedPageCount() const
    {
        return _pageMap.Mapped();
    }
    std::size_t LargeBlockCount() const
    {
        return _hugeBlocks.size();
    }

    static std::size_t LiveSpanCount();
    static std::size_t LiveOsBlockCount()
    {
        return LiveOsBlocks();
    }

private:
    // ---------------------------------------------------------------------
    // Span 描述符池：Span 对象本身比它管理的页小得多，集中管理避免 new/delete
    // 碎片；合并时被吸收的 Span 回收到池里复用。
    // ---------------------------------------------------------------------
    class SpanPool
    {
    public:
        SpanPool() : _chunks(nullptr), _next(nullptr), _last(nullptr), _live(0) {}

        ~SpanPool()
        {
            while (_chunks != nullptr)
            {
                Chunk *chunk = _chunks;
                _chunks = chunk->next;
                delete[] chunk->spans;
                delete chunk;
            }
            // 池销毁时把本池尚未归还的“借出”计数清零
            LiveCount() -= _live;
            _live = 0;
        }

        Span *New()
        {
            Span *span = nullptr;
            if (!_free.empty())
            {
                span = _free.back();
                _free.pop_back();
            }
            else
            {
                if (_next == _last)
                {
                    const std::size_t kChunk = 256;
                    Chunk *chunk = new Chunk;
                    chunk->spans = new Span[kChunk];
                    chunk->next = _chunks;
                    _chunks = chunk;
                    _next = chunk->spans;
                    _last = chunk->spans + kChunk;
                }
                span = _next++;
            }
            ++_live;
            ++LiveCount();
            return span;
        }

        void Delete(Span *span)
        {
            _free.push_back(span);
            --_live;
            --LiveCount();
        }

        static std::size_t &LiveCount()
        {
            static std::size_t count = 0;
            return count;
        }

    private:
        struct Chunk
        {
            Span *spans;
            Chunk *next;
        };

        Chunk *_chunks;
        Span *_next;
        Span *_last;
        std::vector<Span *> _free;
        std::size_t _live; // 本池已借出、尚未 Delete 的 Span 数
    };

    Span *MakeSpan(PageID id, std::size_t n);
    void RegisterSpan(Span *span);   // 把 [id, id+n) 的每一页都映射到 span
    void UnregisterSpan(Span *span); // 把 [id, id+n) 的映射清空

    Span *SplitFront(Span *big, std::size_t k);
    Span *GrowArena();              // 向 OS 申请一个 NPAGES 页的新 arena
    Span *AllocHuge(std::size_t k); // k > NPAGES：直接向 OS 申请

    void RemoveHugeBlock(void *addr);

    PageMap _pageMap;
    SpanList _freeLists[NPAGES + 1]; // 下标 = 空闲 Span 的页数
    std::mutex _mtx;

    SpanPool _spanPool;
    std::vector<void *> _arenas; // 每个 arena 恰好 NPAGES 页
    std::vector<std::pair<void *, std::size_t>> _hugeBlocks;
};

// ---------------------------------------------------------------------------
// 实现
// ---------------------------------------------------------------------------

inline PageCache::~PageCache()
{
    // 把 arena 整块还给 OS。Span 描述符由 SpanPool 析构统一回收，
    // PageMap 的节点由 PageMap 析构统一回收。
    for (std::size_t i = 0; i < _arenas.size(); ++i)
    {
        SystemRelease(_arenas[i], NPAGES * PAGE_SIZE);
    }
    for (std::size_t i = 0; i < _hugeBlocks.size(); ++i)
    {
        SystemRelease(_hugeBlocks[i].first, _hugeBlocks[i].second);
    }
    _arenas.clear();
    _hugeBlocks.clear();
}

inline Span *PageCache::MakeSpan(PageID id, std::size_t n)
{
    Span *span = _spanPool.New();
    span->_pageId = id;
    span->_n = n;
    span->_next = nullptr;
    span->_prev = nullptr;
    span->_freeList.Reset();
    span->_useCount = 0;
    span->_objSize = 0;
    span->_isUse = false;
    return span;
}

inline void PageCache::RegisterSpan(Span *span)
{
    for (std::size_t i = 0; i < span->_n; ++i)
    {
        const bool ok = _pageMap.Set(span->_pageId + i, span);
        assert(ok);
        (void)ok;
    }
}

inline void PageCache::UnregisterSpan(Span *span)
{
    for (std::size_t i = 0; i < span->_n; ++i)
    {
        const bool ok = _pageMap.Set(span->_pageId + i, nullptr);
        assert(ok);
        (void)ok;
    }
}

inline std::size_t PageCache::FreeListLength(std::size_t n) const
{
    assert(n <= NPAGES);
    std::size_t count = 0;
    for (Span *span = _freeLists[n].Head(); span != nullptr; span = span->_next)
    {
        ++count;
    }
    return count;
}

inline std::size_t PageCache::FreeSpanCount() const
{
    std::size_t count = 0;
    for (std::size_t n = 1; n <= NPAGES; ++n)
    {
        for (Span *span = _freeLists[n].Head(); span != nullptr; span = span->_next)
        {
            ++count;
        }
    }
    return count;
}

inline std::size_t PageCache::FreePageCount() const
{
    std::size_t pages = 0;
    for (std::size_t n = 1; n <= NPAGES; ++n)
    {
        for (Span *span = _freeLists[n].Head(); span != nullptr; span = span->_next)
        {
            assert(span->_n == n);
            pages += n;
        }
    }
    return pages;
}

inline std::size_t PageCache::LiveSpanCount()
{
    return SpanPool::LiveCount();
}

// 从 big 的头部切出 k 页留给调用者，剩下的部分作为新的空闲 Span 挂回链表。
// 要求 big->_isUse == true（调用者已经把它从空闲链表摘下并标记使用中）。
inline Span *PageCache::SplitFront(Span *big, std::size_t k)
{
    assert(big != nullptr);
    assert(big->_isUse);
    assert(k <= big->_n);
    if (big->_n == k)
    {
        return big;
    }

    Span *rest = MakeSpan(big->_pageId + k, big->_n - k);
    // 后半段的页原先映射到 big，现在改映射到 rest。
    RegisterSpan(rest);

    big->_n = k;
    _freeLists[rest->_n].PushFront(rest);
    return big;
}

inline Span *PageCache::GrowArena()
{
    void *mem = SystemAlloc(NPAGES);
    if (mem == nullptr)
    {
        throw std::bad_alloc();
    }
    _arenas.push_back(mem);

    const PageID base = static_cast<PageID>(reinterpret_cast<std::uintptr_t>(mem) >> PAGE_SHIFT);
    Span *span = MakeSpan(base, NPAGES);
    RegisterSpan(span);
    return span; // 调用方决定是切分还是整块返回
}

inline Span *PageCache::AllocHuge(std::size_t k)
{
    void *mem = SystemAlloc(k);
    if (mem == nullptr)
    {
        throw std::bad_alloc();
    }
    _hugeBlocks.push_back(std::make_pair(mem, k * PAGE_SIZE));

    const PageID base = static_cast<PageID>(reinterpret_cast<std::uintptr_t>(mem) >> PAGE_SHIFT);
    Span *span = MakeSpan(base, k);
    RegisterSpan(span);
    span->_isUse = true;
    return span;
}

inline Span *PageCache::NewSpan(std::size_t k)
{
    if (k == 0)
    {
        k = 1;
    }

    std::lock_guard<std::mutex> guard(_mtx);

    // 大对象路径：直接向 OS 要 k 页，不进入 arena，也不做合并。
    if (k > NPAGES)
    {
        return AllocHuge(k);
    }

    // 1) 精确命中：空闲链表 k 上有现成的 Span。
    if (!_freeLists[k].Empty())
    {
        Span *span = _freeLists[k].PopFront();
        span->_isUse = true;
        return span;
    }

    // 2) 切分更大的空闲 Span（从最小能满足的桶开始找）。
    for (std::size_t i = k + 1; i <= NPAGES; ++i)
    {
        if (_freeLists[i].Empty())
        {
            continue;
        }
        Span *big = _freeLists[i].PopFront();
        big->_isUse = true;
        return SplitFront(big, k);
    }

    // 3) 空闲池耗尽：向 OS 申请一个新 arena，再切分。
    Span *big = GrowArena();
    big->_isUse = true;
    return SplitFront(big, k);
}

inline void PageCache::RemoveHugeBlock(void *addr)
{
    for (std::size_t i = 0; i < _hugeBlocks.size(); ++i)
    {
        if (_hugeBlocks[i].first == addr)
        {
            _hugeBlocks[i] = _hugeBlocks.back();
            _hugeBlocks.pop_back();
            return;
        }
    }
    assert(false && "huge block not found");
}

inline void PageCache::ReleaseSpanToPageCache(Span *span)
{
    assert(span != nullptr);
    if (span == nullptr)
    {
        return;
    }

    std::lock_guard<std::mutex> guard(_mtx);
    assert(span->_isUse);
    span->_isUse = false;
    span->_freeList.Reset(); // CentralCache 应已归还全部对象
    span->_useCount = 0;
    span->_objSize = 0;

    // 大对象：直接还给 OS。
    if (span->_n > NPAGES)
    {
        void *addr = span->PageStart();
        const std::size_t bytes = span->_n * PAGE_SIZE;
        UnregisterSpan(span);
        _spanPool.Delete(span);
        RemoveHugeBlock(addr);
        SystemRelease(addr, bytes);
        return;
    }

    // ---- 向后合并：span 尾部紧挨着的空闲 Span ----
    for (;;)
    {
        const PageID nextId = span->_pageId + span->_n;
        Span *next = _pageMap.Get(nextId);
        if (next == nullptr || next->_isUse)
        {
            break;
        }
        if (span->_n + next->_n > NPAGES)
        { // 不同 arena 恰好相邻时也不越过上限
            break;
        }
        assert(next->_pageId == nextId);

        _freeLists[next->_n].Erase(next);
        // 被吸收的页改映射到 span。
        for (std::size_t i = 0; i < next->_n; ++i)
        {
            _pageMap.Set(next->_pageId + i, span);
        }
        span->_n += next->_n;
        _spanPool.Delete(next);
    }

    // ---- 向前合并：紧挨着 span 头部的空闲 Span ----
    for (;;)
    {
        if (span->_pageId == 0)
        {
            break;
        }
        Span *prev = _pageMap.Get(span->_pageId - 1);
        if (prev == nullptr || prev->_isUse)
        {
            break;
        }
        if (span->_n + prev->_n > NPAGES)
        {
            break;
        }
        assert(prev->_pageId + prev->_n == span->_pageId);

        _freeLists[prev->_n].Erase(prev);
        for (std::size_t i = 0; i < span->_n; ++i)
        {
            _pageMap.Set(span->_pageId + i, prev);
        }
        prev->_n += span->_n;
        _spanPool.Delete(span);
        span = prev; // 继续向前找
    }

    assert(span->_n <= NPAGES);
    _freeLists[span->_n].PushFront(span);
}

} // namespace mp

#endif // MP_PAGE_CACHE_H
