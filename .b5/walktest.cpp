// walktest [--taken] [--fresh] STEP...: a browser without a window whose user does what the words say, one after another, and what stands in the address line
// after each. Built by storetest.sh as a file of the engine's own library, so it also sees what no page and no program hears: which files the page's
// process may have read, and where the tab stands in its history. With --taken the pages may write their process's messages by hand (window.IPC).
// With --fresh no page is kept as it stood when the user leaves it: whoever comes back has it loaded again, by what the history says of it.
//   open=ADDRESS back forward reload go=N stop  what a user does
//   restore      the history that the page has is given to it again
//   anew         the same in a new window, as the next browser begins with it
//   crash        the page's process ends
//   tab=ADDRESS  open an independent window in the same pool and select it
//   hosts        count the pool's worker-only processes
//   forget       no page is kept any more as it stood
//   holds        the page's process goes on when the page is left, as it does when its site has a second window
//   js=SCRIPT    the user does something on the page
//   later=MS     nothing, for so long; also while a page is on its way
//   choose=PATH  the file that is given when the page asks for one, from now on
//   worker=ADDRESS  the network's process says that a service worker sends the page there      workers=  whether one runs in a local page's process
//   writes=BYTES the network's process writes no file longer than that from now on; without a number as long as it likes
//   runs         whether a service worker runs in the page's process
//   slow-start=MS  the network's next processes begin that long after somebody has asked for them; without a number at once
//   threads      mark the network process thread count, then check its growth on the next call
// With ! behind it (open!=ADDRESS) the next step does not wait until the page is at rest: loaded, and its title does not end with "...".
// A step that is a script lasts until the page's process has gone on from it: on the way it may wait for another process, and its title is told later.
// One line per step: "WALK number: title | address | place, - without one | which item of how many"; what happened meanwhile stands behind it, and
// what other titles there were. A browser that holds much more than it did before the step says so.
#include "config.h"

#include "APINavigation.h"
#include "APIPageConfiguration.h"
#include "AuxiliaryProcessMessages.h"
#include "EngineProgram.h"
#include "FrameInfoData.h"
#include "FrameTreeNodeData.h"
#include "NetworkProcessProxy.h"
#include "PageLoadState.h"
#include "WebBackForwardCache.h"
#include "WebBackForwardList.h"
#include "WebPageProxy.h"
#include "WebProcessPool.h"
#include "WebProcessProxy.h"
#include "WebsiteDataStore.h"
#include <WebKit/WKArray.h>
#include <WebKit/WKContext.h>
#include <WebKit/WKContextConfigurationPlayStation.h>
#include <WebKit/WKContextConfigurationRef.h>
#include <WebKit/WKErrorRef.h>
#include <WebKit/WKFramePolicyListener.h>
#include <WebKit/WKOpenPanelResultListener.h>
#include <WebKit/WKPage.h>
#include <WebKit/WKPageConfigurationRef.h>
#include <WebKit/WKPageNavigationClient.h>
#include <WebKit/WKPageStateClient.h>
#include <WebKit/WKPageUIClient.h>
#include <WebKit/WKPreferencesRef.h>
#include <WebKit/WKPreferencesRefPrivate.h>
#include <WebKit/WKRetainPtr.h>
#include <WebKit/WKRunLoop.h>
#include <WebKit/WKString.h>
#include <WebKit/WKURL.h>
#include <WebKit/WKView.h>
#include <WebKit/WKWebsiteDataStoreRef.h>
#include "WKAPICast.h"
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <malloc.h>
#include <optional>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <vector>
#include <wtf/FileSystem.h>
#include <wtf/MonotonicTime.h>
#include <wtf/RunLoop.h>
#include <wtf/text/MakeString.h>

namespace WebKit {
int WebProcessMain(int argc, char** argv);
int NetworkProcessMain(int argc, char** argv);
}

namespace {

constexpr auto isRest = 700_ms, mostForAStep = 15_s;
constexpr long mostWeight = 160;
// The launcher hands the network's process the words of its browser that begin like curl's.
constexpr const char* slowStart = "WEBKIT_CURL_SLOW_START";

struct Walk {
    std::vector<std::string> steps;
    size_t next { 0 };
    WKRetainPtr<WKPageConfigurationRef> configuration;
    WKRetainPtr<WKViewRef> view;
    WKPageRef page { nullptr };
    std::string chosen;
    WebKit::WebProcessProxy::ShutdownPreventingScopeCounter::Token held;
    // The first one, and those that pages have opened since the step `windows`. The steps are for walk.page.
    std::vector<WKPageRef> pages;
    std::vector<WKRetainPtr<WKViewRef>> opened;
    bool takesWindows { false };
    std::optional<WebCore::ProcessIdentifier> marked;
    bool asksMarked { false };
    bool asksWorkers { false };
    bool asksHosts { false };
    long networkPID { 0 };
    long initialThreads { 0 };
    // Since the step began.
    std::string happened;
    std::vector<std::string> said;
    std::string last;
    WTF::MonotonicTime began, changed;
    bool awaitsProcess { false };
    long weight { 0 };
    std::optional<WTF::MonotonicTime> heavySince;
};

Walk walk;

std::string text(const String& string)
{
    std::string result;
    auto utf8 = string.utf8();
    for (char c : byteCast<char>(utf8.span()))
        result += c == '\n' || c == '\r' ? '~' : c;
    return result;
}

WebKit::WebPageProxy& page()
{
    return *WebKit::toImpl(walk.page);
}

void happened(const std::string& what)
{
    walk.happened += " (" + what + ")";
}

void checkNetworkThreads()
{
    long pid = page().websiteDataStore().networkProcess().processID();
    auto path = "/proc/" + std::to_string(pid) + "/status";
    long count = 0;
    if (auto* file = fopen(path.c_str(), "r")) {
        char line[256];
        while (fgets(line, sizeof(line), file)) {
            if (sscanf(line, "Threads: %ld", &count) == 1)
                break;
        }
        fclose(file);
    }
    printf("NETWORK %ld threads %ld\n", pid, count);
    if (pid <= 0 || count <= 0)
        return happened("no network thread count");
    if (!walk.initialThreads) {
        walk.networkPID = pid;
        walk.initialThreads = count;
        return happened("network threads marked");
    }
    if (walk.networkPID != pid)
        return happened("another network process");
    if (count > walk.initialThreads + 8)
        return happened("network threads increased by " + std::to_string(count - walk.initialThreads));
    happened("network threads bounded");
}

void limitNetworkWrites(const std::string& most)
{
    pid_t pid = page().websiteDataStore().networkProcess().processID();
    struct rlimit limit;
    if (pid <= 0 || prlimit(pid, RLIMIT_FSIZE, nullptr, &limit))
        return happened("no limit for the network's process");
    limit.rlim_cur = most.empty() ? limit.rlim_max : std::stoul(most);
    if (prlimit(pid, RLIMIT_FSIZE, &limit, nullptr))
        return happened("no limit for the network's process");
    // A write beyond the limit has to fail there, not to end it.
    unsigned long long ignored = 0;
    if (auto* file = fopen(("/proc/" + std::to_string(pid) + "/status").c_str(), "r")) {
        char line[256];
        while (fgets(line, sizeof(line), file)) {
            if (sscanf(line, "SigIgn: %llx", &ignored) == 1)
                break;
        }
        fclose(file);
    }
    if (!(ignored >> (SIGXFSZ - 1) & 1))
        return happened("the network's process would end");
    happened(most.empty() ? "writes are free" : "writes are limited");
}

// Takes all the room that is left where this walk keeps its things, or gives it back. Only on a small disk of its own, never on the machine's.
void fillDisk(const std::string& what)
{
    std::string home = getenv("HOME"), ballast = home + "/ballast";
    if (what == "off")
        return happened(::unlink(ballast.c_str()) ? "nothing to give back" : "the disk has room");
    struct statvfs disk;
    if (statvfs(home.c_str(), &disk) || static_cast<uint64_t>(disk.f_blocks) * disk.f_frsize > 64 << 20)
        return happened("no small disk");
    int file = ::open(ballast.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (file < 0)
        return happened("the disk is not filled");
    static const std::string block(65536, 'b');
    bool isFull = false;
    for (size_t most = block.size(); most;) {
        if (::write(file, block.data(), most) > 0)
            continue;
        isFull = errno == ENOSPC;
        most = isFull ? most / 2 : 0;
    }
    ::close(file);
    happened(isFull ? "the disk is full" : "the disk is not filled");
}

// What this process holds, in MB, and no file stands behind.
long weight()
{
    long result = 0;
    char line[256];
    if (auto* file = fopen("/proc/self/status", "r")) {
        while (fgets(line, sizeof(line), file)) {
            if (sscanf(line, "RssAnon: %ld", &result) == 1)
                break;
        }
        fclose(file);
    }
    return result / 1024;
}

// The address is the one that a window shows.
std::string look()
{
    auto& state = page().pageLoadState();
    auto& list = page().backForwardList();
    auto place = page().legacyMainFrameProcess().localPlace().path();
    unsigned before = list.backListCountForAPI(), after = list.forwardListCountForAPI(), all = before + after + !!list.currentItem();
    return text(state.title()) + " | " + text(state.activeURL().string()) + " | " + (place.isNull() ? "-" : text(place)) + " | " + std::to_string(all - after) + "/" + std::to_string(all);
}

void takeStep();
void makeView();

void wait()
{
    auto now = WTF::MonotonicTime::now();
    auto seen = look();
    if (seen != walk.last) {
        walk.last = seen;
        walk.changed = now;
    }
    // What a page has sent lies in the queue for a moment, whatever becomes of it: only what stays counts, without what the allocator keeps for later.
    if (walk.weight >= 0 && weight() > walk.weight + mostWeight)
        malloc_trim(0);
    if (walk.weight < 0 || weight() <= walk.weight + mostWeight)
        walk.heavySince = { };
    else if (!walk.heavySince)
        walk.heavySince = now;
    else if (now - *walk.heavySince > 2_s) {
        happened("the browser holds " + std::to_string(weight() - walk.weight) + " MB more");
        walk.weight = -1;
    }
    auto& state = page().pageLoadState();
    bool goesOn = state.isLoading() || text(state.title()).ends_with("...");
    if ((goesOn || walk.awaitsProcess || now - walk.changed < isRest) && now - walk.began < mostForAStep) {
        RunLoop::mainSingleton().dispatchAfter(50_ms, [] { wait(); });
        return;
    }
    if (std::exchange(walk.awaitsProcess, false))
        happened("its process does not answer");
    if (std::exchange(walk.asksMarked, false))
        happened(walk.marked == page().legacyMainFrameProcess().coreProcessIdentifier() ? "the process of before" : "another process");
    if (std::exchange(walk.asksHosts, false)) {
        unsigned count = 0;
        for (Ref process : page().configuration().processPool().processes())
            count += process->isForWorkers();
        happened("worker hosts " + std::to_string(count));
    }
    if (std::exchange(walk.asksWorkers, false)) {
        unsigned count = 0;
        for (Ref process : page().configuration().processPool().processes()) {
            count += process->localPlace().isGiven() && process->isRunningServiceWorkers();
            printf("PROCESS %llu:%s%s of %zu pages, site %s\n", static_cast<unsigned long long>(process->coreProcessIdentifier().toUInt64()), process->localPlace().isGiven() ? " local" : "",
                process->isRunningServiceWorkers() ? " runs workers" : "", static_cast<size_t>(process->pageCount()), process->site() ? process->site()->toString().utf8().data() : "none");
        }
        happened(count ? "one runs in a local page's process" : "none runs in a local page's process");
    }
    for (auto& title : walk.said) {
        if (title != text(state.title()))
            happened("said " + title);
    }
    printf("WALK %zu: %s%s%s\n", walk.next, seen.c_str(), goesOn ? " (goes on)" : "", walk.happened.c_str());
    takeStep();
}

void open(const std::string& address)
{
    auto url = adoptWK(WKURLCreateWithUTF8CString(address.c_str()));
    if (address.starts_with("file:"))
        WKPageLoadFile(walk.page, url.get(), nullptr);
    else
        WKPageLoadURL(walk.page, url.get());
}

void sendByWorker(const std::string& address)
{
    page().getAllFrames([url = URL { String::fromUTF8(address.c_str()) }](auto&& tree) {
        if (!tree || !tree->info.documentID)
            return happened("no document");
        page().websiteDataStore().networkProcess().navigateServiceWorkerClient(tree->info.frameID, *tree->info.documentID, url, [](auto page, auto) {
            happened(page ? "the worker sent it there" : "the worker was refused");
        });
    });
}

void takeStep()
{
    if (walk.next == walk.steps.size()) {
        printf("WALK END\n");
        return WKRunLoopStopMain();
    }
    auto step = walk.steps[walk.next++];
    auto cut = step.find('=');
    auto word = step.substr(0, cut), what = cut == std::string::npos ? std::string() : step.substr(cut + 1);
    bool waits = !word.ends_with('!');
    if (!waits)
        word.pop_back();
    walk.happened.clear();
    walk.said.clear();
    walk.last.clear();
    walk.began = WTF::MonotonicTime::now();
    walk.weight = weight();
    walk.heavySince = { };
    walk.awaitsProcess = false;

    if (word == "open")
        open(what);
    else if (word == "back")
        WKPageGoBack(walk.page);
    else if (word == "forward")
        WKPageGoForward(walk.page);
    else if (word == "reload")
        WKPageReload(walk.page);
    else if (word == "stop")
        WKPageStopLoading(walk.page);
    else if (word == "go") {
        if (RefPtr item = page().backForwardList().itemAtDeltaFromCurrentIndex(atoi(what.c_str())))
            page().goToBackForwardItem(*item);
        else
            happened("nothing there");
    } else if (word == "restore")
        WKPageRestoreFromSessionState(walk.page, adoptWK(WKPageCopySessionState(walk.page, nullptr, nullptr)).get());
    else if (word == "anew") {
        auto session = adoptWK(WKPageCopySessionState(walk.page, nullptr, nullptr));
        WKPageClose(walk.page);
        makeView();
        WKPageRestoreFromSessionState(walk.page, session.get());
    } else if (word == "crash")
        page().legacyMainFrameProcess().requestTermination(WebKit::ProcessTerminationReason::Crash);
    else if (word == "holds")
        walk.held = page().legacyMainFrameProcess().shutdownPreventingScope();
    else if (word == "forget")
        page().configuration().processPool().backForwardCache().clear();
    else if (word == "later") {
        RunLoop::mainSingleton().dispatchAfter(Seconds::fromMilliseconds(atoi(what.c_str())), [waits] {
            walk.began = WTF::MonotonicTime::now();
            waits ? wait() : takeStep();
        });
        return;
    } else if (word == "js") {
        walk.awaitsProcess = waits;
        WKPageEvaluateJavaScriptInMainFrame(walk.page, adoptWK(WKStringCreateWithUTF8CString(what.c_str())).get(), reinterpret_cast<void*>(walk.next), [](WKTypeRef, WKErrorRef error, void* context) {
            if (error)
                happened("the script threw");
            auto step = reinterpret_cast<size_t>(context);
            if (step != walk.next || !walk.awaitsProcess)
                return;
            // What the script has set is told in a turn of its own. This one comes behind it, or at once when the process has ended.
            page().legacyMainFrameProcess().sendWithAsyncReply(Messages::AuxiliaryProcess::MainThreadPing(), [step] {
                if (step != walk.next)
                    return;
                walk.awaitsProcess = false;
                walk.changed = WTF::MonotonicTime::now();
            });
        });
    } else if (word == "choose")
        walk.chosen = what;
    else if (word == "threads")
        checkNetworkThreads();
    else if (word == "writes")
        limitNetworkWrites(what);
    else if (word == "fill")
        fillDisk(what);
    else if (word == "slow-start")
        what.empty() ? unsetenv(slowStart) : setenv(slowStart, what.c_str(), 1);
    else if (word == "runs")
        happened(page().legacyMainFrameProcess().isRunningServiceWorkers() ? "runs a worker" : "runs no worker");
    else if (word == "hosts")
        walk.asksHosts = true;
    else if (word == "tab") {
        if (walk.pages.empty())
            walk.pages.push_back(walk.page);
        walk.opened.push_back(WTF::move(walk.view));
        makeView();
        walk.pages.push_back(walk.page);
        open(what);
    } else if (word == "windows") {
        walk.takesWindows = true;
        walk.pages = { walk.page };
    } else if (word == "window") {
        if (size_t number = atoi(what.c_str()); number < walk.pages.size())
            walk.page = walk.pages[number];
        else
            happened("no such window");
    } else if (word == "mark")
        walk.marked = page().legacyMainFrameProcess().coreProcessIdentifier();
    else if (word == "marked")
        walk.asksMarked = true;
    else if (word == "workers")
        walk.asksWorkers = true;
    else if (word == "network")
        page().websiteDataStore().terminateNetworkProcess(); // the next one knows only what it is told
    else if (word == "worker")
        sendByWorker(what);
    else if (word == "granted")
        happened(page().legacyMainFrameProcess().hasGoneTo(URL { String::fromUTF8(what.c_str()) }) ? "granted" : "not granted");
    else {
        printf("WALK %s: no such step\n", step.c_str());
        return WKRunLoopStopMain();
    }
    waits ? wait() : takeStep();
}

void failed(WKPageRef, WKNavigationRef, WKErrorRef error, WKTypeRef, const void*)
{
    happened("did not load, " + std::to_string(WKErrorGetErrorCode(error)));
}

void makeView()
{
    walk.view = adoptWK(WKViewCreate(walk.configuration.get()));
    WKViewSetSize(walk.view.get(), WKSizeMake(320, 240));
    walk.page = WKViewGetPage(walk.view.get());

    WKPageNavigationClientV1 navigationClient { };
    navigationClient.base.version = 1;
    navigationClient.decidePolicyForNavigationAction = [](WKPageRef, WKNavigationActionRef, WKFramePolicyListenerRef listener, WKTypeRef, const void*) {
        WKFramePolicyListenerUse(listener);
    };
    navigationClient.didFailProvisionalNavigation = failed;
    navigationClient.didFailNavigation = failed;
    navigationClient.webProcessDidTerminate = [](WKPageRef, WKProcessTerminationReason, const void*) {
        happened("the page's process ended");
    };
    WKPageSetPageNavigationClient(walk.page, &navigationClient.base);
    WKPageUIClientV6 userClient { };
    userClient.base.version = 6;
    userClient.createNewPage = [](WKPageRef, WKPageConfigurationRef configuration, WKNavigationActionRef, WKWindowFeaturesRef, const void*) -> WKPageRef {
        if (!walk.takesWindows)
            return nullptr;
        walk.opened.push_back(adoptWK(WKViewCreate(configuration)));
        WKViewSetSize(walk.opened.back().get(), WKSizeMake(320, 240));
        auto page = WKViewGetPage(walk.opened.back().get());
        walk.pages.push_back(page);
        WKRetain(page);
        return page;
    };
    userClient.runOpenPanel = [](WKPageRef, WKFrameRef, WKOpenPanelParametersRef, WKOpenPanelResultListenerRef listener, const void*) {
        // The process that reads it for the page has no name of the user's files. So it gets a copy, in the one directory that it shares with the browser.
        static constexpr const char* name = "/chosen.txt";
        if (!FileSystem::copyFile(makeString(WebKit::temporaryDirectory(), String::fromUTF8(name)), String::fromUTF8(walk.chosen.c_str())))
            happened("no copy of what was chosen");
        auto url = adoptWK(WKURLCreateWithUTF8CString((std::string("file:///tmp") + name).c_str()));
        WKTypeRef urls[] = { url.get() };
        WKOpenPanelResultListenerChooseFiles(listener, adoptWK(WKArrayCreate(urls, 1)).get(), adoptWK(WKArrayCreate(nullptr, 0)).get());
    };
    WKPageSetPageUIClient(walk.page, &userClient.base);

    WKPageStateClientV0 stateClient { };
    stateClient.didChangeTitle = [](const void*) {
        auto title = text(page().pageLoadState().title());
        if (!title.empty() && !title.ends_with("...") && (walk.said.empty() || walk.said.back() != title))
            walk.said.push_back(title);
    };
    WKPageSetPageStateClient(walk.page, &stateClient.base);
}

} // namespace

int main(int argc, char** argv)
{
    if (!strcmp(argv[0], "WebKitWebProcess"))
        return WebKit::WebProcessMain(argc, argv);
    if (!strcmp(argv[0], "WebKitNetworkProcess")) {
        auto slow = std::string(slowStart) + '=';
        for (int i = 1; i < argc; ++i) {
            if (std::string_view(argv[i]).starts_with(slow))
                WTF::sleep(Seconds::fromMilliseconds(atoi(argv[i] + slow.size())));
        }
        return WebKit::NetworkProcessMain(argc, argv);
    }

    setvbuf(stdout, nullptr, _IOLBF, 0);
    // For the step `writes`: the processes that are started from here have it from here.
    signal(SIGXFSZ, SIG_IGN);
    bool isTaken = false, isFresh = false, isStored = false;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--taken"))
            isTaken = true;
        else if (!strcmp(argv[i], "--fresh"))
            isFresh = true;
        else if (!strcmp(argv[i], "--stored"))
            isStored = true;
        else
            walk.steps.push_back(argv[i]);
    }

    WKRunLoopInitializeMain();
    if (!isStored)
        WebKit::keepNothing();
    auto contextConfiguration = adoptWK(WKContextConfigurationCreate());
    WKContextConfigurationSetWebProcessPath(contextConfiguration.get(), adoptWK(WKStringCreateWithUTF8CString(argv[0])).get());
    auto context = adoptWK(WKContextCreateWithConfiguration(contextConfiguration.get()));
    WKRetainPtr<WKWebsiteDataStoreRef> store = isStored ? WKRetainPtr { WKWebsiteDataStoreGetDefaultDataStore() } : adoptWK(WKWebsiteDataStoreCreateNonPersistentDataStore());
    auto preferences = adoptWK(WKPreferencesCreate());
    WKPreferencesSetBoolValueForKeyForTesting(preferences.get(), isTaken, adoptWK(WKStringCreateWithUTF8CString("IPCTestingAPIEnabled")).get());
    WKPreferencesSetPageCacheEnabled(preferences.get(), !isFresh);
    auto pageConfiguration = adoptWK(WKPageConfigurationCreate());
    WKPageConfigurationSetContext(pageConfiguration.get(), context.get());
    WKPageConfigurationSetWebsiteDataStore(pageConfiguration.get(), store.get());
    WKPageConfigurationSetPreferences(pageConfiguration.get(), preferences.get());
    walk.configuration = WTF::move(pageConfiguration);
    makeView();

    RunLoop::mainSingleton().dispatch([] { takeStep(); });
    WKRunLoopRunMain();
    for (auto page : walk.pages) {
        if (page != walk.page)
            WKPageClose(page);
    }
    WKPageClose(walk.page);
    WebKit::endEngine();
    return 0;
}
