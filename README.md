# Memory-Tracker

[中文说明](README.zh-CN.md)

A Linux tool that shows how an unmodified program uses heap memory and files, and where it forgot to call `free`. It was our Project 2 for CS302 Operating Systems (2021).

| Part | What it does |
|---|---|
| [`src/memtrack.c`](src/memtrack.c) | An `LD_PRELOAD` library that logs heap allocations and `fopen`/`fclose`, and reports memory that was never freed |
| [`monitor/`](monitor) | A Qt window listing the memory use of all processes and threads, refreshed every second |

## Memory tracker

You need Linux with glibc, GCC or Clang, and make.

```sh
make          # builds build/libmemtrack.so
make demo     # runs examples/leak_demo.cpp under the tracker
make test     # runs the regression tests
```

To track your own program, there is no need to change or recompile it:

```sh
LD_PRELOAD=/path/to/libmemtrack.so ./your_program
```

Two logs are written to the directory you start the program from: `mem_info.log` for memory and `handle_info.log` for files. Existing logs are overwritten.

Link your program with `-rdynamic` if you want to see its function names in the call stacks. `static` functions still appear only as addresses; with `-g`, you can look those up with `addr2line`. C++ names can be decoded with `c++filt < mem_info.log`.

### Settings

Set these as environment variables, for example `LEAK_EXPIRE=1000 LD_PRELOAD=... ./your_program`.

| Variable | Default | Meaning |
|---|---|---|
| `LEAK_EXPIRE` | `10000` | Report a block as a possible leak once it has been allocated for this many milliseconds |
| `INS_TRACE` | `1` | Set to `0` to turn off call stacks and `LEAK_EXPIRE` reports, which makes the tracker faster |
| `DEBUG` | `0` | Set to `1` to also log every change to the tracker's block list |

### Example

[`examples/leak_demo.cpp`](examples/leak_demo.cpp) leaks 40 bytes in `forget_malloc()` and 100 bytes in `forget_new()`. This is part of the log from `make demo`:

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

### How it works

- `LD_PRELOAD` makes the program call our `malloc`, `free` and related functions, which pass the request on to the real ones found with `dlsym`. C++ `new` and `delete` are covered because they call `malloc` and `free`.
- Each block gets a small header with its size, allocation time and call stack. The headers form a linked list; `free` removes a block from it, so whatever is left has not been freed.
- Each `free` also checks for blocks older than `LEAK_EXPIRE`. Each one is reported once.

### Limitations

- "Not freed" does not always mean a bug. Some memory is kept on purpose until exit, such as the output buffer of `printf`.
- Expired blocks are only noticed when the program calls `free`.
- There is no exit report if the program is killed by a signal or calls `_exit`.
- Statically linked and setuid programs cannot be tracked.
- A program started by the tracked one is tracked too, and overwrites the logs if it runs in the same directory.
- Every call is written to the log immediately, so programs that allocate a lot become noticeably slower.

## Process monitor

This needs Qt 5 and a C++17 compiler. On Ubuntu:

```sh
sudo apt install qtbase5-dev
cd monitor
qmake CONFIG+=c++17 sample.pro
make
./sample
```

![Process monitor](docs/report/sample.PNG)

The monitor is unchanged from 2021 and has some known problems:

- If a process has no `VmRSS` entry, the value shown is in pages instead of kB.
- It can crash if a process exits during a refresh.
- Process names are cut off at the first digit or symbol.

## Repository layout

| Path | Contents |
|---|---|
| `src/`, `examples/`, `tests/` | The tracker, its demo and its tests |
| `monitor/` | The Qt process monitor |
| `docs/` | [Design document](docs/design/Design%20Document.md), [final report](docs/report/Result%20Analysis.md) and slides |
| `archive/` | Earlier versions and experiments, including the Intel Pin attempt; kept for reference and not built |

The report describes the 2021 version. The file it calls `Final_1_1.c` is now `src/memtrack.c`.

## Authors

- 陈浩: process monitor
- 裴嘉鹏 and 张沐阳: memory tracker and leak detection

Thanks to Prof. 张殷乾 for his guidance.
