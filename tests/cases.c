/* Programs to run under the tracker, selected by name. See run_tests.sh. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(condition)                                                   \
    do {                                                                   \
        if (!(condition)) {                                                \
            fprintf(stderr, "cases.c:%d: %s\n", __LINE__, #condition);     \
            exit(1);                                                       \
        }                                                                  \
    } while (0)

static int aligned_to(const void *ptr, size_t align)
{
    return (uintptr_t)ptr % align == 0;
}

static void alignment(void)
{
    for (size_t size = 1; size < 200; size += 7) {
        void *a = malloc(size);
        void *b = calloc(1, size);
        CHECK(aligned_to(a, 16) && aligned_to(b, 16));
        a = realloc(a, size * 3);
        CHECK(aligned_to(a, 16));
        free(a);
        free(b);
    }
}

static void realloc_moves(void)
{
    void *first = malloc(16);
    void *barrier = malloc(16);
    char *moved = malloc(16);
    void *after = malloc(16);
    strcpy(moved, "keep me");
    free(after);
    void *pin = malloc(16);
    moved = realloc(moved, 1 << 20);
    CHECK(strcmp(moved, "keep me") == 0);
    free(pin);

    char *newest = malloc(16);
    newest = realloc(newest, 1 << 21);
    free(barrier);
    free(malloc(16));
    free(newest);
    free(moved);
    free(first);
}

static void realloc_zero(void)
{
    CHECK(realloc(malloc(16), 0) == NULL);
}

static void aligned_functions(void)
{
    for (size_t align = 8; align <= 8192; align *= 2) {
        void *a = NULL;
        CHECK(posix_memalign(&a, align, 100) == 0);
        void *b = aligned_alloc(align, align);
        void *c = memalign(align, 10);
        CHECK(aligned_to(a, align) && aligned_to(b, align) && aligned_to(c, align));
        memset(a, 7, 100);
        a = realloc(a, 100000);
        CHECK(((char *)a)[99] == 7);
        CHECK(malloc_usable_size(a) >= 100000);
        free(a);
        free(b);
        free(c);
    }
    void *unused;
    CHECK(posix_memalign(&unused, 24, 8) == EINVAL);
}

static void overflow(void)
{
    volatile size_t count = SIZE_MAX / 4 + 2; /* times 4 wraps around to 4 */
    errno = 0;
    CHECK(calloc(count, 4) == NULL && errno == ENOMEM);
    CHECK(reallocarray(NULL, count, 4) == NULL);
    volatile size_t huge = SIZE_MAX - 8;
    CHECK(malloc(huge) == NULL);
}

static void *churn(void *unused)
{
    void *slots[16] = {0};
    for (int i = 0; i < 4000; i++) {
        int slot = i % 16;
        slots[slot] = realloc(slots[slot], 16 + i % 500);
        if (i % 3 == 0) {
            free(slots[slot]);
            slots[slot] = calloc(3, 9);
        }
    }
    for (int i = 0; i < 16; i++)
        free(slots[i]);
    return unused;
}

static void threads(void)
{
    pthread_t workers[4];
    for (int i = 0; i < 4; i++)
        CHECK(pthread_create(&workers[i], NULL, churn, NULL) == 0);
    /* Forking while other threads hold the tracker's lock must not hang. */
    for (int i = 0; i < 20; i++) {
        pid_t child = fork();
        if (child == 0) {
            free(malloc(8));
            _exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && status == 0);
    }
    for (int i = 0; i < 4; i++)
        pthread_join(workers[i], NULL);
}

void leak_here(void)
{
    for (int i = 0; i < 3; i++)
        CHECK(malloc(1234) != NULL);
}

static void expire(void)
{
    leak_here();
    usleep(300 * 1000);
    free(malloc(1));
    free(malloc(1));
}

static void files(void)
{
    char path[180];
    memset(path, 'x', sizeof(path));
    path[sizeof(path) - 1] = '\0';
    FILE *file = fopen(path, "w");
    CHECK(file != NULL && fclose(file) == 0);
    file = fmemopen(NULL, 16, "w");
    CHECK(file != NULL && fclose(file) == 0);
    FILE *volatile none = NULL;
    CHECK(fclose(none) == EOF);
}

static void closed_descriptors(void)
{
    for (int fd = 3; fd < 1024; fd++)
        close(fd);
    for (int i = 0; i < 1000; i++)
        CHECK(open("mine.txt", O_RDWR | O_CREAT, 0644) >= 0);
    free(malloc(777));
}

static const struct {
    const char *name;
    void (*run)(void);
} cases[] = {
    {"alignment", alignment},
    {"realloc_moves", realloc_moves},
    {"realloc_zero", realloc_zero},
    {"aligned_functions", aligned_functions},
    {"overflow", overflow},
    {"threads", threads},
    {"leak", leak_here},
    {"expire", expire},
    {"files", files},
    {"closed_descriptors", closed_descriptors},
};

int main(int argc, char **argv)
{
    for (size_t i = 0; argc == 2 && i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (strcmp(argv[1], cases[i].name) == 0) {
            cases[i].run();
            return 0;
        }
    }
    fprintf(stderr, "usage: cases NAME\n");
    return 2;
}
