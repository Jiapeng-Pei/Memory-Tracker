// A small program with two leaks, for `make demo`.
#include <cstdio>
#include <cstdlib>
#include <unistd.h>

void forget_malloc() {
    void *leaked = malloc(40);
    (void)leaked;
}

void forget_new() {
    int *leaked = new int[25];
    leaked[0] = 1;
}

int main() {
    forget_malloc();
    forget_new();

    int *numbers = static_cast<int *>(calloc(5, sizeof(int)));
    numbers = static_cast<int *>(realloc(numbers, 10 * sizeof(int)));

    if (FILE *file = fopen("/etc/hostname", "r"))
        fclose(file);

    sleep(2);
    free(numbers);  // expired blocks are reported when something is freed
    return 0;
}
