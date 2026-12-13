// concurrent_alloc.h -- 对外统一接口：ConcurrentAlloc / ConcurrentFree
//
// 分派规则：
//   size <= MAX_BYTES（256KB）：走 ThreadCache -> CentralCache -> PageCache 的小对象路径；
//   size >  MAX_BYTES          ：直接向 PageCache 申请 ceil(size / PAGE_SIZE) 页，
//                                并在 Span::_objSize 里记录原始大小，释放时整块归还。
//
// 使用约定：ConcurrentFree(ptr, size) 的 size 必须与分配时一致
// （大对象靠 size 判断走哪条路径，小对象靠 size 计算 size class）。
#ifndef MP_CONCURRENT_ALLOC_H
#define MP_CONCURRENT_ALLOC_H

#include <cassert>
#include <cstddef>
#include <cstdint>

#include "common.h"
#include "page_cache.h"
#include "size_class.h"
#include "thread_cache.h"

namespace mp {

inline void* ConcurrentAlloc(std::size_t size) {
    if (size == 0) {
        size = 1;                    // 0 字节按最小对象处理
    }

    if (size > MAX_BYTES) {
        // 大对象：直接走页缓存。pages > NPAGES 时 PageCache 会直接问 OS 要。
        const std::size_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
        Span* span = PageCache::GetInstance().NewSpan(pages);
        span->_objSize = size;       // 记录原始大小，便于诊断/校验
        return span->PageStart();
    }

    return ThreadCache::Current().Allocate(SizeClass::RoundUp(size));
}

inline void ConcurrentFree(void* ptr, std::size_t size) {
    if (ptr == nullptr) {
        return;
    }
    if (size == 0) {
        size = 1;
    }

    if (size > MAX_BYTES) {
        // 大对象：由对象所在页反查 Span，整块还给 PageCache。
        const PageID id = static_cast<PageID>(
            reinterpret_cast<std::uintptr_t>(ptr) >> PAGE_SHIFT);
        Span* span = PageCache::GetInstance().Lookup(id);
        assert(span != nullptr);
        assert(span->_isUse);
        PageCache::GetInstance().ReleaseSpanToPageCache(span);
        return;
    }

    ThreadCache::Current().Deallocate(ptr, SizeClass::RoundUp(size));
}

} // namespace mp

#endif // MP_CONCURRENT_ALLOC_H
