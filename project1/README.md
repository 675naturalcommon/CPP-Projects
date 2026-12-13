# 仿 TCMalloc 高并发内存池（C++11）

独立的**内存池**项目：三级缓存 ThreadCache / CentralCache / PageCache，
208 个 size class，PageMap 基数树，支持 256KB 以内小对象与更大对象。

## 目录结构

```
memory_pool/
├── include/
│   ├── common.h            # 页大小、桶数等全局常量
│   ├── size_class.h        # 208 个大小类（O(1) 查表）
│   ├── system_alloc.h      # 向 OS 申请/归还整页（VirtualAlloc / mmap）
│   ├── free_list.h         # 侵入式自由链表（8 字节 next 指针）
│   ├── span.h              # Span / SpanList（零哨兵双向链表）
│   ├── page_map.h          # 3 层 12 位基数 PageID -> Span*（原子槽位）
│   ├── page_cache.h        # 页缓存：切分、合并、向 OS 申请
│   ├── central_cache.h     # 208 个桶，桶锁 + 批量搬运 + 跨 Span 回收
│   ├── thread_cache.h      # 线程本地缓存（Windows 用 FLS 而非 thread_local）
│   ├── concurrent_alloc.h  # 对外接口 ConcurrentAlloc / ConcurrentFree
│   └── memory_pool.h       # 统一入口头文件
├── tests/
│   ├── test_step1.cpp      # SizeClass / FreeList / Span / PageMap
│   ├── test_step2.cpp      # PageCache 分配、切分、合并、大块、生命周期
│   └── test_step3.cpp      # 三级缓存 + 8 线程压测 + 回收校验
├── build/
├── .vscode/
└── README.md
```

## 构建与运行（MSYS2 UCRT64，g++ 15.2.0）

```powershell
cd D:\Code\C++\project\memory_pool
g++ -std=c++11 -pedantic -Wshadow -Wall -Wextra -O2 -Iinclude tests/test_step1.cpp -o build/test_step1.exe
g++ -std=c++11 -pedantic -Wshadow -Wall -Wextra -O2 -Iinclude tests/test_step2.cpp -o build/test_step2.exe
g++ -std=c++11 -pedantic -Wshadow -Wall -Wextra -O2 -Iinclude tests/test_step3.cpp -o build/test_step3.exe
.\build\test_step1.exe
.\build\test_step2.exe
.\build\test_step3.exe
```

每套测试最后都打印 `[final] checks=N failed=0 -> OK`。
VS Code 打开 `memory_pool` 文件夹，`Ctrl+Shift+B` 编译，F5 调试 `test_step3`。

## 设计要点

- **绝对页号**：`PageID = addr >> 13`，PageMap 直接以页号为下标；切分/合并只改
  区间映射，不保存指针。
- **每页都注册**：Span 覆盖的每一页都映射到同一个 Span（含中间页），合并时
  命中任意一页即可找到整个 Span。
- **三级分配**：`_freeLists[k]` 精确命中 → 更大自由 Span 切分 → 向 OS 申请
  256MB arena 再切分。
- **两级合并**：先与 `id+n` 向后合并，再与 `id-1` 向前合并，合并时逐页改映射。
- **大小类**：208 个桶，粒度 8/16/128/1024/8192 字节，RoundUp/Index O(1)。
- **锁**：ThreadCache 无锁；CentralCache 每个 size class 一把桶锁；PageCache
  一把全局页锁。加锁顺序固定 Thread → Central → Page，无环。
- **MinGW 兼容性**：Windows 下 `thread_local` 析构可能拿到已释放 TLS 块
  （0xFEEEFEEE），ThreadCache 改用 FLS（`FlsAlloc/FlsGetValue/FlsSetValue`），
  在 FLS 回调里归还全部对象；POSIX 下仍用 `thread_local`。

同级目录 `D:\Code\C++\project`（线程池项目）通过 `-I../project1/include` 引用
本项目的 `ConcurrentAlloc/ConcurrentFree`。
