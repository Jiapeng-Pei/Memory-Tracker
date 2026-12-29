# Memory-Tracker

[English](README.md)

一个 Linux 工具：不用修改程序，就能查看它如何使用堆内存和文件，以及哪里忘了调用 `free`。这是我们 2021 年 CS302 操作系统课程的 Project 2。

| 部分 | 作用 |
|---|---|
| [`src/memtrack.c`](src/memtrack.c) | 通过 `LD_PRELOAD` 加载的库，记录堆内存分配和 `fopen`/`fclose`，并报告没有释放的内存 |
| [`monitor/`](monitor) | Qt 窗口，列出所有进程和线程的内存占用，每秒刷新 |

## 内存追踪工具

需要使用 glibc 的 Linux、GCC 或 Clang，以及 make。

```sh
make          # 生成 build/libmemtrack.so
make demo     # 用追踪工具运行 examples/leak_demo.cpp
make test     # 运行回归测试
```

追踪你自己的程序时，不需要修改或重新编译它：

```sh
LD_PRELOAD=/path/to/libmemtrack.so ./your_program
```

启动程序时所在的目录下会生成两个日志：`mem_info.log` 记录内存，`handle_info.log` 记录文件。已有的同名日志会被覆盖。

如果想在调用栈里看到程序自己的函数名，链接时请加上 `-rdynamic`。`static` 函数仍然只显示地址；编译时加了 `-g` 的话，可以用 `addr2line` 查询。C++ 函数名可以用 `c++filt < mem_info.log` 还原。

### 设置

通过环境变量设置，例如 `LEAK_EXPIRE=1000 LD_PRELOAD=... ./your_program`。

| 变量 | 默认值 | 含义 |
|---|---|---|
| `LEAK_EXPIRE` | `10000` | 内存块分配后超过这么多毫秒仍未释放，就报告为可能的泄漏 |
| `INS_TRACE` | `1` | 设为 `0` 会关闭调用栈和 `LEAK_EXPIRE` 报告，运行更快 |
| `DEBUG` | `0` | 设为 `1` 会额外记录内存块链表的每次变化 |

### 示例

[`examples/leak_demo.cpp`](examples/leak_demo.cpp) 在 `forget_malloc()` 里泄漏 40 字节，在 `forget_new()` 里泄漏 100 字节。以下是 `make demo` 的部分日志：

```text
malloc (40      ), return 0x61e86937bf80 , used size = 40
malloc (100     ), return 0x61e86937c060 , used size = 140
calloc (5 , 4   ), return 0x61e86937c180 , used size = 160
realloc (0x61e86937c180, 40), return 0x61e86937c180 , used size = 180
...
free (0x61e86937c180)
  -Detect Expire: 40 bytes at 0x61e86937bf80, allocated 2000 ms ago
      ./leak_demo(_Z13forget_mallocv+0x16) [0x61e83789d23f]
      ./leak_demo(main+0x11) [0x61e83789d27e]
...
==== Exit report (pid 732): 140 bytes in 2 blocks not freed ====
  -Not freed: 100 bytes in 1 block(s), e.g. 0x61e86937c060
      /lib/x86_64-linux-gnu/libstdc++.so.6(_Znwm+0x24) [0x7443ef4bb904]
      ./leak_demo(_Z10forget_newv+0x16) [0x61e83789d25c]
      ./leak_demo(main+0x16) [0x61e83789d283]
```

### 工作原理

- `LD_PRELOAD` 让程序调用我们的 `malloc`、`free` 等函数，再由它们转给用 `dlsym` 找到的真正的函数。C++ 的 `new` 和 `delete` 会调用 `malloc` 和 `free`，所以也能追踪到。
- 每个内存块前面都有一小段头部，保存大小、分配时间和调用栈。这些头部组成一个链表，`free` 时移除对应的块，因此留在链表里的就是还没释放的内存。
- 每次 `free` 还会检查有没有超过 `LEAK_EXPIRE` 的内存块，每块只报告一次。

### 已知限制

- “未释放”不一定是 bug。有些内存本来就会保留到程序退出，例如 `printf` 的输出缓冲区。
- 只有在程序调用 `free` 时，才会检查过期的内存块。
- 程序被信号杀死或调用 `_exit` 时，没有退出报告。
- 不能追踪静态链接的程序和 setuid 程序。
- 被追踪的程序启动的其他程序也会被追踪；如果在同一目录下运行，会覆盖日志。
- 每次调用都会立即写入日志，所以频繁分配内存的程序会明显变慢。

## 进程监视器

需要 Qt 5 和支持 C++17 的编译器。在 Ubuntu 上：

```sh
sudo apt install qtbase5-dev
cd monitor
qmake CONFIG+=c++17 sample.pro
make
./sample
```

![进程监视器](docs/report/sample.PNG)

监视器的代码保持 2021 年的原样，有几个已知问题：

- 进程没有 `VmRSS` 信息时，显示的数值单位是内存页，而不是 kB。
- 刷新时如果刚好有进程退出，可能会崩溃。
- 进程名会在第一个数字或符号处被截断。

## 目录结构

| 路径 | 内容 |
|---|---|
| `src/`、`examples/`、`tests/` | 追踪工具及其演示和测试 |
| `monitor/` | Qt 进程监视器 |
| `docs/` | [设计文档](docs/design/Design%20Document.md)、[最终报告](docs/report/Result%20Analysis.md)和幻灯片 |
| `archive/` | 早期版本和实验代码，包括 Intel Pin 的尝试；仅供参考，不参与构建 |

报告描述的是 2021 年的版本，其中的 `Final_1_1.c` 就是现在的 `src/memtrack.c`。

## 作者

- 陈浩：进程监视器
- 裴嘉鹏、张沐阳：内存追踪和泄漏检测

感谢张殷乾老师的指导。
