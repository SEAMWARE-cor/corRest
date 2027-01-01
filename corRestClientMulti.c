//
// FILE            corRestClientMulti.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// Concurrent multi-request engine for the HTTP client.
//

#include <stdio.h>                               // snprintf
#include <stdlib.h>                              // calloc, malloc, free
#include <string.h>                              // memset, memcmp, memcpy, strlen, strcmp, strncmp, strerror
#include <stdbool.h>                             // bool, true, false
#include <unistd.h>                              // close, read, write
#include <errno.h>                               // errno
#include <fcntl.h>                               // fcntl
#include <poll.h>                                // poll
#include <sys/socket.h>                          // socket, connect, recv, send, MSG_NOSIGNAL
#include <netinet/in.h>                          // sockaddr_in
#include <netinet/tcp.h>                         // TCP_NODELAY
#include <limits.h>                              // INT_MAX
#include <netdb.h>                               // getaddrinfo, freeaddrinfo
#include <time.h>                                // clock_gettime

#include "corBase/corMemory.h"                   // corMalloc, corCalloc, corRealloc
#include "corBase/corLinux.h"                    // epoll_create1, epoll_ctl, epoll_wait, MSG_NOSIGNAL (macOS: kqueue)
#include "corBase/corCo.h"                      // corCoCurrent
#include "corRest/corRestResolve.h"             // corRestResolve
#if COR_WITH_CLIENT_PROXY
#include "corRest/corRestClientProxy.h"         // corRestClientProxyFor, corRestClientProxyTunnel
#endif
#include "corRest/corRestWait.h"                // corRestWaitFd
#include "corRest/corRestClient.h"                 // CorRestClientConn, CorRestClientMulti, CorRestClientRequest, CorRestClientResponse
#include "corAlloc/CorAlloc.h"                   // CorAlloc



// Forward declarations from corRestClientParse.c
extern int corRestClientResponseComplete(CorRestClientConn* conn);
extern int corRestClientParseResponse(CorRestClientConn* conn, CorRestClientResponse* resp, CorAlloc* allocP);

// From corRestClientRequest.c and corRestClientPool.c
extern int  corRestClientRequestRender(CorRestClientRequest* req, const char* body, int bodyLen, char** bufP, char* why, int whyLen);
extern void corRestClientConnFree(CorRestClientConn* conn);



// -----------------------------------------------------------------------------
//
// Entry states
//
typedef enum CorrMultiState
{
  CorrStateInit = 0,
  CorrStateConnecting,
  CorrStateTls,
  CorrStateWriting,
  CorrStateReading,
  CorrStateDone,
} CorrMultiState;



// -----------------------------------------------------------------------------
//
// CorrMultiEntry - per-request state within multi engine
//
typedef struct CorrMultiEntry
{
  CorrMultiState          state;
  CorRestClientConn*      conn;
  CorRestClientRequest    req;
  CorRestClientResponse   resp;
  CorAlloc*              allocP;
  void*                  userData;

  char*                  sendBuf;
  int                    sendLen;
  int                    sendPos;

  int                    error;

  bool                   fromPool;
  bool                   retried;
} CorrMultiEntry;



// -----------------------------------------------------------------------------
//
// CorRestClientMulti - the multi engine
//
struct CorRestClientMulti
{
  CorrMultiEntry*  entries;
  int             count;
  int             capacity;
  int             done;
  int64_t         maxResponseBytes;  // the cap of each response's body (0 = none) - corRestClientMultiMaxResponse
};



// -----------------------------------------------------------------------------
//
// setNonBlocking -
//
static void setNonBlocking(int fd)
{
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0)
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}



// -----------------------------------------------------------------------------
//
// nowMs -
//
static uint64_t nowMs(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}



// -----------------------------------------------------------------------------
//
// corRestClientMultiCreate - Create a multi-request engine
//
CorRestClientMulti* corRestClientMultiCreate(int capacity)
{
  CorRestClientMulti* multi = (CorRestClientMulti*)corCalloc(1, sizeof(CorRestClientMulti));
  if (multi == NULL)
    return NULL;

  multi->entries = (CorrMultiEntry*)corCalloc(capacity, sizeof(CorrMultiEntry));
  if (multi->entries == NULL)
  {
    free(multi);
    return NULL;
  }

  multi->capacity = capacity;
  return multi;
}



// -----------------------------------------------------------------------------
//
// corRestClientMultiMaxResponse - cap the body of each response (0 = none)
//
void corRestClientMultiMaxResponse(CorRestClientMulti* multi, int64_t maxBytes)
{
  if (multi != NULL)
    multi->maxResponseBytes = (maxBytes > 0) ? maxBytes : 0;
}



// -----------------------------------------------------------------------------
//
// responseTooLarge - has what is read of a response passed the engine's cap on a body?
//
// The body is what follows the header block; until the header block has ended, the bytes read are
// all header, and a header block of more than 64 KiB on top of the cap counts as too large too.
// Searched only once the buffer holds more than the cap - below it, nothing can have passed it.
//
static bool responseTooLarge(CorRestClientMulti* multi, CorRestClientConn* conn)
{
  if ((multi->maxResponseBytes == 0) || (conn->bufLen <= multi->maxResponseBytes))
    return false;

  const char* endP = (const char*) memmem(conn->buf, conn->bufLen, "\r\n\r\n", 4);

  if (endP == NULL)
    return conn->bufLen > multi->maxResponseBytes + 65536;

  int64_t bodyBytes = conn->bufLen - ((endP + 4) - conn->buf);

  return bodyBytes > multi->maxResponseBytes;
}



// -----------------------------------------------------------------------------
//
// corRestClientMultiAdd - Add a request to the multi engine
//
int corRestClientMultiAdd(CorRestClientMulti* multi, CorRestVerb verb, const char* url,
                         CorRestKeyValue* headers, int headerCount,
                         const char* body, int bodyLen,
                         CorAlloc* allocP, void* userData)
{
  if (multi->count >= multi->capacity)
    return -1;

  int idx = multi->count++;
  CorrMultiEntry* entry = &multi->entries[idx];

  memset(entry, 0, sizeof(CorrMultiEntry));

  corRestClientRequestInit(&entry->req, verb, url, allocP);

  for (int i = 0; i < headerCount; i++)
    corRestClientRequestHeader(&entry->req, headers[i].key, headers[i].value);

  if (body != NULL && bodyLen > 0)
    corRestClientRequestBody(&entry->req, body, bodyLen);

  entry->allocP  = allocP;
  entry->userData = userData;
  entry->state    = CorrStateInit;

  memset(&entry->resp, 0, sizeof(CorRestClientResponse));
  entry->resp.headerV    = entry->resp.headers;
  entry->resp.headerSize = COR_REST_INITIAL_KV_SLOTS;

  return idx;
}



// -----------------------------------------------------------------------------
//
// entryDone - the request is finished: with its response, or with an error and what it was
//
static void entryDone(CorRestClientMulti* multi, CorrMultiEntry* entry, int error, const char* detail)
{
  entry->state      = CorrStateDone;
  entry->resp.error = error;
  multi->done++;

  if (detail != entry->resp.errorDetail)
    snprintf(entry->resp.errorDetail, sizeof(entry->resp.errorDetail), "%s", detail);
}



// -----------------------------------------------------------------------------
//
// startConnect - Initiate non-blocking TCP connect
//
static int startConnect(CorrMultiEntry* entry)
{
  CorRestClientRequest* req = &entry->req;

  bool isTls = (strcmp(req->scheme, "https") == 0) ? true : false;
  CorRestClientConn* conn = corRestClientPoolGet(req->host, req->port, isTls);

  if (conn != NULL)
  {
    entry->conn     = conn;
    entry->state    = CorrStateWriting;
    entry->fromPool = true;
    return 0;
  }

  struct addrinfo  hints;
  struct addrinfo* res = NULL;
  char             portStr[8];
  const char*      connectHost = req->host;          // where the socket goes: the host, or its proxy
  unsigned short   connectPort = req->port;

#if COR_WITH_CLIENT_PROXY
  CorRestClientProxyRoute route;

  if (corRestClientProxyFor(isTls, req->host, &route))
  {
    connectHost = route.host;
    connectPort = route.port;

    //
    // What a failure to reach it is - said by the connect steps' failures; cleared once connected
    //
    snprintf(entry->resp.errorDetail, sizeof(entry->resp.errorDetail), "Connection to the proxy %.200s:%d failed", route.host, route.port);
  }
#endif

  memset(&hints, 0, sizeof(hints));
  hints.ai_family   = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  snprintf(portStr, sizeof(portStr), "%d", connectPort);

  if (corRestResolve(connectHost, portStr, &hints, &res) != 0 || res == NULL)
    return -1;

  //
  // EVERY address, not just the first. AF_UNSPEC means getaddrinfo may answer
  // with IPv6 ahead of IPv4 - "localhost" commonly resolves ::1 first - and a
  // listener bound to IPv4 only then refuses that address instantly. Taking the
  // first result and giving up turns a perfectly reachable endpoint into
  // "Connection failed", which is exactly what happened the first time these
  // tests ran somewhere other than a workstation: every distributed operation to
  // localhost failed while the same endpoint answered curl.
  //
  // The blocking client (corRestClient.c) has always walked the list; this one
  // did not. Note the asymmetry with connect() here being non-blocking: a
  // candidate that returns EINPROGRESS is ACCEPTED, and a genuine failure only
  // shows later - so this loop can only skip addresses that fail immediately,
  // which is precisely the ::1-refused case it exists for.
  //
  int              fd = -1;
  struct addrinfo* rp;

  for (rp = res; rp != NULL; rp = rp->ai_next)
  {
    fd = corRestClientSocket(rp->ai_family);
    if (fd < 0)
      continue;

    setNonBlocking(fd);

    int opt = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));

    if ((connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) || (errno == EINPROGRESS))
      break;

    close(fd);
    fd = -1;
  }

  if (fd < 0)
  {
    freeaddrinfo(res);
    return -1;
  }

  conn = (CorRestClientConn*)corCalloc(1, sizeof(CorRestClientConn));
  if (conn == NULL)
  {
    close(fd);
    freeaddrinfo(res);
    return -1;
  }

  conn->fd        = fd;
  conn->aiList    = res;                       // owned by the conn from here
  conn->aiNext    = rp->ai_next;
  conn->port      = req->port;
  conn->tls       = isTls;
  conn->keepAlive = true;
  conn->bufSize   = 8192;
  conn->buf       = (char*)corMalloc(conn->bufSize);
  snprintf(conn->host, sizeof(conn->host), "%s", req->host);

  if (conn->buf == NULL)
  {
    corRestClientConnFree(conn);
    return -1;
  }

  //
  // Connected at once or not, the socket is writable when it is: what comes after the connect is in one place
  //
  entry->conn  = conn;
  entry->state = CorrStateConnecting;

  return 0;
}



// -----------------------------------------------------------------------------
//
// connectNextAddress - the previous candidate failed; try the one after it
//
// Returns the new fd, or -1 when the list is exhausted. The caller re-arms epoll
// on the new descriptor: it is a different socket, and the old one is gone.
//
static int connectNextAddress(CorRestClientConn* conn)
{
  while (conn->aiNext != NULL)
  {
    struct addrinfo* rp = conn->aiNext;
    conn->aiNext = rp->ai_next;

    int fd = corRestClientSocket(rp->ai_family);
    if (fd < 0)
      continue;

    setNonBlocking(fd);

    int opt = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));

    if ((connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) || (errno == EINPROGRESS))
    {
      close(conn->fd);
      conn->fd = fd;
      return fd;
    }

    close(fd);
  }

  return -1;
}



// -----------------------------------------------------------------------------
//
// aiDone - release the address list a connection was still walking
//
static void aiDone(CorRestClientConn* conn)
{
  if (conn->aiList != NULL)
  {
    freeaddrinfo(conn->aiList);
    conn->aiList = NULL;
    conn->aiNext = NULL;
  }
}



// -----------------------------------------------------------------------------
//
// tlsStep - the TLS handshake, as far as it goes without a wait; -1: failed
//
static int tlsStep(CorrMultiEntry* entry, int epollFd, uint32_t idx)
{
  CorRestClientConn* conn = entry->conn;
  int                want = corRestClientTlsHandshake(conn);

  if (want < 0)
  {
    snprintf(entry->resp.errorDetail, sizeof(entry->resp.errorDetail), "TLS with %.200s failed", conn->host);
    corRestClientTlsClose(conn);
    return -1;
  }

  struct epoll_event ev;

  ev.data.u32 = idx;
  ev.events   = (want == POLLIN)? EPOLLIN : EPOLLOUT;
  epoll_ctl(epollFd, EPOLL_CTL_MOD, conn->fd, &ev);

  if (want == 0)
    entry->state = CorrStateWriting;
  return 0;
}



// -----------------------------------------------------------------------------
//
// finishConnect - the socket is writable: connected, or not (-1). For https, the proxy's tunnel and the handshake begin.
//
static int finishConnect(CorrMultiEntry* entry, int epollFd, uint32_t idx, int msLeft)
{
  CorRestClientConn* conn = entry->conn;

  int err = 0;
  socklen_t errLen = sizeof(err);
  getsockopt(conn->fd, SOL_SOCKET, SO_ERROR, &err, &errLen);
  if (err != 0)
    return -1;

  if (conn->tls == false)
  {
    entry->state = CorrStateWriting;
    return 0;
  }

#if COR_WITH_CLIENT_PROXY
  //
  // Through a proxy: the tunnel to the host first - its TLS goes through it. The other requests wait meanwhile.
  //
  CorRestClientProxyRoute route;
  char                    why[256];
  int                     tunnelMs = (entry->req.connectTimeoutMs < msLeft)? entry->req.connectTimeoutMs : msLeft;

  if (corRestClientProxyFor(true, conn->host, &route) &&
      (corRestClientProxyTunnel(conn->fd, conn->host, conn->port, &route, tunnelMs, why, sizeof(why)) != 0))
  {
    snprintf(entry->resp.errorDetail, sizeof(entry->resp.errorDetail), "%s", why);
    return -1;
  }
#endif

  if (corRestClientTlsStart(conn) != 0)
  {
    snprintf(entry->resp.errorDetail, sizeof(entry->resp.errorDetail), "TLS with %.200s failed", conn->host);
    return -1;
  }

  entry->state = CorrStateTls;
  return tlsStep(entry, epollFd, idx);
}



// -----------------------------------------------------------------------------
//
// connectAgain - a connection of the pool that turned out to be closed: the request once more, on a new one
//
static void connectAgain(CorRestClientMulti* multi, CorrMultiEntry* entry, int epollFd, uint32_t idx)
{
  epoll_ctl(epollFd, EPOLL_CTL_DEL, entry->conn->fd, NULL);
  corRestClientConnFree(entry->conn);

  entry->conn     = NULL;
  entry->fromPool = false;
  entry->retried  = true;
  entry->sendPos  = 0;

  if (startConnect(entry) != 0)
  {
    entryDone(multi, entry, CORR_ERR_CONNECT, (entry->resp.errorDetail[0] != 0)? entry->resp.errorDetail : "Connection failed");
    return;
  }

  struct epoll_event ev;
  ev.data.u32 = idx;
  ev.events   = EPOLLOUT;
  epoll_ctl(epollFd, EPOLL_CTL_ADD, entry->conn->fd, &ev);
}



// -----------------------------------------------------------------------------
//
// corRestClientMultiPerform - Execute all pending requests concurrently
//
int corRestClientMultiPerform(CorRestClientMulti* multi, int timeoutMs)
{
  if (multi->count == 0)
    return 0;

  int epollFd = epoll_create1(0);
  if (epollFd < 0)
    return -1;

  uint64_t startTime = nowMs();

  for (int i = 0; i < multi->count; i++)
  {
    CorrMultiEntry* entry = &multi->entries[i];

    if (corRestClientUrlParse(&entry->req) != 0)
    {
      entryDone(multi, entry, CORR_ERR_URL, "Malformed URL");
      continue;
    }

    char why[256];

    entry->sendPos = 0;
    entry->sendLen = corRestClientRequestRender(&entry->req, entry->req.body, entry->req.bodyLen, &entry->sendBuf, why, sizeof(why));
    if (entry->sendLen < 0)
    {
      entryDone(multi, entry, entry->sendLen, why);
      continue;
    }

    if (startConnect(entry) != 0)
    {
      entryDone(multi, entry, CORR_ERR_CONNECT, (entry->resp.errorDetail[0] != 0)? entry->resp.errorDetail : "Connection failed");   // a proxy's is said already
      continue;
    }

    struct epoll_event ev;
    ev.data.u32 = (uint32_t)i;
    ev.events   = EPOLLOUT;
    epoll_ctl(epollFd, EPOLL_CTL_ADD, entry->conn->fd, &ev);
  }

  // Event loop
  struct epoll_event events[64];

  while (multi->done < multi->count)
  {
    uint64_t elapsed = nowMs() - startTime;
    if ((int)elapsed >= timeoutMs)
    {
      for (int i = 0; i < multi->count; i++)
      {
        CorrMultiEntry* entry = &multi->entries[i];
        if (entry->state != CorrStateDone)
          entryDone(multi, entry, CORR_ERR_TIMEOUT, "Request timeout");
      }
      break;
    }

    int waitMs = timeoutMs - (int)elapsed;
    if (waitMs > 1000)
      waitMs = 1000;

    //
    // Inside a coroutine, the wait is the scheduler's (corRestWaitFd - an epoll fd is pollable itself),
    // and the set is then read without waiting. Elsewhere one epoll_wait, as always.
    //
    int nev;
    if (corCoCurrent() != NULL)
    {
      int w = corRestWaitFd(epollFd, POLLIN, waitMs, NULL);

      //
      // -1: no wait is to be had - the loop is stopping (ECANCELED, corCoLoopCancel) or the wait itself
      // failed. Waiting again would fail again, at once, round after round until the deadline: every
      // request still open ends here
      //
      if (w < 0)
      {
        char why[100];

        snprintf(why, sizeof(why), "No wait for the response: %s", strerror(errno));

        for (int i = 0; i < multi->count; i++)
        {
          CorrMultiEntry* entry = &multi->entries[i];

          if (entry->state != CorrStateDone)
            entryDone(multi, entry, CORR_ERR_RECV, why);
        }
        break;
      }

      nev = (w > 0) ? epoll_wait(epollFd, events, 64, 0) : 0;
    }
    else
      nev = epoll_wait(epollFd, events, 64, waitMs);

    for (int e = 0; e < nev; e++)
    {
      int idx = (int)events[e].data.u32;
      CorrMultiEntry* entry = &multi->entries[idx];

      if (entry->state == CorrStateDone)
        continue;

      CorRestClientConn* conn = entry->conn;

      switch (entry->state)
      {
        case CorrStateConnecting:
        case CorrStateTls:
        {
          int r;

          if (entry->state == CorrStateConnecting)
          {
            int left = timeoutMs - (int) (nowMs() - startTime);

            r = finishConnect(entry, epollFd, idx, (left > 0)? left : 0);
          }
          else
            r = tlsStep(entry, epollFd, idx);

          if (r != 0)
          {
            //
            // This candidate refused. A non-blocking connect answers EINPROGRESS
            // even for a port nobody listens on, so the choice of address can
            // only be judged here - and "localhost" resolves ::1 before
            // 127.0.0.1 on most systems while a server may be listening on IPv4
            // alone. Try the next address before calling the endpoint dead.
            //
            int newFd = connectNextAddress(conn);

            if (newFd >= 0)
            {
              struct epoll_event ev;
              ev.data.u32 = (uint32_t)idx;
              ev.events   = EPOLLOUT;
              epoll_ctl(epollFd, EPOLL_CTL_ADD, newFd, &ev);
              entry->state = CorrStateConnecting;
              break;
            }

            // what a proxy or TLS refused is said already
            entryDone(multi, entry, CORR_ERR_CONNECT, (entry->resp.errorDetail[0] != 0)? entry->resp.errorDetail : "Connection failed");
            break;
          }

          if (entry->state == CorrStateWriting)
          {
            aiDone(conn);                    // connected: the rest of the list is moot
            entry->resp.errorDetail[0] = 0;  // and no failure to tell
          }
          break;
        }

        case CorrStateWriting:
        {
          int remaining = entry->sendLen - entry->sendPos;
          int n;

          if (conn->ssl != NULL)
            n = corRestClientTlsWrite(conn, entry->sendBuf + entry->sendPos, remaining);
          else
            n = (int)send(conn->fd, entry->sendBuf + entry->sendPos, remaining, MSG_NOSIGNAL);   // a receiver gone: EPIPE, not SIGPIPE

          if (n < 0)
          {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
              break;

            if (entry->fromPool && !entry->retried)
            {
              connectAgain(multi, entry, epollFd, idx);
              break;
            }

            char why[100];

            snprintf(why, sizeof(why), "send() failed (errno=%d %s)", errno, strerror(errno));
            entryDone(multi, entry, CORR_ERR_SEND, why);
            break;
          }

          entry->sendPos += n;

          if (entry->sendPos >= entry->sendLen)
          {
            entry->state = CorrStateReading;
            conn->bufLen = 0;
            conn->head   = (entry->req.verb == CorVerbHead);

            struct epoll_event ev;
            ev.data.u32 = (uint32_t)idx;
            ev.events   = EPOLLIN;
            epoll_ctl(epollFd, EPOLL_CTL_MOD, conn->fd, &ev);
          }
          break;
        }

        case CorrStateReading:
        {
          //
          // Over TLS, one read may leave bytes OpenSSL has already taken off the socket and decrypted
          // (SSL_pending): the socket then never becomes readable again for them, and epoll would wait for
          // the timeout. So, while the response is incomplete and OpenSSL holds more, read again here.
          //
        readMore:
          if (conn->bufSize - conn->bufLen < 4096)
          {
            int   newSize = (conn->bufSize <= INT_MAX / 2)? conn->bufSize * 2 : 0;                  // not over 1 GiB
            char* newBuf  = (newSize != 0)? (char*)corRealloc(conn->buf, newSize) : NULL;

            if (newBuf == NULL)
            {
              char why[100];

              snprintf(why, sizeof(why), "Failed to grow recv buffer (size=%d)", conn->bufSize);
              entryDone(multi, entry, CORR_ERR_ALLOC, why);
              break;
            }
            conn->buf     = newBuf;
            conn->bufSize = newSize;
          }

          int n;
          if (conn->ssl != NULL)
            n = corRestClientTlsRead(conn, conn->buf + conn->bufLen, conn->bufSize - conn->bufLen);
          else
            n = (int)read(conn->fd, conn->buf + conn->bufLen, conn->bufSize - conn->bufLen);

          if (n <= 0)
          {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
              break;

            int recvErrno = (n == 0)? 0 : errno;

            if (entry->fromPool && !entry->retried && conn->bufLen == 0)
            {
              connectAgain(multi, entry, epollFd, idx);
              break;
            }

            // Peer closed cleanly (n == 0): for HTTP/1.0-with-Connection-close
            // framing (no Content-Length, no chunked) EOF is the legitimate
            // body terminator — what's in the buffer IS the complete response.
            // Try to parse it before declaring an error; if the parser
            // succeeds (it knows about the !keepAlive case), succeed too.
            if (n == 0 && conn->bufLen > 0)
            {
              int pr = corRestClientParseResponse(conn, &entry->resp, entry->allocP);
              if (pr == 0 || pr == -2)
              {
                entryDone(multi, entry, (pr == 0)? 0 : CORR_ERR_ALLOC, (pr == 0)? "" : "Failed to allocate the response");
                break;
              }
              // anything else is truncated: an error
            }

            // include the head of the buffer (CR/LF replaced with | and ~)
            // so the trace stays single-line yet shows HTTP framing.
            char buf[256];
            int  dumpLen = conn->bufLen < 200 ? conn->bufLen : 200;
            int  j = 0;
            for (int k = 0; k < dumpLen && j < (int)sizeof(buf)-1; k++)
            {
              char c = conn->buf[k];
              buf[j++] = (c == '\r') ? '|' : (c == '\n') ? '~' : c;
            }
            buf[j] = 0;
            //
            // The precisions are what make this fit: errorDetail is 256 bytes and
            // the head alone can be 255, so without them the compiler is right to
            // warn that the tail of the message may be lost. Bounded, the worst
            // case is a truncated head - which is what a "head" is for anyway.
            //
            snprintf(entry->resp.errorDetail, sizeof(entry->resp.errorDetail),
                     "%s (n=%d, errno=%d %.40s, bufLen=%d, head=%.120s)",
                     (n == 0) ? "Connection closed by peer" : "recv() failed",
                     n, recvErrno, strerror(recvErrno), conn->bufLen, buf);
            entryDone(multi, entry, (n == 0)? CORR_ERR_CLOSED : CORR_ERR_RECV, entry->resp.errorDetail);
            break;
          }

          conn->bufLen += n;

          //
          // The cap on a body (corRestClientMultiMaxResponse): passed, the request ends here and the
          // connection is closed (an error is never pooled) - the rest of the body is not read
          //
          if (responseTooLarge(multi, conn))
          {
            char why[100];

            snprintf(why, sizeof(why), "response body larger than %lld bytes - not read further", (long long) multi->maxResponseBytes);
            entryDone(multi, entry, CORR_ERR_TOO_LARGE, why);
            break;
          }

          int cr = corRestClientResponseComplete(conn);
          if (cr == 0)
          {
            bool ok = (corRestClientParseResponse(conn, &entry->resp, entry->allocP) == 0);   // complete, and so well-formed: only memory can fail

            entryDone(multi, entry, ok? 0 : CORR_ERR_ALLOC, ok? "" : "Failed to allocate the response");
          }
          else if (cr < 0)
            entryDone(multi, entry, CORR_ERR_PARSE, "Malformed HTTP response");
          else if ((conn->ssl != NULL) && (corRestClientTlsPending(conn) > 0))
            goto readMore;
          break;
        }

        default:
          break;
      }
    }
  }

  // Cleanup
  for (int i = 0; i < multi->count; i++)
  {
    CorrMultiEntry* entry = &multi->entries[i];

    free(entry->sendBuf);
    entry->sendBuf = NULL;

    if (entry->conn != NULL)
    {
      if (entry->resp.error == 0 && entry->conn->keepAlive)
        corRestClientPoolPut(entry->conn);
      else
        corRestClientConnFree(entry->conn);   // and the address list it may still have
      entry->conn = NULL;
    }
  }

  close(epollFd);

  return multi->done;
}



// -----------------------------------------------------------------------------
//
// corRestClientMultiResponse - Get the response for entry at index
//
CorRestClientResponse* corRestClientMultiResponse(CorRestClientMulti* multi, int index)
{
  if (index < 0 || index >= multi->count)
    return NULL;

  return &multi->entries[index].resp;
}



// -----------------------------------------------------------------------------
//
// corRestClientMultiDestroy - Free the multi engine
//
void corRestClientMultiDestroy(CorRestClientMulti* multi)
{
  if (multi == NULL)
    return;

  for (int i = 0; i < multi->count; i++)
  {
    CorrMultiEntry* entry = &multi->entries[i];

    free(entry->sendBuf);

    corRestClientResponseCleanup(&entry->resp);  // the header vector and the response's copy, if malloc'd

    corRestClientRequestCleanup(&entry->req);   // the header vector, if malloc'd - not an allocator's
  }

  free(multi->entries);
  free(multi);
}
