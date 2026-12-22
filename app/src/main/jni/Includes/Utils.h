#ifndef UTILS
#define UTILS

#include <jni.h>
#include <unistd.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdio.h>
#include <string>
#include "Logger.h"
#include "KittyMemory/KittyMemory.h"

typedef uintptr_t DWORD;

inline bool libLoaded = false;

inline DWORD findLibrary(const char *library) {
    // KittyMemory::getAbsoluteAddress() knows how to skip read-only decoy
    // mappings of the same file and returns the real load bias.
    return (DWORD) KittyMemory::getAbsoluteAddress(library, 0);
}

inline DWORD getAbsoluteAddress(const char *libraryName, DWORD relativeAddr) {
    DWORD base = findLibrary(libraryName);
    if (base == 0)
        return 0;
    return base + relativeAddr;
}

inline jboolean isGameLibLoaded(JNIEnv *env, jobject thiz) {
    (void)env;
    (void)thiz;
    return libLoaded ? JNI_TRUE : JNI_FALSE;
}

inline bool isLibraryLoaded(const char *libraryName) {
    if (libraryName == nullptr || libraryName[0] == '\0')
        return false;

    const size_t targetLen = strlen(libraryName);
    FILE *fp = fopen("/proc/self/maps", "rt");
    if (fp == NULL)
        return false;

    bool found = false;
    char *line = nullptr;
    size_t cap = 0;
    while (getline(&line, &cap, fp) >= 0) {
        char perms[8] = {0};
        int pathStart = 0;
        if (sscanf(line, "%*s %7s %*s %*s %*s %n", perms, &pathStart) < 1 || pathStart <= 0)
            continue;
        if (strchr(perms, 'x') == NULL)
            continue;

        char *path = line + pathStart;
        size_t pathLen = strlen(path);
        while (pathLen > 0 && (path[pathLen - 1] == '\n' || path[pathLen - 1] == '\r')) {
            path[--pathLen] = '\0';
        }
        if (pathLen == 0)
            continue;

        // Match either full path or basename exactly to avoid substring false positives.
        const char *slash = strrchr(path, '/');
        const char *base = (slash != NULL) ? (slash + 1) : path;
        size_t baseLen = strlen(base);
        if ((baseLen == targetLen && strcmp(base, libraryName) == 0) ||
            strcmp(path, libraryName) == 0) {
            libLoaded = true;
            found = true;
            break;
        }
    }
    free(line);
    fclose(fp);
    return found;
}

inline uintptr_t string2Offset(const char *c) {
    int base = 16;
    // See if this function catches all possibilities.
    // If it doesn't, the function would have to be amended
    // whenever you add a combination of architecture and
    // compiler that is not yet addressed.
    static_assert(sizeof(uintptr_t) == sizeof(unsigned long)
                  || sizeof(uintptr_t) == sizeof(unsigned long long),
                  "Please add string to handle conversion for this architecture.");

    // Now choose the correct function ...
    if (sizeof(uintptr_t) == sizeof(unsigned long)) {
        return strtoul(c, nullptr, base);
    }

    // All other options exhausted, sizeof(uintptr_t) == sizeof(unsigned long long))
    return strtoull(c, nullptr, base);
}

namespace ToastLength {
    inline const int LENGTH_LONG = 1;
    inline const int LENGTH_SHORT = 0;
}

#endif