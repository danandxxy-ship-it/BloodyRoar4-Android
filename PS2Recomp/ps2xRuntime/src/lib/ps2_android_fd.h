#pragma once
// "/proc/self/fd/<n>" -> n, -1 for any other path. The disc image on Android is an open descriptor, read with pread64.
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
static inline int ps2xAndroidFdOfPath(const char *path)
{
    static const char prefix[] = "/proc/self/fd/";
    if (!path || std::strncmp(path, prefix, sizeof(prefix) - 1) != 0)
        return -1;
    return std::atoi(path + sizeof(prefix) - 1);
}
