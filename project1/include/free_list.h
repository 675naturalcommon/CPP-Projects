// free_list.h -- 侵入式自由链表
//
// 空闲对象的前 8 字节被复用为 next 指针，因此不需要额外的链表节点，
// 已分配对象也不带任何头部元数据（零开销）。
//
// 约定：
//   * 所有进入链表的对象必须至少 8 字节对齐，且大小 >= sizeof(void*)。
//   * 链表按“头插头取”工作，天然 LIFO。
//   * _maxSize 是慢启动阈值：ThreadCache 一次向 CentralCache 补多少、
//     私有链表攒到多少才批量归还，都由它控制。
#ifndef MP_FREE_LIST_H
#define MP_FREE_LIST_H

#include <cstddef>

#include "common.h"

namespace mp
{

struct FreeList
{
    FreeList() : _head(nullptr), _size(0), _maxSize(1) {}

    // 取空闲块内藏的 next 指针（引用，可读可写）
    static void *&Next(void *obj)
    {
        return *static_cast<void **>(obj);
    }

    bool Empty() const
    {
        return _head == nullptr;
    }
    std::size_t Size() const
    {
        return _size;
    }
    std::size_t MaxSize() const
    {
        return _maxSize;
    }

    // 慢启动：1 -> 2 -> 3 -> 4 -> 6 -> 9 ...（1.5 倍增长，由调用方封顶）
    void GrowMaxSize()
    {
        _maxSize += _maxSize >> 1;
        if (_maxSize < 2) _maxSize = 2;
    }

    void SetMaxSize(std::size_t n)
    {
        _maxSize = (n == 0) ? 1 : n;
    }

    // 清空链表：丢弃所有对象（仅重置元数据，不释放对象内存）。
    // 供 Span 回收复用时重置 _freeList 使用。
    void Reset()
    {
        _head = nullptr;
        _size = 0;
    }

    void Push(void *obj)
    {
        Next(obj) = _head;
        _head = obj;
        ++_size;
    }

    void *Pop()
    {
        if (_head == nullptr) return nullptr;
        void *obj = _head;
        _head = Next(obj);
        --_size;
        return obj;
    }

    // 头插一段已经串好的区间 [start..end]，共 n 个；O(1)
    void PushRange(void *start, void *end, std::size_t n)
    {
        if (n == 0) return;
        Next(end) = _head;
        _head = start;
        _size += n;
    }

    // 从头部摘最多 n 个，通过 start/end 返回这段的首尾，返回实际个数
    std::size_t PopRange(void *&start, void *&end, std::size_t n)
    {
        if (n == 0 || _head == nullptr)
        {
            start = nullptr;
            end = nullptr;
            return 0;
        }
        start = _head;
        end = start;
        std::size_t count = 1;
        while (count < n && Next(end) != nullptr)
        {
            end = Next(end);
            ++count;
        }
        _head = Next(end);
        Next(end) = nullptr;
        _size -= count;
        return count;
    }

private:
    void *_head;          // 链表头
    std::size_t _size;    // 当前挂载对象数
    std::size_t _maxSize; // 慢启动阈值
};

} // namespace mp

#endif // MP_FREE_LIST_H
