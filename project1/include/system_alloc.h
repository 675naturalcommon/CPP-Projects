// system_alloc.h -- 向操作系统申请/归还内存
//
// 设计约定：
//   1. 统一以“页”为单位：PAGE_SIZE = 8KB。
//   2. 返回值必须按 PAGE_SIZE 对齐（Linux 的 mmap 只保证 4KB 对齐，
//      所以这里多映射一页再裁掉首尾，保证严格的 8KB 对齐）。
//   3. 内存按需提交（Windows MEM_COMMIT / mmap 懒分配），
//      调用方拿到后可以直接读写。
//
// 跨平台：
//   _WIN32  -> VirtualAlloc / VirtualFree
//   其他    -> mmap / munmap（POSIX，Linux 下 MAP_ANONYMOUS 可用）
#ifndef MP_SYSTEM_ALLOC_H
#define MP_SYSTEM_ALLOC_H

#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <sys/mman.h>
#  include <unistd.h>
#endif

#include "common.h"

namespace mp {

// 当前仍由 SystemAlloc 持有、尚未 SystemRelease 的块数。
// 只用于单测检查“是否把内存还给了 OS”，不参与运行时逻辑。
inline std::size_t& LiveOsBlocks() {
    static std::size_t count = 0;
    return count;
}

// 申请 kPages 页，返回按 PAGE_SIZE 对齐的首地址；失败返回 nullptr。
inline void* SystemAlloc(std::size_t kPages) {
    if (kPages == 0) {
        kPages = 1;
    }
    const std::size_t bytes = kPages * PAGE_SIZE;

#if defined(_WIN32)
    void* p = ::VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (p == nullptr) {
        return nullptr;
    }
    ++LiveOsBlocks();
    return p;
#else
    // 多映射一页，用来把首地址对齐到 8KB；裁掉首尾之后映射恰好是 bytes。
    void* raw = ::mmap(nullptr, bytes + PAGE_SIZE,
                       PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) {
        return nullptr;
    }

    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(raw);
    const std::uintptr_t aligned =
        (base + static_cast<std::uintptr_t>(PAGE_SIZE - 1)) &
        ~static_cast<std::uintptr_t>(PAGE_SIZE - 1);
    const std::size_t head = static_cast<std::size_t>(aligned - base);
    const std::size_t tail = PAGE_SIZE - head;

    // head / tail 都是系统页大小（4KB）的整数倍，munmap 可以安全裁掉。
    if (head != 0) {
        ::munmap(reinterpret_cast<void*>(base), head);
    }
    if (tail != 0) {
        ::munmap(reinterpret_cast<void*>(aligned + bytes), tail);
    }
    ++LiveOsBlocks();
    return reinterpret_cast<void*>(aligned);
#endif
}

// 归还 SystemAlloc 申请的内存；bytes 必须与申请时一致。
inline void SystemRelease(void* p, std::size_t bytes) {
    if (p == nullptr) {
        return;
    }
#if defined(_WIN32)
    (void)bytes;   // VirtualFree(p, 0, MEM_RELEASE) 会释放整个分配
    ::VirtualFree(p, 0, MEM_RELEASE);
#else
    ::munmap(p, bytes);
#endif
    --LiveOsBlocks();
}

} // namespace mp

#endif // MP_SYSTEM_ALLOC_H
