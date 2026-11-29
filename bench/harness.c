#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

extern uint32_t points(uint32_t requested);

static uint32_t parse_count(const char *arg) {
    char *end;
    errno = 0;
    uintmax_t n = strtoumax(arg, &end, 10);
    if (arg[0] < '0' || arg[0] > '9' || *end || errno || n > UINT32_MAX) {
        fprintf(stderr, "Invalid uint32 count '%s'\n", arg);
        exit(2);
    }
    return (uint32_t)n;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        perror("clock_gettime");
        exit(1);
    }
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s POINT_COUNT REPEATS\n", argv[0]);
        return 2;
    }
    uint32_t count = parse_count(argv[1]);
    uint32_t repeats = parse_count(argv[2]);
    uint32_t shorter = count ? count - 1 : 0;
    uint32_t warm_fold = points(count);
    uint64_t checksum = UINT64_C(14695981039346656037);
    uint64_t start = now_ns();
    for (uint32_t r = 0; r < repeats; ++r) {
        uint32_t result = points((r & 1) ? shorter : count);
        checksum = (checksum ^ result) * UINT64_C(1099511628211);
    }
    uint64_t elapsed = now_ns() - start;
    printf("%" PRIu32 " %016" PRIx64 " %" PRIu64 "\n", warm_fold, checksum, elapsed);
    return 0;
}
