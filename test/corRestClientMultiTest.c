//
// FILE            corRestClientMultiTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// The multi engine (corRestClientMulti*), against a scripted peer
//
#include <errno.h>                                // errno, EMFILE
#include <fcntl.h>                                // fcntl, O_NONBLOCK
#include <netdb.h>                                // freeaddrinfo
#include <netinet/in.h>                           // sockaddr_in6
#include <stdio.h>                                // snprintf
#include <stdlib.h>                               // malloc, free
#include <string.h>                               // memset, strstr
#include <sys/epoll.h>                            // epoll_create1
#include <unistd.h>                               // close

#include "corBase/corCo.h"                        // corCoCreate, corCoResume
#include "corBase/corCoLoop.h"                    // corCoLoopCancel
#include "corBase/corLinux.h"                     // MSG_NOSIGNAL
#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*
#include "corRest/corRestClient.h"
#include "corRest/corRestWait.h"                  // corRestCoWaitSet

#include "mocks.h"                                // mallocMock, ...
#include "peer.h"                                 // peerStart, ...

#define OK(body)  "HTTP/1.1 200 OK\r\nContent-Length: " body

static CorRestClientMulti* multiP;
static unsigned short      port;
static const char*         scheme = "http";
static char                urlV[70][100];
static int                 urls;



static void begin(int capacity)
{
  if (multiP != NULL)
    corRestClientMultiDestroy(multiP);
  multiP = corRestClientMultiCreate(capacity);
  urls   = 0;
}

static int add(CorRestVerb verb, const char* path, const char* body)
{
  snprintf(urlV[urls], sizeof(urlV[urls]), "%s://127.0.0.1:%d%s", scheme, port, path);
  return corRestClientMultiAdd(multiP, verb, urlV[urls++], NULL, 0, body, (body != NULL)? strlen(body) : 0, NULL, NULL);
}

static CorRestClientResponse* response(int ix)
{
  return corRestClientMultiResponse(multiP, ix);
}

static const char* body(int ix)
{
  return (response(ix)->body != NULL)? response(ix)->body : "(none)";
}

static void check(int ix, int error)
{
  if (response(ix)->error != error)
    printf("  %s: %s\n", urlV[ix], response(ix)->errorDetail);
  COR_CHECK_INT(response(ix)->error, error);
  COR_CHECK_INT(response(ix)->errorDetail[0] != 0, error != 0);
  if (error != 0)
    COR_CHECK_INT(response(ix)->statusCode, 0);
}

static bool has(const char* text, const char* what)
{
  bool there = (strstr(text, what) != NULL);

  if (there == false)
    printf("  no '%s' in: %s\n", what, text);
  return there;
}

static void end(void)
{
  corRestClientMultiDestroy(multiP);
  multiP = NULL;
  corRestClientInit(1, 1, NULL);
  peerStop();
}



COR_TEST(api)
{
  corRestClientMultiDestroy(NULL);
  corRestClientMultiMaxResponse(NULL, 5);
  begin(1);
  COR_CHECK_INT(corRestClientMultiPerform(multiP, 100), 0);                       // nothing to do
  COR_CHECK_INT(add(CorVerbGet, "/", NULL), 0);
  COR_CHECK_INT(add(CorVerbGet, "/", NULL), -1);
  COR_CHECK(corRestClientMultiResponse(multiP, -1) == NULL);
  COR_CHECK(corRestClientMultiResponse(multiP, 1) == NULL);
  COR_CHECK(corRestClientMultiResponse(multiP, 0) != NULL);
  end();
}



COR_TEST(headerWithLineBreak)
{
  static CorRestKeyValue headerV[1] = { { "X-One", "1\r\nX-Two: 2" } };

  begin(1);
  corRestClientMultiAdd(multiP, CorVerbGet, "http://127.0.0.1:1/", headerV, 1, NULL, 0, NULL, NULL);
  COR_CHECK_INT(corRestClientMultiPerform(multiP, 300), 1);
  check(0, CORR_ERR_SEND);
  end();
}



COR_TEST(connectFails)
{
  int fd = peerListen(&port);

  close(fd);
  begin(1);
  add(CorVerbGet, "/", NULL);
  COR_CHECK_INT(corRestClientMultiPerform(multiP, 10000), 1);
  check(0, CORR_ERR_CONNECT);
  end();
}



//
// A cap on the body: passed, the rest is not read
//
COR_TEST(maxResponse)
{
  static char             big[200000];
  static char             bigHeader[200000];
  static const PeerAnswer answers[] = { { big, PeerNext, "/big" }, { OK("10\r\n\r\n0123456789"), PeerNext, "/fits" }, { bigHeader, PeerNext, "/header" } };

  int len = sprintf(big, OK("150000\r\n\r\n"));
  memset(&big[len], 'x', 150000);
  len = sprintf(bigHeader, "HTTP/1.1 200 OK\r\nX-Big: ");
  memset(&bigHeader[len], 'x', 150000);

  port = peerStart(answers, 3);
  begin(3);
  corRestClientMultiMaxResponse(multiP, 10);
  add(CorVerbGet, "/big", NULL);
  add(CorVerbGet, "/fits", NULL);
  add(CorVerbGet, "/header", NULL);
  COR_CHECK_INT(corRestClientMultiPerform(multiP, 5000), 3);
  check(0, CORR_ERR_TOO_LARGE);
  check(1, 0);
  COR_CHECK_STR(body(1), "0123456789");
  check(2, CORR_ERR_TOO_LARGE);
  end();
}



COR_TEST(bigBothWays)
{
  int   size  = 5 * 1024 * 1024;
  char* bytes = (char*) malloc(size + 200);
  char* sent  = (char*) malloc(size + 1);

  for (int ix = 0; ix < size; ix++)
    sent[ix] = 'a' + ix % 26;
  sent[size] = 0;

  int len = sprintf(bytes, "HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n", size);
  memcpy(&bytes[len], sent, size + 1);

  PeerAnswer answers[] = { { bytes, PeerNext, "/" } };

  port = peerStart(answers, 1);
  begin(1);
  add(CorVerbPost, "/", sent);
  COR_CHECK_INT(corRestClientMultiPerform(multiP, 10000), 1);
  check(0, 0);
  COR_CHECK_INT(response(0)->bodyLen, size);
  COR_CHECK(strcmp(body(0), sent) == 0);
  end();
  free(bytes);
  free(sent);
}



//
// ... and that peer is gone: the port refuses
//
COR_TEST(poolStaleRefused)
{
  static const PeerAnswer answers[] = { { OK("1\r\n\r\n1") } };

  corRestClientInit(4, 30, NULL);
  port = peerStart(answers, 1);
  begin(1);
  add(CorVerbGet, "/", NULL);
  corRestClientMultiPerform(multiP, 5000);
  check(0, 0);
  peerStop();

  begin(1);
  add(CorVerbGet, "/", NULL);
  corRestClientMultiPerform(multiP, 5000);
  check(0, CORR_ERR_CONNECT);
  end();
}



// ----------------------------------------------------------------------------------------------------------------------------
//
// TLS
//
//
// One peer accepts the connection and never answers the TLS handshake: its request times out, the other's is answered
//
COR_TEST(tlsMutePeer)
{
  static const PeerAnswer answers[] = { { OK("3\r\n\r\none"), PeerNext, "/one" } };
  unsigned short          mutePort;
  int                     fd = peerListen(&mutePort);

  scheme = "https";
  corRestClientTlsInsecureSet(true);
  begin(2);
  port = mutePort;
  add(CorVerbGet, "/mute", NULL);
  port = peerTlsStart(answers, 1);
  add(CorVerbGet, "/one", NULL);

  long long start = peerNowMs();

  COR_CHECK_INT(corRestClientMultiPerform(multiP, 4000), 2);
  COR_CHECK(peerNowMs() - start < 9000);
  check(0, CORR_ERR_TIMEOUT);
  check(1, 0);
  close(fd);
  end();
}



COR_TEST(tlsFails)
{
  static const PeerAnswer answers[] = { { OK("3\r\n\r\none"), PeerNext } };

  scheme = "https";
  port = peerTlsStart(answers, 1);
  begin(1);
  add(CorVerbGet, "/", NULL);                                                     // no CA has signed its certificate
  COR_CHECK_INT(corRestClientMultiPerform(multiP, 10000), 1);
  check(0, CORR_ERR_CONNECT);
  COR_CHECK(has(response(0)->errorDetail, "TLS with 127.0.0.1 failed"));
  peerStop();

  port = peerStart(answers, 1);                                                   // no TLS there
  begin(1);
  add(CorVerbGet, "/", NULL);
  COR_CHECK_INT(corRestClientMultiPerform(multiP, 200), 1);
  COR_CHECK(response(0)->error != 0);
  end();
}



// ----------------------------------------------------------------------------------------------------------------------------
//
// What the system refuses
//

#if defined(__linux__)    // mocks
//
// localhost as a list of two addresses: the first refuses
//
static int resolveTwo(const char* host, const char* portString, const struct addrinfo* hintsP, struct addrinfo** resPP)
{
  struct addrinfo* firstP;
  struct addrinfo* secondP;
  unsigned short   closedPort;
  char             closed[8];

  close(peerListen(&closedPort));
  snprintf(closed, sizeof(closed), "%d", closedPort);
  int r = __real_getaddrinfo(host, closed, hintsP, &firstP);
  r |= __real_getaddrinfo(host, portString, hintsP, &secondP);
  firstP->ai_next = secondP;
  *resPP = firstP;
  return r;
}

static int  noResolve(const char* host, const char* p, const struct addrinfo* hintsP, struct addrinfo** resPP) { return EAI_NONAME; }

static int  socketsLeft;
static int  socketSome(int family, int type, int protocol)                        { return (socketsLeft-- > 0)? __real_socket(family, type, protocol) : -1; }

static int  connectsBad;
static int  connectSome(int fd, const struct sockaddr* addrP, socklen_t len)
{
  if (connectsBad-- > 0)
  {
    errno = ENETUNREACH;
    return -1;
  }
  return __real_connect(fd, addrP, len);
}

COR_TEST(addresses)
{
  static const PeerAnswer answers[] = { { OK("3\r\n\r\none"), PeerNext, "/one" } };

  port = peerStart(answers, 1);

  getaddrinfoMock = resolveTwo;                                                   // the first refuses the connection: the second
  begin(1);
  add(CorVerbGet, "/one", NULL);
  corRestClientMultiPerform(multiP, 10000);
  check(0, 0);

  corRestClientInit(1, 1, NULL);
  connectMock = connectSome;                                                      // the first cannot be reached: the second
  connectsBad = 1;
  begin(1);
  add(CorVerbGet, "/one", NULL);
  corRestClientMultiPerform(multiP, 10000);
  check(0, 0);

  corRestClientInit(1, 1, NULL);
  connectsBad = 2;                                                                // neither
  begin(1);
  add(CorVerbGet, "/one", NULL);
  corRestClientMultiPerform(multiP, 10000);
  check(0, CORR_ERR_CONNECT);
  connectMock = NULL;

  socketMock = socketSome;
  for (int allowed = 0; allowed < 2; allowed++)                                   // no socket: for the first, or for the second when the first has refused
  {
    corRestClientInit(1, 1, NULL);
    socketsLeft = allowed + 1;                                                    // resolveTwo has one of them
    begin(1);
    add(CorVerbGet, "/one", NULL);
    corRestClientMultiPerform(multiP, 10000);
    check(0, CORR_ERR_CONNECT);
  }
  socketMock = NULL;

  getaddrinfoMock = noResolve;
  begin(1);
  add(CorVerbGet, "/one", NULL);
  corRestClientMultiPerform(multiP, 10000);
  check(0, CORR_ERR_CONNECT);
  getaddrinfoMock = NULL;
  end();
}



//
// Connected at once, without EINPROGRESS: an https request is still TLS on the wire
//
static int connectNow(int fd, const struct sockaddr* addrP, socklen_t len)
{
  int flags = fcntl(fd, F_GETFL, 0);

  fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  int r = __real_connect(fd, addrP, len);
  fcntl(fd, F_SETFL, flags);
  return r;
}

COR_TEST(connectedAtOnce)
{
  static const PeerAnswer answers[] = { { OK("3\r\n\r\none"), PeerNext, "/one" } };

  scheme = "https";
  corRestClientTlsInsecureSet(true);
  port = peerTlsStart(answers, 1);
  connectMock = connectNow;
  begin(1);
  add(CorVerbGet, "/one", NULL);
  corRestClientMultiPerform(multiP, 10000);
  connectMock = NULL;
  check(0, 0);
  COR_CHECK_STR(body(0), "one");
  end();
}



static __thread bool mine;
static __thread int  left;

static void* mallocSome(size_t size)              { return ((mine == false) || (left-- > 0))? __real_malloc(size) : NULL; }
static void* callocSome(size_t n, size_t size)    { return ((mine == false) || (left-- > 0))? __real_calloc(n, size) : NULL; }
static void* reallocSome(void* p, size_t size)    { return ((mine == false) || (left-- > 0))? __real_realloc(p, size) : NULL; }

static void memory(int allocations)
{
  mine = (allocations >= 0);
  left = allocations;
  mallocMock  = mine? mallocSome  : NULL;
  callocMock  = mine? callocSome  : NULL;
  reallocMock = mine? reallocSome : NULL;
}


COR_TEST(outOfMemory)
{
  static char             big[20000];
  static const PeerAnswer answers[] = { { big, PeerNext, "/big" } };
  int                     done = 0;
  int                     allowed;

  int len = sprintf(big, OK("19000\r\n\r\n"));
  memset(&big[len], 'x', 19000);

  port = peerStart(answers, 1);
  for (allowed = 0; (done == 0) && (allowed < 50); allowed++)
  {
    memory(allowed);
    begin(1);
    if (multiP == NULL)
    {
      memory(-1);
      continue;
    }
    add(CorVerbGet, "/big", NULL);
    corRestClientMultiPerform(multiP, 5000);
    memory(-1);

    int error = response(0)->error;

    if (error == 0)
    {
      COR_CHECK_INT(response(0)->bodyLen, 19000);
      done = 1;
    }
    else
      COR_CHECK((error == CORR_ERR_ALLOC) || (error == CORR_ERR_CONNECT));
  }
  COR_CHECK_INT(done, 1);
  COR_CHECK(allowed > 5);
  end();
}



static int     noEpoll(int flags)                                                 { errno = EMFILE; return -1; }
static ssize_t sendFails(int fd, const void* buf, size_t len, int flags)          { errno = EPIPE; return -1; }
static ssize_t sendAgain(int fd, const void* buf, size_t len, int flags)
{
  sendMock = NULL;
  errno    = EAGAIN;
  return -1;
}

COR_TEST(systemRefuses)
{
  static const PeerAnswer answers[] = { { OK("3\r\n\r\none"), PeerNext, "/one" } };

  corRestClientInit(4, 30, NULL);
  port = peerStart(answers, 1);

  begin(1);
  add(CorVerbGet, "/one", NULL);
  epoll_create1Mock = noEpoll;
  COR_CHECK_INT(corRestClientMultiPerform(multiP, 10000), -1);
  epoll_create1Mock = NULL;

  sendMock = sendAgain;
  corRestClientMultiPerform(multiP, 10000);
  check(0, 0);

  begin(1);
  add(CorVerbGet, "/one", NULL);
  sendMock = sendFails;                                                           // first on the connection of the pool, then on a new one
  corRestClientMultiPerform(multiP, 10000);
  sendMock = NULL;
  check(0, CORR_ERR_SEND);
  for (int ix = 0; (ix < 200) && (peerConnections() < 2); ix++)
    peerSleepMs(5);
  COR_CHECK_INT(peerConnections(), 2);
  end();
}
#endif  // mocks
