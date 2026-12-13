// common.h -- 全局常量与基础类型
//
// 设计约定：
//   1. 页大小 8KB，所有页号都是 8KB 对齐的页框下标。
//   2. 小对象上限 256KB，超过该值直接走 PageCache 的大对象路径。
//   3. SizeClass 共 208 个桶，所有桶的对象大小都是 8 的倍数。
#ifndef MP_COMMON_H
#define MP_COMMON_H

#include <cstddef>
#include <cstdint>

namespace mp {

typedef std::size_t PageID;

constexpr std::size_t PAGE_SHIFT = 13;                                  // 2^13 = 8KB
constexpr std::size_t PAGE_SIZE  = static_cast<std::size_t>(1) << PAGE_SHIFT;

constexpr std::size_t MAX_BYTES  = 256 * 1024;   // 小对象上限：256KB
constexpr std::size_t NFREELISTS = 208;          // SizeClass 桶数
constexpr std::size_t NPAGES     = 32768;        // PageCache 管理 32768 页 = 256MB

constexpr std::size_t BATCH_BYTES = 64 * 1024;   // 一次批量搬运的目标字节数
constexpr std::size_t MAX_BATCH   = 512;         // 一次批量搬运的对象数硬上限

static_assert((PAGE_SIZE & (PAGE_SIZE - 1)) == 0, "PAGE_SIZE must be a power of two");
static_assert(MAX_BYTES % PAGE_SIZE == 0, "MAX_BYTES must be a multiple of PAGE_SIZE");
static_assert(NFREELISTS == 16 + 56 + 56 + 56 + 24, "size class layout changed");

} // namespace mp

#endif // MP_COMMON_H
