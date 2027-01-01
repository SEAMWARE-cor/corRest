//
// FILE            corRestServerTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// The HTTP servers (corRestBackendMhd.c, corRestBackendBuiltin.c), asked over a socket - each test with every server
// the build has
//
#include <errno.h>                                // EAGAIN, ENOMEM
#include <poll.h>                                 // POLLIN
#include <pthread.h>                              // pthread_t
#include <signal.h>                               // signal, SIGPIPE
#include <stdio.h>                                // snprintf
#include <stdlib.h>                               // malloc, free
#include <string.h>                               // memcpy, strcmp, strlen, strstr
#include <sys/socket.h>                           // send, shutdown
#include <unistd.h>                               // close

#include "corAlloc/corAllocStrdup.h"              // corAllocStrdup
#include "corBase/corLinux.h"                     // MSG_NOSIGNAL
#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*
#include "corBase/corMemory.h"                    // corMemoryWaiting
#include "corRest/corRest.h"                      // corRest
#include "corRest/corRestBackend.h"               // corRestBackendSelect, corRestAsyncPoolUp
#include "corRest/corRestClient.h"                // corRestClientRequestDo, ...
#include "corRest/corRestClientAsync.h"           // corRestClientAsyncInitLocal
#include "corRest/corRestHooks.h"                 // corRestSet...Hook
#include "corRest/corRestInHeader.h"              // corRestInHeader
#include "corRest/corRestInit.h"                  // corRestInit, corRestListen
#include "corRest/corRestOutHeader.h"             // corRestOutHeaderAdd
#include "corRest/corRestProblem.h"               // corRestProblem
#include "corRest/corRestStop.h"                  // corRestStop
#include "corRest/corRestStream.h"                // corRestStreamResponse, corRestStreamWrite, corRestStreamEnd
#include "corRest/corRestWait.h"                  // corRestWaitFd

#include "mocks.h"                                // mallocMock, ...
#include "peer.h"                                 // peerPort, peerConnect, peerRead



// ----------------------------------------------------------------------------------------------------------------------------
//
// serverUse - the server of this round; false: the build does not have it
//
enum { Mhd = 0, Builtin, Servers };

static bool serverUse(int server)
{
#if COR_HTTP_SERVER_MHD && COR_HTTP_SERVER_BUILTIN
  return corRestBackendSelect((server == Mhd)? "mhd" : "builtin");
#elif COR_HTTP_SERVER_MHD
  return (server == Mhd);
#else
  return (server == Builtin);
#endif
}

#define EVERY_SERVER(server)  for (int server = 0; server < Servers; server++) if (serverUse(server))



// ----------------------------------------------------------------------------------------------------------------------------
//
// The services
//
static bool getS(void)
{
  corRest.out.payload     = "hello";
  corRest.out.payloadSize = 5;
  corRest.out.contentType = "text/plain";
  corRestOutHeaderAdd("X-Path", corAllocStrdup(&corRest.kalloc, corRest.in.urlPath));
  corRestOutHeaderAdd("X-Verb", corRest.in.verbString);
  if (corRest.in.uriParamCount > 0)
    corRestOutHeaderAdd("X-Param", corRest.in.uriParamV[0].value);
  corRestOutHeaderAdd("X-Got", corRestInHeader("X-Give"));
  return true;
}

static bool echoS(void)
{
  corRest.out.payload     = corRest.in.payload;
  corRest.out.payloadSize = corRest.in.payloadSize;
  corRest.out.contentType = "text/plain";
  return true;
}

static bool waitS(void)                                                                    // as for a Context Source that takes 30 ms
{
  int fdV[2];

  COR_CHECK_INT(pipe(fdV), 0);
  corRestWaitFd(fdV[0], POLLIN, 30, NULL);
  close(fdV[0]);
  close(fdV[1]);
  return getS();
}

static bool stuckS(void)
{
  int fdV[2];

  COR_CHECK_INT(pipe(fdV), 0);
  corRestWaitFd(fdV[0], POLLIN, 10000, NULL);
  close(fdV[0]);
  close(fdV[1]);
  return getS();
}

#define ALL           (~(uint64_t) 0)
#define S(v, url, fn) { v, url, fn, ALL, 0, NULL, { { 0 }, { .textBody = 1 } }, NULL, NULL, 0 }

static bool streamS(void);

static bool linkS(void)                                                                    // an answer whose Link header names the request's URL
{
  corRestOutHeaderAdd("Link", corRest.in.wildcard[0]);
  corRest.out.httpStatusCode = 200;
  return true;
}

static CorRestServiceSimplified serviceV[] =
{
  S(CorVerbGet,  "/get",             getS),
  S(CorVerbGet,  "/get/*",           getS),
  S(CorVerbGet,  "/link/*",          linkS),
  S(CorVerbGet,  "/wait",            waitS),
  S(CorVerbGet,  "/stuck",           stuckS),
  S(CorVerbGet,  "/stream",          streamS),
  S(CorVerbPost, "/echo",            echoS),
  S(CorVerbPost, "/ngsi-ld/v1/echo", echoS)
};
static CorRestServiceSimplified otherV[] = { S(CorVerbGet, "/other", getS) };

static unsigned short port;

static void start(int poolSize)
{
  signal(SIGPIPE, SIG_IGN);
  COR_CHECK_INT(corRestInit(serviceV, sizeof(serviceV) / sizeof(serviceV[0]), 0, poolSize), 0);
  port = peerPort(NULL, 0);
  COR_CHECK(port != 0);
}



// ----------------------------------------------------------------------------------------------------------------------------
//
// ask - bytes sent on a connection of their own, all that comes back
//
static char out[70000];

#if defined(__linux__)    // mocks
static __thread bool           testThread;                                                 // its allocations do not fail
#endif  // mocks
static CorRestStream* volatile streamP;                                                    // the last stream opened
static volatile int            opened;

static int openAndSend(const char* bytes)
{
  int fd = peerConnect(port);

  send(fd, bytes, strlen(bytes), MSG_NOSIGNAL);
  return fd;
}

static int askFor(const char* bytes, int ms)
{
  int fd  = openAndSend(bytes);
  int len = peerRead(fd, out, sizeof(out) - 1, ms);

  out[len] = 0;
  close(fd);
  return (strncmp(out, "HTTP/1.1 ", 9) == 0)? atoi(&out[9]) : 0;
}

static int ask(const char* bytes) { return askFor(bytes, 5000); }

static void answerRead(int fd)                                                             // one, of a service that says hello
{
  int len = 0;

  do
  {
    int n = peerRead(fd, &out[len], 1, 5000);

    if (n <= 0)
      break;
    len += n;
    out[len] = 0;
  } while ((len < 5) || (strcmp(&out[len - 5], "hello") != 0));
}

#define END "Connection: close\r\n\r\n"

static bool has(const char* what)
{
  if (strcasestr(out, what) != NULL)
    return true;
  printf("  no '%s' in '%s'\n", what, out);
  return false;
}



COR_TEST(requests)
{
  EVERY_SERVER(s)
  {
    start(2);

    COR_CHECK_INT(ask("GET /get?a=1%202+3 HTTP/1.1\r\nHost: h\r\nX-Give: 7\r\n" END), 200);
    COR_CHECK(has("X-Path: /get\r\n") && has("X-Verb: GET\r\n") && has("X-Param: 1 2 3\r\n") && has("X-Got: 7\r\n"));
    COR_CHECK(has("Content-Length: 5\r\n") && has("Content-Type: text/plain\r\n") && has("\r\n\r\nhello"));

    COR_CHECK_INT(ask("GET /get/a%20b%3Fc HTTP/1.1\r\nHost: h\r\n" END), 200);
    COR_CHECK(has("X-Path: /get/a b?c\r\n"));
    COR_CHECK_INT(ask("GET /get/a%20b%3Fc/?x=%2B HTTP/1.1\r\nHost: h\r\n" END), 200);
    COR_CHECK(has("X-Path: /get/a b?c\r\n") && has("X-Param: +\r\n"));
    COR_CHECK_INT(ask("GET /get/ HTTP/1.1\r\nHost: h\r\n" END), 200);
    COR_CHECK(has("X-Path: /get\r\n"));
    COR_CHECK_INT(ask("GET /get? HTTP/1.1\r\nHost: h\r\n" END), 200);

    COR_CHECK_INT(ask("HEAD /get HTTP/1.1\r\nHost: h\r\n" END), 200);
    COR_CHECK(has("Content-Length: 5\r\n"));
    COR_CHECK(strstr(out, "hello") == NULL);

    COR_CHECK_INT(ask("POST /echo HTTP/1.1\r\nHost: h\r\nContent-Type: text/plain\r\nContent-Length: 4\r\n" END "body"), 200);
    COR_CHECK(has("\r\n\r\nbody"));
    if (s == Mhd)                                                                 // corHttp's business
    {
      COR_CHECK_INT(ask("POST /echo HTTP/1.1\r\nHost: h\r\nContent-Type: text/plain\r\nTransfer-Encoding: chunked\r\n" END "3\r\nbod\r\n1\r\ny\r\n0\r\n\r\n"), 200);
      COR_CHECK(has("\r\n\r\nbody"));
    }
    COR_CHECK_INT(ask("GET /nothing HTTP/1.1\r\nHost: h\r\n" END), 404);
    COR_CHECK_INT(ask("FETCH /get HTTP/1.1\r\nHost: h\r\n" END), 400);
    COR_CHECK_INT(ask("POST /ngsi-ld/v1/echo HTTP/1.1\r\nHost: h\r\n" END), 411);

    //
    // Two requests on a connection
    //
    int fd = openAndSend("GET /get/1 HTTP/1.1\r\nHost: h\r\n\r\n");

    answerRead(fd);
    COR_CHECK(has("X-Path: /get/1\r\n"));
    send(fd, "GET /get/2 HTTP/1.1\r\nHost: h\r\n\r\n", sizeof("GET /get/2 HTTP/1.1\r\nHost: h\r\n\r\n") - 1, MSG_NOSIGNAL);
    answerRead(fd);
    COR_CHECK(has("X-Path: /get/2\r\n"));
    close(fd);

    corRestStop();
    COR_CHECK_INT(peerPort(NULL, 0), 0);
    corRestStop();
  }
}



//
// The body: in pieces, and over the limit - with and without a length, on every path
//
COR_TEST(bodies)
{
  static const char* pathV[] = { "/echo", "/ngsi-ld/v1/echo" };
  int                size    = 200000;
  char*              big     = (char*) malloc(size + 1);
  char*              answer  = (char*) malloc(size + 1000);
  char               request[300];

  for (int ix = 0; ix < size; ix++)
    big[ix] = 'a' + ix % 26;
  big[size] = 0;

  EVERY_SERVER(s)
  {
    corRestSetMaxRequestSize(0);
    start(2);

    snprintf(request, sizeof(request), "POST /echo HTTP/1.1\r\nHost: h\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n" END, size);

    int fd = openAndSend(request);

    for (int o = 0; o < size; o += 50000)
    {
      COR_CHECK_INT(send(fd, &big[o], 50000, MSG_NOSIGNAL), 50000);
      peerSleepMs(5);
    }

    int len = peerRead(fd, answer, size + 999, 5000);

    answer[len] = 0;
    COR_CHECK(strncmp(answer, "HTTP/1.1 200", 12) == 0);
    COR_CHECK(strcmp(&answer[len - size], big) == 0);
    close(fd);
    corRestStop();

    corRestSetMaxRequestSize(1000);
    start(2);
    for (int px = 0; px < 2; px++)
    {
      snprintf(request, sizeof(request), "POST %s HTTP/1.1\r\nHost: h\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n" END, pathV[px], size);
      fd = openAndSend(request);
      send(fd, big, 100000, MSG_NOSIGNAL);
      send(fd, &big[100000], 100000, MSG_NOSIGNAL);

      len = peerRead(fd, answer, size, 5000);
      answer[len] = 0;
      if (len > 0)                                                                // it may close on a client that still sends
        COR_CHECK(strncmp(answer, "HTTP/1.1 413", 12) == 0);
      close(fd);

      snprintf(request, sizeof(request), "POST %s HTTP/1.1\r\nHost: h\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n" END, pathV[px], size);
      COR_CHECK_INT(s == Builtin? ask(request) : 413, 413);                       // refused by its length alone

      snprintf(request, sizeof(request), "POST %s HTTP/1.1\r\nHost: h\r\nContent-Type: text/plain\r\nContent-Length: 1001\r\n" END "%.100s", pathV[px], big);
      COR_CHECK_INT(askFor(request, 100), 0);                                     // the rest of it is waited for
    }

    char* small = (char*) malloc(1400);

    snprintf(small, 1400, "POST /echo HTTP/1.1\r\nHost: h\r\nContent-Type: text/plain\r\nContent-Length: 1000\r\n" END "%.1000s", big);
    COR_CHECK_INT(ask(small), 200);
    snprintf(small, 1400, "POST /ngsi-ld/v1/echo HTTP/1.1\r\nHost: h\r\nContent-Type: text/plain\r\nContent-Length: 1001\r\n" END "%.1001s", big);
    COR_CHECK_INT(ask(small), 413);
    COR_CHECK(has("exceeds broker limit of 1000 bytes"));
    if (s == Mhd)                                                                 // MHD's body in pieces, counted
    {
      snprintf(small, 1400, "POST /echo HTTP/1.1\r\nHost: h\r\nContent-Type: text/plain\r\nTransfer-Encoding: chunked\r\n" END "3e9\r\n%.1001s\r\n0\r\n\r\n", big);
      COR_CHECK_INT(ask(small), 413);
    }
    free(small);
    corRestStop();
  }

  corRestSetMaxRequestSize(0);
  free(big);
  free(answer);
}



COR_TEST(manyHeaders)
{
  EVERY_SERVER(s)
  {
    char request[4000] = "GET /get HTTP/1.1\r\nHost: h\r\n";

    start(1);
    for (int ix = 0; ix < 100; ix++)
      strcat(request, "X-In: z\r\n");
    strcat(request, "X-Give: last\r\n" END);
    COR_CHECK_INT(ask(request), (s == Mhd)? 200 : 431);
    if (s == Mhd)
      COR_CHECK(has("X-Got: last\r\n"));
    corRestStop();
  }
}



//
// A request that does not fit libmicrohttpd's connection memory: said in the log, once a second
//
COR_TEST(connectionMemory)
{
  EVERY_SERVER(s)
  {
    char* request = (char*) malloc(80000);

    corRestConnectionMemorySet(4);
    start(1);
    for (int round = 0; round < 3; round++)
    {
      int o = snprintf(request, 80000, (round == 1)? "GET /get HTTP/1.1\r\nX-In: " : "GET /get?a=");

      if (round == 2)
        peerSleepMs(1100);
      memset(&request[o], 'a', 20000);
      strcpy(&request[o + 20000], (round == 1)? "\r\nHost: h\r\n" END : " HTTP/1.1\r\nHost: h\r\n" END);

      int status = ask(request);

      if ((s == Mhd) && (status != 0))
        COR_CHECK_INT(status, (round == 1)? 431 : 414);
    }
    COR_CHECK_INT(ask("GET /get HTTP/1.1\r\nHost: h\r\n" END), 200);
    corRestConnectionMemorySet(-1);
    corRestStop();
    free(request);
  }
}


//
// The headers of the answer do not fit beside the request's: libmicrohttpd closes the connection, so 414 is answered instead
//
COR_TEST(answerHeadersMemory)
{
  EVERY_SERVER(s)
  {
    static char req[16000];
    int         answered = 0;

    corRestConnectionMemorySet(12);
    start(0);

    for (int len = 1000; len <= 9000; len += 500)
    {
      snprintf(req, sizeof(req), "GET /link/%0*d HTTP/1.1\r\nHost: h\r\n" END, len, 7);

      int status = ask(req);

      if ((s == Mhd) && (status == 414))
      {
        COR_CHECK(has("--httpConnectionMemory"));
        COR_CHECK(len > 5000);
        continue;
      }

      COR_CHECK_INT(status, 200);
      answered += 1;
    }

    COR_CHECK((answered == 17) || ((s == Mhd) && (answered >= 9)));
    COR_CHECK((s != Mhd) || (answered < 17));
    corRestConnectionMemorySet(-1);
    corRestStop();
  }
}



// ----------------------------------------------------------------------------------------------------------------------------
//
// Where a request runs, and the application's part of it
//
static volatile int datas;
static volatile int posts;
static volatile int coroutines;
static bool         yes(void)              { return true; }
static bool         no(void)               { return false; }
static bool         coYes(void)            { __atomic_add_fetch(&coroutines, 1, __ATOMIC_RELAXED); return true; }
static void*        dataAlloc(void)        { __atomic_add_fetch(&datas, 1, __ATOMIC_RELAXED); return malloc(1); }
static void         dataFree(void* p)      { __atomic_sub_fetch(&datas, 1, __ATOMIC_RELAXED); free(p); }
static void         post(void)             { __atomic_add_fetch(&posts, 1, __ATOMIC_RELAXED); COR_CHECK(corRest.userData != NULL); }
static void         postWaits(void)
{
  int fdV[2];

  COR_CHECK_INT(pipe(fdV), 0);
  corRestWaitFd(fdV[0], POLLIN, 30, NULL);
  close(fdV[0]);
  close(fdV[1]);
  post();
}

static void waitFor(volatile int* p, int value)
{
  for (int ix = 0; (ix < 3000) && (__atomic_load_n(p, __ATOMIC_RELAXED) != value); ix++)
    peerSleepMs(1);
  COR_CHECK_INT(__atomic_load_n(p, __ATOMIC_RELAXED), value);
}

COR_TEST(whereItRuns)
{
  corRestSetUserDataHooks(dataAlloc, dataFree);
  EVERY_SERVER(s)
  {
    for (int mode = 0; mode < 7; mode++)
    {
      int fdV[20];

      posts      = 0;
      coroutines = 0;
      corRestHttpLoopsSet((mode == 4)? 3 : (mode == 5)? 1000 : 0);
      COR_CHECK_INT(corRestBackendLoops(), (s == Mhd)? 1 : (mode == 4)? 3 : (mode == 5)? 64 : 1);
      corRestHttpLoopsSet((mode == 4)? 3 : 0);
      corRestSetInlineHook((mode == 1)? yes : (mode == 2)? no : NULL);
      corRestSetFinishInlineHook((mode == 1)? yes : (mode == 2)? no : NULL);
      corRestSetCoroutineHook((mode >= 3)? coYes : NULL);
      corRestSetFinishCoroutineHook((mode >= 3)? yes : NULL);
      corRestSetPostResponseHook((mode == 6)? postWaits : post);
      start(2);

      for (int ix = 0; ix < 20; ix++)
        fdV[ix] = openAndSend((ix % 2 == 0)? "GET /get HTTP/1.1\r\nHost: h\r\n" END : "GET /wait HTTP/1.1\r\nHost: h\r\n" END);
      for (int ix = 0; ix < 20; ix++)
      {
        out[peerRead(fdV[ix], out, sizeof(out) - 1, 5000)] = 0;
        COR_CHECK(has("HTTP/1.1 200") && has("hello"));
        close(fdV[ix]);
      }
      waitFor(&posts, 20);
      waitFor(&datas, 0);
      COR_CHECK_INT(coroutines, ((s == Builtin) && (mode >= 3))? 20 : 0);
      corRestStop();
    }
  }
}



//
// A stop with requests under way: each is ended, and nothing of it is left
//
#if COR_HTTP_SERVER_BUILTIN
COR_TEST(stopWithRequests)
{
  corRestSetUserDataHooks(dataAlloc, dataFree);
  EVERY_SERVER(s)
  {
    if (s == Mhd)                                                                 // waits for its workers: the ten seconds
      continue;

    for (int mode = 0; mode < 3; mode++)
    {
      int       fdV[4];
      long long t0;

      posts = 0;
      corRestSetCoroutineHook(yes);
      corRestSetFinishCoroutineHook((mode == 2)? NULL : yes);
      corRestSetPostResponseHook((mode == 1)? postWaits : post);
      start(1);
      for (int ix = 0; ix < 3; ix++)
        fdV[ix] = openAndSend("GET /stuck HTTP/1.1\r\nHost: h\r\n\r\n");
      fdV[3] = openAndSend("POST /echo HTTP/1.1\r\nHost: h\r\nContent-Length: 10\r\n\r\nabc");
      waitFor(&datas, 3);
      peerSleepMs(50);
      t0 = peerNowMs();
      corRestStop();
      COR_CHECK(peerNowMs() - t0 < 3000);
      COR_CHECK_INT(datas, 0);
      COR_CHECK_INT(posts, 3);
      for (int ix = 0; ix < 4; ix++)
        close(fdV[ix]);
    }
  }
}
#endif



//
// A client that leaves before its answer
//
COR_TEST(clientLeaves)
{
  corRestSetUserDataHooks(dataAlloc, dataFree);
  corRestSetPostResponseHook(post);
  EVERY_SERVER(s)
  {
    for (int mode = 0; mode < 2; mode++)
    {
      posts = 0;
      corRestSetCoroutineHook((mode == 1)? yes : NULL);
      start(2);
      for (int ix = 0; ix < 5; ix++)
      {
        int fd = openAndSend("GET /wait HTTP/1.1\r\nHost: h\r\n\r\n");

        waitFor(&datas, 1);
        close(fd);
        waitFor(&datas, 0);
      }
      COR_CHECK_INT(posts, 5);
      COR_CHECK_INT(ask("GET /get HTTP/1.1\r\nHost: h\r\n" END), 200);
      corRestStop();
    }
  }
}



#if defined(__linux__)    // mocks
//
// The notification sender on the loop, full: the connection whose write filled it is read again when the phase after its
// response ends
//
#if COR_HTTP_SERVER_BUILTIN
static char         receiverUrl[100];
static volatile int delivered;
static void         deliveredF(void* ctx, int rc, CorRestClientResponse* respP) { COR_CHECK_INT(rc, 0); __atomic_add_fetch(&delivered, 1, __ATOMIC_RELAXED); }

static void postNotifies(void)
{
  CorRestClientRequest req;

  corRestClientRequestInit(&req, CorVerbPost, receiverUrl, NULL);
  corRestClientRequestBody(&req, "n", 1);
  COR_CHECK_INT(corRestClientAsyncSend(&req, NULL, deliveredF, NULL), 0);
  corRestClientRequestCleanup(&req);
  __atomic_add_fetch(&posts, 1, __ATOMIC_RELAXED);
}

static volatile int noHeld;
static void* mallocNoHeld(size_t size)                              // no memory to remember a held connection (three pointers)
{
  if (size == 3 * sizeof(void*))
  {
    __atomic_add_fetch(&noHeld, 1, __ATOMIC_RELAXED);
    return NULL;
  }
  return __real_malloc(size);
}

COR_TEST(senderFull)
{
  static const PeerAnswer answers[] = { { "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n", PeerNext, "/n", .delayMs = 20 } };

  snprintf(receiverUrl, sizeof(receiverUrl), "http://127.0.0.1:%d/n", peerStart(answers, 1));
  corRestClientInit(10, 60, "test");
  EVERY_SERVER(s)
  {
    if (s == Mhd)
      continue;

    unsigned short peer = peerPort(NULL, 0);

    for (int mode = 0; mode < 2; mode++)
    {
      int fdV[3];

      posts     = 0;
      delivered = 0;
      COR_CHECK_INT(corRestClientAsyncInitLocal(1, 1), 0);
      corRestSetFinishCoroutineHook(yes);
      corRestSetPostResponseHook(postNotifies);
      start(1);
      port       = peerPort(&peer, 1);
      mallocMock = (mode == 1)? mallocNoHeld : NULL;
      for (int ix = 0; ix < 3; ix++)
        fdV[ix] = openAndSend("GET /get/1 HTTP/1.1\r\nHost: h\r\n\r\n");
      for (int round = 0; round < 3; round++)
      {
        for (int ix = 0; ix < 3; ix++)
        {
          answerRead(fdV[ix]);
          COR_CHECK(has("/get/1") && has("200 OK"));
          if (round < 2)
            send(fdV[ix], "GET /get/1 HTTP/1.1\r\nHost: h\r\n\r\n", sizeof("GET /get/1 HTTP/1.1\r\nHost: h\r\n\r\n") - 1, MSG_NOSIGNAL);
          else
            close(fdV[ix]);
        }
      }
      waitFor(&posts, 9);
      waitFor(&delivered, 9);
      mallocMock = NULL;
      corRestClientAsyncStop();
      corRestStop();
    }
    COR_CHECK(noHeld > 0);
  }
  peerStop();
}
#endif
#endif  // mocks


// ----------------------------------------------------------------------------------------------------------------------------
//
// Upgrades
//
static bool  refuseUpgrade;
static char  took[100];
static int   ctxValue;

static void take(int fd, const char* extra, int extraLen, CorRestUpgradeClose closeFn, void* closeArg, void* ctx)
{
  COR_CHECK(ctx == &ctxValue);
  snprintf(took, sizeof(took), "%.*s", extraLen, extra);
  send(fd, "now something else", 18, MSG_NOSIGNAL);
  shutdown(fd, SHUT_WR);
  closeFn(closeArg);
}

static CorRestUpgradeTake upgrade(const char* protocol, void** ctxP)
{
  corRestOutHeaderAdd("Upgrade", protocol);
  corRestOutHeaderAdd("Connection", "Upgrade");
  if (refuseUpgrade)
  {
    corRest.out.headerCount = 0;
    corRestProblem(403, "urn:t", "No", "not %s", protocol);
    return NULL;
  }
  *ctxP = &ctxValue;
  return take;
}

#define UPGRADE "GET /get HTTP/1.1\r\nHost: h\r\nConnection: Upgrade\r\nUpgrade: chat\r\n\r\n"

COR_TEST(upgrades)
{
  EVERY_SERVER(s)
  {
    corRestSetUpgradeHook(upgrade);
    start(1);
    COR_CHECK_INT(ask("GET /get HTTP/1.1\r\nHost: h\r\n" END), 200);
    COR_CHECK_INT(ask(UPGRADE "and more"), 101);
    COR_CHECK(has("Upgrade: chat\r\n") && has("\r\n\r\nnow something else"));

    refuseUpgrade = true;
    COR_CHECK_INT(askFor(UPGRADE, 300), 403);
    COR_CHECK(has("not chat"));
    refuseUpgrade = false;

    corRestSetUpgradeHook(NULL);
    COR_CHECK_INT(askFor(UPGRADE, 300), 200);
    corRestStop();
  }
}



#if COR_WITH_STREAM
// ----------------------------------------------------------------------------------------------------------------------------
//
// Responses over time
//

static void streamOpen(CorRestStream* sP, void* ctx)
{
  COR_CHECK(ctx == &ctxValue);
  streamP = sP;
  __atomic_add_fetch(&opened, 1, __ATOMIC_RELEASE);
}

static bool streamS(void)
{
  COR_CHECK(corRestStreamPossible());
  COR_CHECK(corRestStreamResponse(NULL, NULL) == false);
  COR_CHECK(corRestStreamResponse(streamOpen, &ctxValue));
  corRestOutHeaderAdd("Content-Type", "text/event-stream");
  return true;
}

#define STREAM "GET /stream HTTP/1.1\r\nHost: h\r\n" END

static int streamAsk(void)
{
  opened = 0;

  int fd = openAndSend(STREAM);

  waitFor(&opened, 1);
  return fd;
}

COR_TEST(streams)
{
  EVERY_SERVER(s)
  {
    start(1);

    int fd = streamAsk();

    peerSleepMs(20);
    COR_CHECK(corRestStreamWrite(streamP, "one,", 4));
    peerSleepMs(20);
    COR_CHECK(corRestStreamWrite(streamP, "", 0));
    COR_CHECK(corRestStreamWrite(streamP, "two,", 4));
    COR_CHECK(corRestStreamWrite(streamP, "three", 5));
    corRestStreamEnd(streamP);
    out[peerRead(fd, out, sizeof(out) - 1, 5000)] = 0;
    COR_CHECK(has("HTTP/1.1 200") && has("Content-Type: text/event-stream\r\n") && has("one,") && has("two,") && has("three"));
    COR_CHECK(has("\r\n0\r\n"));
    close(fd);

    //
    // The client leaves: a write says so, of nothing or of something
    //
    for (int ix = 0; ix < 2; ix++)
    {
      int n;

      fd = streamAsk();
      corRestStreamWrite(streamP, "x", 1);
      peerSleepMs(20);
      close(fd);
      peerSleepMs(20);
      for (n = 0; (n < 300) && corRestStreamWrite(streamP, "yy", (ix == 0)? 0 : 2); n++)
        peerSleepMs(10);
      COR_CHECK(n < 300);
      COR_CHECK(corRestStreamWrite(streamP, "yy", (ix == 0)? 0 : 2) == false);
      corRestStreamEnd(streamP);
    }

    //
    // A client that reads nothing: cut, 16 MB behind
    //
    char* mb = (char*) malloc(1024 * 1024);
    int   n;

    memset(mb, 'm', 1024 * 1024);
    fd = streamAsk();
    for (n = 0; (n < 100) && corRestStreamWrite(streamP, mb, 1024 * 1024); n++)
      ;
    COR_CHECK((n >= 15) && (n < 60));
    COR_CHECK(corRestStreamWrite(streamP, mb, 1) == false);
    corRestStreamEnd(streamP);
    close(fd);
    free(mb);
    corRestStop();
  }
}



#if defined(__linux__) && COR_HTTP_SERVER_MHD    // mocks
//
// A stream that never runs empty takes no more memory than what waits in it
//
static size_t        biggest;
static void*         reallocWatch(void* p, size_t size)
{
  if (testThread && (size > biggest))
    biggest = size;
  return __real_realloc(p, size);
}

COR_TEST(streamBuffer)
{
  EVERY_SERVER(s)
  {
    if (s == Builtin)                                                             // corHttp's
      continue;

    char* piece = (char*) malloc(60000);
    char* in    = (char*) malloc(400000);
    int   total = 0;

    memset(piece, 'p', 60000);
    testThread = true;
    start(1);

    int fd = streamAsk();

    reallocMock = reallocWatch;
    for (int ix = 0; ix < 100; ix++)                                              // 30 kB stay behind, after a while more than the socket's
      COR_CHECK(corRestStreamWrite(streamP, piece, 60000));
    for (int ix = 0; ix < 1000; ix++)
    {
      int n = (int) recv(fd, in, 60000, 0);

      COR_CHECK(n > 0);
      total += n;
      while (total >= 60000)
      {
        COR_CHECK(corRestStreamWrite(streamP, piece, 60000));
        total -= 60000;
      }
    }
    reallocMock = NULL;
    COR_CHECK(biggest <= 16 * 1024 * 1024);
    corRestStreamEnd(streamP);
    while (recv(fd, in, 400000, 0) > 0)
      ;
    close(fd);
    corRestStop();
    free(piece);
    free(in);
  }
}
#endif  // mocks
#else
static bool streamS(void)
{
  COR_CHECK(corRestStreamPossible() == false);
  COR_CHECK(corRestStreamResponse(NULL, NULL) == false);
  return getS();
}

COR_TEST(noStreams)
{
  EVERY_SERVER(s)
  {
    start(1);
    COR_CHECK_INT(ask("GET /stream HTTP/1.1\r\nHost: h\r\n" END), 200);
    corRestStop();
  }
}
#endif


// ----------------------------------------------------------------------------------------------------------------------------
//
// The second listener
//
COR_TEST(listeners)
{
  static const char* hostV[] = { "127.0.0.1", "::1" };

  EVERY_SERVER(s)
  {
    corRestSetUpgradeHook(upgrade);
    start(1);

    unsigned short first = port;

    if (s == Builtin)
      COR_CHECK_INT(corRestListen("127.0.0.1", 0, otherV, 1), -1);
    else
    {
      COR_CHECK_INT(corRestListen("no.such.host.invalid", 0, otherV, 1), -1);
      COR_CHECK_INT(corRestListen("192.0.2.1", 0, otherV, 1), -1);                // no address of this machine

      for (int ix = 0; ix < 2; ix++)
      {
        if (corRestListen(hostV[ix], 0, otherV, 1) != 0)
        {
          COR_CHECK_INT(ix, 1);                                                   // a machine without IPv6
          continue;
        }
        if (ix == 0)
        {
          port = peerPort(&first, 1);
          COR_CHECK_INT(ask("GET /other HTTP/1.1\r\nHost: h\r\n" END), 200);
          COR_CHECK_INT(ask("GET /get HTTP/1.1\r\nHost: h\r\n" END), 404);
          COR_CHECK_INT(askFor("GET /other HTTP/1.1\r\nHost: h\r\nConnection: Upgrade\r\nUpgrade: chat\r\n\r\n", 300), 200);
          port = first;
          COR_CHECK_INT(ask("GET /other HTTP/1.1\r\nHost: h\r\n" END), 404);
        }
        corRestStop();
        start(1);
        first = port;
      }
    }

    //
    // A port that is taken
    //
    corRestStop();

    unsigned short taken;
    int            fd = peerListenAny(&taken);

    COR_CHECK_INT(corRestInit(serviceV, 1, taken, 1), -1);
    COR_CHECK(corRestAsyncPoolUp() == false);
    close(fd);
    corRestSetUpgradeHook(NULL);
  }
}



//
// HTTPS: with a key and a certificate - with one of them no server at all, never one in the clear
//
COR_TEST(https)
{
  char* cert;
  char* key;

  peerCertificate(&cert, &key, NULL);
  EVERY_SERVER(s)
  {
    corRestHttpsServerCredentialsSet(key, NULL);
    COR_CHECK_INT(corRestInit(serviceV, 1, 0, 1), -1);
    corRestHttpsServerCredentialsSet(NULL, cert);
    COR_CHECK_INT(corRestInit(serviceV, 1, 0, 1), -1);
    corRestHttpsServerCredentialsSet(key, cert);
    if (s == Builtin)
      COR_CHECK_INT(corRestInit(serviceV, 1, 0, 1), -1);
    else
    {
      start(1);
      COR_CHECK(ask("GET /get HTTP/1.1\r\nHost: h\r\n" END) != 200);

      char                  url[100];
      CorRestClientRequest  req;
      CorRestClientResponse resp;

      snprintf(url, sizeof(url), "https://127.0.0.1:%d/get", port);
      corRestClientInit(10, 60, "test");
      COR_CHECK_INT(corRestClientTlsInit(), 0);
      corRestClientTlsInsecureSet(true);
      corRestClientRequestInit(&req, CorVerbGet, url, NULL);
      COR_CHECK_INT(corRestClientSend(&req, &resp), 0);
      COR_CHECK_INT(resp.statusCode, 200);
      COR_CHECK_INT(resp.bodyLen, 5);
      corRestClientResponseCleanup(&resp);
      corRestClientRequestCleanup(&req);
      corRestStop();
    }
    corRestHttpsServerCredentialsSet(NULL, NULL);
  }
  free(cert);
  free(key);
}



#if defined(__linux__)    // mocks
// ----------------------------------------------------------------------------------------------------------------------------
//
// The system refuses
//
#if COR_HTTP_SERVER_BUILTIN
static int  threadsLeft;
static int  threadSome(pthread_t* t, const pthread_attr_t* aP, void* (*fn)(void*), void* arg) { return (threadsLeft-- > 0)? __real_pthread_create(t, aP, fn, arg) : EAGAIN; }

COR_TEST(startFails)
{
  EVERY_SERVER(s)
  {
    if (s == Mhd)                                                                 // its threads are its own business
      continue;
    corRestHttpLoopsSet(3);
    for (int ix = 1; ix < 4; ix++)                                                // the first is the worker's
    {
      threadsLeft        = ix;
      pthread_createMock = threadSome;
      COR_CHECK_INT(corRestInit(serviceV, 1, 0, 1), -1);
      pthread_createMock = NULL;
      COR_CHECK_INT(peerPort(NULL, 0), 0);
    }
    corRestHttpLoopsSet(1);
    start(1);
    corRestStop();
  }
}
#endif



static volatile int allowed = -1;                  // allocations, of the server's threads; -1: all
static volatile int refused;
static bool  may(void)
{
  if (testThread || (__atomic_load_n(&allowed, __ATOMIC_RELAXED) == -1))
    return true;
  if (__atomic_fetch_sub(&allowed, 1, __ATOMIC_RELAXED) > 0)
    return true;
  __atomic_store_n(&allowed, 0, __ATOMIC_RELAXED);
  __atomic_add_fetch(&refused, 1, __ATOMIC_RELAXED);
  return false;
}
static void* mallocSome(size_t size)                                { return may()? __real_malloc(size) : NULL; }
static void* callocSome(size_t n, size_t size)                      { return may()? __real_calloc(n, size) : NULL; }
static void* reallocSome(void* p, size_t size)                      { return may()? __real_realloc(p, size) : NULL; }
static char* strdupSome(const char* str)                            { return may()? __real_strdup(str) : NULL; }
static char* corAllocSome(CorAlloc* kaP, unsigned long long size)   { return may()? __real_corAlloc(kaP, size) : NULL; }

COR_TEST(outOfMemory)
{
  static const char* requestV[] =
  {
    "POST /echo?a=1&b=2 HTTP/1.1\r\nHost: h\r\nContent-Type: text/plain\r\nX-1: 1\r\nX-2: 2\r\nContent-Length: 4\r\n" END "body",
    "GET /get/a%3Fb HTTP/1.1\r\nHost: h\r\n" END,
    UPGRADE,
#if COR_WITH_STREAM
    STREAM
#endif
  };

  testThread = true;
  corRestSetUpgradeHook(upgrade);
  EVERY_SERVER(s)
  {
    for (int mode = 0; mode < 2; mode++)
    {
      corRestSetCoroutineHook((mode == 1)? yes : NULL);
      corRestSetFinishCoroutineHook((mode == 1)? yes : NULL);
      start(1);
      for (unsigned int rx = 0; rx < sizeof(requestV) / sizeof(requestV[0]); rx++)
      {
        int n;

        if ((s == Builtin) && (rx == 2))                                          // below
          continue;
        for (n = 0; n < 200; n++)
        {
          refused        = 0;
          allowed        = n;
          opened         = 0;
          streamP        = NULL;
          mallocMock     = mallocSome;
          callocMock     = callocSome;
          reallocMock    = reallocSome;
          strdupMock     = strdupSome;
          corAllocMock   = corAllocSome;

          int fd = openAndSend(requestV[rx]);

          if (rx == 3)
          {
            for (int ix = 0; (ix < 50) && (opened == 0); ix++)
              peerSleepMs(1);
            if (streamP != NULL)
            {
              corRestStreamWrite(streamP, "xyz", 3);
              corRestStreamEnd(streamP);
            }
          }
          out[peerRead(fd, out, sizeof(out) - 1, 500)] = 0;
          allowed      = -1;
          mallocMock   = NULL;
          callocMock   = NULL;
          reallocMock  = NULL;
          strdupMock   = NULL;
          corAllocMock = NULL;
          close(fd);

          int status = (out[0] == 0)? 0 : atoi(&out[9]);

          if ((status == 200) && (rx == 0))
            COR_CHECK(has("\r\n\r\nbody"));
          if (refused == 0)
          {
            COR_CHECK_INT(status, (rx == 2)? 101 : 200);
            break;
          }
        }
        COR_CHECK(n < 200);
      }
      COR_CHECK_INT(ask("GET /get HTTP/1.1\r\nHost: h\r\n" END), 200);
      corRestStop();
    }
  }
}



#if COR_HTTP_SERVER_BUILTIN
static void* mallocNoUpgrade(size_t size)                           // no memory for the two pointers of an upgrade
{
  return (testThread || (size != 2 * sizeof(void*)))? __real_malloc(size) : NULL;
}

COR_TEST(upgradeOutOfMemory)
{
  testThread = true;
  corRestSetUpgradeHook(upgrade);
  EVERY_SERVER(s)
  {
    if (s == Mhd)                                                   // in the request's arena
      continue;
    start(1);
    mallocMock = mallocNoUpgrade;
    COR_CHECK_INT(askFor(UPGRADE, 300), 500);
    COR_CHECK(has("out of memory"));
    COR_CHECK(strstr(out, "Upgrade") == NULL);
    mallocMock = NULL;
    COR_CHECK_INT(ask(UPGRADE), 101);
    corRestStop();
  }
}
#endif



//
// The process is short of memory (corMemoryShort): a request on an open connection gets the 503 that is ready, and no
// connection is taken - libmicrohttpd closes it, corHttp leaves it waiting. Then there is memory again
//
COR_TEST(shortOfMemory)
{
  static const char* requestV[] =
  {
    "GET /get HTTP/1.1\r\nHost: h\r\n\r\n",
    "POST /echo HTTP/1.1\r\nHost: h\r\nContent-Type: text/plain\r\nContent-Length: 4\r\n\r\nbody"
  };

  EVERY_SERVER(s)
  {
    start(2);

    for (int rx = 0; rx < 2; rx++)
    {
      int fd = openAndSend("GET /get/1 HTTP/1.1\r\nHost: h\r\n\r\n");

      answerRead(fd);
      COR_CHECK(has("X-Path: /get/1\r\n"));

      atomic_store(&corMemoryWaiting, 1);
      send(fd, requestV[rx], strlen(requestV[rx]), MSG_NOSIGNAL);
      out[peerRead(fd, out, sizeof(out) - 1, 5000)] = 0;                                     // until it is closed
      COR_CHECK(has("HTTP/1.1 503 Service Unavailable\r\n") && has("Retry-After: 5\r\n") && has("onnection: close\r\n"));
      COR_CHECK(has("Content-Type: application/json\r\n") && has("\r\n\r\n{\"type\":\"about:blank\",\"title\":\"Service Unavailable\",\"status\":503,"));
      close(fd);

      fd = openAndSend("GET /get/2 HTTP/1.1\r\nHost: h\r\n" END);
      out[peerRead(fd, out, sizeof(out) - 1, 200)] = 0;
      COR_CHECK_INT(out[0], 0);

      atomic_store(&corMemoryWaiting, 0);
      if (s == Builtin)
      {
        out[peerRead(fd, out, sizeof(out) - 1, 5000)] = 0;
        COR_CHECK(has("X-Path: /get/2\r\n"));
      }
      close(fd);
    }

    COR_CHECK_INT(ask("GET /get HTTP/1.1\r\nHost: h\r\n" END), 200);
    corRestStop();
  }
}
#endif  // mocks


#if COR_HTTP_SERVER_MHD && COR_HTTP_SERVER_BUILTIN
COR_TEST(selectUnknown)
{
  COR_CHECK(corRestBackendSelect("another") == false);
}
#endif



//
// A body's length is an int
//
#if COR_HTTP_SERVER_MHD
static void* dataHugeBody(void)                                     // as if so much of the body were in already
{
  corRest.in.payloadSize = 0x7fffffff - 8200;
  return malloc(1);
}

COR_TEST(hugeBody)
{
  EVERY_SERVER(s)
  {
    if (s == Builtin)
      continue;
    corRestSetMaxRequestSize(0);
    corRestSetUserDataHooks(dataHugeBody, free);
    start(1);
    COR_CHECK_INT(ask("POST /echo HTTP/1.1\r\nHost: h\r\nContent-Type: text/plain\r\nContent-Length: 10\r\n" END "0123456789"), 413);
    COR_CHECK(has("exceeds 2 GiB"));
    corRestStop();
  }
}
#endif



//
// What is no HTTP: refused by the server itself
//
COR_TEST(noHttp)
{
  static const char* v[] = { "GET\r\n\r\n", "\r\n\r\nx y z\r\n\r\n", "GET /get HTTP/1.1\r\n\r\n", "GET /get HTTP/9.9\r\nHost: h\r\n\r\n", "POST /echo HTTP/1.1\r\nHost: h\r\nContent-Length: x\r\n\r\n", "GET /get HTTP/1.1\r\nHost: h\r\n: v\r\n\r\n" };

  EVERY_SERVER(s)
  {
    start(1);
    for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
      askFor(v[ix], 50);
    COR_CHECK_INT(ask("GET /get HTTP/1.1\r\nHost: h\r\n" END), 200);
    corRestStop();
  }
}



#if defined(__linux__)    // mocks
//
// The loops of the built-in server: more than there are places for connections, and starts that fail
//
#if COR_HTTP_SERVER_BUILTIN
static CorHttpStatus noShare(CorHttpServer* v, int n) { return (CorHttpStatus) (CorHttpOk + 1); }

COR_TEST(loops)
{
  if (serverUse(Builtin))
  {
    corRestHttpLoopsSet(64);
    start(1);
    for (int ix = 0; ix < 5; ix++)
      COR_CHECK_INT(ask("GET /get HTTP/1.1\r\nHost: h\r\n" END), 200);
    corRestStop();

    unsigned short taken;
    int            fd = peerListen(&taken);

    corRestHttpLoopsSet(3);
    COR_CHECK_INT(corRestInit(serviceV, 1, taken, 1), -1);
    close(fd);
    corHttpAcceptShareMock = noShare;
    COR_CHECK_INT(corRestInit(serviceV, 1, 0, 1), -1);
    corHttpAcceptShareMock = NULL;
    COR_CHECK_INT(peerPort(NULL, 0), 0);
    corRestHttpLoopsSet(1);
  }
}
#endif



#if COR_HTTP_SERVER_MHD
static struct MHD_Response* noUpgrade(MHD_UpgradeHandler handler, void* cls) { return NULL; }

COR_TEST(mhdNoUpgrade)
{
  if (serverUse(Mhd))
  {
    corRestSetUpgradeHook(upgrade);
    start(1);
    MHD_create_response_for_upgradeMock = noUpgrade;
    COR_CHECK_INT(askFor(UPGRADE, 300), 0);
    MHD_create_response_for_upgradeMock = NULL;
    COR_CHECK_INT(ask(UPGRADE), 101);
    corRestStop();
  }
}
#endif



#if COR_WITH_STREAM
#if COR_HTTP_SERVER_MHD
static struct MHD_Response* noStream(uint64_t size, size_t blockSize, MHD_ContentReaderCallback readF, void* cls, MHD_ContentReaderFreeCallback freeF) { return NULL; }

static void* endLater(void* arg)
{
  peerSleepMs(100);
  corRestStreamEnd(streamP);
  return NULL;
}

COR_TEST(mhdStreams)
{
  if (serverUse(Mhd))
  {
    start(1);
    MHD_create_response_from_callbackMock = noStream;
    close(streamAsk());
    COR_CHECK(streamP == NULL);
    MHD_create_response_from_callbackMock = NULL;

    //
    // No memory for what is written: the client is cut off, as one that is too far behind
    //
    int fd = streamAsk();

    refused     = 0;
    allowed     = 0;
    reallocMock = reallocSome;
    testThread  = false;
    COR_CHECK(corRestStreamWrite(streamP, "x", 1) == false);
    reallocMock = NULL;
    allowed     = -1;
    COR_CHECK(corRestStreamWrite(streamP, "x", 1) == false);
    corRestStreamEnd(streamP);
    out[peerRead(fd, out, sizeof(out) - 1, 5000)] = 0;
    COR_CHECK(strstr(out, "0\r\n\r\n") == NULL);
    close(fd);

    //
    // A stop waits for the stream to end
    //
    pthread_t tid;
    long long t0;

    fd = streamAsk();
    pthread_create(&tid, NULL, endLater, NULL);
    t0 = peerNowMs();
    corRestStop();
    COR_CHECK((peerNowMs() - t0 >= 50) && (peerNowMs() - t0 < 1500));
    pthread_join(tid, NULL);
    close(fd);
  }
}
#endif

#if COR_HTTP_SERVER_BUILTIN
static void* mallocNoStream(size_t size)  { return (size == sizeof(void*))? NULL : __real_malloc(size); }

COR_TEST(builtinNoStream)
{
  if (serverUse(Builtin))
  {
    start(1);
    mallocMock = mallocNoStream;
    int fd = streamAsk();
    mallocMock = NULL;
    COR_CHECK(streamP == NULL);
    out[peerRead(fd, out, sizeof(out) - 1, 5000)] = 0;
    COR_CHECK(has("\r\n0\r\n"));
    close(fd);
    corRestStop();
  }
}
#endif
#endif
#endif  // mocks
