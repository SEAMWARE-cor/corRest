#ifndef CORREST_CORRESTCLIENTASYNC_H_
#define CORREST_CORRESTCLIENTASYNC_H_

//
// FILE            corRestClientAsync.h
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// corRestClientAsync - send a request and go on: the answer comes to a function of the caller's, later
//
// A sender is one or more threads of its own, each an epoll loop with coroutines on it (corBase corCoLoop,
// bound to corRest by corRestCoLoopInit). A request handed to it is copied - its URL, its headers, its body -
// and sent by corRestClientSend in a coroutine of a loop: every wait of the client (connect, TLS, DNS, write,
// read) yields to the loop, so one thread has many requests on their way at once. When the answer is there,
// or the request failed, the caller's function is called on the loop's thread, with the response.
//
// A loop has at most inFlightMax requests on their way at once - so many connections - and holds at most queueMax
// (waiting and on their way); a caller that hands it one more waits until there is room: what is handed over is
// never dropped.
//
#include <stdbool.h>                             // bool

#include "corRest/corRestClient.h"               // CorRestClientRequest, CorRestClientResponse



// -----------------------------------------------------------------------------
//
// CorRestAsyncDone - the answer to a request handed to the sender
//
// On the loop's thread, in a coroutine of it: it may wait (corRestWaitFd yields), it must not block for long -
// every other request of the loop waits meanwhile. rc: corRestClientSend's. respP: the response - its memory
// is released when the function returns. No request is bound to the thread (corRestP NULL).
//
typedef void (*CorRestAsyncDone)(void* ctx, int rc, CorRestClientResponse* respP);



// -----------------------------------------------------------------------------
//
// corRestClientAsyncInit - start the sender: threadN loops, each at most inFlightMax requests on their way and
// queueMax held (queueMax >= inFlightMax); 0 ok, -1 an error
//
extern int corRestClientAsyncInit(int threadN, int inFlightMax, int queueMax);



// -----------------------------------------------------------------------------
//
// corRestClientAsyncOn - the sender is running
//
extern bool corRestClientAsyncOn(void);



// -----------------------------------------------------------------------------
//
// corRestClientAsyncSend - hand a built request (verb, URL, headers, body, timeouts) to the sender
//
// What reqP holds is copied: the caller may clean it up as soon as this returns. Waits while the chosen
// loop holds queueMax requests. doneF(ctx, ...) is called once, later, on the loop's thread. 0 ok, -1 not
// sent (the sender is not running, or out of memory) - doneF is then not called.
//
// key - the order key: the requests handed over with one key go out one at a time, each when the one before
// it is answered, in the order handed over (one receiver's notifications of one subscription); requests of
// different keys, or with none (NULL), in any order, many at once.
//
extern int corRestClientAsyncSend(CorRestClientRequest* reqP, void* key, CorRestAsyncDone doneF, void* ctx);



// -----------------------------------------------------------------------------
//
// corRestClientAsyncStop - stop the sender: what is on its way is finished (each request has its timeout),
// then the threads end
//
extern void corRestClientAsyncStop(void);

#endif  // CORREST_CORRESTCLIENTASYNC_H_
