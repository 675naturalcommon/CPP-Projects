// page_map.h -- 页号 -> Span* 的三层基数树
//
// 用途：释放路径拿到任意对象指针 p，用 (uintptr_t)p >> PAGE_SHIFT 得到页号，
//       再 O(1) 查回它所属的 Span，从而知道对象大小、所属桶、能否回收。
//
// 位宽：每层 12 位，三层共 36 位页号。
//   36 位页号 * 8KB = 2^49 字节 = 512TB 地址空间，
//   覆盖 x86-64 的 48 位虚拟地址（页号最大 35 位）。
//
// 内存：每个节点 4096 个槽位 * 8 字节 = 32KB，按需分配。
//   叶子节点覆盖 4096 页 = 32MB 地址空间，因此页映射的额外开销约为
//   每 32MB 堆内存 64KB（中间节点 + 叶子节点）。
//
// 类型转换：槽位统一用 void* 存放。中间层用 static_cast<Node*> 还原为节点，
//   叶子层用 static_cast<Span*> 还原为 Span 指针。从 void* 转回对象指针用
//   static_cast 即可（这是标准定义的行为）；reinterpret_cast 只在
//   “整数 <-> 指针”时才需要（见 Span::PageStart）。
//
// 并发：写入（注册/注销/合并改映射）全部发生在 PageCache 全局锁内；
//   读取路径无锁。为消除 C++11 数据竞争，槽位与根节点使用
//   std::atomic<void*>：写侧 store(release)，读侧 load(acquire)，
//   节点初始化完成后再发布指针，读者看到非空指针时节点内容一定已就绪。
#ifndef MP_PAGE_MAP_H
#define MP_PAGE_MAP_H

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "common.h"

namespace mp
{

struct Span; // 前置声明，避免头文件循环依赖

class PageMap
{
public:
    static const std::size_t kBits = 12;
    static const std::size_t kSize = static_cast<std::size_t>(1) << kBits; // 4096
    static const std::size_t kMask = kSize - 1;
    static const std::size_t kLevels = 3;
    static const std::uint64_t kMaxPageId = static_cast<std::uint64_t>(1)
                                            << (kBits * kLevels); // 2^36

    PageMap();
    ~PageMap();

    // 注册 id -> span；span 为 nullptr 等价于 Erase。
    // id 超出 36 位页号范围时返回 false，且不修改任何状态。
    bool Set(PageID id, Span *span);

    // 查询；未注册（或任一层节点不存在）返回 nullptr。
    Span *Get(PageID id) const;

    void Erase(PageID id)
    {
        (void)Set(id, nullptr);
    }

    // 当前已分配的节点数（本实例，测试/诊断用）
    std::size_t NodeCount() const
    {
        return _nodeCount;
    }

    // 当前已注册（叶子槽位非空）的页数，O(1)
    std::size_t Mapped() const
    {
        return _mapped;
    }

    // 全局存活节点数（所有 PageMap 实例之和），用于验证析构是否彻底释放
    static std::size_t LiveNodeCount()
    {
        return LiveNodes();
    }

private:
    struct Node
    {
        std::atomic<void *> slots[kSize];
        Node()
        {
            for (std::size_t i = 0; i < kSize; ++i)
            {
                slots[i].store(nullptr, std::memory_order_relaxed);
            }
        }
    };

    PageMap(const PageMap &);
    PageMap &operator=(const PageMap &);

    Node *NewNode()
    {
        Node *node = new Node(); // 先分配成功，再更新计数；异常时计数器不受影响
        ++_nodeCount;
        ++LiveNodes();
        return node;
    }

    static std::size_t &LiveNodes()
    {
        static std::size_t count = 0; // 进程内所有 PageMap 共享
        return count;
    }

    // level == 1：node 的槽位指向 level-2 节点；level == 2：直接 delete
    static void Destroy(Node *node, std::size_t level);

    std::atomic<void *> _root[kSize]; // 第一层：页号 [35:24] -> Node*
    std::size_t _nodeCount;
    std::size_t _mapped;
};

inline PageMap::PageMap() : _nodeCount(0), _mapped(0)
{
    for (std::size_t i = 0; i < kSize; ++i)
    {
        _root[i].store(nullptr, std::memory_order_relaxed);
    }
}

inline PageMap::~PageMap()
{
    for (std::size_t i = 0; i < kSize; ++i)
    {
        Node *node = static_cast<Node *>(_root[i].load(std::memory_order_relaxed));
        if (node != nullptr) Destroy(node, 1);
    }
}

inline void PageMap::Destroy(Node *node, std::size_t level)
{
    if (node == nullptr) return;
    if (level == 1)
    {
        for (std::size_t i = 0; i < kSize; ++i)
        {
            Node *child = static_cast<Node *>(node->slots[i].load(std::memory_order_relaxed));
            if (child != nullptr) Destroy(child, 2);
        }
    }
    // level == 2 时，槽位里存的是 Span*，归 PageCache 所有，这里绝不 delete
    delete node;
    --LiveNodes();
}

inline bool PageMap::Set(PageID id, Span *span)
{
    const std::uint64_t pid = static_cast<std::uint64_t>(id);
    if (pid >= kMaxPageId) return false;

    const std::size_t i0 = static_cast<std::size_t>((pid >> (2 * kBits)) & kMask);
    const std::size_t i1 = static_cast<std::size_t>((pid >> kBits) & kMask);
    const std::size_t i2 = static_cast<std::size_t>(pid & kMask);

    Node *level1 = static_cast<Node *>(_root[i0].load(std::memory_order_acquire));
    if (level1 == nullptr)
    {
        if (span == nullptr) return true; // 删一个不存在的映射：无操作
        level1 = NewNode();

        // 节点已构造完毕，用 release 发布，保证无锁读者看到的是完整节点。
        _root[i0].store(level1, std::memory_order_release);
    }

    Node *level2 = static_cast<Node *>(level1->slots[i1].load(std::memory_order_acquire));
    if (level2 == nullptr)
    {
        if (span == nullptr) return true;
        level2 = NewNode();
        level1->slots[i1].store(level2, std::memory_order_release);
    }

    void *old = level2->slots[i2].load(std::memory_order_relaxed);
    if (span != nullptr)
    {
        if (old == nullptr) ++_mapped;
    }
    else
    {
        if (old != nullptr) --_mapped;
    }
    level2->slots[i2].store(span, std::memory_order_release);
    return true;
}

inline Span *PageMap::Get(PageID id) const
{
    const std::uint64_t pid = static_cast<std::uint64_t>(id);
    if (pid >= kMaxPageId) return nullptr;

    const std::size_t i0 = static_cast<std::size_t>((pid >> (2 * kBits)) & kMask);
    const std::size_t i1 = static_cast<std::size_t>((pid >> kBits) & kMask);
    const std::size_t i2 = static_cast<std::size_t>(pid & kMask);

    Node *level1 = static_cast<Node *>(_root[i0].load(std::memory_order_acquire));
    if (level1 == nullptr) return nullptr;

    Node *level2 = static_cast<Node *>(level1->slots[i1].load(std::memory_order_acquire));
    if (level2 == nullptr) return nullptr;

    return static_cast<Span *>(level2->slots[i2].load(std::memory_order_acquire));
}

} // namespace mp

#endif // MP_PAGE_MAP_H
