#define _GNU_SOURCE
#include <fontconfig/fontconfig.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <fcntl.h>
static char b[64][1 << 16];
/* What names a place is taken out: <include>, <dir>, <cachedir> with nothing but text inside. */
static void strip(char* t, const char* name) {
    char open[32], close[32]; sprintf(open, "<%s", name); sprintf(close, "</%s>", name); size_t n = strlen(open);
    for (char* p = t; (p = strstr(p, open)); ) { char* e = strchr(p, '>'); if (!e || (p[n] != '>' && p[n] != ' ')) { p++; continue; }
        char* f = strchr(e, '<'); if (!f || strncmp(f, close, strlen(close))) { p++; continue; } f += strlen(close); memmove(p, f, strlen(f) + 1); } }
static void enter(int fonts) { if (fchdir(fonts) || chroot(".") || chdir("/")) perror("fonts"); }
int main(int c, char** v) { /* cage MODE FILE...: MODE letters: c = an empty root, s = stripped, h = HOME=/ */
    FcInit(); int n = c - 2; const char* m = v[1]; printf("== %s, fontconfig %d\n", m, FcGetVersion());
    for (int i = 0; i < n && i < 64; i++) { FILE* f = fopen(v[i + 2], "r"); if (!f) { perror(v[i + 2]); continue; } b[i][fread(b[i], 1, sizeof b[i] - 1, f)] = 0; fclose(f); }
    int fonts = open("/usr/share/fonts", O_RDONLY | O_DIRECTORY);
    if (strchr(m, 'c')) { char d[] = "/tmp/nothing"; mkdir(d, 0111); if (unshare(CLONE_NEWUSER) || chroot(d) || chdir("/")) perror("cage"); }
    if (strchr(m, 'h')) setenv("HOME", "/", 1);
    if (strchr(m, 'r')) enter(fonts);
    FcConfig* k = FcConfigCreate(); int bad = 0;
    for (int i = 0; i < n; i++) { if (strchr(m, 's')) { strip(b[i], "include"); strip(b[i], "dir"); strip(b[i], "cachedir"); }
        if (!FcConfigParseAndLoadFromMemory(k, (FcChar8*)b[i], FcTrue)) { bad++; printf("REFUSED %s\n", v[i + 2]); } fflush(stdout); }
    if (strchr(m, 'c') && !strchr(m, 'r')) enter(fonts);
    FcConfigParseAndLoadFromMemory(k, (FcChar8*)(strchr(m, 'c') ? "<fontconfig></fontconfig>" : "<fontconfig><dir>/usr/share/fonts</dir></fontconfig>"), FcTrue);
    if (strchr(m, 'n')) { DIR* o = opendir("/"); struct dirent* e; while (o && (e = readdir(o))) { char w[300]; if (e->d_name[0] == '.') continue; snprintf(w, sizeof w, "/%s", e->d_name); FcConfigAppFontAddFile(k, (FcChar8*)w); } }
    FcConfigSetRescanInterval(k, 0); if (!FcConfigSetCurrent(k)) puts("NOT CURRENT");
    for (int w = 0; w < 3; w++) { const char* names[] = { "monospace", "mono", "serif" }; FcPattern* p = FcNameParse((FcChar8*)names[w]); FcConfigSubstitute(k, p, FcMatchPattern); FcDefaultSubstitute(p);
        int j = 0; FcChar8 *s, *got = 0; while (FcPatternGetString(p, FC_FAMILY, j, &s) == FcResultMatch) j++; FcResult r; FcPattern* q = FcFontMatch(k, p, &r); if (q) FcPatternGetString(q, FC_FAMILY, 0, &got);
        printf("%s: %d names, %s\n", names[w], j, got ? (char*)got : "none"); }
    FcStrList* l = FcConfigGetFontDirs(k); FcChar8* d; while ((d = FcStrListNext(l))) printf("font directory %s\n", d);
    FcFontSet* a = FcConfigGetFonts(k, FcSetSystem); FcFontSet* a2 = FcConfigGetFonts(k, FcSetApplication); printf("%d by name; ", a2 ? a2->nfont : -1); printf("%d fonts; / is %s\n", a ? a->nfont : -1, access("/truetype", R_OK) ? "unreadable" : "readable");
    printf("%d refused\n", bad); return 0; }
