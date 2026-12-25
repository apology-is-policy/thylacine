#include "config.h"
#include <gtest/gtest.h>
#include <signal.h>
#include <sys/prctl.h>
#include <wtf/MainThread.h>
#include <wtf/RunLoop.h>
#include <wtf/Threading.h>
int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);
    prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY); // a debugger may attach
    testing::InitGoogleTest(&argc, argv);
    WTF::initializeMainThread();
    return RUN_ALL_TESTS();
}
