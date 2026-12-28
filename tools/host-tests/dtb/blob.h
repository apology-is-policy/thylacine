// What the two host programs over lib/dtb.c share: a blob in a room of its own, and
// the end of a command. Behind the room lies what a step outside it runs into: the
// address sanitizer's red zone, or without it a page that is not mapped.
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__SANITIZE_ADDRESS__)
#define SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SANITIZED 1
#endif
#endif

// The end of a command. Its blobs are never freed, which a leak checker at exit()
// would take for its own answer.
static _Noreturn void quit(int status) {
    fflush(NULL);
    _exit(status);
}

static unsigned char *room(size_t len) {
#ifdef SANITIZED
    return malloc(len);
#else
    size_t page = (size_t)sysconf(_SC_PAGESIZE), whole = (len + page - 1) / page * page;
    unsigned char *p = mmap(NULL, whole + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED || mprotect(p + whole, page, PROT_NONE) != 0) return NULL;
    return p + ((whole - len) & ~(size_t)7);     // a blob is aligned to eight
#endif
}

static unsigned char *load(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f || fseek(f, 0, SEEK_END) != 0) quit(2);
    *len = (size_t)ftell(f);
    rewind(f);
    unsigned char *p = room(*len);
    if (!p || fread(p, 1, *len, f) != *len) quit(2);
    fclose(f);
    return p;
}
