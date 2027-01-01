typedef void CURL; typedef void CURLM; typedef struct { int msg; CURL* easy; union { void* p; int result; } data; } CURLMsg;
CURL* curl_easy_init(void); CURLM* curl_multi_init(void); int curl_global_init(long); int curl_easy_setopt(CURL*, int, ...); int curl_multi_add_handle(CURLM*, CURL*); int curl_multi_perform(CURLM*, int*); int curl_multi_poll(CURLM*, void*, unsigned, int, int*); int curl_easy_pause(CURL*, int); CURLMsg* curl_multi_info_read(CURLM*, int*); char* curl_version(void);
enum { CURLOPT_URL = 10002, CURLOPT_WRITEFUNCTION = 20011, CURLOPT_ERRORBUFFER = 10010, CURLOPT_SSL_VERIFYPEER = 64, CURLOPT_SSL_VERIFYHOST = 81, CURL_ERROR_SIZE = 256, CURLPAUSE_CONT = 0, CURL_GLOBAL_ALL = 3 };
#define CURL_WRITEFUNC_PAUSE 0x10000001
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static size_t got; static int held, wants; static double since;
static double now(void){struct timespec t;timespec_get(&t,TIME_UTC);return t.tv_sec+t.tv_nsec/1e9;}
static size_t body(char*p,size_t a,size_t b,void*u){if(wants&&!held){held=1;since=now();return CURL_WRITEFUNC_PAUSE;}got+=a*b;return a*b;}
int main(int n,char**v){char why[CURL_ERROR_SIZE]="";wants=atoi(v[2]);curl_global_init(CURL_GLOBAL_ALL);CURLM*m=curl_multi_init();CURL*e=curl_easy_init();
curl_easy_setopt(e,CURLOPT_URL,v[1]);curl_easy_setopt(e,CURLOPT_SSL_VERIFYPEER,0L);curl_easy_setopt(e,CURLOPT_SSL_VERIFYHOST,0L);curl_easy_setopt(e,CURLOPT_WRITEFUNCTION,body);curl_easy_setopt(e,CURLOPT_ERRORBUFFER,why);
curl_multi_add_handle(m,e);int run=1;while(run){curl_multi_perform(m,&run);if(held==1&&now()-since>1.5){held=2;curl_easy_pause(e,CURLPAUSE_CONT);}if(run)curl_multi_poll(m,NULL,0,100,NULL);}
int left;CURLMsg*g=curl_multi_info_read(m,&left);printf("%s pause=%d: %zu bytes, result %d, \"%s\" (%s)\n",strrchr(v[1],'/'),wants,got,g?g->data.result:-1,why,curl_version());return 0;}
