// Shared by the tests in this folder.
#pragma once
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static int failures;

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

static inline uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static inline int entries(char const *path) {
    int count = 0;
    DIR *dir = opendir(path);
    if (!dir) return -1;
    while (readdir(dir)) count++;
    closedir(dir);
    return count;
}

static inline int open_fds(void) {
    return entries("/proc/self/fd");
}

// GPU memory held through this process's DRM file descriptors, or 0 if the driver does not report it.
static inline uint64_t gpu_kib(void) {
    uint64_t total = 0;
    DIR *dir = opendir("/proc/self/fdinfo");
    if (!dir) return 0;
    for (struct dirent *entry; (entry = readdir(dir));) {
        char path[300], line[256];
        snprintf(path, sizeof path, "/proc/self/fdinfo/%s", entry->d_name);
        FILE *file = fopen(path, "r");
        if (!file) continue;
        while (fgets(line, sizeof line, file)) {
            unsigned long long value;
            char unit[8] = "";
            if (sscanf(line, "drm-total-%*[^:]: %llu %7s", &value, unit) < 1) continue;
            total += strcmp(unit, "MiB") == 0 ? value * 1024 : strcmp(unit, "KiB") == 0 ? value : value / 1024;
        }
        fclose(file);
    }
    closedir(dir);
    return total;
}
