//
// FILE            corRestResolveTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// Waits (corRestWait.c) and name lookups (corRestResolve.c), on a thread and inside a coroutine; corRestFetch
//
#include <errno.h>                                // errno, EINTR
#include <netdb.h>                                // getaddrinfo, freeaddrinfo
#include <poll.h>                                 // POLLIN
#include <pthread.h>                              // pthread_kill
#include <signal.h>                               // sigaction
#include <stdio.h>                                // fopen, snprintf
#include <stdlib.h>                               // calloc, mkdtemp
#include <string.h>                               // memset, strcmp
#include <unistd.h>                               // pipe, close

#include "corAlloc/corAllocBufferInit.h"          // corAllocBufferInit
#include "corAlloc/corAllocBufferReset.h"         // corAllocBufferReset
#include "corBase/corCo.h"                        // corCoCreate
#include "corBase/corCoLoop.h"                    // corCoLoopEvent, ...
#include "corBase/corLinux.h"                     // epoll_create1, epoll_wait
#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*
#include "corRest/corRest.h"                      // corRestP
#include "corRest/corRestFetch.h"
#include "corRest/corRestResolve.h"
#include "corRest/corRestWait.h"

#include "mocks.h"                                // getaddrinfoMock, ...
#include "peer.h"                                 // peerStart, ...



// ----------------------------------------------------------------------------------------------------------------------------
//
// An event loop for a coroutine
//
static int epollFd = -1;

static void coRun(void (*fn)(void*), void* arg, bool* doneP)
{
  if (epollFd == -1)
  {
    epollFd = epoll_create1(0);
    corRestCoLoopInit(epollFd);
  }

  corCoLoopResume(corCoCreate(fn, arg));

  while (*doneP == false)
  {
    struct epoll_event evV[4];
    int                ms = corCoLoopTimeoutMs();
    int                n  = epoll_wait(epollFd, evV, 4, ((ms >= 0) && (ms < 50))? ms : 50);

    for (int ix = 0; ix < n; ix++)
      corCoLoopEvent(evV[ix].data.ptr, evV[ix].events);
    corCoLoopExpire();
  }
}



static void onSignal(int sig) { }

static pthread_t mainTid;
static void* signaller(void* arg)
{
  for (int ix = 0; ix < 5; ix++)
  {
    peerSleepMs(10);
    pthread_kill(mainTid, SIGUSR1);
  }
  return NULL;
}

COR_TEST(waitThread)
{
  int              fdV[2];
  short            revents = 0;
  struct sigaction sa;
  pthread_t        tid;

  COR_CHECK_INT(pipe(fdV), 0);
  COR_CHECK_INT(corRestWaitFd(fdV[1], POLLOUT, 0, &revents), 1);
  COR_CHECK_INT(revents, POLLOUT);

  memset(&sa, 0, sizeof(sa));                                                     // interrupted, it waits on - as long as it was told to
  sa.sa_handler = onSignal;
  sigaction(SIGUSR1, &sa, NULL);
  mainTid = pthread_self();
  pthread_create(&tid, NULL, signaller, NULL);

  long long start = peerNowMs();

  COR_CHECK_INT(corRestWaitFd(fdV[0], POLLIN, 100, NULL), 0);
  COR_CHECK(peerNowMs() - start >= 95);
  COR_CHECK(peerNowMs() - start < 1000);
  pthread_join(tid, NULL);

  COR_CHECK_INT(write(fdV[1], "x", 1), 1);
  COR_CHECK_INT(corRestWaitFd(fdV[0], POLLIN, -1, NULL), 1);
}



#if defined(__linux__)    // mocks
//
// Interrupted at once: it waits on. Interrupted when the time is over: the wait is, too
//
static int polls;
static int pollInterrupted(struct pollfd* fdV, nfds_t n, int timeoutMs)
{
  if (++polls > 1)
    peerSleepMs(timeoutMs + 5);
  errno = EINTR;
  return -1;
}

COR_TEST(waitInterrupted)
{
  pollMock = pollInterrupted;
  COR_CHECK_INT(corRestWaitFd(0, POLLIN, 1000, NULL), 0);
  pollMock = NULL;
  COR_CHECK_INT(polls, 2);
}
#endif  // mocks


//
// The request of a coroutine is bound to the thread again when its wait is over
//
static CorRestState*   stateP;
static int             waitFdV[2];
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static bool            coDone;

static void coWaiter(void* arg)
{
  corRestP = stateP;
  COR_CHECK_INT(corRestWaitFd(waitFdV[0], POLLIN, 20, NULL), 0);
  COR_CHECK(corRestP == stateP);

  corRestMutexLock(&mutex);
  COR_CHECK(corRestP == stateP);
  pthread_mutex_unlock(&mutex);

  void* handle = NULL;

  COR_CHECK_INT(corRestPark(&handle, 10), 0);
  COR_CHECK(corRestP == stateP);
  coDone = true;
}

static void* mutexHolder(void* arg)
{
  pthread_mutex_lock(&mutex);
  peerSleepMs(50);
  pthread_mutex_unlock(&mutex);
  return NULL;
}

COR_TEST(waitCoroutine)
{
  pthread_t tid;

  COR_CHECK_INT(pipe(waitFdV), 0);
  stateP = (CorRestState*) calloc(1, sizeof(CorRestState));
  pthread_create(&tid, NULL, mutexHolder, NULL);
  peerSleepMs(10);
  coRun(coWaiter, NULL, &coDone);
  COR_CHECK(corRestP == NULL);                                                    // not on the loop
  pthread_join(tid, NULL);
  free(stateP);
}



#if defined(__linux__)    // mocks
// ----------------------------------------------------------------------------------------------------------------------------
//
// Name lookups
//
static pthread_t       lookupTid;                                                 // the thread the lookup ran on
static int             lookupMs;
static char            lookupHost[100];
static struct addrinfo aHints;

static int lookup(const char* host, const char* port, const struct addrinfo* hintsP, struct addrinfo** resPP)
{
  lookupTid = pthread_self();
  snprintf(lookupHost, sizeof(lookupHost), "%s", (host != NULL)? host : "(null)");
  peerSleepMs(lookupMs);

  if ((host != NULL) && (strcmp(host, "none.example.org") == 0))
    return EAI_NONAME;
  return __real_getaddrinfo("127.0.0.1", port, hintsP, resPP);
}
#endif  // mocks


typedef struct Ask
{
  const char* host;
  const char* port;
  int         r;
  bool        address;
  bool        thread;                                                             // looked up on another thread
  bool        done;
} Ask;

#if defined(__linux__)    // mocks
static void coResolve(void* arg)
{
  Ask*             aP   = (Ask*) arg;
  struct addrinfo* resP = NULL;

  aP->r       = corRestResolve(aP->host, aP->port, &aHints, &resP);
  aP->address = (resP != NULL);
  aP->thread  = (pthread_equal(lookupTid, pthread_self()) == 0);
  if (resP != NULL)
    freeaddrinfo(resP);
  aP->done = true;
}

static Ask askInCoroutine(const char* host, const char* port)
{
  Ask ask = { host, port, 7, false, false, false };

  coRun(coResolve, &ask, &ask.done);
  return ask;
}

COR_TEST(resolve)
{
  Ask ask = { "127.0.0.1", "80", 7, false, false, false };

  aHints.ai_family   = AF_INET;
  aHints.ai_socktype = SOCK_STREAM;
  getaddrinfoMock    = lookup;

  coResolve(&ask);                                                                // on a thread: here
  COR_CHECK_INT(ask.r, 0);
  COR_CHECK_INT(ask.thread, false);

  ask = askInCoroutine("a.example.org", "80");                                           // in a coroutine: on a thread of its own
  COR_CHECK_INT(ask.r, 0);
  COR_CHECK(ask.address);
  COR_CHECK(ask.thread);
  COR_CHECK_STR(lookupHost, "a.example.org");

  ask = askInCoroutine("a.example.org", NULL);
  COR_CHECK_INT(ask.r, 0);

  ask = askInCoroutine("none.example.org", "80");
  COR_CHECK_INT(ask.r, EAI_NONAME);
  COR_CHECK(ask.address == false);

  static const char* v[] = { "localhost", "127.0.0.1", "::1" };                    // nobody to ask

  for (int ix = 0; ix < 3; ix++)
  {
    ask = askInCoroutine(v[ix], "80");
    COR_CHECK_INT(ask.r, 0);
    COR_CHECK_INT(ask.thread, false);
  }
}



//
// The coroutine gives up first: the thread frees what it found
//
static int waitNothing(int fd, short events, int timeoutMs, short* reventsP) { return 0; }

COR_TEST(resolveTimeout)
{
  Ask ask = { "a.example.org", "80", 7, false, false, false };

  aHints.ai_family = AF_INET;
  getaddrinfoMock  = lookup;
  lookupMs         = 30;
  corRestCoWaitSet(waitNothing);
  corCoResume(corCoCreate(coResolve, &ask));
  COR_CHECK_INT(ask.r, EAI_AGAIN);
  COR_CHECK(ask.address == false);
  peerSleepMs(100);
}



static void* noCalloc(size_t n, size_t size)                                                 { return NULL; }
static int   noEventfd(unsigned int count, int flags)                                        { return -1; }
static int   noThread(pthread_t* t, const pthread_attr_t* aP, void* (*fn)(void*), void* arg) { return EAGAIN; }
static int   strdupsLeft;
static char* strdupSome(const char* s)                                                       { return (strdupsLeft-- > 0)? __real_strdup(s) : NULL; }

COR_TEST(resolveNoThread)
{
  aHints.ai_family = AF_INET;
  getaddrinfoMock  = lookup;

  for (int ix = 0; ix < 5; ix++)                                                  // looked up here, with the name it has
  {
    if (ix == 0)      callocMock         = noCalloc;
    else if (ix == 1) eventfdMock        = noEventfd;
    else if (ix == 2) pthread_createMock = noThread;
    else              strdupMock         = strdupSome;
    strdupsLeft = ix - 3;

    Ask ask = askInCoroutine("a.example.org", "80");

    callocMock         = NULL;
    eventfdMock        = NULL;
    pthread_createMock = NULL;
    strdupMock         = NULL;
    COR_CHECK_INT(ask.r, 0);
    COR_CHECK_INT(ask.thread, false);
    COR_CHECK_STR(lookupHost, "a.example.org");
  }
}



#endif  // mocks



#if COR_WITH_JWT          // corRestFetch is for the keys
// ----------------------------------------------------------------------------------------------------------------------------
//
// corRestFetch
//
static CorAlloc ka;
static char     kaBuf[4096];
static char     err[300];

#if defined(__linux__)    // mocks
static char*    noAlloc(CorAlloc* kaP, unsigned long long size)
{
  corAllocMock = NULL;
  return NULL;
}

COR_TEST(fetchFile)
{
  char  dir[] = "/tmp/corRestXXXXXX";
  char  path[100];
  char  uri[120];
  char* text;

  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 4096, NULL, "test");
  COR_CHECK(mkdtemp(dir) != NULL);
  snprintf(path, sizeof(path), "%s/a", dir);
  snprintf(uri, sizeof(uri), "file://%s", path);

  COR_CHECK(corRestFetch(path, &ka, err, sizeof(err)) == NULL);
  COR_CHECK(strstr(err, "cannot open") != NULL);

  FILE* fP = fopen(path, "w");
  fputs("text", fP);
  fclose(fP);
  text = corRestFetch(path, &ka, err, sizeof(err));
  COR_CHECK_STR((text != NULL)? text : "(null)", "text");
  text = corRestFetch(uri, &ka, err, sizeof(err));
  COR_CHECK_STR((text != NULL)? text : "(null)", "text");

  err[0] = 0;
  COR_CHECK(corRestFetch(dir, &ka, err, sizeof(err)) == NULL);                    // a directory
  COR_CHECK(strstr(err, "cannot read") != NULL);

  err[0]       = 0;
  corAllocMock = noAlloc;
  COR_CHECK(corRestFetch(path, &ka, err, sizeof(err)) == NULL);
  COR_CHECK(err[0] != 0);
  unlink(path);
  rmdir(dir);
  corAllocBufferReset(&ka, false);
}
#endif  // mocks


COR_TEST(fetchUrl)
{
  static const PeerAnswer answers[] =
  {
    { "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\ntext", PeerNext, "/a" }, { "HTTP/1.1 204 No\r\n\r\n", PeerNext, "/b" }, { "HTTP/1.1 404 No\r\nContent-Length: 1\r\n\r\nx", PeerNext, "/c" },
    { NULL, PeerClose, "/d" }
  };
  static const char* errorV[] = { "", ": no body", ": 404", ": Connection closed" };
  unsigned short     port     = peerStart(answers, 4);
  char               url[100];
  char*              text;

  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 4096, NULL, "test");
  for (int ix = 0; ix < 4; ix++)
  {
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/%c", port, 'a' + ix);
    text = corRestFetch(url, &ka, err, sizeof(err));
    COR_CHECK_STR((text != NULL)? text : "(null)", (ix == 0)? "text" : "(null)");
    if (strstr(err, errorV[ix]) == NULL)
      COR_CHECK_STR(err, errorV[ix]);
  }

  COR_CHECK(strstr(peerRequest(0), "Accept: application/json\r\n") != NULL);

  char* full = corRestFetch("https://u:secret@127.0.0.1:1/", &ka, err, sizeof(err));

  COR_CHECK(full == NULL);
  COR_CHECK(strstr(err, "secret") == NULL);
  corAllocBufferReset(&ka, false);
  peerStop();
}



#if defined(__linux__)    // mocks
static int   allocsLeft;
static char* allocSome(CorAlloc* kaP, unsigned long long size) { return (allocsLeft-- > 0)? __real_corAlloc(kaP, size) : NULL; }

COR_TEST(fetchOutOfMemory)
{
  static const PeerAnswer answers[] = { { "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\ntext", PeerNext, "/" } };
  char                    url[100];

  snprintf(url, sizeof(url), "http://127.0.0.1:%d/", peerStart(answers, 1));
  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 4096, NULL, "test");
  for (int allowed = 0; allowed < 2; allowed++)
  {
    err[0]       = 0;
    allocsLeft   = allowed;
    corAllocMock = allocSome;
    COR_CHECK(corRestFetch(url, &ka, err, sizeof(err)) == NULL);
    corAllocMock = NULL;
    COR_CHECK(err[0] != 0);
  }
  corAllocBufferReset(&ka, false);
  peerStop();
}
#endif  // mocks
#endif  // COR_WITH_JWT
