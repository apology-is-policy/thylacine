// curl-embed -- libcurl as WebKit's network process drives it (Source/WebCore/platform/network/curl), which
// neither the curl tool nor upstream's serverless tests do: one multi handle turned by a thread that others
// wake, a share handle with its locks, the CA list set in the SSL_CTX callback, a connection taken over with
// CONNECT_ONLY, and transfers cancelled half way.
//
//   curl-embed HTTPS-BASE CA.pem HTTP-BASE
//
// The server (tools/interactive/curl-peer.py) answers /bytes/N with N bytes, the k-th being k * 7 mod 251, and
// /slow with a first piece and then nothing. One line a check, and a verdict that counts them.
#include <curl/curl.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <netdb.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { TRANSFERS = 12, SHARERS = 4, ROUNDS = 3 };

static const char *https_base, *http_base;
static char ca[65536];
static int ca_len, ran, failed;

static void check(const char *name, int ok, const char *why)
{
    ran++;
    failed += !ok;
    printf("curl-embed: %s: %s%s\n", name, ok ? "ok" : "FAILED: ", ok ? "" : why);
    fflush(stdout);
}

static long ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

struct body {
    size_t len, stop_after;
    int wrong;
};

static size_t take(char *p, size_t size, size_t n, void *arg)
{
    struct body *b = arg;
    n *= size;
    for (size_t i = 0; i < n; i++)
        b->wrong |= (unsigned char)p[i] != (b->len + i) * 7 % 251;
    b->len += n;
    return n;
}

static CURLcode trust(CURL *e, void *ctx, void *arg)
{
    (void)e, (void)arg;
    BIO *in = BIO_new_mem_buf(ca, ca_len);
    X509 *x = in ? PEM_read_bio_X509(in, NULL, NULL, NULL) : NULL;
    int ok = x && X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx), x) == 1;
    X509_free(x);
    BIO_free(in);
    ERR_clear_error();
    return ok ? CURLE_OK : CURLE_SSL_CACERT_BADFILE;
}

static CURL *easy(const char *base, const char *path, struct body *b, CURLSH *share)
{
    char url[512];
    CURL *e = curl_easy_init();
    snprintf(url, sizeof url, "%s%s", base, path);
    curl_easy_setopt(e, CURLOPT_URL, url);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    if (curl_easy_setopt(e, CURLOPT_PROTOCOLS_STR, "file,http,https") != CURLE_OK)
        check("protocols", 0, "libcurl refuses WebKit's three");
    curl_easy_setopt(e, CURLOPT_CAINFO, NULL);
    curl_easy_setopt(e, CURLOPT_CAPATH, NULL);
    curl_easy_setopt(e, CURLOPT_SSL_CTX_FUNCTION, trust);
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, take);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, b);
    curl_easy_setopt(e, CURLOPT_PRIVATE, b);
    curl_easy_setopt(e, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(e, CURLOPT_SHARE, share);
    return e;
}

static void version(void)
{
    const curl_version_info_data *v = curl_version_info(CURLVERSION_NOW);
    long want = CURL_VERSION_LARGEFILE | CURL_VERSION_SSL | CURL_VERSION_LIBZ | CURL_VERSION_PSL | CURL_VERSION_ASYNCHDNS
                | CURL_VERSION_THREADSAFE | CURL_VERSION_HSTS | CURL_VERSION_ALTSVC;
    int n = 0;
    while (v->protocols[n])
        n++;
    printf("curl-embed: %s\n", curl_version());
    check("version", (v->features & want) == want && n == 3, "a feature is missing, or there are not three protocols");
}

// --- one thread turns the multi handle, and another wakes it ---

struct waker {
    CURLM *m;
    int after_ms, times;
};

static void *wake(void *arg)
{
    struct waker *w = arg;
    for (int i = 0; i < w->times; i++) {
        usleep(w->after_ms * 1000);
        curl_multi_wakeup(w->m);
    }
    return NULL;
}

static void wakeups(void)
{
    CURLM *m = curl_multi_init();
    struct waker w = { m, 200, 5 };
    pthread_t t;
    int woke = 0;
    long from = ms();
    pthread_create(&t, NULL, wake, &w);
    for (int i = 0; i < w.times; i++) {
        int n = -1;
        long at = ms();
        curl_multi_poll(m, NULL, 0, 20000, &n);
        woke += ms() - at < 10000;
    }
    pthread_join(t, NULL);
    // One before the wait is not lost, and one is enough for one wait.
    curl_multi_wakeup(m);
    curl_multi_poll(m, NULL, 0, 20000, NULL);
    long early = ms() - from;
    curl_multi_poll(m, NULL, 0, 300, NULL);
    long slept = ms() - from - early;
    char why[120];
    snprintf(why, sizeof why, "%d of %d waits woken, %ld ms in all, then a wait of %ld ms", woke, w.times, early, slept);
    check("wakeup", woke == w.times && early >= 1000 && early < 15000 && slept >= 290, why);
    curl_multi_cleanup(m);
}

static int turn(CURLM *m, int *done, int *bad, CURLcode *last)
{
    int running = 0, left;
    curl_multi_perform(m, &running);
    CURLMsg *msg;
    while ((msg = curl_multi_info_read(m, &left))) {
        CURL *e = msg->easy_handle;
        struct body *b = NULL;
        *last = msg->data.result;
        curl_easy_getinfo(e, CURLINFO_PRIVATE, &b);
        *bad += msg->data.result != CURLE_OK || b->wrong;
        (*done)++;
        curl_multi_remove_handle(m, e);
        curl_easy_cleanup(e);
    }
    if (running)
        curl_multi_poll(m, NULL, 0, 1000, NULL);
    return running;
}

static void many(void)
{
    CURLM *m = curl_multi_init();
    struct body b[TRANSFERS];
    size_t want = 0, got = 0;
    int done = 0, bad = 0;
    CURLcode last = CURLE_OK;
    curl_multi_setopt(m, CURLMOPT_MAX_HOST_CONNECTIONS, 6L);
    memset(b, 0, sizeof b);
    for (int i = 0; i < TRANSFERS; i++) {
        char path[40];
        snprintf(path, sizeof path, "/bytes/%d", 1000 + i * 30011);
        want += 1000 + i * 30011;
        curl_multi_add_handle(m, easy(i % 3 ? https_base : http_base, path, &b[i], NULL));
    }
    long end = ms() + 90000;
    while (turn(m, &done, &bad, &last) && ms() < end)
        ;
    turn(m, &done, &bad, &last);
    for (int i = 0; i < TRANSFERS; i++)
        got += b[i].len;
    char why[160];
    snprintf(why, sizeof why, "%d of %d done, %d bad (last: %s), %zu bytes of %zu", done, TRANSFERS, bad, curl_easy_strerror(last), got, want);
    check("transfers", done == TRANSFERS && !bad && got == want, why);
    curl_multi_cleanup(m);
}

static void cancel(void)
{
    CURLM *m = curl_multi_init();
    struct body b = { 0 };
    CURL *e = easy(https_base, "/slow", &b, NULL);
    int done = 0, bad = 0;
    CURLcode last = CURLE_OK;
    curl_multi_add_handle(m, e);
    long end = ms() + 30000;
    while (!b.len && ms() < end && turn(m, &done, &bad, &last))
        ;
    long at = ms();
    curl_multi_remove_handle(m, e);
    curl_easy_cleanup(e);
    curl_multi_cleanup(m);
    char why[120];
    snprintf(why, sizeof why, "%zu bytes before, %d done, %ld ms to let go", b.len, done, ms() - at);
    check("cancel", b.len && !done && ms() - at < 5000, why);
}

// --- a share handle under threads ---

static pthread_mutex_t locks[CURL_LOCK_DATA_LAST];
static int taken[CURL_LOCK_DATA_LAST];

static void lock(CURL *e, curl_lock_data d, curl_lock_access a, void *arg)
{
    (void)e, (void)a, (void)arg;
    pthread_mutex_lock(&locks[d]);
    taken[d]++;
}

static void unlock(CURL *e, curl_lock_data d, void *arg)
{
    (void)e, (void)arg;
    pthread_mutex_unlock(&locks[d]);
}

static void *sharer(void *arg)
{
    long bad = 0;
    for (int i = 0; i < ROUNDS; i++) {
        struct body b = { 0 };
        CURL *e = easy(https_base, "/bytes/40000", &b, arg);
        bad += curl_easy_perform(e) != CURLE_OK || b.wrong || b.len != 40000;
        curl_easy_cleanup(e);
    }
    return (void *)bad;
}

static void shared(void)
{
    CURLSH *s = curl_share_init();
    pthread_t t[SHARERS];
    long bad = 0;
    for (int i = 0; i < CURL_LOCK_DATA_LAST; i++)
        pthread_mutex_init(&locks[i], NULL);
    curl_share_setopt(s, CURLSHOPT_LOCKFUNC, lock);
    curl_share_setopt(s, CURLSHOPT_UNLOCKFUNC, unlock);
    curl_share_setopt(s, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE);
    curl_share_setopt(s, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
    curl_share_setopt(s, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
    for (int i = 0; i < SHARERS; i++)
        pthread_create(&t[i], NULL, sharer, s);
    for (int i = 0; i < SHARERS; i++) {
        void *r;
        pthread_join(t[i], &r);
        bad += (long)r;
    }
    int freed = curl_share_cleanup(s) == CURLSHE_OK;
    char why[160];
    snprintf(why, sizeof why, "%ld of %d bad, locks taken: dns %d, session %d, cleanup %s", bad, SHARERS * ROUNDS,
             taken[CURL_LOCK_DATA_DNS], taken[CURL_LOCK_DATA_SSL_SESSION], freed ? "ok" : "refused");
    check("share", !bad && freed && taken[CURL_LOCK_DATA_DNS] && taken[CURL_LOCK_DATA_SSL_SESSION], why);
}

// --- a connection taken over ---

static void connect_only(void)
{
    static const char ask[] = "GET /bytes/5000 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    struct body b = { 0 };
    CURL *e = easy(https_base, "/", &b, NULL);
    curl_socket_t fd = CURL_SOCKET_BAD;
    char buf[16384], *body = NULL, why[160];
    size_t n = 0, sent = 0, had = 0;
    curl_easy_setopt(e, CURLOPT_CONNECT_ONLY, 1L);
    CURLcode r = curl_easy_perform(e);
    if (r == CURLE_OK)
        r = curl_easy_getinfo(e, CURLINFO_ACTIVESOCKET, &fd);
    if (r == CURLE_OK)
        r = curl_easy_send(e, ask, sizeof ask - 1, &sent);
    long end = ms() + 30000;
    while (r == CURLE_OK && ms() < end) {
        r = curl_easy_recv(e, buf + had, sizeof buf - had, &n);
        if (r == CURLE_AGAIN) {
            struct pollfd p = { fd, POLLIN, 0 };
            poll(&p, 1, 1000);
            r = CURLE_OK;
        } else if (r == CURLE_OK && n == 0) {
            break;
        } else {
            had += n;
        }
    }
    for (size_t i = 0; i + 4 <= had && !body; i++)
        if (!memcmp(buf + i, "\r\n\r\n", 4))
            body = buf + i + 4;
    if (body)
        take(body, 1, had - (body - buf), &b);
    snprintf(why, sizeof why, "%s, descriptor %d, %zu of %zu sent, %zu bytes back, body %zu%s", curl_easy_strerror(r), (int)fd, sent,
             sizeof ask - 1, had, b.len, b.wrong ? " wrong" : "");
    check("connect-only", r == CURLE_OK && sent == sizeof ask - 1 && !memcmp(buf, "HTTP/1.1 200", 12) && b.len == 5000 && !b.wrong, why);
    curl_easy_cleanup(e);
}

// --- what a caller is told ---

static void refusals(void)
{
    struct body b = { 0 };
    CURL *e = easy(https_base, "/bytes/10", &b, NULL);
    curl_easy_setopt(e, CURLOPT_SSL_CTX_FUNCTION, NULL);
    CURLcode r = curl_easy_perform(e);
    check("no CA", r == CURLE_PEER_FAILED_VERIFICATION, curl_easy_strerror(r));
    curl_easy_cleanup(e);

    e = easy("http://no-such-host.invalid", "/", &b, NULL);
    r = curl_easy_perform(e);
    check("no host", r == CURLE_COULDNT_RESOLVE_HOST, curl_easy_strerror(r));
    curl_easy_cleanup(e);

    e = easy("http://127.0.0.1:1", "/", &b, NULL);
    r = curl_easy_perform(e);
    check("nobody there", r == CURLE_COULDNT_CONNECT, curl_easy_strerror(r));
    curl_easy_cleanup(e);

    e = easy("ftp://127.0.0.1", "/", &b, NULL);
    r = curl_easy_perform(e);
    check("no ftp", r == CURLE_UNSUPPORTED_PROTOCOL, curl_easy_strerror(r));
    curl_easy_cleanup(e);
}

/* curl has one word for a name that is not there and for a name that nobody could look
 * up, and remembers only the first. */
static int no_such_name(const char *name)
{
    struct addrinfo *res;
    int r = getaddrinfo(name, NULL, NULL, &res);
    printf("curl-embed: %s: %s\n", name, r ? gai_strerror(r) : "it has an address");
    return r == EAI_NONAME ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "-n")) return no_such_name(argv[2]);
    FILE *f = argc == 4 ? fopen(argv[2], "rb") : NULL;
    if (!f || (ca_len = fread(ca, 1, sizeof ca, f)) <= 0) {
        fprintf(stderr, "usage: curl-embed HTTPS-BASE CA.pem HTTP-BASE | -n NAME\n");
        return 2;
    }
    fclose(f);
    https_base = argv[1];
    http_base = argv[3];
    curl_global_init(CURL_GLOBAL_ALL);
    version();
    wakeups();
    many();
    cancel();
    shared();
    connect_only();
    refusals();
    curl_global_cleanup();
    printf("curl-embed: %d of %d ok\n", ran - failed, ran);
    return failed ? 1 : 0;
}
