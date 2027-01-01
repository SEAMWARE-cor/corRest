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
// corRestClientAsyncInitLocal - start the sender with no thread of its own: on the event loop of the built-in
// HTTP server (corRestClientAsyncHere), as a coroutine of it - the same queue, order keys and limits, without the
// hand-over from one thread to another. For a server of one loop on one CPU, where a thread of its own would only
// share the CPU with the loop. A request handed over by the loop itself is started at once; one from any other
// thread waits in the queue as with the threads. 0 ok, -1 an error
//
// corRestClientAsyncStop then finishes what the sender holds on the loop, which must still run: call it before
// the HTTP server is stopped. What a loop stopped first never started is answered as failed (rc -1).
//
extern int corRestClientAsyncInitLocal(int inFlightMax, int queueMax);



// -----------------------------------------------------------------------------
//
// corRestClientAsyncHere - the calling thread is an event loop (corRestCoLoopInit done): the local sender, if it
// has none yet, runs on it - called by the built-in server's loops as they start; nothing without a local sender
//
extern void corRestClientAsyncHere(void);



// -----------------------------------------------------------------------------
//
// corRestClientAsyncHereBusy - the local sender runs on the calling thread's loop, and it, or a request of it, has not ended
//
extern bool corRestClientAsyncHereBusy(void);



// -----------------------------------------------------------------------------
//
// corRestClientAsyncFull - the sender on the HTTP loop (corRestClientAsyncInitLocal) holds --notifyQueue, or
// requests already wait for room: a request handed over now waits for room, behind them. The built-in server then holds the connection of a request whose
// post-response phase starts (corHttpHold) until that phase ends - the client that brings more waits, as all of
// them do when a sender thread is full. false for the sender threads, and with no sender.
//
extern bool corRestClientAsyncFull(void);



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
// corRestClientAsyncStop - stop the sender: what it holds is finished (each request has its timeout), for 5 seconds at
// most - what is left then is failed (rc -1) - then the threads end
//
// The local sender, its 5 seconds over: still on (corRestClientAsyncOn) - its loop fails what is left as it stops, and
// this function, called once more after that, ends it.
//
extern void corRestClientAsyncStop(void);

#endif  // CORREST_CORRESTCLIENTASYNC_H_
