// span.h -- Span（一段连续页）与 SpanList（Span 双向链表）
//
// Span 同时承担两个角色：
//   1. PageCache 中：描述“从第 _pageId 页开始、共 _n 页”的一段内存；
//   2. CentralCache 中：作为某个 size class 的对象仓库，
//      _freeList 挂着切好的小对象，_useCount 记录已借出给线程的数量。
//
// _freeList 直接内嵌一个 FreeList 对象（而不是裸 void*），
// 这样 CentralCache 可以同时维护“头指针 + 对象计数”，
// PageCache 归还 Span 时只需 _freeList.Reset() 即可复用。
#ifndef MP_SPAN_H
#define MP_SPAN_H

#include <cstddef>
#include <cstdint>

#include "common.h"
#include "free_list.h"

namespace mp
{

struct Span
{
    PageID _pageId = 0; // 起始页号
    std::size_t _n = 0; // 页数

    Span *_next = nullptr; // SpanList 双向链表指针
    Span *_prev = nullptr;

    FreeList _freeList;        // CentralCache：切好的小对象自由链表
    std::size_t _useCount = 0; // 已借出给 ThreadCache 的对象数
    std::size_t _objSize = 0;  // 对象大小；大对象为原始请求大小
    bool _isUse = false;       // PageCache：true 表示已分配出去

    bool HasFree() const
    {
        return !_freeList.Empty();
    }

    // 该 Span 的首地址（页号左移 PAGE_SHIFT）
    void *PageStart() const
    {
        return reinterpret_cast<void *>(static_cast<std::uintptr_t>(_pageId) << PAGE_SHIFT);
    }

    std::size_t Bytes() const
    {
        return _n * PAGE_SIZE;
    }
};

// 轻量双向链表：只保存 head/tail 指针。
// PageCache 需要 NPAGES + 1 条这样的链表，用哨兵节点会浪费大量内存。
struct SpanList
{
    SpanList() : _head(nullptr), _tail(nullptr) {}

    bool Empty() const
    {
        return _head == nullptr;
    }
    Span *Head() const
    {
        return _head;
    }
    Span *Tail() const
    {
        return _tail;
    }

    void PushFront(Span *span)
    {
        span->_prev = nullptr;
        span->_next = _head;
        if (_head != nullptr)
        {
            _head->_prev = span;
        }
        else
        {
            _tail = span;
        }
        _head = span;
    }

    void PushBack(Span *span)
    {
        span->_next = nullptr;
        span->_prev = _tail;
        if (_tail != nullptr)
        {
            _tail->_next = span;
        }
        else
        {
            _head = span;
        }
        _tail = span;
    }

    void Erase(Span *span)
    {
        if (span->_prev != nullptr)
        {
            span->_prev->_next = span->_next;
        }
        else
        {
            _head = span->_next;
        }
        if (span->_next != nullptr)
        {
            span->_next->_prev = span->_prev;
        }
        else
        {
            _tail = span->_prev;
        }
        span->_prev = nullptr;
        span->_next = nullptr;
    }

    Span *PopFront()
    {
        Span *span = _head;
        if (span != nullptr) Erase(span);
        return span;
    }

private:
    Span *_head;
    Span *_tail;
};

} // namespace mp

#endif // MP_SPAN_H
