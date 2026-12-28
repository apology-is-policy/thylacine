// Put behind the rule and its faulty copies by placetest.sh.
#include <cstdio>
#include <wtf/MainThread.h>

template<class Place> static unsigned wrongAnswers(bool isLoud)
{
    unsigned wrong = 0;
    auto is = [&](bool wanted, bool answer, const char* what) {
        if (wanted == answer)
            return;
        ++wrong;
        if (isLoud)
            printf("PLACE wrong: %s is %s\n", what, answer ? "true" : "false");
    };
#define IS(wanted, ...) is(wanted, __VA_ARGS__, #__VA_ARGS__)
    auto url = [](const char* text) { return URL { String::fromUTF8(text) }; };
    constexpr auto page = "file:///home/u/doc/a.html", site = "https://site.example/a.html", siteBlob = "blob:https://site.example/6e1f9f7e", ownBlob = "blob:file:///6e1f9f7e",
        nobodysBlob = "blob:null/6e1f9f7e";

    {
        Place fresh;
        IS(true, fresh.mayShow(url(page), true));
        IS(false, fresh.mayShow(url(page), false));
        IS(true, fresh.mayShow(url(site), true));
        IS(true, fresh.mayShow(url(site), false));
        IS(true, fresh.mayShow(url("about:blank"), false));
        IS(true, fresh.mayShow(url(siteBlob), false));
        IS(true, fresh.mayShow(url(ownBlob), true));
        IS(false, fresh.isGiven());
        IS(false, fresh.mayHaveShown(url(page)));
        IS(true, fresh.mayHaveShown(url(site)));
        IS(false, fresh.mayHaveShown(url(ownBlob)));
        // Whose Blob it is that comes first, nobody knows.
        fresh.willShow(url(ownBlob), { });
        IS(false, fresh.mayShow(url(page), true));
        fresh.willShow(url(page), { });
        IS(false, fresh.isGiven());
        IS(true, Place::plainPath(url("file:///home/u/a%00b")).isNull());
        IS(false, fresh.holds(url(page)));
        IS(false, fresh.holds(String { }));
    }
    {
        Place local;
        local.willShow(url(page), { });
        IS(true, local.path() == "/home/u/doc/"_s);
        IS(true, local.holds(url(page)));
        IS(true, local.holds(url("file:///home/u/doc/sub/b.js?x#y")));
        IS(false, local.holds(url("file:///home/u/doc")));
        IS(false, local.holds(url("file:///home/u/docs/b.js")));
        IS(false, local.holds(url("file:///home/u/secret")));
        IS(false, local.holds(url("file:///home/u/doc/../secret")));
        IS(false, local.holds(url("file:///home/u/doc/..%2Fsecret")));
        IS(false, local.holds(url("file:///home/u/doc/%2e%2e%2f%2e%2e%2fsecret")));
        IS(true, local.holds(url("file:///home/u/doc/x%2F..%2Fb.js")));
        IS(false, local.holds(url("https://site.example/home/u/doc/b.js")));
        IS(true, local.mayShow(url("file:///home/u/doc/b.html"), false));
        IS(false, local.mayShow(url("file:///home/u/b.html"), false));
        IS(false, local.mayShow(url("file:///home/u/b.html"), true));
        IS(true, local.mayShow(url("about:blank"), false));
        // The address says what the process wrote that made the Blob. Whose it is, the caller knows.
        IS(false, local.mayShow(url(ownBlob), false));
        IS(false, local.mayShow(url(nobodysBlob), false));
        IS(true, local.mayShow(url(ownBlob), false, true));
        IS(true, local.mayShow(url(nobodysBlob), false, true));
        IS(false, local.mayShow(url(siteBlob), false));
        IS(false, local.mayShow(url(siteBlob), false, true));
        IS(false, local.mayShow(url(site), false));
        IS(false, local.mayShow(url(site), true));
        IS(false, local.mayShow(url("data:text/html,x"), false));
        IS(true, local.isGiven());
        IS(true, local.mayHaveShown(url(page)));
        IS(true, local.mayHaveShown(url("file:///home/u/doc/sub/b.html?x#y")));
        IS(false, local.mayHaveShown(url("file:///home/u/b.html")));
        IS(true, local.mayHaveShown(url("about:blank")));
        IS(true, local.mayHaveShown(url(ownBlob)));
        IS(false, local.mayHaveShown(url(site)));
        IS(false, local.mayHaveShown(url(siteBlob)));
        // The first page's place stays.
        local.willShow(url("file:///home/u/doc/sub/c.html"), { });
        IS(true, local.path() == "/home/u/doc/"_s);
        local.willShow(url("file:///etc/c.html"), { });
        IS(true, local.path() == "/home/u/doc/"_s);
        local.willShow(url("about:blank"), { });
        IS(true, local.path() == "/home/u/doc/"_s);
        local.willShow(url(ownBlob), { });
        IS(true, local.path() == "/home/u/doc/"_s);
        // Whatever led to a website here: it stays a process that may read files, and each website is refused to it.
        local.willShow(url(site), { });
        IS(true, local.path() == "/home/u/doc/"_s);
        IS(false, local.hasWebsite());
        IS(false, local.mayShow(url(site), true));
        local.willRunWebsite();
        IS(true, local.isGiven());
        IS(false, local.hasWebsite());
    }
    {
        Place worker;
        worker.willRunWebsite();
        IS(false, worker.mayShow(url(page), true));
        IS(true, worker.mayShow(url(site), false));
    }
    auto place = [&](const char* page, const char* directory) {
        Place given;
        given.willShow(url(page), url(directory));
        return given;
    };
    IS(true, place("file:///home/u/doc/sub/a.html", "file:///home/u/doc/").path() == "/home/u/doc/"_s);
    IS(true, place("file:///home/u/doc/sub/a.html", "file:///home/u/doc").path() == "/home/u/doc/"_s);
    IS(true, place("file:///home/u/doc/sub/a.html", "file:///home/u/do").path() == "/home/u/doc/sub/"_s);
    IS(true, place("file:///home/u/doc/a.html", "file:///etc/").path() == "/home/u/doc/"_s);
    IS(true, place("file:///home/u/doc/a.html", "file:///").path() == "/home/u/doc/"_s);
    IS(true, place("file:///home/u/doc/a.html", "https://site.example/home/").path() == "/home/u/doc/"_s);
    IS(true, place("file:///home/u%2Fdoc/a.html", "").path() == "/home/u/doc/"_s);
    auto root = place("file:///a.html", "file:///");
    IS(true, root.holds(url("file:///a.html")));
    IS(false, root.holds(url("file:///b.html")));
    IS(false, root.holds(url("file:///a.html.bak")));
    IS(false, root.holds(url("file:///etc/passwd")));
#undef IS
    return wrong;
}

int main()
{
    WTF::initializeMainThread();
    unsigned wrong = wrongAnswers<Place0::LocalPlace>(true);
    printf("PLACE %s 0 the rule: %u wrong answers\n", wrong ? "RED" : "ok", wrong);
#define FAULT(n, what) wrong = wrongAnswers<Place##n::LocalPlace>(false); printf("PLACE %s %d %s: %u wrong answers\n", wrong ? "ok" : "RED", n, what, wrong);
    EACH(FAULT)
    return 0;
}
