// boosty [--private] [--] [ADDRESS...]: the browser. Without an address it opens an empty page.
#include "config.h"
#include "Window.h"

#include <WebKit/WKContext.h>
#include <WebKit/WKContextConfigurationPlayStation.h>
#include <WebKit/WKContextConfigurationRef.h>
#include <WebKit/WKPageConfigurationRef.h>
#include <WebKit/WKPreferencesRef.h>
#include <WebKit/WKRunLoop.h>
#include <WebKit/WKString.h>
#include <WebKit/WKWebsiteDataStoreRef.h>
#include <optional>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace WebKit {
int WebProcessMain(int argc, char** argv);
int NetworkProcessMain(int argc, char** argv);
void keepNothing();
void endEngine();
}

// WebKit's Tools/PagePaint/pagepaint.cpp.
int pagePaintMain(int argc, char** argv);

int main(int argc, char** argv)
{
    // The page's and the network's process are this program too: the launcher names the role.
    if (!strcmp(argv[0], "WebKitWebProcess"))
        return WebKit::WebProcessMain(argc, argv);
    if (!strcmp(argv[0], "WebKitNetworkProcess"))
        return WebKit::NetworkProcessMain(argc, argv);

    // Under the name of the program that paints a page without a window it is that one, and what the tests try is the engine that the browser has.
    const char* program = argv[0];
    auto* slash = strrchr(program, '/');
    if (!strcmp(slash ? slash + 1 : program, "pagepaint"))
        return pagePaintMain(argc, argv);

    bool isPrivate = false;
    int first = 1;
    for (; first < argc && argv[first][0] == '-'; ++first) {
        if (!strcmp(argv[first], "--")) {
            ++first;
            break;
        }
        if (strcmp(argv[first], "--private")) {
            fprintf(stderr, "usage: boosty [--private] [--] [ADDRESS...]\n");
            return 2;
        }
        isPrivate = true;
    }

    WKRunLoopInitializeMain();
    if (isPrivate)
        WebKit::keepNothing();
    auto contextConfiguration = adoptWK(WKContextConfigurationCreate());
    // The page and network processes run this same program. A bare name needs the installed path.
    auto* engineProgram = slash ? program : "/webkit/boosty";
    WKContextConfigurationSetWebProcessPath(contextConfiguration.get(), adoptWK(WKStringCreateWithUTF8CString(engineProgram)).get());
    auto context = adoptWK(WKContextCreateWithConfiguration(contextConfiguration.get()));

    // The default store makes its directories as soon as it is asked for.
    WKRetainPtr<WKWebsiteDataStoreRef> store;
    if (isPrivate)
        store = adoptWK(WKWebsiteDataStoreCreateNonPersistentDataStore());
    else
        store = WKWebsiteDataStoreGetDefaultDataStore();
    auto preferences = adoptWK(WKPreferencesCreate());
    // A page opens another one when its user clicked, and not by itself.
    WKPreferencesSetJavaScriptCanOpenWindowsAutomatically(preferences.get(), false);

    auto configuration = adoptWK(WKPageConfigurationCreate());
    WKPageConfigurationSetContext(configuration.get(), context.get());
    WKPageConfigurationSetWebsiteDataStore(configuration.get(), store.get());
    WKPageConfigurationSetPreferences(configuration.get(), preferences.get());

    auto* palette = getenv("HALCYON_PALETTE");
    int result = 1;
    {
        std::optional<Boosty::Window> window;
        window.emplace(configuration.get(), Boosty::Colors::from(palette ? palette : ""));
        for (int i = first; i < argc; ++i)
            window->openTabForWords(String::fromUTF8(argv[i]));
        if (window->open()) {
            WKRunLoopRunMain();
            result = 0;
        }
    }
    WebKit::endEngine();
    return result;
}
