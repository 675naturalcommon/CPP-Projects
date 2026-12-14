// size_class.h -- 请求大小 <-> 桶下标 <-> 对象大小的映射
//
// 分段规则（共 208 个桶）：
//   [1,     128]   粒度 8      -> 16 个桶，下标 0   .. 15
//   (128,   1024]  粒度 16     -> 56 个桶，下标 16  .. 71
//   (1024,  8192]  粒度 128    -> 56 个桶，下标 72  .. 127
//   (8192,  65536] 粒度 1024   -> 56 个桶，下标 128 .. 183
//   (65536, 262144]粒度 8192   -> 24 个桶，下标 184 .. 207
//
// 表初始化：
//   index[MAX_BYTES + 1] 与 size[NFREELISTS] 在首次调用时由构造函数填充，
//   使用 C++11 函数内静态局部变量（magic static）保证线程安全的一次性初始化。
//   初始化完成后每次查询只是一次普通内存读，无锁、O(1)。
//   也可以在 main 开头显式调用 WarmUp()，把初始化开销移出性能敏感路径。
//
// 边界语义：
//   size == 0        视为 1 字节，映射到 0 号桶（实际分配 8 字节）。
//   size > MAX_BYTES 视为大对象，Index 返回 NFREELISTS（哨兵下标）。
//   ClassSize(NFREELISTS) 返回 0，调用方应先判断 IsLarge。
#ifndef MP_SIZE_CLASS_H
#define MP_SIZE_CLASS_H

#include <cstddef>
#include <cstdint>

#include "common.h"

namespace mp
{

class SizeClass
{
public:
    // 提前构建静态表（可选；不调用也会在首次查询时自动构建）
    static void WarmUp()
    {
        (void)GetTables();
    }

    // 请求大小 -> 实际分配大小（向上取整到对应档位）
    static std::size_t RoundUp(std::size_t size)
    {
        if (size == 0) size = 1;
        if (size <= 128)
        {
            return (size + 7) & ~static_cast<std::size_t>(7);
        }
        if (size <= 1024)
        {
            return (size + 15) & ~static_cast<std::size_t>(15);
        }
        if (size <= 8192)
        {
            return (size + 127) & ~static_cast<std::size_t>(127);
        }
        if (size <= 65536)
        {
            return (size + 1023) & ~static_cast<std::size_t>(1023);
        }
        return (size + 8191) & ~static_cast<std::size_t>(8191);
    }

    // 请求大小 -> 桶下标；size > MAX_BYTES 返回 NFREELISTS
    static std::size_t Index(std::size_t size)
    {
        if (size > MAX_BYTES) return NFREELISTS;
        return static_cast<std::size_t>(GetTables().index[size]);
    }

    // 桶下标 -> 对象大小；下标越界返回 0
    static std::size_t ClassSize(std::size_t index)
    {
        if (index >= NFREELISTS) return 0;
        return static_cast<std::size_t>(GetTables().size[index]);
    }

    static bool IsLarge(std::size_t size)
    {
        return size > MAX_BYTES;
    }

    // 一次向 CentralCache 批量搬运的对象数上限（按 64KB 目标折算并夹紧）
    static std::size_t NumMoveSize(std::size_t size)
    {
        if (size == 0) size = 1;
        std::size_t n = BATCH_BYTES / size;
        if (n < 2) n = 2;
        if (n > MAX_BATCH) n = MAX_BATCH;
        return n;
    }

    // 新建一个 Span 时切多少页：保证能容纳一批对象
    // 前置条件：0 < size <= MAX_BYTES（批量字节数最大 512 * 256KB = 128MB，不会溢出）
    static std::size_t NumMovePage(std::size_t size)
    {
        if (size == 0) size = 1;
        const std::size_t bytes = NumMoveSize(size) * size;
        const std::size_t k = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
        return k == 0 ? 1 : k;
    }

private:
    struct Tables
    {
        std::uint16_t index[MAX_BYTES + 1]; // size -> 桶下标（0..207）
        std::uint32_t size[NFREELISTS];     // 桶下标 -> 对象大小
        Tables();
    };

    static const Tables &GetTables()
    {
        static const Tables tables; // C++11 magic static：线程安全的惰性初始化
        return tables;
    }

    SizeClass(); // 纯静态类，禁止实例化
    SizeClass(const SizeClass &);
    SizeClass &operator=(const SizeClass &);
};

inline SizeClass::Tables::Tables()
{
    std::size_t i = 0;

    // 1. 每个桶的对象大小
    for (i = 0; i < 16; ++i)
    {
        size[i] = static_cast<std::uint32_t>(8 * (i + 1));
    }
    for (i = 16; i < 72; ++i)
    {
        size[i] = static_cast<std::uint32_t>(128 + 16 * (i - 15));
    }
    for (i = 72; i < 128; ++i)
    {
        size[i] = static_cast<std::uint32_t>(1024 + 128 * (i - 71));
    }
    for (i = 128; i < 184; ++i)
    {
        size[i] = static_cast<std::uint32_t>(8192 + 1024 * (i - 127));
    }
    for (i = 184; i < NFREELISTS; ++i)
    {
        size[i] = static_cast<std::uint32_t>(65536 + 8192 * (i - 183));
    }

    // 2. 反向填充 index 表：每个桶覆盖 (上一个桶大小, 本桶大小] 的区间
    index[0] = 0; // 0 字节按 8 字节处理
    for (std::size_t c = 0; c < NFREELISTS; ++c)
    {
        const std::size_t lo = (c == 0) ? 1 : static_cast<std::size_t>(size[c - 1]) + 1;
        const std::size_t hi = static_cast<std::size_t>(size[c]);
        for (std::size_t s = lo; s <= hi; ++s)
        {
            index[s] = static_cast<std::uint16_t>(c);
        }
    }
}

} // namespace mp

#endif // MP_SIZE_CLASS_H
