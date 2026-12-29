/*
 * Memory-Tracker: an LD_PRELOAD library that records heap and FILE* activity
 * of an unmodified program and points out memory that was never freed.
 *
 * Every allocation is prefixed with a `struct block`. Blocks are kept in a
 * linked list ordered from oldest to newest, so whatever remains in the list
 * has not been freed.
 *
 * Locking rule: never call backtrace(), backtrace_symbols() or a hooked
 * function while holding `lock`. They can take the dynamic loader's lock, which
 * another thread may hold while it waits for ours.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <limits.h>
#include <malloc.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))
#define CALLER __builtin_return_address(0)

#define MIN_ALIGN 16
#define MAX_FRAMES 15
#define BLOCK_MAGIC 0x6d656d747261636bULL
#define LOG_FD_MIN 900

struct block {
    struct block *prev;
    struct block *next;
    void *base; /* what the real allocator returned */
    size_t size;
    int64_t created_ms;
    void *frames[MAX_FRAMES];
    int32_t nframes;
    int32_t tracked;
    uint64_t magic;
} __attribute__((aligned(MIN_ALIGN)));

/* The magic must directly precede the user pointer: for a pointer we did not
 * hand out, that is the allocator's own metadata and is safe to read. */
_Static_assert(offsetof(struct block, magic) + sizeof(uint64_t) == sizeof(struct block),
               "magic must be the last field, without padding");

struct log_file {
    const char *name;
    char path[PATH_MAX];
    int fd;
    dev_t dev;
    ino_t ino;
};

/* Settings, see the README. */
static bool opt_debug = false;
static bool opt_trace = true;
static int64_t opt_expire_ms = 10000;

static pthread_mutex_t lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static struct block *oldest = NULL;
static struct block *newest = NULL;
static struct block *next_to_expire = NULL; /* oldest block not yet reported */
static size_t live_blocks = 0;
static size_t live_bytes = 0;

static struct log_file mem_log = {.name = "mem_info.log", .fd = -1};
static struct log_file handle_log = {.name = "handle_info.log", .fd = -1};

/* Set once the constructor is done. Earlier allocations are not recorded. */
static bool started = false;

/* Set while the tracker itself runs, so that its own allocations are ignored.
 * initial-exec avoids a malloc() on first access. */
static __thread bool in_tracker __attribute__((tls_model("initial-exec"))) = false;

static void *(*real_malloc)(size_t);
static void *(*real_calloc)(size_t, size_t);
static void *(*real_realloc)(void *, size_t);
static void *(*real_memalign)(size_t, size_t);
static size_t (*real_usable_size)(void *);
static void (*real_free)(void *);
static FILE *(*real_fopen)(const char *, const char *);
static FILE *(*real_fopen64)(const char *, const char *);
static int (*real_fclose)(FILE *);

/*
 * Bootstrap allocator: dlsym() may allocate while we are still looking up the
 * real functions, so those few requests are served from a static buffer.
 */

static char boot_buffer[64 * 1024] __attribute__((aligned(MIN_ALIGN)));
static size_t boot_used = 0;

static void *boot_alloc(size_t align, size_t size)
{
    if (align < MIN_ALIGN)
        align = MIN_ALIGN;
    uintptr_t start = (uintptr_t)boot_buffer + boot_used + sizeof(size_t);
    uintptr_t user = (start + align - 1) & ~(uintptr_t)(align - 1);
    size_t offset = user - (uintptr_t)boot_buffer;
    if (offset > sizeof(boot_buffer) || size > sizeof(boot_buffer) - offset) {
        errno = ENOMEM;
        return NULL;
    }
    ((size_t *)user)[-1] = size;
    boot_used = offset + size;
    return (void *)user;
}

static bool is_boot(const void *ptr)
{
    return (uintptr_t)ptr >= (uintptr_t)boot_buffer &&
           (uintptr_t)ptr < (uintptr_t)boot_buffer + sizeof(boot_buffer);
}

static size_t boot_size(const void *ptr)
{
    return ((const size_t *)ptr)[-1];
}

static void lookup(void *target, const char *name)
{
    void *symbol = dlsym(RTLD_NEXT, name);
    if (symbol == NULL) {
        static const char message[] = "memtrack: cannot find the real allocator\n";
        syscall(SYS_write, STDERR_FILENO, message, sizeof(message) - 1);
        abort();
    }
    memcpy(target, &symbol, sizeof(symbol));
}

/* Returns false if called recursively from dlsym(). The first call happens
 * during startup, before the program can have created threads. */
static bool resolve(void)
{
    static bool resolving = false;
    static bool resolved = false;

    if (resolved)
        return true;
    if (resolving)
        return false;
    resolving = true;
    lookup(&real_malloc, "malloc");
    lookup(&real_calloc, "calloc");
    lookup(&real_realloc, "realloc");
    lookup(&real_memalign, "memalign");
    lookup(&real_usable_size, "malloc_usable_size");
    lookup(&real_free, "free");
    lookup(&real_fopen, "fopen");
    lookup(&real_fopen64, "fopen64");
    lookup(&real_fclose, "fclose");
    resolved = true;
    return true;
}

/*
 * Logging. Raw system calls are used because write() is a cancellation point:
 * a thread cancelled there would never release `lock`.
 */

static void log_open(struct log_file *log, int extra_flags)
{
    struct stat st;
    int fd = syscall(SYS_openat, AT_FDCWD, log->path,
                     O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | extra_flags, 0644);
    log->fd = -1;
    if (fd < 0)
        return;

    /* Stay clear of the low descriptor numbers the program expects to get. */
    int high = fcntl(fd, F_DUPFD_CLOEXEC, LOG_FD_MIN);
    if (high >= 0) {
        syscall(SYS_close, fd);
        fd = high;
    }
    if (fstat(fd, &st) == 0) {
        log->fd = fd;
        log->dev = st.st_dev;
        log->ino = st.st_ino;
    }
}

static void log_start(struct log_file *log)
{
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) == NULL ||
        snprintf(log->path, sizeof(log->path), "%s/%s", cwd, log->name) >= (int)sizeof(log->path))
        snprintf(log->path, sizeof(log->path), "%s", log->name);

    log_open(log, O_TRUNC);
    if (log->fd < 0)
        fprintf(stderr, "memtrack: cannot write %s\n", log->path);
}

/* Call with `lock` held. */
static void log_write(struct log_file *log, const char *text, size_t length)
{
    struct stat st;
    if (log->fd < 0)
        return;

    /* The program may have closed our descriptor and got the same number for a
     * file of its own, which we must not write to. */
    if (fstat(log->fd, &st) != 0 || st.st_dev != log->dev || st.st_ino != log->ino) {
        log_open(log, 0);
        if (log->fd < 0)
            return;
    }
    while (length > 0) {
        long written = syscall(SYS_write, log->fd, text, length);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return;
        text += written;
        length -= written;
    }
}

/* For short lines only. Call with `lock` held. */
__attribute__((format(printf, 2, 3)))
static void log_line(struct log_file *log, const char *format, ...)
{
    char buffer[256];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    if (length >= (int)sizeof(buffer))
        length = sizeof(buffer) - 1;
    if (length > 0)
        log_write(log, buffer, length);
}

/*
 * Call stacks
 */

/* Stores the stack starting at `caller`, which hides the tracker's own frames. */
static int capture_stack(void **frames, void *caller)
{
    void *raw[MAX_FRAMES + 5];
    int count = backtrace(raw, MAX_FRAMES + 5);
    int first = 0;
    while (first < count && raw[first] != caller)
        first++;
    if (first == count)
        first = 0;

    count -= first;
    if (count > MAX_FRAMES)
        count = MAX_FRAMES;
    memcpy(frames, raw + first, count * sizeof(void *));
    return count;
}

/* Logs a title and a stack in one write, so that threads do not mix them up.
 * Call without `lock`, and with `in_tracker` set. */
static void log_stack(const char *title, void *const *frames, int nframes)
{
    char buffer[4096];
    size_t used = 0;
    char **names = nframes > 0 ? backtrace_symbols(frames, nframes) : NULL;

    int length = snprintf(buffer, sizeof(buffer), "%s\n", title);
    if (length > 0)
        used = length;
    if (nframes == 0)
        used += snprintf(buffer + used, sizeof(buffer) - used, "      (no call stack)\n");
    for (int i = 0; i < nframes; i++) {
        size_t room = sizeof(buffer) - used;
        if (names != NULL)
            length = snprintf(buffer + used, room, "      %s\n", names[i]);
        else
            length = snprintf(buffer + used, room, "      [%p]\n", frames[i]);
        if (length < 0 || (size_t)length >= room)
            break;
        used += length;
    }
    free(names);

    pthread_mutex_lock(&lock);
    log_write(&mem_log, buffer, used);
    pthread_mutex_unlock(&lock);
}

/*
 * Block list. Call these with `lock` held.
 */

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void list_add(struct block *block)
{
    block->created_ms = now_ms();
    block->next = NULL;
    block->prev = newest;
    if (newest != NULL)
        newest->next = block;
    else
        oldest = block;
    newest = block;
    if (next_to_expire == NULL)
        next_to_expire = block;
    live_blocks++;
    live_bytes += block->size;
}

static void list_remove(struct block *block)
{
    if (block->prev != NULL)
        block->prev->next = block->next;
    else
        oldest = block->next;
    if (block->next != NULL)
        block->next->prev = block->prev;
    else
        newest = block->prev;
    if (next_to_expire == block)
        next_to_expire = block->next;
    live_blocks--;
    live_bytes -= block->size;
}

static void log_debug(const char *action, size_t size)
{
    if (opt_debug)
        log_line(&mem_log, "  --%s node with size = %zu, Unfreed pointer: %zu, Used size = %zu\n\n",
                 action, size, live_blocks, live_bytes);
}

/*
 * Allocation
 */

static struct block *block_of(void *ptr)
{
    struct block *block = (struct block *)ptr - 1;
    return block->magic == BLOCK_MAGIC ? block : NULL;
}

/* Allocates header and user memory. The caller must have called resolve(). */
static struct block *block_new(size_t align, size_t size, bool zero)
{
    size_t offset = sizeof(struct block);
    if (align > MIN_ALIGN)
        offset = (offset + align - 1) & ~(align - 1);
    if (offset < sizeof(struct block) || size > PTRDIFF_MAX - offset) {
        errno = ENOMEM;
        return NULL;
    }

    char *base;
    if (align > MIN_ALIGN)
        base = real_memalign(align, offset + size);
    else if (zero)
        base = real_calloc(1, offset + size);
    else
        base = real_malloc(offset + size);
    if (base == NULL)
        return NULL;

    struct block *block = (struct block *)(base + offset) - 1;
    block->base = base;
    block->size = size;
    block->nframes = 0;
    block->tracked = false;
    block->magic = BLOCK_MAGIC;
    return block;
}

/* Records a new block and logs `call`, the text describing the request. */
static void *track(struct block *block, void *caller, const char *call)
{
    if (block == NULL)
        return NULL;
    void *user = block + 1;
    if (!started || in_tracker)
        return user;

    int saved_errno = errno;
    in_tracker = true;
    if (opt_trace)
        block->nframes = capture_stack(block->frames, caller);
    block->tracked = true;

    pthread_mutex_lock(&lock);
    list_add(block);
    log_line(&mem_log, "%s, return %p , used size = %zu\n", call, user, live_bytes);
    log_debug("insert", block->size);
    pthread_mutex_unlock(&lock);

    in_tracker = false;
    errno = saved_errno;
    return user;
}

static void *allocate_aligned(const char *name, size_t align, size_t size, void *caller)
{
    char call[96];
    if (!resolve())
        return boot_alloc(align, size);
    snprintf(call, sizeof(call), "%s (%zu, %zu)", name, align, size);
    return track(block_new(align, size, false), caller, call);
}

/* Reports each block that outlived LEAK_EXPIRE, once. */
static void report_expired(void)
{
    for (;;) {
        struct block copy;
        void *user = NULL;
        int64_t age = 0;

        pthread_mutex_lock(&lock);
        if (next_to_expire != NULL) {
            age = now_ms() - next_to_expire->created_ms;
            if (age >= opt_expire_ms) {
                copy = *next_to_expire;
                user = next_to_expire + 1;
                next_to_expire = next_to_expire->next;
            }
        }
        pthread_mutex_unlock(&lock);
        if (user == NULL)
            return;

        char title[160];
        snprintf(title, sizeof(title), "  -Detect Expire: %zu bytes at %p, allocated %lld ms ago",
                 copy.size, user, (long long)age);
        log_stack(title, copy.frames, copy.nframes);
    }
}

EXPORT void *malloc(size_t size)
{
    char call[64];
    if (!resolve())
        return boot_alloc(MIN_ALIGN, size);
    snprintf(call, sizeof(call), "malloc (%-8zu)", size);
    return track(block_new(MIN_ALIGN, size, false), CALLER, call);
}

EXPORT void *calloc(size_t count, size_t size)
{
    char call[96];
    size_t total;
    if (__builtin_mul_overflow(count, size, &total)) {
        errno = ENOMEM;
        return NULL;
    }
    if (!resolve())
        return boot_alloc(MIN_ALIGN, total); /* static memory, never reused: already zero */
    snprintf(call, sizeof(call), "calloc (%-2zu, %-4zu)", count, size);
    return track(block_new(MIN_ALIGN, total, true), CALLER, call);
}

EXPORT void free(void *ptr)
{
    if (ptr == NULL || is_boot(ptr) || !resolve())
        return;

    struct block *block = block_of(ptr);
    if (block == NULL) {
        real_free(ptr);
        return;
    }

    int saved_errno = errno;
    if (block->tracked) {
        pthread_mutex_lock(&lock);
        list_remove(block);
        log_line(&mem_log, "free (%p)\n", ptr);
        log_debug("remove", block->size);
        pthread_mutex_unlock(&lock);
    }
    block->magic = 0;
    real_free(block->base);

    if (started && opt_trace && !in_tracker) {
        in_tracker = true;
        report_expired();
        in_tracker = false;
    }
    errno = saved_errno;
}

static void *reallocate(void *ptr, size_t size, void *caller)
{
    char call[96];
    if (ptr == NULL) {
        if (!resolve())
            return boot_alloc(MIN_ALIGN, size);
        snprintf(call, sizeof(call), "realloc (%p, %zu)", ptr, size);
        return track(block_new(MIN_ALIGN, size, false), caller, call);
    }
    if (size == 0) {
        free(ptr);
        return NULL;
    }
    if (is_boot(ptr)) {
        void *copy = malloc(size);
        if (copy != NULL)
            memcpy(copy, ptr, size < boot_size(ptr) ? size : boot_size(ptr));
        return copy;
    }

    struct block *block = block_of(ptr);
    if (block == NULL)
        return real_realloc(ptr, size);

    size_t offset = (char *)ptr - (char *)block->base;
    if (size > PTRDIFF_MAX - offset) {
        errno = ENOMEM;
        return NULL;
    }

    if (!block->tracked) {
        char *base = real_realloc(block->base, offset + size);
        if (base == NULL)
            return NULL;
        block = (struct block *)(base + offset) - 1;
        block->base = base;
        block->size = size;
        return block + 1;
    }

    void *frames[MAX_FRAMES];
    int nframes = 0;
    int saved_errno = errno;
    bool outer = in_tracker;
    in_tracker = true;
    if (opt_trace)
        nframes = capture_stack(frames, caller);

    /* Keep the lock while the memory moves: once the old address is released,
     * another thread may receive it and must not log it before we do. */
    pthread_mutex_lock(&lock);
    list_remove(block);
    char *base = real_realloc(block->base, offset + size);
    if (base == NULL) {
        list_add(block);
        saved_errno = ENOMEM;
    } else {
        block = (struct block *)(base + offset) - 1;
        block->base = base;
        block->size = size;
        block->nframes = nframes;
        memcpy(block->frames, frames, nframes * sizeof(void *));
        list_add(block);
        log_line(&mem_log, "realloc (%p, %zu), return %p , used size = %zu\n",
                 ptr, size, (void *)(block + 1), live_bytes);
        log_debug("resize", size);
    }
    pthread_mutex_unlock(&lock);
    in_tracker = outer;
    errno = saved_errno;
    return base == NULL ? NULL : block + 1;
}

EXPORT void *realloc(void *ptr, size_t size)
{
    return reallocate(ptr, size, CALLER);
}

EXPORT void *reallocarray(void *ptr, size_t count, size_t size)
{
    size_t total;
    if (__builtin_mul_overflow(count, size, &total)) {
        errno = ENOMEM;
        return NULL;
    }
    return reallocate(ptr, total, CALLER);
}

static bool is_power_of_two(size_t value)
{
    return value != 0 && (value & (value - 1)) == 0;
}

EXPORT int posix_memalign(void **result, size_t align, size_t size)
{
    if (!is_power_of_two(align) || align % sizeof(void *) != 0)
        return EINVAL;
    int saved_errno = errno;
    void *ptr = allocate_aligned("posix_memalign", align, size, CALLER);
    errno = saved_errno;
    if (ptr == NULL)
        return ENOMEM;
    *result = ptr;
    return 0;
}

EXPORT void *aligned_alloc(size_t align, size_t size)
{
    if (!is_power_of_two(align)) {
        errno = EINVAL;
        return NULL;
    }
    return allocate_aligned("aligned_alloc", align, size, CALLER);
}

EXPORT void *memalign(size_t align, size_t size)
{
    size_t rounded = MIN_ALIGN;
    while (rounded < align) {
        if (rounded > SIZE_MAX / 2) {
            errno = EINVAL;
            return NULL;
        }
        rounded *= 2;
    }
    return allocate_aligned("memalign", rounded, size, CALLER);
}

EXPORT void *valloc(size_t size)
{
    return allocate_aligned("valloc", sysconf(_SC_PAGESIZE), size, CALLER);
}

EXPORT void *pvalloc(size_t size)
{
    size_t page = sysconf(_SC_PAGESIZE);
    if (size > SIZE_MAX - page) {
        errno = ENOMEM;
        return NULL;
    }
    return allocate_aligned("pvalloc", page, (size + page - 1) & ~(page - 1), CALLER);
}

EXPORT size_t malloc_usable_size(void *ptr)
{
    if (ptr == NULL)
        return 0;
    if (is_boot(ptr))
        return boot_size(ptr);
    struct block *block = block_of(ptr);
    if (block != NULL)
        return block->size;
    return resolve() ? real_usable_size(ptr) : 0;
}

/*
 * File handles
 */

static void log_handle(const char *text, int length, size_t capacity)
{
    if (length < 0)
        return;
    if ((size_t)length >= capacity)
        length = capacity - 1;
    pthread_mutex_lock(&lock);
    log_write(&handle_log, text, length);
    pthread_mutex_unlock(&lock);
}

static FILE *open_and_log(FILE *(*open_file)(const char *, const char *),
                          const char *path, const char *mode)
{
    FILE *file = open_file(path, mode);
    if (started && !in_tracker) {
        char text[PATH_MAX + 128];
        int saved_errno = errno;
        int length = snprintf(text, sizeof(text), "\nfopen(%.*s, %s)\n  return %p \n",
                              PATH_MAX, path, mode, (void *)file);
        log_handle(text, length, sizeof(text));
        errno = saved_errno;
    }
    return file;
}

EXPORT FILE *fopen(const char *path, const char *mode)
{
    resolve();
    return open_and_log(real_fopen, path, mode);
}

EXPORT FILE *fopen64(const char *path, const char *mode)
{
    resolve();
    return open_and_log(real_fopen64, path, mode);
}

EXPORT int fclose(FILE *file)
{
    /* glibc declares the argument nonnull, so a plain check may be optimized out. */
    FILE *volatile checked = file;
    resolve();
    if (checked == NULL) {
        errno = EINVAL;
        return EOF;
    }
    if (started && !in_tracker) {
        char link[64];
        char path[PATH_MAX];
        char text[PATH_MAX + 128];
        int saved_errno = errno;
        ssize_t length = -1;
        int fd = fileno(file);
        if (fd >= 0) {
            snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
            length = readlink(link, path, sizeof(path) - 1);
        }
        if (length >= 0)
            path[length] = '\0';
        else
            strcpy(path, "(unknown)");
        int size = snprintf(text, sizeof(text), "\nfclose(%p) \n  filepath = %s\n",
                            (void *)file, path);
        log_handle(text, size, sizeof(text));
        errno = saved_errno;
    }
    return real_fclose(file);
}

/*
 * Startup and exit
 */

static bool env_flag(const char *name, bool fallback)
{
    const char *value = getenv(name);
    if (value == NULL)
        return fallback;
    return value[0] != '\0' && strcmp(value, "0") != 0;
}

static void before_fork(void)
{
    pthread_mutex_lock(&lock);
}

static void after_fork_parent(void)
{
    pthread_mutex_unlock(&lock);
}

static void after_fork_child(void)
{
    /* The owner recorded in the mutex is the parent's thread. */
    pthread_mutex_t fresh = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
    lock = fresh;
}

__attribute__((constructor)) static void tracker_start(void)
{
    void *frame;
    resolve();
    in_tracker = true;

    opt_debug = env_flag("DEBUG", opt_debug);
    opt_trace = env_flag("INS_TRACE", opt_trace);
    const char *expire = getenv("LEAK_EXPIRE");
    if (expire != NULL) {
        char *end;
        long long value = strtoll(expire, &end, 10);
        if (end != expire && *end == '\0' && value >= 0)
            opt_expire_ms = value;
        else
            fprintf(stderr, "memtrack: ignoring invalid LEAK_EXPIRE=%s\n", expire);
    }

    log_start(&mem_log);
    log_start(&handle_log);
    long tid = syscall(SYS_gettid);
    log_line(&mem_log, "            Current thread's ID: %ld \n\n", tid);
    log_line(&handle_log, "            Current thread's ID: %ld \n\n", tid);

    /* The first call loads libgcc, better now than inside some malloc(). */
    backtrace(&frame, 1);
    pthread_atfork(before_fork, after_fork_parent, after_fork_child);

    in_tracker = false;
    started = true;
}

struct leak {
    void *user;
    size_t bytes;
    size_t blocks;
    int nframes;
    void *frames[MAX_FRAMES];
};

static int compare_stack(const void *a, const void *b)
{
    const struct leak *x = a, *y = b;
    if (x->nframes != y->nframes)
        return x->nframes < y->nframes ? -1 : 1;
    return memcmp(x->frames, y->frames, x->nframes * sizeof(void *));
}

static int compare_bytes(const void *a, const void *b)
{
    const struct leak *x = a, *y = b;
    return (x->bytes < y->bytes) - (x->bytes > y->bytes);
}

/* Lists the blocks that are still allocated, grouped by call stack. */
__attribute__((destructor)) static void tracker_exit(void)
{
    in_tracker = true;

    pthread_mutex_lock(&lock);
    size_t count = 0;
    struct leak *leaks = real_calloc(live_blocks + 1, sizeof(*leaks));
    for (struct block *b = oldest; leaks != NULL && b != NULL; b = b->next) {
        struct leak *leak = &leaks[count++];
        leak->user = b + 1;
        leak->bytes = b->size;
        leak->blocks = 1;
        leak->nframes = b->nframes;
        memcpy(leak->frames, b->frames, b->nframes * sizeof(void *));
    }
    log_line(&mem_log, "\n==== Exit report (pid %d): %zu bytes in %zu blocks not freed ====\n",
             (int)getpid(), live_bytes, live_blocks);
    pthread_mutex_unlock(&lock);

    if (count > 0) {
        size_t groups = 0;
        qsort(leaks, count, sizeof(*leaks), compare_stack);
        for (size_t i = 1; i < count; i++) {
            if (compare_stack(&leaks[groups], &leaks[i]) == 0) {
                leaks[groups].bytes += leaks[i].bytes;
                leaks[groups].blocks++;
            } else {
                leaks[++groups] = leaks[i];
            }
        }
        groups++;
        qsort(leaks, groups, sizeof(*leaks), compare_bytes);
        for (size_t i = 0; i < groups; i++) {
            char title[160];
            snprintf(title, sizeof(title), "  -Not freed: %zu bytes in %zu block(s), e.g. %p",
                     leaks[i].bytes, leaks[i].blocks, leaks[i].user);
            log_stack(title, leaks[i].frames, leaks[i].nframes);
        }
    }
    real_free(leaks);
    in_tracker = false;
}
