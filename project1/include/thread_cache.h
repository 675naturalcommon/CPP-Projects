// thread_cache.h -- ThreadCache（线程缓存）：每个线程私有的无锁小对象缓存
//
// 每个线程一份 ThreadCache，208 条 FreeList 分别对应 208 个 size class。
// 分配/释放命中私有链表时完全无锁；只有以下两种情况才访问 CentralCache：
//   * 私有链表为空            -> FetchFromCentralCache 批量补货；
//   * 私有链表长度达到阈值     -> ListTooLong 批量归还。
//
// 线程退出时 thread_local 的 TlsSlot 析构，调用 ReleaseAll 把剩余对象全部还给
// CentralCache，保证不会有对象随着线程结束而永久泄漏。
//
// 注意：MSYS2/MinGW 的 GCC 对带析构函数的 thread_local 对象（emutls 实现）会在
// 析构前提前回收其存储，析构函数里读到的是 0xFEEEFEEE——实测连 8 字节的 TlsSlot
// 也会中招（-O0 调试版 + gdb 下必现）。因此 Windows 下完全不用 thread_local，
// 改用 FlsAlloc / FlsSetValue（Fiber Local Storage）：线程退出时由系统回调可靠地
// 执行 ReleaseAll 并 delete；Linux/POSIX 下仍用标准 thread_local 析构。
//
// 慢启动：每个桶的 _maxSize 从 1 开始按 1.5 倍增长，封顶 NumMoveSize(size)。
// 小对象一次多拿（降低锁竞争），大对象一次少拿（降低内存占用）。
#ifndef MP_THREAD_CACHE_H
#define MP_THREAD_CACHE_H

#include <cassert>
#include <cstddef>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "central_cache.h"
#include "common.h"
#include "free_list.h"
#include "size_class.h"

namespace mp
{

class ThreadCache
{
public:
    // 当前线程的 ThreadCache：Windows 下用 FLS 管理生命周期，POSIX 下用 thread_local。
    static ThreadCache &Current()
    {
#ifdef _WIN32
        const DWORD index = GetFlsIndex();
        if (index != FLS_OUT_OF_INDEXES)
        {
            void *raw = FlsGetValue(index);
            if (raw != nullptr)
            {
                return *static_cast<ThreadCache *>(raw);
            }
            ThreadCache *tc = new ThreadCache();
            if (FlsSetValue(index, tc))
            {
                return *tc;
            }
            return *tc; // 极端的 FLS 分配失败：退化，进程结束时随进程回收
        }
        static thread_local ThreadCache *fallback = nullptr;
        if (fallback == nullptr)
        {
            fallback = new ThreadCache();
        }
        return *fallback;
#else
        TlsSlot &slot = GetSlot();
        if (slot.tc == nullptr)
        {
            slot.tc = new ThreadCache();
        }
        return *slot.tc;
#endif
    }

    // 分配一个对象；size 必须是 SizeClass::RoundUp 之后的大小。
    void *Allocate(std::size_t size)
    {
        assert(size > 0 && size <= MAX_BYTES);
        const std::size_t index = SizeClass::Index(size);
        assert(index < NFREELISTS);

        FreeList &list = _freeLists[index];
        if (!list.Empty())
        {
            return list.Pop(); // 快路径：无锁
        }
        return FetchFromCentralCache(index, SizeClass::ClassSize(index));
    }

    // 释放一个对象；size 同样必须是 RoundUp 之后的大小。
    void Deallocate(void *ptr, std::size_t size)
    {
        assert(ptr != nullptr);
        assert(size > 0 && size <= MAX_BYTES);
        const std::size_t index = SizeClass::Index(size);
        assert(index < NFREELISTS);

        FreeList &list = _freeLists[index];
        list.Push(ptr);
        if (list.Size() >= list.MaxSize())
        {
            ListTooLong(list, SizeClass::ClassSize(index));
        }
    }

    // 把本线程所有私有链表清空并还给 CentralCache。
    // 由 thread_local 析构函数自动调用，也可以在测试/线程池复用前手动调用。
    void ReleaseAll()
    {
        for (std::size_t i = 0; i < NFREELISTS; ++i)
        {
            FreeList &list = _freeLists[i];
            if (list.Empty())
            {
                continue;
            }
            void *start = nullptr;
            void *end = nullptr;
            const std::size_t n = list.PopRange(start, end, list.Size());
            if (n > 0)
            {
                CentralCache::GetInstance().ReturnRange(start, SizeClass::ClassSize(i));
            }
        }
    }

private:
    // 慢启动补货：取一批对象，返回第一个，其余挂回私有链表。
    void *FetchFromCentralCache(std::size_t index, std::size_t size)
    {
        FreeList &list = _freeLists[index];

        std::size_t batchNum = list.MaxSize();
        const std::size_t limit = SizeClass::NumMoveSize(size);
        if (batchNum > limit)
        {
            batchNum = limit;
        }
        if (list.MaxSize() < limit)
        {
            list.GrowMaxSize();
            if (list.MaxSize() > limit)
            {
                list.SetMaxSize(limit);
            }
        }

        void *start = nullptr;
        void *end = nullptr;
        const std::size_t n = CentralCache::GetInstance().FetchRange(start, end, batchNum, size);
        if (n == 0)
        {
            return nullptr;
        }

        if (n > 1)
        {
            // start 返回给调用者，剩下的 [Next(start) .. end] 挂回私有链表。
            list.PushRange(FreeList::Next(start), end, n - 1);
        }
        return start;
    }

    // 私有链表过长：批量归还一批给 CentralCache（只归还 MaxSize 个，
    // 剩下的继续留在本地，避免“刚还完又立刻补货”的抖动）。
    void ListTooLong(FreeList &list, std::size_t size)
    {
        std::size_t batchNum = list.MaxSize();
        if (batchNum > list.Size())
        {
            batchNum = list.Size();
        }
        void *start = nullptr;
        void *end = nullptr;
        const std::size_t n = list.PopRange(start, end, batchNum);
        if (n > 0)
        {
            CentralCache::GetInstance().ReturnRange(start, size);
        }
    }

#ifdef _WIN32
    // 线程退出回调：Windows 在 thread detach 时调用，把 ThreadCache 里的对象
    // 全部还给 CentralCache，然后 delete。FLS 回调不经过 MinGW 的 emutls，
    // 因此不会出现 thread_local 析构时存储已被提前回收的问题。
    static VOID NTAPI OnThreadExit(PVOID p)
    {
        ThreadCache *tc = static_cast<ThreadCache *>(p);
        if (tc == nullptr)
        {
            return;
        }
        tc->ReleaseAll();
        delete tc;
    }

    static DWORD GetFlsIndex()
    {
        static const DWORD index = FlsAlloc(&ThreadCache::OnThreadExit);
        return index;
    }
#else
    // POSIX：thread_local 析构可靠，直接用 TlsSlot 管理生命周期。
    struct TlsSlot
    {
        ThreadCache *tc;
        TlsSlot() : tc(nullptr) {}
        ~TlsSlot()
        {
            if (tc != nullptr)
            {
                tc->ReleaseAll();
                delete tc;
                tc = nullptr;
            }
        }
    };

    static TlsSlot &GetSlot()
    {
        static thread_local TlsSlot slot;
        return slot;
    }
#endif

    FreeList _freeLists[NFREELISTS];
};

} // namespace mp

#endif // MP_THREAD_CACHE_H
