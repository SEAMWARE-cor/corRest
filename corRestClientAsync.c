//
// FILE            corRestClientAsync.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include <stdlib.h>                              // malloc, calloc, free
#include <string.h>                              // memset, memcpy, strlen
#include <stdbool.h>                             // bool, true, false
#include <stdint.h>                              // uint64_t, uintptr_t
#include <unistd.h>                              // read, close
#include <errno.h>                               // errno, EINTR
#include <pthread.h>                             // pthread_*

#include "corBase/corLinux.h"                    // epoll_create1, epoll_ctl, epoll_wait, eventfd, corEventfdSignal (macOS: kqueue, a pipe)
#include "corBase/corCo.h"                       // corCoCreate
#include "corBase/corCoLoop.h"                   // corCoLoopEvent, corCoLoopExpire, corCoLoopResume, corCoLoopTimeoutMs
#include "corLog/corLog.h"                       // COR_E

#include "corRest/corRestWait.h"                 // corRestCoLoopInit
#include "corRest/corRestClient.h"               // corRestClientRequestInit, corRestClientSend, ...
#include "corRest/corRestClientAsync.h"          // own interface



// -----------------------------------------------------------------------------
//
// AsyncJob - one request handed over: a copy of it, in one block (the struct, then the header vector, then
// the strings)
//
typedef struct AsyncJob
{
  struct AsyncJob*  next;                        // in the loop's queue, or in its key's waiting list
  struct AsyncLoop* loopP;
  void*             key;                         // the order key - NULL: none
  CorRestVerb       verb;
  char*             url;
  char**            headerV;                     // name, value, name, value, ...
  int               headerN;                     // pairs
  char*             body;                        // NULL: none
  int               bodyLen;
  int               connectMs;
  int               requestMs;
  CorRestAsyncDone  doneF;
  void*             ctx;
} AsyncJob;



// -----------------------------------------------------------------------------
//
// AsyncLoop - one thread of the sender
//
typedef struct AsyncKey
{
  void*             key;
  AsyncJob*         waitHead;                    // the key's requests handed over after the one on its way
  AsyncJob*         waitTail;
  struct AsyncKey*  next;                        // in its bucket
} AsyncKey;

#define KEY_BUCKETS 1024

typedef struct AsyncLoop
{
  pthread_t        tid;
  int              epollFd;
  int              wakeFd;                       // written to hand the loop new jobs, or to stop it
  pthread_mutex_t  mutex;
  pthread_cond_t   room;                         // signalled when outstanding drops
  AsyncJob*        head;                         // handed over, not yet started
  AsyncJob*        tail;
  int              outstanding;                  // handed over and not finished (waiting + on their way)
  int              running;                      // on their way (a coroutine each) - the loop's thread only
  AsyncJob*        readyHead;                    // a key's next, ready to start - the loop's thread only
  AsyncJob*        readyTail;
  AsyncKey*        keyV[KEY_BUCKETS];            // the keys with a request on its way - the loop's thread only
  bool             stopping;
} AsyncLoop;

static AsyncLoop*    loopV     = NULL;
static int           loopN     = 0;
static int           queueMax  = 0;
static int           inFlightMax = 0;
static unsigned int  nextLoop  = 0;              // round robin over the loops



// -----------------------------------------------------------------------------
//
// keyHash / keyLookup - the keys with a request on its way, of one loop
//
static unsigned int keyHash(void* key)
{
  uintptr_t k = (uintptr_t) key;

  return (unsigned int) ((k >> 4) ^ (k >> 16));
}

static AsyncKey** keyLookup(AsyncLoop* lP, void* key)
{
  AsyncKey** kPP = &lP->keyV[keyHash(key) % KEY_BUCKETS];

  while ((*kPP != NULL) && ((*kPP)->key != key))
    kPP = &(*kPP)->next;

  return kPP;                                    // *kPP NULL: the key has nothing on its way
}



// -----------------------------------------------------------------------------
//
// jobRun - one request, in a coroutine of the loop: sent, its answer handed to the caller's function
//
// A request with an order key: the next one of its key, if any, is made ready - the loop starts it
//
static void jobRun(void* arg)
{
  AsyncJob*              jobP = (AsyncJob*) arg;
  AsyncLoop*             lP   = jobP->loopP;
  void*                  key  = jobP->key;
  CorRestClientRequest   req;
  CorRestClientResponse  resp;

  memset(&resp, 0, sizeof(resp));
  corRestClientRequestInit(&req, jobP->verb, jobP->url, NULL);

  for (int ix = 0; ix < jobP->headerN; ix++)
    corRestClientRequestHeader(&req, jobP->headerV[2 * ix], jobP->headerV[2 * ix + 1]);

  if (jobP->body != NULL)
    corRestClientRequestBody(&req, jobP->body, jobP->bodyLen);

  corRestClientRequestTimeout(&req, jobP->connectMs, jobP->requestMs);

  int rc = corRestClientSend(&req, &resp);

  jobP->doneF(jobP->ctx, rc, &resp);

  corRestClientResponseCleanup(&resp);
  corRestClientRequestCleanup(&req);
  free(jobP);

  lP->running -= 1;

  bool ready = false;

  if (key != NULL)
  {
    AsyncKey** kPP = keyLookup(lP, key);
    AsyncKey*  kP  = *kPP;

    if ((kP != NULL) && (kP->waitHead != NULL))  // the key's next: ready, the key stays on its way
    {
      AsyncJob* nextP = kP->waitHead;

      kP->waitHead = nextP->next;
      if (kP->waitHead == NULL)
        kP->waitTail = NULL;

      nextP->next = NULL;
      if (lP->readyTail == NULL)
        lP->readyHead = nextP;
      else
        lP->readyTail->next = nextP;
      lP->readyTail = nextP;
      ready         = true;
    }
    else if (kP != NULL)                         // nothing more of the key
    {
      *kPP = kP->next;
      free(kP);
    }
  }

  pthread_mutex_lock(&lP->mutex);
  lP->outstanding -= 1;
  bool waiting = (lP->head != NULL);
  pthread_cond_signal(&lP->room);
  pthread_mutex_unlock(&lP->mutex);

  if ((waiting == true) || (ready == true))      // room for one more on its way: the loop starts it
    corEventfdSignal(lP->wakeFd);
}



// -----------------------------------------------------------------------------
//
// jobStart - a request on its way, in a coroutine of its own
//
static void jobStart(AsyncLoop* lP, AsyncJob* jobP)
{
  lP->running += 1;

  CorCo* coP = corCoCreate(jobRun, jobP);

  if (coP != NULL)
    corCoLoopResume(coP);
  else
    jobRun(jobP);                                // out of coroutine stacks: here, its waits a poll() each
}



// -----------------------------------------------------------------------------
//
// loopDrain - the jobs waiting, each started in a coroutine of its own - while fewer than inFlightMax are on their way
//
// First the ready ones (a key's next, its previous answered), then those handed over: one whose key has a request on
// its way waits in the key's list, behind it - a key's requests go out one at a time, in the order handed over
//
static void loopDrain(AsyncLoop* lP)
{
  uint64_t count;

  if (read(lP->wakeFd, &count, sizeof(count)) < 0) {}   // the wake-up itself - the lists are what counts

  while ((lP->running < inFlightMax) && (lP->readyHead != NULL))
  {
    AsyncJob* jobP = lP->readyHead;

    lP->readyHead = jobP->next;
    if (lP->readyHead == NULL)
      lP->readyTail = NULL;

    jobStart(lP, jobP);
  }

  while (lP->running < inFlightMax)
  {
    pthread_mutex_lock(&lP->mutex);
    AsyncJob* jobP = lP->head;

    if (jobP != NULL)
    {
      lP->head = jobP->next;
      if (lP->head == NULL)
        lP->tail = NULL;
    }
    pthread_mutex_unlock(&lP->mutex);

    if (jobP == NULL)
      break;

    jobP->next = NULL;

    if (jobP->key != NULL)
    {
      AsyncKey** kPP = keyLookup(lP, jobP->key);

      if (*kPP != NULL)                          // its key has one on its way: behind it
      {
        if ((*kPP)->waitTail == NULL)
          (*kPP)->waitHead = jobP;
        else
          (*kPP)->waitTail->next = jobP;
        (*kPP)->waitTail = jobP;
        continue;
      }

      AsyncKey* kP = (AsyncKey*) calloc(1, sizeof(AsyncKey));

      if (kP != NULL)                            // out of memory: sent with no order kept
      {
        kP->key = jobP->key;
        *kPP    = kP;
      }
      else
        jobP->key = NULL;
    }

    jobStart(lP, jobP);
  }
}



// -----------------------------------------------------------------------------
//
// loopThread - one thread of the sender: the epoll loop its coroutines run on
//
static void* loopThread(void* arg)
{
  AsyncLoop*          lP = (AsyncLoop*) arg;
  struct epoll_event  evV[64];

  corRestCoLoopInit(lP->epollFd);

  while (true)
  {
    int coMs = corCoLoopTimeoutMs();
    int n    = epoll_wait(lP->epollFd, evV, 64, ((coMs >= 0) && (coMs < 1000)) ? coMs : 1000);

    if ((n < 0) && (errno != EINTR))
    {
      COR_E("async client loop: epoll_wait: %s", strerror(errno));
      break;
    }

    for (int ix = 0; ix < n; ix++)
    {
      void* ptr = evV[ix].data.ptr;

      if (corCoLoopEvent(ptr, evV[ix].events) == true)   // a socket a coroutine of the loop waits for
        continue;

      if (ptr == lP)
        loopDrain(lP);
    }

    corCoLoopExpire();

    pthread_mutex_lock(&lP->mutex);
    bool done = (lP->stopping == true) && (lP->outstanding == 0);
    pthread_mutex_unlock(&lP->mutex);

    if (done == true)
      break;
  }

  return NULL;
}



// -----------------------------------------------------------------------------
//
// corRestClientAsyncInit -
//
int corRestClientAsyncInit(int threadN, int inFlightMaxArg, int queueMaxArg)
{
  if ((threadN < 1) || (inFlightMaxArg < 1) || (queueMaxArg < inFlightMaxArg) || (loopV != NULL))
    return -1;

  inFlightMax = inFlightMaxArg;

  loopV = (AsyncLoop*) calloc(threadN, sizeof(AsyncLoop));
  if (loopV == NULL)
    return -1;

  queueMax = queueMaxArg;

  for (int ix = 0; ix < threadN; ix++)
  {
    AsyncLoop* lP = &loopV[ix];

    lP->epollFd = epoll_create1(EPOLL_CLOEXEC);
    lP->wakeFd  = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

    if ((lP->epollFd < 0) || (lP->wakeFd < 0))
    {
      COR_E("async client: epoll/eventfd: %s", strerror(errno));
      return -1;
    }

    struct epoll_event ev;

    memset(&ev, 0, sizeof(ev));
    ev.events   = EPOLLIN;
    ev.data.ptr = lP;                            // untagged: the loop's own (corCoLoop tags the coroutines')

    if (epoll_ctl(lP->epollFd, EPOLL_CTL_ADD, lP->wakeFd, &ev) != 0)
    {
      COR_E("async client: epoll_ctl: %s", strerror(errno));
      return -1;
    }

    pthread_mutex_init(&lP->mutex, NULL);
    pthread_cond_init(&lP->room, NULL);

    if (pthread_create(&lP->tid, NULL, loopThread, lP) != 0)
    {
      COR_E("async client: pthread_create: %s", strerror(errno));
      return -1;
    }

    loopN += 1;
  }

  return 0;
}



// -----------------------------------------------------------------------------
//
// corRestClientAsyncOn -
//
bool corRestClientAsyncOn(void)
{
  return (loopN > 0);
}



// -----------------------------------------------------------------------------
//
// corRestClientAsyncSend -
//
int corRestClientAsyncSend(CorRestClientRequest* reqP, void* key, CorRestAsyncDone doneF, void* ctx)
{
  if (loopN == 0)
    return -1;

  //
  // The copy: the struct, the header vector, then the URL, the header strings and the body
  //
  size_t urlLen = strlen(reqP->url) + 1;
  size_t size   = sizeof(AsyncJob) + 2 * reqP->headerCount * sizeof(char*) + urlLen;

  for (int ix = 0; ix < reqP->headerCount; ix++)
  {
    size += strlen(reqP->headerV[ix].key) + 1;
    size += ((reqP->headerV[ix].value != NULL) ? strlen(reqP->headerV[ix].value) : 0) + 1;
  }

  if (reqP->body != NULL)
    size += reqP->bodyLen + 1;

  AsyncJob* jobP = (AsyncJob*) malloc(size);

  if (jobP == NULL)
    return -1;

  char* p = (char*) jobP + sizeof(AsyncJob);

  jobP->next      = NULL;
  jobP->verb      = reqP->verb;
  jobP->headerN   = reqP->headerCount;
  jobP->headerV   = (char**) p;
  p              += 2 * reqP->headerCount * sizeof(char*);
  jobP->connectMs = reqP->connectTimeoutMs;
  jobP->requestMs = reqP->requestTimeoutMs;
  jobP->doneF     = doneF;
  jobP->ctx       = ctx;

  jobP->url = p;
  memcpy(p, reqP->url, urlLen);
  p += urlLen;

  for (int ix = 0; ix < reqP->headerCount; ix++)
  {
    const char* value    = (reqP->headerV[ix].value != NULL) ? reqP->headerV[ix].value : "";
    size_t      keyLen   = strlen(reqP->headerV[ix].key) + 1;
    size_t      valueLen = strlen(value) + 1;

    jobP->headerV[2 * ix] = p;
    memcpy(p, reqP->headerV[ix].key, keyLen);
    p += keyLen;

    jobP->headerV[2 * ix + 1] = p;
    memcpy(p, value, valueLen);
    p += valueLen;
  }

  jobP->body    = NULL;
  jobP->bodyLen = 0;

  if (reqP->body != NULL)
  {
    jobP->body    = p;
    jobP->bodyLen = reqP->bodyLen;
    memcpy(p, reqP->body, reqP->bodyLen);
    p[reqP->bodyLen] = 0;
  }

  //
  // To a loop - a key always to the same one - waiting while it holds queueMax
  //
  unsigned int ix = (key != NULL) ? keyHash(key) : __atomic_fetch_add(&nextLoop, 1, __ATOMIC_RELAXED);
  AsyncLoop*   lP = &loopV[ix % loopN];

  jobP->loopP = lP;
  jobP->key   = key;

  pthread_mutex_lock(&lP->mutex);

  while ((lP->outstanding >= queueMax) && (lP->stopping == false))
    pthread_cond_wait(&lP->room, &lP->mutex);

  if (lP->stopping == true)
  {
    pthread_mutex_unlock(&lP->mutex);
    free(jobP);
    return -1;
  }

  if (lP->tail == NULL)
    lP->head = jobP;
  else
    lP->tail->next = jobP;
  lP->tail         = jobP;
  lP->outstanding += 1;

  pthread_mutex_unlock(&lP->mutex);

  corEventfdSignal(lP->wakeFd);
  return 0;
}



// -----------------------------------------------------------------------------
//
// corRestClientAsyncStop -
//
void corRestClientAsyncStop(void)
{
  for (int ix = 0; ix < loopN; ix++)
  {
    AsyncLoop* lP = &loopV[ix];

    pthread_mutex_lock(&lP->mutex);
    lP->stopping = true;
    pthread_cond_broadcast(&lP->room);
    pthread_mutex_unlock(&lP->mutex);

    corEventfdSignal(lP->wakeFd);
  }

  for (int ix = 0; ix < loopN; ix++)
  {
    pthread_join(loopV[ix].tid, NULL);
    close(loopV[ix].epollFd);
    corEventfdClose(loopV[ix].wakeFd);
  }

  free(loopV);
  loopV = NULL;
  loopN = 0;
}
