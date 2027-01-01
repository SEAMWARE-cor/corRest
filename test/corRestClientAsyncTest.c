//
// FILE            corRestClientAsyncTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// The asynchronous sender: threads of its own, and as a coroutine of an event loop (local)
//
#include <dirent.h>                               // opendir, readdir
#include <errno.h>                                // errno, EBADF
#include <poll.h>                                 // POLLIN
#include <pthread.h>                              // pthread_create, pthread_join
#include <stdint.h>                               // uint64_t, uintptr_t
#include <stdio.h>                                // snprintf
#include <string.h>                               // memset, strstr
#include <unistd.h>                               // close

#include "corBase/corCo.h"                        // corCoCreate
#include "corBase/corCoLoop.h"                    // corCoLoopEvent, ...
#include "corBase/corLinux.h"                     // epoll_create1, epoll_wait
#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*
#include "corRest/corRestClientAsync.h"
#include "corRest/corRestWait.h"                  // corRestCoLoopInit

#include "mocks.h"                                // mallocMock, ...
#include "peer.h"                                 // peerStart, ...

static const PeerAnswer slowV[] = { { "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nab", PeerNext, "/slow", 0, 0, 100 },
                                    { "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nab", PeerNext, "/" } };

static unsigned short  port;
static int             ok;                        // answered well
static int             failed;
static char            order[200];                // the contexts, as they are answered
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;



static void answered(void* ctx, int rc, CorRestClientResponse* respP)
{
  pthread_mutex_lock(&lock);
  if ((rc == 0) && (respP->statusCode == 200) && (strcmp(respP->body, "ab") == 0))
    ++ok;
  else
    ++failed;
  if (ctx != NULL)
    strcat(order, (char*) ctx);
  pthread_mutex_unlock(&lock);
}

static int send_(const char* path, void* key, const char* ctx)
{
  CorRestClientRequest req;
  char                 url[100];

  snprintf(url, sizeof(url), "http://127.0.0.1:%d%s", port, path);
  corRestClientRequestInit(&req, CorVerbPost, url, NULL);
  corRestClientRequestHeader(&req, "X-One", "1");
  corRestClientRequestHeader(&req, "X-Null", NULL);
  corRestClientRequestBody(&req, "body", 4);
  corRestClientRequestTimeout(&req, 2000, 2000);

  int r = corRestClientAsyncSend(&req, key, answered, (void*) ctx);

  memset(url, 'x', sizeof(url));                                                  // what was handed over is a copy
  corRestClientRequestCleanup(&req);
  return r;
}

static void end(void)
{
  corRestClientInit(1, 1, NULL);
  peerStop();
}



COR_TEST(arguments)
{
  COR_CHECK(corRestClientAsyncOn() == false);
  COR_CHECK(corRestClientAsyncFull() == false);
  COR_CHECK_INT(send_("/", NULL, NULL), -1);
  corRestClientAsyncHere();                                                       // no sender: nothing
  corRestClientAsyncStop();

  COR_CHECK_INT(corRestClientAsyncInit(0, 1, 1), -1);
  COR_CHECK_INT(corRestClientAsyncInit(1, 0, 1), -1);
  COR_CHECK_INT(corRestClientAsyncInit(1, 2, 1), -1);
  COR_CHECK_INT(corRestClientAsyncInitLocal(0, 1), -1);
  COR_CHECK_INT(corRestClientAsyncInitLocal(2, 1), -1);

  COR_CHECK_INT(corRestClientAsyncInit(1, 1, 1), 0);
  COR_CHECK(corRestClientAsyncOn());
  COR_CHECK(corRestClientAsyncFull() == false);
  COR_CHECK_INT(corRestClientAsyncInit(1, 1, 1), -1);                             // there is one
  COR_CHECK_INT(corRestClientAsyncInitLocal(1, 1), -1);
  corRestClientAsyncHere();                                                       // not local: nothing
  corRestClientAsyncStop();
  COR_CHECK(corRestClientAsyncOn() == false);
}



#if defined(__linux__)
static int descriptors(void)
{
  int            n    = 0;
  DIR*           dirP = opendir("/proc/self/fd");
  struct dirent* eP;

  while ((eP = readdir(dirP)) != NULL)
    n += (eP->d_name[0] != '.');
  closedir(dirP);
  return n;
}

//
// The connections of a burst, idle for longer than the pool's time: closed, though no more is sent
//
COR_TEST(idleOnesClosed)
{
  port = peerStart(slowV, 2);
  corRestClientInit(20, 1, NULL);
  COR_CHECK_INT(corRestClientAsyncInit(2, 10, 20), 0);

  int before = descriptors();

  for (int ix = 0; ix < 10; ix++)
    COR_CHECK_INT(send_("/slow", NULL, NULL), 0);

  for (int ix = 0; (ix < 500) && (__atomic_load_n(&ok, __ATOMIC_RELAXED) < 10); ix++)
    usleep(10000);
  COR_CHECK_INT(ok, 10);
  COR_CHECK(descriptors() > before);

  for (int ix = 0; (ix < 1000) && (descriptors() > before); ix++)
    usleep(10000);
  COR_CHECK_INT(descriptors(), before);

  corRestClientAsyncStop();
  end();
}
#endif



COR_TEST(threads)
{
  port = peerStart(slowV, 2);
  corRestClientInit(30, 30, NULL);
  COR_CHECK_INT(corRestClientAsyncInit(2, 4, 8), 0);

  for (int ix = 0; ix < 40; ix++)
    COR_CHECK_INT(send_("/", NULL, NULL), 0);
  corRestClientAsyncStop();
  COR_CHECK_INT(ok, 40);
  COR_CHECK_INT(failed, 0);
  COR_CHECK(strstr(peerRequest(0), "X-One: 1\r\nX-Null: \r\nContent-Length: 4\r\n\r\nbody") != NULL);
  end();
}



//
// The requests of one key: one after another, in the order they were handed over; others meanwhile
//
COR_TEST(keys)
{
  int a;
  int b;

  port = peerStart(slowV, 2);
  corRestClientInit(30, 30, NULL);
  COR_CHECK_INT(corRestClientAsyncInit(1, 10, 20), 0);

  long long start = peerNowMs();

  send_("/slow", &a, "1");
  send_("/slow", &a, "2");
  send_("/",     &a, "3");
  send_("/",     &b, "x");
  send_("/",     &a, "4");
  corRestClientAsyncStop();
  COR_CHECK_STR(order, "x1234");
  COR_CHECK_INT(ok, 5);
  COR_CHECK(peerNowMs() - start >= 200);
  end();
}



COR_TEST(failures)
{
  int fd = peerListen(&port);

  close(fd);                                                                      // nobody there
  COR_CHECK_INT(corRestClientAsyncInit(1, 1, 5), 0);
  send_("/", NULL, NULL);
  send_("/", NULL, NULL);
  corRestClientAsyncStop();
  COR_CHECK_INT(failed, 2);
}



//
// A full queue: the caller waits for room - or for the sender to stop
//
static int   sentR;
static void* sendThread(void* arg)
{
  sentR = send_("/", NULL, (char*) arg);
  return NULL;
}

COR_TEST(full)
{
  pthread_t tid;

  port = peerStart(slowV, 2);
  COR_CHECK_INT(corRestClientAsyncInit(1, 1, 1), 0);
  send_("/slow", NULL, "1");

  long long start = peerNowMs();

  COR_CHECK_INT(send_("/slow", NULL, "2"), 0);
  COR_CHECK(peerNowMs() - start > 50);
  sentR = 7;
  pthread_create(&tid, NULL, sendThread, "3");
  peerSleepMs(20);
  corRestClientAsyncStop();
  pthread_join(tid, NULL);
  COR_CHECK_INT(sentR, -1);                                                       // not taken: the caller has it still
  COR_CHECK_INT(ok, 2);
  COR_CHECK_STR(order, "12");
  end();
}



// ----------------------------------------------------------------------------------------------------------------------------
//
// Local: on the event loop of this test
//
static int           epollFd;
static volatile bool loopEnd;
static volatile bool loopCancel;                                                  // end as a server does that is stopped first
static volatile int  coSent[4];
static bool          coFull;
static volatile bool loopStarted;

//
// stackKept - the stack a returned function had is the coroutine's own: nothing of the sender's writes to it, for some
// rounds of the loop
//
static bool stackChecked;
static bool stackChanged;

static __attribute__((noinline)) void stackKept(void)
{
  volatile unsigned char bytes[8000];
  void*                  handle = NULL;

  for (unsigned int ix = 0; ix < sizeof(bytes); ix++)
    bytes[ix] = 0x55;
  for (int round = 0; round < 20; round++)
    corCoLoopPark(&handle, 1);
  for (unsigned int ix = 0; ix < sizeof(bytes); ix++)
    stackChanged = stackChanged || (bytes[ix] != 0x55);
}

static void coSend(void* arg)                                                     // a request's coroutine of the loop
{
  int ix = (int) (long) arg;

  if (ix == 3)
    coFull = corRestClientAsyncFull();
  coSent[ix] = send_("/slow", NULL, (ix == 1)? "1" : (ix == 2)? "2" : "3");
  if (stackChecked)
    stackKept();
}

static void loopRound(void)
{
  struct epoll_event evV[16];
  int                ms = corCoLoopTimeoutMs();
  int                n  = epoll_wait(epollFd, evV, 16, ((ms >= 0) && (ms < 10))? ms : 10);

  for (int ix = 0; ix < n; ix++)
    corCoLoopEvent(evV[ix].data.ptr, evV[ix].events);
  corCoLoopExpire();
}

static void loopFinish(void)
{
  corCoLoopCancel();
  for (int ix = 0; (ix < 100) && corCoLoopPending(); ix++)
    corCoLoopExpire();
}

static void* loopThread(void* arg)
{
  bool sender = (arg != NULL);

  epollFd = epoll_create1(0);
  corRestCoLoopInit(epollFd);
  corRestClientAsyncHere();
  corRestClientAsyncHere();                                                       // it has started

  if (sender && (strcmp((char*) arg, "queued") == 0))
  {
    corCoLoopResume(corCoCreate(coSend, (void*) 1L));
    loopStarted = true;
    while (coSent[0] != 0)                                                        // another thread's
      loopRound();
    loopRound();
    corCoLoopResume(corCoCreate(coSend, (void*) 2L));
    corCoLoopResume(corCoCreate(coSend, (void*) 3L));
  }
  else if (sender)
  {
    for (long ix = 1; ix < 4; ix++)
      corCoLoopResume(corCoCreate(coSend, (void*) ix));
    coSent[0] = send_("/slow", NULL, "0");                                        // on the loop's own stack: no wait there
  }
  else
    loopStarted = true;

  while (loopEnd == false)
    loopRound();
  if (loopCancel)
    loopFinish();
  close(epollFd);
  return NULL;
}



COR_TEST(local)
{
  pthread_t tid;

  port = peerStart(slowV, 2);
  COR_CHECK_INT(corRestClientAsyncInitLocal(1, 5), 0);
  COR_CHECK(corRestClientAsyncOn());
  COR_CHECK_INT(send_("/slow", NULL, "a"), 0);                                    // before there is a loop: waits for it
  COR_CHECK(corRestClientAsyncFull() == false);
  pthread_create(&tid, NULL, loopThread, NULL);
  COR_CHECK_INT(send_("/", NULL, "b"), 0);
  COR_CHECK_INT(send_("/slow", NULL, "c"), 0);
  while (ok < 2)
    peerSleepMs(5);
  corRestClientAsyncStop();                                                       // with one on its way: it is finished
  COR_CHECK_INT(ok, 3);
  COR_CHECK_STR(order, "abc");
  loopEnd = true;
  pthread_join(tid, NULL);
  end();
}



//
// A full queue on the loop: its coroutines park and get their places in the order they came
//
COR_TEST(localFull)
{
  pthread_t tid;

  port = peerStart(slowV, 2);
  COR_CHECK_INT(corRestClientAsyncInitLocal(1, 1), 0);
  pthread_create(&tid, NULL, loopThread, "send");
  while (ok < 3)
    peerSleepMs(5);
  corRestClientAsyncStop();
  COR_CHECK_INT(coFull, true);
  COR_CHECK_INT(coSent[1], 0);
  COR_CHECK_INT(coSent[2], 0);
  COR_CHECK_INT(coSent[3], 0);
  COR_CHECK_INT(coSent[0], -1);
  COR_CHECK_STR(order, "123");
  loopEnd = true;
  pthread_join(tid, NULL);
  end();
}



//
// Stopped with coroutines parked: they are not left there
//
COR_TEST(localStopParked)
{
  pthread_t tid;

  port = peerStart(slowV, 2);
  COR_CHECK_INT(corRestClientAsyncInitLocal(1, 1), 0);
  pthread_create(&tid, NULL, loopThread, "send");
  while (peerRequests() == 0)
    peerSleepMs(5);
  coSent[2] = coSent[3] = 7;
  corRestClientAsyncStop();
  loopEnd = true;
  pthread_join(tid, NULL);
  COR_CHECK_INT(ok, 1);
  COR_CHECK_INT(coSent[2], -1);
  COR_CHECK_INT(coSent[3], -1);
  end();
}



//
// The loop stops first: what it had not started is answered as failed
//
COR_TEST(localLoopFirst)
{
  pthread_t tid;
  int       key;

  port = peerStart(slowV, 2);
  COR_CHECK_INT(corRestClientAsyncInitLocal(1, 9), 0);
  pthread_create(&tid, NULL, loopThread, NULL);
  for (int ix = 0; ix < 3; ix++)
    send_("/slow", &key, NULL);
  while (peerRequests() == 0)
    peerSleepMs(2);
  loopCancel = true;
  loopEnd    = true;
  pthread_join(tid, NULL);
  COR_CHECK_INT(send_("/", NULL, NULL), -1);
  corRestClientAsyncStop();
  COR_CHECK_INT(ok, 0);
  COR_CHECK_INT(failed, 3);
  end();
}



//
// Many with one key, and many keys: each key's in their order, as the places come free
//
COR_TEST(keysMany)
{
  static const PeerAnswer fastV[] = { { "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nab", PeerNext, "/", .delayMs = 5 } };
  int                     keyV[3];

  port = peerStart(fastV, 1);
  COR_CHECK_INT(corRestClientAsyncInit(1, 2, 100), 0);
  for (int ix = 0; ix < 30; ix++)
    COR_CHECK_INT(send_("/", &keyV[ix % 3], NULL), 0);
  corRestClientAsyncStop();
  COR_CHECK_INT(ok, 30);
  COR_CHECK_INT(failed, 0);
  end();
}



//
// Two threads, and sixteen keys with a request on its way each, whatever their addresses: eight a thread. A key's next goes
// where its first is, in order
//
static pthread_t tidV[80];
static int       lastV[80];
static int       stressNoV[80];
static int       unordered;
static int       moved;                           // answered on another thread than the key's one before

typedef struct KeyJob { int key; int no; } KeyJob;

static void answeredOn(void* ctx, int rc, CorRestClientResponse* respP)
{
  KeyJob* jP = (KeyJob*) ctx;

  pthread_mutex_lock(&lock);
  if (jP->no != lastV[jP->key] + 1)
    ++unordered;
  if ((jP->no > 1) && (pthread_equal(tidV[jP->key], pthread_self()) == 0))
    ++moved;
  lastV[jP->key] = jP->no;
  tidV[jP->key]  = pthread_self();
  ++ok;
  pthread_mutex_unlock(&lock);
}

COR_TEST(keysBalanced)
{
  void*                keyV[16];
  static KeyJob        jobV[16][3];
  CorRestClientRequest req;
  char                 url[100];
  int                  keys  = 0;
  int                  first = 0;

  //
  // Keys a hash of the address puts on one thread (corRestClientAsync.c: keyHash)
  //
  for (uint64_t k = 64; keys < 16; k += 64)
  {
    if ((((k * 0x9E3779B97F4A7C15ULL) >> 32) % 2) == 0)
      keyV[keys++] = (void*) (uintptr_t) k;
  }

  port = peerStart(slowV, 2);
  COR_CHECK_INT(corRestClientAsyncInit(2, 32, 100), 0);
  snprintf(url, sizeof(url), "http://127.0.0.1:%d/slow", port);

  for (int no = 1; no <= 3; no++)
  {
    for (int ix = 0; ix < 16; ix++)
    {
      jobV[ix][no - 1].key = ix;
      jobV[ix][no - 1].no  = no;
      corRestClientRequestInit(&req, CorVerbPost, url, NULL);
      corRestClientRequestTimeout(&req, 5000, 5000);
      COR_CHECK_INT(corRestClientAsyncSend(&req, keyV[ix], answeredOn, &jobV[ix][no - 1]), 0);
      corRestClientRequestCleanup(&req);
    }
  }

  corRestClientAsyncStop();

  for (int ix = 0; ix < 16; ix++)
    first += (pthread_equal(tidV[ix], tidV[0]) != 0) ? 1 : 0;

  COR_CHECK_INT(ok, 48);
  COR_CHECK_INT(unordered, 0);
  COR_CHECK_INT(moved, 0);
  COR_CHECK_INT(first, 8);
  end();
}



//
// Two threads, eight keys each; those of one have one request, those of the other six: four of these move, the order kept
//
static void keyJob(KeyJob* jP, int key, int no, void* keyP, const char* path)
{
  CorRestClientRequest req;
  char                 url[100];

  jP->key = key;
  jP->no  = no;
  snprintf(url, sizeof(url), "http://127.0.0.1:%d%s", port, path);
  corRestClientRequestInit(&req, CorVerbPost, url, NULL);
  corRestClientRequestTimeout(&req, 5000, 5000);
  if (corRestClientAsyncSend(&req, keyP, answeredOn, jP) != 0)
  {
    pthread_mutex_lock(&lock);
    ++failed;
    pthread_mutex_unlock(&lock);
  }
  corRestClientRequestCleanup(&req);
}

static int answeredN(void)
{
  pthread_mutex_lock(&lock);
  int n = ok + failed;
  pthread_mutex_unlock(&lock);

  return n;
}

COR_TEST(keysMove)
{
  static const PeerAnswer fastV[] = { { "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nab", PeerNext, "/", .delayMs = 20 } };
  static KeyJob           jobV[16][6];
  char                    keyV[16];
  int                     first  = 0;
  int                     answers = 0;

  port = peerStart(fastV, 1);
  COR_CHECK_INT(corRestClientAsyncInit(2, 32, 200), 0);

  for (int no = 1; no <= 6; no++)
  {
    for (int ix = 0; ix < 16; ix++)
    {
      if ((no == 1) || (ix % 2 == 0))                                             // the even keys: all on the first thread
      {
        keyJob(&jobV[ix][no - 1], ix, no, &keyV[ix], "/");
        ++answers;
      }
    }
  }

  for (int ms = 0; (answeredN() < answers) && (ms < 5000); ms++)                         // a loop that stops takes no key over
    peerSleepMs(1);
  corRestClientAsyncStop();

  for (int ix = 2; ix < 16; ix += 2)
    first += (pthread_equal(tidV[ix], tidV[0]) != 0) ? 1 : 0;

  COR_CHECK_INT(ok, answers);
  COR_CHECK_INT(moved, 4);
  COR_CHECK_INT(unordered, 0);
  COR_CHECK_INT(first, 3);                                                        // and key 0: four on each
  end();
}



//
// Four threads hand over, three send, eighty keys: every request is answered once, a key's in their order - those the stop
// finds waiting, too
//
static KeyJob stressV[4][1000];
static char   stressKeyV[80];

static void* stressThread(void* arg)
{
  int t = (int) (intptr_t) arg;

  for (int ix = 0; ix < 1000; ix++)
  {
    int key = (ix % 5 == 0) ? t * 20 + ix / 5 % 20 : t * 20 + ix % 2;             // two of its twenty have most

    stressV[t][ix].key = key;
    keyJob(&stressV[t][ix], key, ++stressNoV[key], &stressKeyV[key], "/");
  }

  return NULL;
}

static void stress(int queueMax, int stopAt)
{
  static const PeerAnswer fastV[] = { { "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nab", PeerNext, "/" } };
  pthread_t               tV[4];

  port = peerStart(fastV, 1);
  corRestClientInit(30, 30, NULL);
  COR_CHECK_INT(corRestClientAsyncInit(3, 16, queueMax), 0);
  for (int t = 0; t < 4; t++)
    pthread_create(&tV[t], NULL, stressThread, (void*) (intptr_t) t);

  while (answeredN() < stopAt)
    peerSleepMs(1);

  for (int t = 0; t < 4; t++)
    pthread_join(tV[t], NULL);

  long long start = peerNowMs();

  corRestClientAsyncStop();
  COR_CHECK(peerNowMs() - start < 4000);                                          // finished, not given up
  COR_CHECK_INT(ok, 4000);
  COR_CHECK_INT(failed, 0);
  COR_CHECK_INT(unordered, 0);
  end();
}

COR_TEST(keysStress)     { stress(5000, 0);   }
COR_TEST(keysStressFull) { stress(40,   500); }                                   // a full queue: those who hand over wait



COR_TEST(localParkedLoopFirst)
{
  pthread_t tid;

  port = peerStart(slowV, 2);
  COR_CHECK_INT(corRestClientAsyncInitLocal(1, 1), 0);
  loopCancel   = true;
  loopEnd      = true;
  stackChecked = true;
  coSent[1] = coSent[2] = coSent[3] = 7;
  pthread_create(&tid, NULL, loopThread, "send");
  pthread_join(tid, NULL);
  corRestClientAsyncStop();
  COR_CHECK_INT(coSent[1], 0);
  COR_CHECK_INT(coSent[2], -1);
  COR_CHECK_INT(coSent[3], -1);
  COR_CHECK(stackChanged == false);
  COR_CHECK_INT(failed, 1);
  end();
}



//
// The same, when the sender has had work since it parked: the loop ends that one's wait before the sender's
//
COR_TEST(localParkedLoopLater)
{
  pthread_t tid;

  port = peerStart(slowV, 2);
  COR_CHECK_INT(corRestClientAsyncInitLocal(1, 2), 0);
  loopCancel   = true;
  stackChecked = true;
  coSent[0] = coSent[1] = coSent[2] = coSent[3] = 7;
  pthread_create(&tid, NULL, loopThread, "queued");
  while (loopStarted == false)
    peerSleepMs(1);
  coSent[0] = send_("/slow", NULL, "0");
  while (peerRequests() < 2)
    peerSleepMs(2);
  peerSleepMs(20);
  loopEnd = true;
  pthread_join(tid, NULL);
  corRestClientAsyncStop();
  COR_CHECK_INT(coSent[1], 0);
  COR_CHECK_INT(coSent[2], 0);
  COR_CHECK_INT(coSent[3], -1);
  COR_CHECK(stackChanged == false);
  COR_CHECK_INT(ok, 1);
  COR_CHECK_INT(failed, 2);
  end();
}



//
// A receiver that takes a request and never answers, a queue of one key: each would take its whole timeout, one after the
// other. The stop gives them 5 seconds, then the rest fails - every one of them answered
//
static const PeerAnswer muteV[] = { { NULL, PeerMute, "/" } };

COR_TEST(stopReceiverSilent)
{
  port = peerStart(muteV, 1);
  COR_CHECK_INT(corRestClientAsyncInit(1, 10, 100), 0);
  for (int ix = 0; ix < 20; ix++)
    send_("/", &port, NULL);

  long long start = peerNowMs();

  corRestClientAsyncStop();
  COR_CHECK(peerNowMs() - start < 8000);
  COR_CHECK(corRestClientAsyncOn() == false);
  COR_CHECK_INT(failed, 20);
  end();
}



//
// The same with the local sender: its loop runs on after the 5 seconds, and ends them when it stops
//
COR_TEST(localStopReceiverSilent)
{
  pthread_t tid;

  port = peerStart(muteV, 1);
  COR_CHECK_INT(corRestClientAsyncInitLocal(10, 100), 0);
  loopCancel = true;
  pthread_create(&tid, NULL, loopThread, NULL);
  while (loopStarted == false)
    peerSleepMs(1);
  for (int ix = 0; ix < 20; ix++)
    send_("/", &port, NULL);

  long long start = peerNowMs();

  corRestClientAsyncStop();
  COR_CHECK(peerNowMs() - start < 8000);
  COR_CHECK(corRestClientAsyncOn() == true);
  loopEnd = true;
  pthread_join(tid, NULL);
  corRestClientAsyncStop();
  COR_CHECK(corRestClientAsyncOn() == false);
  COR_CHECK_INT(failed, 20);
  end();
}



COR_TEST(localNoLoop)
{
  COR_CHECK_INT(corRestClientAsyncInitLocal(1, 5), 0);
  COR_CHECK_INT(send_("/", NULL, NULL), 0);
  corRestClientAsyncStop();
  COR_CHECK_INT(failed, 1);
}



#if defined(__linux__)    // mocks
// ----------------------------------------------------------------------------------------------------------------------------
//
// What the system refuses
//
static int   left;
static int   noEpoll(int flags)                                                           { return (left-- > 0)? __real_epoll_create1(flags) : -1; }
static int   noEventfd(unsigned int count, int flags)                                     { return (left-- > 0)? __real_eventfd(count, flags) : -1; }
static int   noEpollCtl(int e, int op, int fd, struct epoll_event* evP)                   { return (left-- > 0)? __real_epoll_ctl(e, op, fd, evP) : -1; }
static int   noThread(pthread_t* t, const pthread_attr_t* aP, void* (*fn)(void*), void* arg) { return (left-- > 0)? __real_pthread_create(t, aP, fn, arg) : EAGAIN; }
static void* noCalloc(size_t n, size_t size)                                              { return NULL; }
static void* noMalloc(size_t size)                                                        { return NULL; }
static CorCo* noCo(void (*fn)(void*), void* arg)                                          { return NULL; }

COR_TEST(initFails)
{
  for (int ix = 0; ix < 8; ix++)
  {
    left = ix % 2;                                                                // the first, or the second thread's
    if (ix / 2 == 0)      epoll_create1Mock  = noEpoll;
    else if (ix / 2 == 1) eventfdMock        = noEventfd;
    else if (ix / 2 == 2) epoll_ctlMock      = noEpollCtl;
    else                  pthread_createMock = noThread;

    COR_CHECK_INT(corRestClientAsyncInit(2, 1, 1), -1);
    epoll_create1Mock  = NULL;
    eventfdMock        = NULL;
    epoll_ctlMock      = NULL;
    pthread_createMock = NULL;
    COR_CHECK(corRestClientAsyncOn() == false);
  }

  callocMock = noCalloc;
  COR_CHECK_INT(corRestClientAsyncInit(2, 1, 1), -1);
  COR_CHECK_INT(corRestClientAsyncInitLocal(1, 1), -1);
  callocMock = NULL;

  left        = 0;
  eventfdMock = noEventfd;
  COR_CHECK_INT(corRestClientAsyncInitLocal(1, 1), -1);
  eventfdMock = NULL;

  COR_CHECK_INT(corRestClientAsyncInit(2, 1, 1), 0);                              // it can be had later
  corRestClientAsyncStop();
}



COR_TEST(sendRefused)
{
  int key;

  port = peerStart(slowV, 2);
  corRestClientInit(4, 30, NULL);
  COR_CHECK_INT(corRestClientAsyncInit(1, 2, 5), 0);
  send_("/", NULL, NULL);                                                         // a connection in the pool
  while (ok < 1)
    peerSleepMs(2);
  peerSleepMs(20);

  mallocMock = noMalloc;
  COR_CHECK_INT(send_("/", NULL, NULL), -1);
  mallocMock = NULL;

  corCoCreateMock = noCo;                                                         // no stack for a coroutine: sent without one
  COR_CHECK_INT(send_("/", NULL, NULL), 0);
  while (ok < 2)
    peerSleepMs(2);
  corCoCreateMock = NULL;
  peerSleepMs(20);

  callocMock = noCalloc;                                                          // no memory for the key: sent without its order
  COR_CHECK_INT(send_("/", &key, NULL), 0);
  while (ok < 3)
    peerSleepMs(2);
  callocMock = NULL;
  corRestClientAsyncStop();
  COR_CHECK_INT(ok, 3);
  end();
}



COR_TEST(localNoCoroutine)
{
  COR_CHECK_INT(corRestClientAsyncInitLocal(1, 5), 0);
  corCoCreateMock = noCo;
  corRestClientAsyncHere();
  corCoCreateMock = NULL;
  COR_CHECK_INT(send_("/", NULL, NULL), -1);                                      // the caller sends it itself
  corRestClientAsyncStop();
}



static int badWait(int e, struct epoll_event* evV, int n, int timeoutMs)
{
  errno = EBADF;
  return -1;
}

COR_TEST(loopFails)
{
  epoll_waitMock = badWait;
  COR_CHECK_INT(corRestClientAsyncInit(1, 1, 1), 0);
  peerSleepMs(50);                                                                // its thread has ended
  COR_CHECK_INT(send_("/", NULL, NULL), -1);
  corRestClientAsyncStop();
  epoll_waitMock = NULL;
}
#endif  // mocks
