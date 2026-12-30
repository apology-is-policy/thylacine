// late: the engine's program with a late start: every process of the browser comes through here. The second network process of one browser begins LATE ms after it was asked for.
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
int main(int argc, char** argv)
{
    (void)argc;
    if (!strcmp(argv[0], "WebKitNetworkProcess")) {
        char mark[64];
        snprintf(mark, sizeof mark, "/tmp/late-%d", getppid());
        int first = open(mark, O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (first < 0)
            usleep(LATE * 1000);
        else
            close(first);
    }
    execv(REAL, argv);
    perror(REAL);
    return 127;
}
