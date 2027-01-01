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
#include <time.h>                                // time, clock_gettime
#include <pthread.h>                             // pthread_*
#include <poll.h>                                // POLLIN

#include "corBase/corMemory.h"                   // corMalloc, corCalloc
#include "corBase/corLinux.h"                    // epoll_create1, epoll_ctl, epoll_wait, eventfd, corEventfdSignal (macOS: kqueue, a pipe)
#include "corBase/corCo.h"                       // corCoCreate
#include "corBase/corCoLoop.h"                   // corCoLoopEvent, corCoLoopExpire, corCoLoopResume, corCoLoopTimeoutMs, corCoLoopWait, corCoLoopCancel, corCoLoopPending
#include "corLog/corLog.h"                       // COR_E

#include "corRest/corRestWait.h"                 // corRestCoLoopInit
#include "corRest/corRestClient.h"               // corRestClientRequestInit, corRestClientSend, ...
#include "corRest/corRest.h"                     // corRestP
#include "corRest/corRestClientAsync.h"          // own interface



// -----------------------------------------------------------------------------
//
// AsyncJob - one request handed over: a copy of it, in one block (the struct, then the header vector, then
// the strings)
//
typedef struct AsyncJob
{
  struct AsyncJob*  next;                        // in a loop's queue, or in its key's waiting list
  struct AsyncLoop* loopP;                       // the loop it runs on
  struct AsyncLoop* roomP;                       // the loop whose room it takes (outstanding) - another one, if its key moved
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
typedef struct AsyncLoop
{
  pthread_t        tid;
  int              epollFd;
  int              wakeFd;                       // written to hand the loop new jobs, or to stop it
  pthread_mutex_t  mutex;
  pthread_cond_t   room;                         // signalled when outstanding drops
  AsyncJob*        head;                         // handed over, not yet started
  AsyncJob*        tail;
  int              outstanding;                  // handed over and not finished (waiting + on their way), on whatever loop
  int              keys;                         // the keys it has (AsyncKey.loopIx) - atomic
  int              senders;                      // threads inside corRestClientAsyncSend with this loop: it is not freed under them
  int              running;                      // on their way (a coroutine each) - the loop's thread only
  AsyncJob*        readyHead;                    // a key's next, ready to start - the loop's thread only
  AsyncJob*        readyTail;
  bool             stopping;
  long long        stopBy;                       // stopping: what is not finished by then (nowMs) is given up
  bool             local;                        // no thread of its own: a coroutine of an event loop (corRestClientAsyncInitLocal)
  bool             attached;                     // local: its event loop has started it (corRestClientAsyncHere)
  bool             ended;                        // its coroutine (local) or its thread has ended - nothing more is started
  struct RoomWait* roomHead;                     // local: the coroutines of its loop parked for room, first come first
  struct RoomWait* roomTail;
} AsyncLoop;



// -----------------------------------------------------------------------------
//
// RoomWait - local: a coroutine of the loop parked (corCoLoopPark) until the sender has room - on its stack
//
// An answered request hands its place to the first one parked (granted): a request arriving meanwhile cannot take
// it, and none parked waits behind those arriving after it
//
typedef struct RoomWait
{
  void*            handle;                       // corCoLoopWake's - NULL once woken
  bool             granted;                      // woken with the place of an answered request
  struct RoomWait* next;
} RoomWait;



// -----------------------------------------------------------------------------
//
// AsyncKey - an order key with a request handed to a loop and not finished, and those handed over after it
//
// One table for all loops: a key is not bound to one. When its request is finished the next goes out, on the loop that has
// far fewer keys if there is one (keyNext). Bound to a loop, a few busy keys came to lie on one, its thread the limit and
// another one idle; and they stayed there, as a key that always has a request waiting is never without a loop.
//
typedef struct AsyncKey
{
  void*             key;
  int               loopIx;                      // the loop that has its request
  AsyncJob*         waitHead;                    // those handed over after it
  AsyncJob*         waitTail;
  struct AsyncKey*  next;                        // in its bucket
} AsyncKey;

#define KEY_BUCKETS 4096
#define KEY_LOCKS   64                           // one for each 64th bucket

static AsyncKey**      keyV = NULL;
static pthread_mutex_t keyLockV[KEY_LOCKS];      // taken inside a loop's mutex, never the other way around

static AsyncLoop*    loopV     = NULL;
static int           loopN     = 0;
static int           queueMax  = 0;
static int           inFlightMax = 0;
static unsigned int  nextLoop  = 0;              // round robin over the loops

static __thread bool onLocalLoop = false;        // this thread is the event loop the local sender runs on



// -----------------------------------------------------------------------------
//
// nowMs - CLOCK_MONOTONIC in milliseconds
//
static long long nowMs(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}



// -----------------------------------------------------------------------------
//
// keyHash / keyLock / keyLookup - a key in the table: its lock held around the lookup and what is done with the result
//
// Mixed: the address of a key says nothing about the bucket it gets. The address' own bits gave most of the keys of
// one allocation pattern to a few of the buckets
//
static unsigned int keyHash(void* key)
{
  uint64_t k = (uint64_t) (uintptr_t) key;

  return (unsigned int) ((k * 0x9E3779B97F4A7C15ULL) >> 32);
}

static pthread_mutex_t* keyLock(void* key)
{
  pthread_mutex_t* lockP = &keyLockV[keyHash(key) % KEY_LOCKS];

  pthread_mutex_lock(lockP);
  return lockP;
}

static AsyncKey** keyLookup(void* key)
{
  AsyncKey** kPP = &keyV[keyHash(key) % KEY_BUCKETS];

  while ((*kPP != NULL) && ((*kPP)->key != key))
    kPP = &(*kPP)->next;

  return kPP;                                    // *kPP NULL: the key has nothing on its way
}



// -----------------------------------------------------------------------------
//
// loopFewestKeys - the loop with the fewest keys; as many on two: the first - with little to send one thread is woken and
// the others sleep
//
static int loopFewestKeys(void)
{
  int loopIx = 0;
  int fewest = -1;

  for (int ix = 0; ix < loopN; ix++)
  {
    int keys = __atomic_load_n(&loopV[ix].keys, __ATOMIC_RELAXED);

    if (__atomic_load_n(&loopV[ix].ended, __ATOMIC_RELAXED) == true)         // its thread is gone
      continue;

    if ((fewest == -1) || (keys < fewest))
    {
      fewest = keys;
      loopIx = ix;
    }
  }

  return loopIx;
}



// -----------------------------------------------------------------------------
//
// keyLoop - the loop for a request of a key: the one that has the key, else the one with the fewest
//
static int keyLoop(void* key)
{
  if (loopN == 1)
    return 0;

  pthread_mutex_t* lockP  = keyLock(key);
  AsyncKey*        kP     = *keyLookup(key);
  int              loopIx = (kP != NULL) ? kP->loopIx : -1;

  pthread_mutex_unlock(lockP);

  return (loopIx != -1) ? loopIx : loopFewestKeys();
}



// -----------------------------------------------------------------------------
//
// keyWait - a request handed over whose key has one not finished: behind it, true. Else the key is the loop's, false: the
// request is to be given to the loop
//
// Out of memory: false, and the request has no key any more - sent with no order kept
//
static bool keyWait(AsyncLoop* lP, AsyncJob* jobP)
{
  pthread_mutex_t* lockP = keyLock(jobP->key);
  AsyncKey**       kPP   = keyLookup(jobP->key);
  AsyncKey*        kP    = *kPP;
  bool             waits = (kP != NULL);

  if (waits == true)
  {
    if (kP->waitTail == NULL)
      kP->waitHead = jobP;
    else
      kP->waitTail->next = jobP;
    kP->waitTail = jobP;
  }
  else if ((kP = (AsyncKey*) corCalloc(1, sizeof(AsyncKey))) != NULL)
  {
    kP->key    = jobP->key;
    kP->loopIx = lP - loopV;
    *kPP       = kP;
    __atomic_fetch_add(&lP->keys, 1, __ATOMIC_RELAXED);
  }

  pthread_mutex_unlock(lockP);

  if (kP == NULL)
    jobP->key = NULL;

  return waits;
}



// -----------------------------------------------------------------------------
//
// keyNext - a request of the key is finished: the key's next one, and the loop for it; none (NULL): the key is gone
//
// The loop stays the same, unless the key has still more waiting and another loop has at least two keys fewer: one key
// moved between loops that differ by one would only turn the difference around.
//
static AsyncJob* keyNext(AsyncLoop* lP, void* key, AsyncLoop** loopPP)
{
  pthread_mutex_t* lockP = keyLock(key);
  AsyncKey**       kPP   = keyLookup(key);
  AsyncKey*        kP    = *kPP;
  AsyncJob*        nextP = kP->waitHead;

  *loopPP = lP;

  if (nextP == NULL)
  {
    *kPP = kP->next;
    free(kP);
    __atomic_fetch_sub(&lP->keys, 1, __ATOMIC_RELAXED);
  }
  else
  {
    kP->waitHead = nextP->next;
    if (kP->waitHead == NULL)
      kP->waitTail = NULL;
    nextP->next = NULL;

    if ((loopN > 1) && (kP->waitHead != NULL))
    {
      int        loopIx = loopFewestKeys();
      AsyncLoop* toP    = &loopV[loopIx];

      if (__atomic_load_n(&lP->keys, __ATOMIC_RELAXED) - __atomic_load_n(&toP->keys, __ATOMIC_RELAXED) >= 2)
      {
        __atomic_fetch_sub(&lP->keys, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&toP->keys, 1, __ATOMIC_RELAXED);
        kP->loopIx = loopIx;
        *loopPP    = toP;
      }
    }
  }

  pthread_mutex_unlock(lockP);
  return nextP;
}



// -----------------------------------------------------------------------------
//
// keyBack - a key moved to a loop that takes nothing more (the sender stops): it stays on the one it was on
//
static void keyBack(AsyncLoop* lP, AsyncLoop* toP, void* key)
{
  pthread_mutex_t* lockP = keyLock(key);

  (*keyLookup(key))->loopIx = lP - loopV;
  __atomic_fetch_sub(&toP->keys, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add(&lP->keys, 1, __ATOMIC_RELAXED);

  pthread_mutex_unlock(lockP);
}



// -----------------------------------------------------------------------------
//
// loopQueue - a request at the end of the loop's queue - the loop's mutex held
//
static void loopQueue(AsyncLoop* lP, AsyncJob* jobP)
{
  if (lP->tail == NULL)
    lP->head = jobP;
  else
    lP->tail->next = jobP;
  lP->tail = jobP;
}



// -----------------------------------------------------------------------------
//
// jobRun - one request, in a coroutine of the loop: sent, its answer handed to the caller's function
//
// A request with an order key: the next one of its key, if any, is made ready - the loop starts it - or goes to another loop
//
static void roomWake(AsyncLoop* lP, bool all)
{
  while (lP->roomHead != NULL)
  {
    RoomWait* rP = lP->roomHead;

    lP->roomHead = rP->next;
    if (lP->roomHead == NULL)
      lP->roomTail = NULL;

    rP->next = NULL;
    if (rP->handle != NULL)
      corCoLoopWake(rP->handle);
    rP->handle = NULL;

    if (all == false)
      break;
  }
}



// -----------------------------------------------------------------------------
//
// jobRun -
//
static void jobRun(void* arg)
{
  AsyncJob*              jobP = (AsyncJob*) arg;
  AsyncLoop*             lP    = jobP->loopP;
  AsyncLoop*             roomP = jobP->roomP;
  void*                  key   = jobP->key;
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
    AsyncLoop* toP;
    AsyncJob*  nextP = keyNext(lP, key, &toP);

    if ((nextP != NULL) && (toP != lP))          // to another loop - which may have been stopped, and ended, meanwhile
    {
      pthread_mutex_lock(&toP->mutex);
      bool taken = (toP->stopping == false) && (toP->ended == false);
      if (taken == true)
      {
        loopQueue(toP, nextP);
        corEventfdSignal(toP->wakeFd);           // its mutex held: the loop cannot end before it
      }
      pthread_mutex_unlock(&toP->mutex);

      if (taken == true)
        nextP = NULL;
      else
        keyBack(lP, toP, key);
    }

    if (nextP != NULL)
    {
      if (lP->readyTail == NULL)
        lP->readyHead = nextP;
      else
        lP->readyTail->next = nextP;
      lP->readyTail = nextP;
      ready         = true;
    }
  }

  //
  // Its place: to the first coroutine of the loop parked for room (local), else freed
  //
  RoomWait* grantP = NULL;

  pthread_mutex_lock(&roomP->mutex);
  if ((roomP->local == true) && (roomP->roomHead != NULL) && (roomP->stopping == false))
  {
    grantP          = roomP->roomHead;
    roomP->roomHead = grantP->next;
    if (roomP->roomHead == NULL)
      roomP->roomTail = NULL;
    grantP->next    = NULL;
    grantP->granted = true;
  }
  else
    roomP->outstanding -= 1;
  pthread_cond_signal(&roomP->room);
  if ((roomP != lP) && (roomP->stopping == true))          // it may wait for this one only
    corEventfdSignal(roomP->wakeFd);
  pthread_mutex_unlock(&roomP->mutex);

  pthread_mutex_lock(&lP->mutex);
  bool wake = (ready == true) || (lP->head != NULL) || (lP->stopping == true);
  pthread_mutex_unlock(&lP->mutex);

  if ((grantP != NULL) && (grantP->handle != NULL))
  {
    void* handle = grantP->handle;

    grantP->handle = NULL;
    corCoLoopWake(handle);
  }

  if (wake == true)                              // room for one more on its way: the loop starts it; or it was the last
    corEventfdSignal(lP->wakeFd);
}



// -----------------------------------------------------------------------------
//
// jobStart - a request on its way, in a coroutine of its own
//
static void jobStart(AsyncLoop* lP, AsyncJob* jobP)
{
  lP->running += 1;
  jobP->loopP  = lP;

  CorCo* coP = corCoCreate(jobRun, jobP);

  //
  // The local sender starts it from whatever runs on its loop - a request's coroutine among them, whose
  // request stays bound to the thread across the resume (the loop's resume hook unbinds it)
  //
  CorRestState* savedP = corRestP;

  if (coP != NULL)
    corCoLoopResume(coP);
  else
    jobRun(jobP);                                // out of coroutine stacks: here, its waits a poll() each

  corRestP = savedP;
}



// -----------------------------------------------------------------------------
//
// loopDrain - the jobs waiting, each started in a coroutine of its own - while fewer than inFlightMax are on their way
//
// First the ready ones (a key's next, its previous answered), then those handed over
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
  time_t              sweptAt = 0;

  corRestCoLoopInit(lP->epollFd);

  while (true)
  {
    int coMs = corCoLoopTimeoutMs();
    int n    = epoll_wait(lP->epollFd, evV, 64, ((coMs >= 0) && (coMs < 1000)) ? coMs : 1000);

    if ((n < 0) && (errno != EINTR))
    {
      COR_E("async client loop: epoll_wait: %s", strerror(errno));

      pthread_mutex_lock(&lP->mutex);
      __atomic_store_n(&lP->ended, true, __ATOMIC_RELAXED);      // loopFewestKeys reads it with no lock
      pthread_cond_broadcast(&lP->room);
      pthread_mutex_unlock(&lP->mutex);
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

    if ((lP == loopV) && (time(NULL) != sweptAt))        // one of the threads, once a second
    {
      sweptAt = time(NULL);
      corRestClientPoolSweep();
    }

    pthread_mutex_lock(&lP->mutex);
    bool done   = (lP->stopping == true) && (lP->outstanding == 0) && (lP->running == 0) && (lP->head == NULL) && (lP->readyHead == NULL);
    bool giveUp = (lP->stopping == true) && (done == false) && (nowMs() >= lP->stopBy);
    pthread_mutex_unlock(&lP->mutex);

    //
    // Time is up: those on their way fail at once, each by its own failure path, and nothing more is started - what
    // was not is answered as failed by loopRelease
    //
    if (giveUp == true)
    {
      corCoLoopCancel();
      while ((lP->running > 0) && (corCoLoopPending() == true))
        corCoLoopExpire();
    }

    if ((done == true) || (giveUp == true))
      break;
  }

  return NULL;
}



// -----------------------------------------------------------------------------
//
// loopSetup - one thread of the sender started: 0, or -1 and nothing of it left
//
static int loopSetup(AsyncLoop* lP)
{
  const char* what = "epoll_create1";

  lP->wakeFd  = -1;
  lP->epollFd = epoll_create1(EPOLL_CLOEXEC);

  if (lP->epollFd >= 0)
  {
    what       = "eventfd";
    lP->wakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  }

  if (lP->wakeFd >= 0)
  {
    struct epoll_event ev;

    memset(&ev, 0, sizeof(ev));
    ev.events   = EPOLLIN;
    ev.data.ptr = lP;                            // untagged: the loop's own (corCoLoop tags the coroutines')

    what = "epoll_ctl";
    if (epoll_ctl(lP->epollFd, EPOLL_CTL_ADD, lP->wakeFd, &ev) == 0)
    {
      pthread_mutex_init(&lP->mutex, NULL);
      pthread_cond_init(&lP->room, NULL);

      errno = pthread_create(&lP->tid, NULL, loopThread, lP);
      if (errno == 0)
        return 0;
      what = "pthread_create";
    }
  }

  COR_E("async client: %s: %s", what, strerror(errno));

  if (lP->wakeFd >= 0)
    corEventfdClose(lP->wakeFd);
  if (lP->epollFd >= 0)
    close(lP->epollFd);
  return -1;
}



// -----------------------------------------------------------------------------
//
// keysInit - the key table
//
static void keysRelease(void);

static bool keysInit(void)
{
  keyV = (AsyncKey**) corCalloc(KEY_BUCKETS, sizeof(AsyncKey*));
  if (keyV == NULL)
    return false;

  for (int ix = 0; ix < KEY_LOCKS; ix++)
    pthread_mutex_init(&keyLockV[ix], NULL);

  return true;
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
  queueMax    = queueMaxArg;

  loopV = (AsyncLoop*) corCalloc(threadN, sizeof(AsyncLoop));
  if (loopV == NULL)
    return -1;

  if (keysInit() == false)
  {
    free(loopV);
    loopV = NULL;
    return -1;
  }

  for (int ix = 0; ix < threadN; ix++)
  {
    if (loopSetup(&loopV[ix]) != 0)
    {
      corRestClientAsyncStop();                  // those that have started
      return -1;
    }

    loopN += 1;
  }

  return 0;
}



// -----------------------------------------------------------------------------
//
// localLoop - the local sender: a coroutine of the event loop that started it (corRestClientAsyncHere), in place
// of a thread - the same queue, keys and limits, its wake-up eventfd waited for by corCoLoopWait
//
// It ends when the sender is stopped and nothing is outstanding any more, or when the event loop stops (the
// wait cancelled): what is still on its way is then cancelled with the loop's other coroutines, and what was
// never started is answered by corRestClientAsyncStop, as failed.
//
static void localLoop(void* arg)
{
  AsyncLoop* lP = (AsyncLoop*) arg;

  while (true)
  {
    loopDrain(lP);

    pthread_mutex_lock(&lP->mutex);
    bool done = (lP->stopping == true) && (lP->outstanding == 0);
    pthread_mutex_unlock(&lP->mutex);

    if (lP->stopping == true)                    // stopped: no one waits for room any more
      roomWake(lP, true);

    if (done == true)
      break;

    if (corCoLoopWait(lP->wakeFd, POLLIN, -1, NULL) < 0)
      break;
  }

  roomWake(lP, true);

  pthread_mutex_lock(&lP->mutex);
  lP->ended = true;
  pthread_cond_broadcast(&lP->room);
  pthread_mutex_unlock(&lP->mutex);
}



// -----------------------------------------------------------------------------
//
// corRestClientAsyncInitLocal -
//
int corRestClientAsyncInitLocal(int inFlightMaxArg, int queueMaxArg)
{
  if ((inFlightMaxArg < 1) || (queueMaxArg < inFlightMaxArg) || (loopV != NULL))
    return -1;

  loopV = (AsyncLoop*) corCalloc(1, sizeof(AsyncLoop));
  if (loopV == NULL)
    return -1;

  if (keysInit() == false)
  {
    free(loopV);
    loopV = NULL;
    return -1;
  }

  inFlightMax = inFlightMaxArg;
  queueMax    = queueMaxArg;

  AsyncLoop* lP = &loopV[0];

  lP->local   = true;
  lP->epollFd = -1;
  lP->wakeFd  = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

  if (lP->wakeFd < 0)
  {
    COR_E("async client: eventfd: %s", strerror(errno));
    keysRelease();
    free(loopV);
    loopV = NULL;
    return -1;
  }

  pthread_mutex_init(&lP->mutex, NULL);
  pthread_cond_init(&lP->room, NULL);

  loopN = 1;
  return 0;
}



// -----------------------------------------------------------------------------
//
// corRestClientAsyncHere -
//
void corRestClientAsyncHere(void)
{
  if ((loopN != 1) || (loopV[0].local == false))
    return;

  AsyncLoop* lP = &loopV[0];

  pthread_mutex_lock(&lP->mutex);
  bool taken = lP->attached;                     // by another loop
  lP->attached = true;
  pthread_mutex_unlock(&lP->mutex);

  if (taken == true)
    return;

  CorCo* coP = corCoCreate(localLoop, lP);

  if (coP == NULL)
  {
    COR_E("async client: no coroutine for the local sender - the notifications are sent by the threads that have them");
    pthread_mutex_lock(&lP->mutex);
    lP->stopping = true;
    lP->ended    = true;
    pthread_cond_broadcast(&lP->room);
    pthread_mutex_unlock(&lP->mutex);
    return;
  }

  onLocalLoop = true;
  corCoLoopResume(coP);                          // drains what was handed over before, then waits for its eventfd
}



// -----------------------------------------------------------------------------
//
// corRestClientAsyncHereBusy -
//
bool corRestClientAsyncHereBusy(void)
{
  if ((onLocalLoop == false) || (loopN != 1) || (loopV[0].local == false))
    return false;

  AsyncLoop* lP = &loopV[0];

  pthread_mutex_lock(&lP->mutex);
  bool busy = (lP->ended == false) || (lP->running > 0);
  pthread_mutex_unlock(&lP->mutex);

  return busy;
}



// -----------------------------------------------------------------------------
//
// corRestClientAsyncFull -
//
bool corRestClientAsyncFull(void)
{
  if ((loopN != 1) || (loopV[0].local == false))
    return false;

  AsyncLoop* lP = &loopV[0];

  pthread_mutex_lock(&lP->mutex);
  bool full = ((lP->outstanding >= queueMax) || (lP->roomHead != NULL)) && (lP->stopping == false) && (lP->ended == false);
  pthread_mutex_unlock(&lP->mutex);

  return full;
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

  AsyncJob* jobP = (AsyncJob*) corMalloc(size);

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
  // To a loop - a key's to the one that has the key - waiting while it holds queueMax
  //
  int        loopIx = (key != NULL) ? keyLoop(key) : (int) (__atomic_fetch_add(&nextLoop, 1, __ATOMIC_RELAXED) % loopN);
  AsyncLoop* lP     = &loopV[loopIx];

  jobP->loopP = lP;
  jobP->roomP = lP;
  jobP->key   = key;

  pthread_mutex_lock(&lP->mutex);
  int sender = (onLocalLoop == false)? 1 : 0;    // a coroutine of the local loop ends with that loop, before the sender is freed
  lP->senders += sender;

  //
  // Room: another thread waits for the loop to make it. On the local sender's own loop the coroutine parks, the
  // loop running its requests meanwhile, behind those already parked, until an answered request hands it its place
  // (first come first); on that loop's own stack, where nothing can wait, the request is not handed over (sent by
  // the caller)
  //
  bool granted = false;

  while ((granted == false) && (lP->stopping == false) && (lP->ended == false) &&
         ((lP->outstanding >= queueMax) || ((onLocalLoop == true) && (lP->roomHead != NULL))))
  {
    if (onLocalLoop == false)
      pthread_cond_wait(&lP->room, &lP->mutex);
    else if (corCoCurrent() == NULL)
      break;
    else
    {
      RoomWait      rw     = { NULL, false, NULL };
      CorRestState* savedP = corRestP;

      if (lP->roomTail == NULL)
        lP->roomHead = &rw;
      else
        lP->roomTail->next = &rw;
      lP->roomTail = &rw;

      pthread_mutex_unlock(&lP->mutex);
      int w = corCoLoopPark(&rw.handle, -1);
      corRestP = savedP;
      pthread_mutex_lock(&lP->mutex);
      granted = rw.granted;

      if (w != 1)                                // not woken (the loop is stopping): out of the list, if still in it
      {
        RoomWait** rPP = &lP->roomHead;
        RoomWait*  prevP = NULL;

        while ((*rPP != NULL) && (*rPP != &rw))
        {
          prevP = *rPP;
          rPP   = &(*rPP)->next;
        }

        if (*rPP == &rw)
        {
          *rPP = rw.next;
          if (lP->roomTail == &rw)
            lP->roomTail = prevP;
        }
        break;                                   // no waiting any more
      }
    }
  }

  if ((lP->stopping == true) || (lP->ended == true) || ((granted == false) && (lP->outstanding >= queueMax)))
  {
    if (granted == true)                         // the place it was handed: given back
      lP->outstanding -= 1;
    lP->senders -= sender;
    pthread_cond_broadcast(&lP->room);           // corRestClientAsyncStop may wait for this sender to leave
    pthread_mutex_unlock(&lP->mutex);
    free(jobP);
    return -1;
  }

  bool waits = (key != NULL) && (keyWait(lP, jobP) == true);

  if (waits == false)
    loopQueue(lP, jobP);
  if (granted == false)                          // a granted one has the answered request's place
    lP->outstanding += 1;
  lP->senders -= sender;

  pthread_mutex_unlock(&lP->mutex);

  if (waits == true)                             // the one before it, when finished, sees to it
    return 0;

  //
  // On the local sender's own loop: started right here, after what was handed over before it - no eventfd,
  // no thread switch
  //
  if ((onLocalLoop == true) && (lP->local == true))
    loopDrain(lP);
  else
    corEventfdSignal(lP->wakeFd);

  return 0;
}



// -----------------------------------------------------------------------------
//
// jobsFailed - a list of jobs never started, each answered as failed (rc -1, no response) and freed
//
static void jobsFailed(AsyncJob* jobP)
{
  while (jobP != NULL)
  {
    AsyncJob*             nextP = jobP->next;
    CorRestClientResponse resp;

    memset(&resp, 0, sizeof(resp));
    jobP->doneF(jobP->ctx, -1, &resp);
    free(jobP);
    jobP = nextP;
  }
}



// -----------------------------------------------------------------------------
//
// loopRelease - a loop that has ended, as all the others: its last senders gone, what it never started answered as failed
//
static void loopRelease(AsyncLoop* lP)
{
  pthread_mutex_lock(&lP->mutex);
  while (lP->senders > 0)
    pthread_cond_wait(&lP->room, &lP->mutex);

  AsyncJob* listV[2] = { lP->head, lP->readyHead };   // never started: handed over, and a key's next made ready

  lP->head      = NULL;
  lP->tail      = NULL;
  lP->readyHead = NULL;
  lP->readyTail = NULL;
  pthread_mutex_unlock(&lP->mutex);

  for (int lx = 0; lx < 2; lx++)
    jobsFailed(listV[lx]);

  if (lP->running > 0)
    COR_W("async client: %d notification(s) on their way when the event loop stopped - never answered", lP->running);

  corEventfdClose(lP->wakeFd);
}



// -----------------------------------------------------------------------------
//
// keysRelease - the key table, all loops ended: the requests behind one never finished answered as failed
//
static void keysRelease(void)
{
  if (keyV == NULL)
    return;

  for (int bx = 0; bx < KEY_BUCKETS; bx++)
  {
    while (keyV[bx] != NULL)
    {
      AsyncKey* kP = keyV[bx];

      keyV[bx] = kP->next;
      jobsFailed(kP->waitHead);
      free(kP);
    }
  }

  for (int ix = 0; ix < KEY_LOCKS; ix++)
    pthread_mutex_destroy(&keyLockV[ix]);

  free(keyV);
  keyV = NULL;
}



// -----------------------------------------------------------------------------
//
// corRestClientAsyncStop -
//
// The local sender: what it holds is finished on its loop, which still runs (the caller stops the event loop after
// this), each request with its timeout. What its loop never started - the loop stopped first - is answered here.
//
// Not for longer than 5 seconds: a receiver that accepts and never answers takes its whole timeout for every request,
// and those of one key go one at a time - a queue of them held the stop for hours. What is left then is failed. The
// local sender's are ended by its loop, when that stops: it is left running here, and the caller calls this function
// once more, after the loop (corRestClientAsyncOn says so).
//
void corRestClientAsyncStop(void)
{
  for (int ix = 0; ix < loopN; ix++)
  {
    AsyncLoop* lP = &loopV[ix];

    pthread_mutex_lock(&lP->mutex);
    if (lP->stopping == false)                   // the second call keeps the time of the first
      lP->stopBy = nowMs() + 5000;
    lP->stopping = true;
    pthread_cond_broadcast(&lP->room);
    pthread_mutex_unlock(&lP->mutex);

    corEventfdSignal(lP->wakeFd);
  }

  for (int ix = 0; ix < loopN; ix++)
  {
    AsyncLoop* lP = &loopV[ix];

    if (lP->local == true)
    {
      pthread_mutex_lock(&lP->mutex);
      while ((lP->attached == true) && (lP->ended == false) && (nowMs() < lP->stopBy))
      {
        struct timespec ts;

        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100000000;                 // a look at the time every 100 ms
        if (ts.tv_nsec >= 1000000000)
        {
          ts.tv_sec  += 1;
          ts.tv_nsec -= 1000000000;
        }
        pthread_cond_timedwait(&lP->room, &lP->mutex, &ts);
      }
      bool unfinished = (lP->attached == true) && (lP->ended == false);
      pthread_mutex_unlock(&lP->mutex);

      if (unfinished == true)                    // the loop still runs them: to be called again when it has stopped
        return;
    }
    else
    {
      pthread_join(lP->tid, NULL);
      close(lP->epollFd);
    }
  }

  //
  // All have ended: until then one may finish a request that takes another's room
  //
  for (int ix = 0; ix < loopN; ix++)
    loopRelease(&loopV[ix]);

  keysRelease();

  if (loopV != NULL)
    free(loopV);
  loopV = NULL;
  loopN = 0;
}
