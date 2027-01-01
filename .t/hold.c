// Loaded before all else into the browser's processes (by /etc/ld.so.preload: its helpers are born with an empty environment): whoever leaves by exit() rests here for 300 ms, after every cleanup that was registered later (OpenSSL's among them).
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static char line[300];
static void hold(void)
{
    dprintf(2, "HELD %d %s\n", (int)getpid(), line);
    struct timespec t = { 0, 300 * 1000 * 1000 }; nanosleep(&t, 0);
    dprintf(2, "HELD %d let go\n", (int)getpid());
}
__attribute__((constructor)) static void begin(void)
{
    char path[4096]; ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1);
    if (n <= 0) return;
    path[n] = 0; const char* base = strrchr(path, '/');
    if (!base || strcmp(base, "/boosty")) return;
    int fd = open("/proc/self/cmdline", O_RDONLY); n = read(fd, line, sizeof line - 1); close(fd);
    for (ssize_t i = 0; i < n; ++i) if (!line[i]) line[i] = ' ';
    atexit(hold);
}
