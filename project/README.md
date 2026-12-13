# 线程池（C++11，任务节点跑在内存池上）

独立的线程池项目：固定线程数、`std::future` 返回值、异常透传、优雅关闭。
任务队列节点 `TaskNode` 重载 `operator new/delete`，内存来自**同级目录**
`D:\Code\C++\project1`（内存池项目）的 `ConcurrentAlloc/ConcurrentFree`。

## 依赖与目录

```
D:\Code\C++\project            <- 本项目（线程池）
├── include/thread_pool.h
├── tests/test_thread_pool.cpp
├── build/
├── .vscode/
└── README.md

D:\Code\C++\project1           <- 被引用的内存池项目
└── include/...
```

本工程通过 `-I../project1/include` 引用内存池头文件，两个项目必须保持同级目录。

## 构建与运行

```powershell
cd D:\Code\C++\project
g++ -std=c++11 -pedantic -Wshadow -Wall -Wextra -O2 -Iinclude -I../project1/include tests/test_thread_pool.cpp -o build/test_thread_pool.exe
.\build\test_thread_pool.exe
```

VS Code 打开 `project` 文件夹，`Ctrl+Shift+B` 编译，F5 调试线程池测试。

## 用法

```cpp
#include "thread_pool.h"

mp::ThreadPool pool(8);                                   // 0 = hardware_concurrency()

std::future<int> f = pool.enqueue([](int a, int b) { return a + b; }, 1, 2);
int r = f.get();                                          // 3

pool.enqueue([]{ /* void 任务 */ });
pool.shutdown();                                          // 排空队列、执行完剩余任务再 join
```

## 设计要点

- **与内存池联动**：`TaskNode` 约 48 B，`operator new` 调 `ConcurrentAlloc`，
  `operator delete` 调 `ConcurrentFree`——任务队列完全跑在内存池上。
- **返回值/异常**：每个任务用 `std::packaged_task` + `std::bind` 包装，
  `enqueue` 返回 `std::future`；异常在 `future.get()` 处重新抛出。
- **优雅关闭**：`shutdown()` 置 `_stop`、唤醒全部 worker、join；队列中剩余任务
  全部执行完才退出；`_joining/_joined` 保证幂等，析构自动调用。
- **并发安全**：`std::mutex` + `std::condition_variable` 保护任务队列；
  worker 弹出节点后在锁外执行任务，避免长时间持锁。
- **测试**：返回值、并发计数、异常透传、优雅关闭、析构自动 drain、
  8 线程 10 万任务压测、任务内 ConcurrentAlloc/Free 的回收校验。
