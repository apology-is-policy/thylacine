// Use the engine's helper entry point and run loop without opening an IPC channel.
#include "config.h"
#include "AuxiliaryProcessMain.h"
#include "NetworkProcess.h"
#include <cstdio>
#include <cstdlib>

namespace {

class Helper final : public WebKit::AuxiliaryProcessMainBase<WebKit::NetworkProcess, false> {
    void initializeAuxiliaryProcess(WebKit::AuxiliaryProcessInitializationParameters&&) override
    {
        WTF::RunLoop::mainSingleton().dispatch([this] {
            m_ran = true;
            WTF::RunLoop::mainSingleton().stop();
        });
    }

    void platformFinalize() override
    {
        if (m_ran) {
            std::puts("finalized");
            std::fflush(stdout);
        }
    }

    bool m_ran { false };
};

} // namespace

int main(int argc, char** argv)
{
    if (std::atexit([] { std::puts("exit handler"); }))
        return 2;
    return WebKit::AuxiliaryProcessMain<Helper>(argc, argv);
}
