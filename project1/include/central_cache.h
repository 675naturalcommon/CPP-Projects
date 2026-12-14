// central_cache.h -- CentralCache（中心缓存）：ThreadCache 与 PageCache 之间的批发层
//
// 结构：208 个 Bucket，每个 Bucket 管一个 size class：
//   * _spans：该 size class 的 Span 链表，Span 内部挂着切好的小对象；
//   * _mtx  ：桶锁。不同 size class 之间完全并行，同一桶内串行。
//   * alignas(64)：让每个 Bucket 独占缓存行，避免相邻桶的锁/指针伪共享。
//
// 数据流：
//   ThreadCache 私有链表为空时 -> FetchRange 批量取对象 -> 返回 1 个，其余挂在
//   线程私有链表；
//   ThreadCache 私有链表过长/线程退出 -> ReturnRange 批量归还 ->
//   Span::_useCount 减到 0 时，说明该 Span 切出的对象全部回来了，
//   从桶链表摘除并交给 PageCache 合并、回收。
//
// 锁序：ThreadCache（无锁） -> Bucket 锁 -> PageCache 全局锁。
//       反向不存在，因此不会死锁。
#ifndef MP_CENTRAL_CACHE_H
#define MP_CENTRAL_CACHE_H

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>

#include "common.h"
#include "free_list.h"
#include "page_cache.h"
#include "size_class.h"
#include "span.h"

namespace mp
{

class CentralCache
{
public:
    // 进程级单例（leaky，永不析构）。C++11 的函数内 static 初始化线程安全。
    // Bucket 是 alignas(64)，C++11 没有 over-aligned new，所以这里用一块对齐的
    // 静态存储 + placement new 构造，既满足对齐又不会触发 -Waligned-new。
    static CentralCache &GetInstance()
    {
        struct Storage
        {
            alignas(64) unsigned char bytes[sizeof(CentralCache)];
            Storage()
            {
                new (bytes) CentralCache();
            }
        };
        static Storage storage;
        return *reinterpret_cast<CentralCache *>(storage.bytes);
    }

    // 从 size 对应的桶里摘出一批对象，start..end 是已串好的区间。
    // 返回实际摘出的对象个数（可能少于 batchNum，取决于 Span 剩余量）。
    // 调用方负责把除第一个以外的对象挂回自己的私有链表。
    std::size_t FetchRange(void *&start, void *&end, std::size_t batchNum, std::size_t size);

    // 批量归还一批对象（start 开始、通过对象内嵌 next 串起来的单链表）。
    // 内部按对象反查 Span，_useCount 归零的 Span 会被摘链并还给 PageCache。
    void ReturnRange(void *start, std::size_t size);

    // ---- 诊断接口（所有线程 join 后调用） ----
    std::size_t SpanCount(std::size_t index); // 某桶中 Span 数
    std::size_t TotalSpanCount();             // 所有桶 Span 总数

private:
    struct alignas(64) Bucket
    {
        SpanList _spans;
        std::mutex _mtx;

        Bucket() {}
    };

    CentralCache() {}

    // 前置条件：调用方已持有 list 所属桶的锁。
    // 遍历 list 找一个还有空闲对象的 Span；没有就向 PageCache 要新页并切分。
    Span *GetOneSpan(SpanList &list, std::size_t size);

    Bucket _buckets[NFREELISTS];
};

inline Span *CentralCache::GetOneSpan(SpanList &list, std::size_t size)
{
    for (Span *span = list.Head(); span != nullptr; span = span->_next)
    {
        if (!span->_freeList.Empty())
        {
            return span;
        }
    }

    // 当前桶内没有可用 Span：向 PageCache 申请一批页，切成小对象。
    const std::size_t pages = SizeClass::NumMovePage(size);
    Span *span = PageCache::GetInstance().NewSpan(pages);
    span->_objSize = size;
    span->_useCount = 0;

    char *begin = static_cast<char *>(span->PageStart());
    const std::size_t bytes = span->Bytes();
    const std::size_t count = bytes / size; // 尾部不足一个对象的空间丢弃
    assert(count >= 1);

    // 把 [begin, begin + count*size) 串成单链表：对象前 8 字节存 next。
    void *first = begin;
    void *last = begin + (count - 1) * size;
    for (std::size_t i = 0; i + 1 < count; ++i)
    {
        FreeList::Next(begin + i * size) = begin + (i + 1) * size;
    }
    FreeList::Next(last) = nullptr;

    span->_freeList.Reset();
    span->_freeList.PushRange(first, last, count);

    list.PushFront(span);
    return span;
}

inline std::size_t CentralCache::FetchRange(void *&start, void *&end, std::size_t batchNum,
                                            std::size_t size)
{
    assert(size > 0 && size <= MAX_BYTES);
    const std::size_t index = SizeClass::Index(size);
    assert(index < NFREELISTS);

    Bucket &bucket = _buckets[index];
    std::lock_guard<std::mutex> guard(bucket._mtx);

    Span *span = GetOneSpan(bucket._spans, size);
    std::size_t n = span->_freeList.Size();
    if (n > batchNum)
    {
        n = batchNum;
    }
    const std::size_t got = span->_freeList.PopRange(start, end, n);
    span->_useCount += got;
    return got;
}

inline void CentralCache::ReturnRange(void *start, std::size_t size)
{
    if (start == nullptr)
    {
        return;
    }
    assert(size > 0 && size <= MAX_BYTES);
    const std::size_t index = SizeClass::Index(size);
    assert(index < NFREELISTS);

    Bucket &bucket = _buckets[index];
    std::lock_guard<std::mutex> guard(bucket._mtx);

    void *cur = start;
    while (cur != nullptr)
    {
        // 先保存 next：Push 会覆盖对象前 8 字节。
        void *next = FreeList::Next(cur);

        const PageID id = static_cast<PageID>(reinterpret_cast<std::uintptr_t>(cur) >> PAGE_SHIFT);
        Span *span = PageCache::GetInstance().Lookup(id);
        assert(span != nullptr);
        assert(span->_isUse);

        span->_freeList.Push(cur);
        assert(span->_useCount > 0);
        --span->_useCount;

        // 该 Span 切出的对象已全部归还：整块还给 PageCache（由它合并相邻空闲页）。
        // 同一批中来自同一 Span 的对象数一定小于等于 _useCount，
        // 因此只会在最后一个对象归还时才减到 0，不会提前释放。
        if (span->_useCount == 0)
        {
            bucket._spans.Erase(span);
            PageCache::GetInstance().ReleaseSpanToPageCache(span);
        }

        cur = next;
    }
}

inline std::size_t CentralCache::SpanCount(std::size_t index)
{
    assert(index < NFREELISTS);
    Bucket &bucket = _buckets[index];
    std::lock_guard<std::mutex> guard(bucket._mtx);
    std::size_t count = 0;
    for (Span *span = bucket._spans.Head(); span != nullptr; span = span->_next)
    {
        ++count;
    }
    return count;
}

inline std::size_t CentralCache::TotalSpanCount()
{
    std::size_t total = 0;
    for (std::size_t i = 0; i < NFREELISTS; ++i)
    {
        total += SpanCount(i);
    }
    return total;
}

} // namespace mp

#endif // MP_CENTRAL_CACHE_H
