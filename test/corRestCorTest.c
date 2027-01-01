//
// FILE            corRestCorTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// cor:// - the server against a raw client, the client against a raw peer, and the two together
//
#if COR_WITH_COR_PROTOCOL

#include <errno.h>                                // errno, EMFILE, ECONNRESET
#include <poll.h>                                 // poll, POLLIN
#include <pthread.h>                              // pthread_create, pthread_join
#include <stdio.h>                                // snprintf
#include <stdlib.h>                               // malloc, free
#include <string.h>                               // memcpy, strcmp, strlen
#include <sys/socket.h>                           // send, recv, setsockopt
#include <sys/time.h>                             // struct timeval
#include <unistd.h>                               // close, pipe, usleep

#include "corAlloc/corAllocBufferInit.h"          // corAllocBufferInit
#include "corAlloc/corAllocBufferReset.h"         // corAllocBufferReset
#include "corBase/corCo.h"                        // corCoCreate
#include "corBase/corCoLoop.h"                    // corCoLoopEvent, ...
#include "corBase/corLinux.h"                     // epoll_create1, epoll_wait
#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*
#include "corRest/corRest.h"                      // corRest
#include "corRest/corRestBackend.h"               // corRestWorkerPoolStop
#include "corRest/corRestCor.h"
#include "corRest/corRestHooks.h"                 // corRestSet...Hook
#include "corRest/corRestInHeader.h"              // corRestInHeader
#include "corRest/corRestInit.h"                  // corRestPrepare
#include "corRest/corRestOutHeader.h"             // corRestOutHeaderAdd
#include "corRest/corRestProblem.h"               // corRestProblem
#include "corRest/corRestWait.h"                  // corRestWaitFd, corRestCoLoopInit
#include "corTree/corTreeBin.h"                   // corTreeBinEncode, corTreeBinDecode
#include "corTree/corTreeBuilder.h"               // corTreeObject, ...
#include "corTree/corTreeLookup.h"                // corTreeLookup

#include "mocks.h"                                // mallocMock, ...
#include "peer.h"                                 // peerListen, peerConnect, ...

enum { HELLO = 1, HELLO_ACK = 2, REQUEST = 3, RESPONSE = 4 };

static const char* namespaceV[] = { "https://uri.example.org/ns/", "https://other.example.org/" };



// ----------------------------------------------------------------------------------------------------------------------------
//
// Raw - one end of a connection, by hand: the frames as the test wants them
//
typedef struct Raw
{
  int           fd;
  CorBinTables  out;
  CorBinTables  in;
} Raw;

static __thread CorAlloc  ka;                      // the test's trees
static __thread char      kaBuf[1024];
static __thread bool      kaUp;
static __thread bool      testThread;              // not the server's: its allocations do not fail (oom tests)

static CorAlloc* kaGet(void)
{
  if (kaUp == false)
    corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 16 * 1024, NULL, "test");
  kaUp = true;
  return &ka;
}

static void kaEnd(void)
{
  if (kaUp == true)
    corAllocBufferReset(&ka, false);
  kaUp = false;
}



static void rawTables(Raw* rP)
{
  corTreeBinTablesInit(&rP->out, 1024, 8192);
  corTreeBinTablesInit(&rP->in,  1024, 8192);
  corTreeBinTablesPreload(&rP->out, namespaceV, 2);
  corTreeBinTablesPreload(&rP->in,  namespaceV, 2);
}

static void rawClose(Raw* rP)
{
  close(rP->fd);
  corTreeBinTablesRelease(&rP->out);
  corTreeBinTablesRelease(&rP->in);
  memset(rP, 0, sizeof(Raw));
  rP->fd = -1;
}



//
// rawFrame - a frame, malloc'd: its length in *lenP
//
static char* rawFrame(Raw* rP, int type, uint32_t correlation, CorNode* treeP, int* lenP)
{
  CorBinBuffer b     = { (char*) malloc(1024), 16, 1024 };
  bool         plain = (type == HELLO) || (type == HELLO_ACK);

  corTreeBinEncode(treeP, NULL, plain? NULL : &rP->out, &b);

  uint32_t bodyLen = b.len - 16;

  memset(b.buf, 0, 16);
  memcpy(b.buf, "\xC0OR\x01", 4);
  b.buf[4] = type;
  memcpy(&b.buf[8],  &correlation, 4);
  memcpy(&b.buf[12], &bodyLen, 4);
  *lenP = b.len;
  return b.buf;
}

static bool rawWrite(int fd, const char* buf, int len)
{
  while (len > 0)
  {
    ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);

    if (n <= 0)
      return false;
    buf += n;
    len -= n;
  }
  return true;
}

static void rawSend(Raw* rP, int type, uint32_t correlation, CorNode* treeP)
{
  int   len;
  char* frame = rawFrame(rP, type, correlation, treeP, &len);

  rawWrite(rP->fd, frame, len);
  free(frame);
}

static bool readFull(int fd, char* buf, int len)
{
  while (len > 0)
  {
    ssize_t n = recv(fd, buf, len, 0);

    if (n <= 0)
      return false;
    buf += n;
    len -= n;
  }
  return true;
}

//
// rawRecv - the next frame's type (0: the connection was closed; -1: nothing for 5 s), its correlation and tree
//
static int rawRecv(Raw* rP, uint32_t* correlationP, CorNode** treePP)
{
  char     h[16];
  uint32_t len;

  *treePP = NULL;
  errno   = 0;
  if (readFull(rP->fd, h, 16) == false)
    return ((errno == EAGAIN) || (errno == EWOULDBLOCK))? -1 : 0;

  memcpy(correlationP, &h[8],  4);
  memcpy(&len,         &h[12], 4);

  char* buf = corAlloc(kaGet(), len + 1);

  if (readFull(rP->fd, buf, len) == false)
    return 0;

  const char* error;
  bool        plain = (h[4] == HELLO) || (h[4] == HELLO_ACK);

  *treePP = corTreeBinDecode(buf, len, NULL, plain? NULL : &rP->in, kaGet(), &error);
  return h[4];
}

static CorNode* helloMake(int version, int terms, int namespaces)
{
  CorNode* treeP = corTreeObject(kaGet(), NULL);

  corTreeChildAdd(treeP, corTreeInteger(kaGet(), "version", version));
  corTreeChildAdd(treeP, corTreeInteger(kaGet(), "terms", terms));
  corTreeChildAdd(treeP, corTreeInteger(kaGet(), "namespaces", namespaces));
  return treeP;
}

static CorNode* requestMake(const char* verb, const char* path, CorNode* bodyP)
{
  CorNode* treeP = corTreeObject(kaGet(), NULL);
  CorNode* hdrP  = corTreeObject(kaGet(), "headers");

  corTreeChildAdd(treeP, corTreeString(kaGet(), "verb", verb));
  corTreeChildAdd(treeP, corTreeString(kaGet(), "path", path));
  corTreeChildAdd(hdrP, corTreeString(kaGet(), "X-Floor-Number", "7"));
  corTreeChildAdd(treeP, hdrP);
  if (bodyP != NULL)
  {
    bodyP->name = "body";
    corTreeChildAdd(treeP, bodyP);
  }
  return treeP;
}

#if defined(__linux__)    // mocks
static CorNode* responseMake(int status, const char* text)
{
  CorNode* treeP = corTreeObject(kaGet(), NULL);
  CorNode* hdrP  = corTreeObject(kaGet(), "headers");

  corTreeChildAdd(treeP, corTreeInteger(kaGet(), "status", status));
  corTreeChildAdd(hdrP, corTreeString(kaGet(), "X-Building-Number", text));
  corTreeChildAdd(treeP, hdrP);

  CorNode* bodyP = corTreeObject(kaGet(), "body");

  corTreeChildAdd(bodyP, corTreeString(kaGet(), "temperatureOfTheRoom", text));
  corTreeChildAdd(treeP, bodyP);
  return treeP;
}
#endif  // mocks


static const char* sOf(CorNode* treeP, const char* name)
{
  CorNode* nodeP = (treeP != NULL)? corTreeLookup(treeP, name) : NULL;

  return ((nodeP != NULL) && (nodeP->type == CorString))? nodeP->value.s : "(none)";
}

static int iOf(CorNode* treeP, const char* name)
{
  CorNode* nodeP = (treeP != NULL)? corTreeLookup(treeP, name) : NULL;

  return ((nodeP != NULL) && (nodeP->type == CorInt))? (int) nodeP->value.i : -1;
}



// ----------------------------------------------------------------------------------------------------------------------------
//
// The server
//
static unsigned short  port;
static volatile bool   coroutines     = true;                                     // what the hooks answer
static volatile bool   finishInline   = true;
static volatile bool   finishCo       = false;
static volatile int    finished       = 0;                                        // post-response phases run
static volatile int    arrived        = 0;                                        // requests in /wait
static int             gateV[2]       = { -1, -1 };                               // /wait/gate waits for a byte here
static volatile bool   headerSeen     = false;                                    // /wait/...: X-Floor-Number was there after the wait
static volatile int    userDatas      = 0;

static bool echoS(void)
{
  corRest.out.responseTree = corRest.in.requestTree;
  corRest.out.payloadSize  = 1;
  corRestOutHeaderAdd("X-Floor", (corRestInHeader("X-Floor-Number") != NULL)? corRestInHeader("X-Floor-Number") : "none");
  return true;
}

static bool pathS(void)
{
  CorNode* treeP = corTreeObject(corRest.kallocP, NULL);
  CorNode* idP   = corTreeString(corRest.kallocP, "id", corRest.in.wildcard[0]);

  if ((treeP == NULL) || (idP == NULL))
  {
    corRestProblem(500, COR_REST_ERROR_INTERNAL, "Internal Error", "out of memory");
    return false;
  }

  corRest.out.responseTree = treeP;
  corTreeChildAdd(treeP, idP);
  for (int ix = 0; ix < corRest.in.uriParamCount; ix++)
  {
    if ((idP = corTreeString(corRest.kallocP, corRest.in.uriParamV[ix].key, corRest.in.uriParamV[ix].value)) != NULL)
      corTreeChildAdd(treeP, idP);
  }
  return true;
}

static bool textS(void)
{
  corRest.out.payload     = "plain";
  corRest.out.payloadSize = 5;
  return true;
}

static bool emptyS(void)
{
  corRest.out.httpStatusCode = 204;
  return true;
}

static bool bigS(void)
{
  int   size = 6 * 1024 * 1024;
  char* s    = corAlloc(corRest.kallocP, size + 1);

  memset(s, 'b', size);
  corRest.out.responseTree = corTreeObject(corRest.kallocP, NULL);
  corTreeChildAdd(corRest.out.responseTree, corTreeString(corRest.kallocP, "big", s));
  return true;
}

static bool waitS(void)
{
  const char* what = corRest.in.wildcard[0];
  char        c;

  __atomic_add_fetch(&arrived, 1, __ATOMIC_RELAXED);
  if (strcmp(what, "gate") == 0)
  {
    corRestWaitFd(gateV[0], POLLIN, 5000, NULL);
    COR_CHECK_INT(read(gateV[0], &c, 1), 1);
  }
  else
    corRestWaitFd(gateV[0], 0, atoi(what), NULL);                                 // no event: its time
  headerSeen = (corRestInHeader("X-Floor-Number") != NULL);
  return pathS();
}

static bool busyS(void)                                                           // stops the loop
{
  __atomic_add_fetch(&arrived, 1, __ATOMIC_RELAXED);
  peerSleepMs(atoi(corRest.in.wildcard[0]));
  return emptyS();
}

static CorRestServiceSimplified serviceV[] =
{
  { CorVerbPost, "/echo",       echoS,  ~0ULL, 0, NULL, { { 0 }, { 0 } }, NULL, NULL, 0 },
  { CorVerbGet,  "/path/*",     pathS,  ~0ULL, 0, NULL, { { 0 }, { 0 } }, NULL, NULL, 0 },
  { CorVerbGet,  "/text",       textS,  ~0ULL, 0, NULL, { { 0 }, { 0 } }, NULL, NULL, 0 },
  { CorVerbGet,  "/empty",      emptyS, ~0ULL, 0, NULL, { { 0 }, { 0 } }, NULL, NULL, 0 },
  { CorVerbGet,  "/big",        bigS,   ~0ULL, 0, NULL, { { 0 }, { 0 } }, NULL, NULL, 0 },
  { CorVerbGet,  "/wait/*",     waitS,  ~0ULL, 0, NULL, { { 0 }, { 0 } }, NULL, NULL, 0 },
  { CorVerbGet,  "/busy/*",     busyS,  ~0ULL, 0, NULL, { { 0 }, { 0 } }, NULL, NULL, 0 }
};

static bool inlineHook(void)          { return (strncmp(corRest.in.urlPath, "/wait", 5) != 0); }
static bool coroutineHook(void)       { return coroutines; }
static bool finishInlineHook(void)    { return finishInline; }
static bool finishCoroutineHook(void) { return finishCo; }
static void postResponse(void)        { __atomic_add_fetch(&finished, 1, __ATOMIC_RELAXED); }
static void* userDataAlloc(void)      { void* p = malloc(1); if (p != NULL) __atomic_add_fetch(&userDatas, 1, __ATOMIC_RELAXED); return p; }
static void userDataFree(void* p)     { __atomic_sub_fetch(&userDatas, 1, __ATOMIC_RELAXED); free(p); }

static void serverStart(int loops)
{
  testThread = true;
  if (pipe(gateV) != 0)
    return;
  corRestSetInlineHook(inlineHook);
  corRestSetCoroutineHook(coroutineHook);
  corRestSetFinishInlineHook(finishInlineHook);
  corRestSetFinishCoroutineHook(finishCoroutineHook);
  corRestSetPostResponseHook(postResponse);
  corRestSetUserDataHooks(userDataAlloc, userDataFree);
  corRestCorInit(NULL, namespaceV, 2, 400);
  COR_CHECK_INT(corRestPrepare(serviceV, sizeof(serviceV) / sizeof(serviceV[0]), 2), 0);
  COR_CHECK(corRestCorListen(0, loops));
  port = peerPort(NULL, 0);
  COR_CHECK(port != 0);
}

static Raw rawConnect(void)                                                       // HELLO said
{
  Raw      r;
  uint32_t correlation = 0;
  CorNode* treeP;

  r.fd = peerConnect(port);
  rawTables(&r);
  rawSend(&r, HELLO, 5, helloMake(1, 400, 2));
  COR_CHECK_INT(rawRecv(&r, &correlation, &treeP), HELLO_ACK);
  COR_CHECK_INT(correlation, 5);
  COR_CHECK_INT(iOf(treeP, "version"), 1);
  COR_CHECK_INT(iOf(treeP, "terms"), 400);
  COR_CHECK_INT(iOf(treeP, "namespaces"), 2);
  return r;
}

static CorNode* rawAsk(Raw* rP, uint32_t correlation, const char* verb, const char* path, CorNode* bodyP)
{
  uint32_t c = 0;
  CorNode* treeP;

  rawSend(rP, REQUEST, correlation, requestMake(verb, path, bodyP));
  COR_CHECK_INT(rawRecv(rP, &c, &treeP), RESPONSE);
  COR_CHECK_INT(c, correlation);
  return treeP;
}

static bool closedByPeer(int fd)
{
  char c;

  errno = 0;
  return (recv(fd, &c, 1, 0) == 0) || (errno == ECONNRESET);
}

static void stillServes(void)
{
  Raw r = rawConnect();

  COR_CHECK_INT(iOf(rawAsk(&r, 1, "GET", "/path/a", NULL), "status"), 200);
  rawClose(&r);
}

static void waitFor(volatile int* p, int value)
{
  for (int ix = 0; (ix < 1000) && (__atomic_load_n(p, __ATOMIC_RELAXED) < value); ix++)
    usleep(5000);
  COR_CHECK_INT(__atomic_load_n(p, __ATOMIC_RELAXED), value);
}

//
// userDatasGone - each request's user data is freed: that is the last of a request, after its response and 'finished'
//
static void userDatasGone(void)
{
  for (int ms = 0; (ms < 5000) && (userDatas != 0); ms++)
    usleep(1000);
  COR_CHECK_INT(userDatas, 0);
}



COR_TEST(requests)
{
  serverStart(2);

  Raw      r     = rawConnect();
  CorNode* bodyP = corTreeObject(kaGet(), NULL);

  corTreeChildAdd(bodyP, corTreeString(kaGet(), "https://uri.example.org/ns/temperature", "21"));

  CorNode* respP = rawAsk(&r, 1, "POST", "/echo", bodyP);

  COR_CHECK_INT(iOf(respP, "status"), 200);
  COR_CHECK_STR(sOf(corTreeLookup(respP, "headers"), "X-Floor"), "7");
  COR_CHECK_STR(sOf(corTreeLookup(respP, "headers"), "Content-Type"), "application/json");
  COR_CHECK_STR(sOf(corTreeLookup(respP, "body"), "https://uri.example.org/ns/temperature"), "21");

  respP = rawAsk(&r, 0xFFFFFFFF, "GET", "/path/a%2Eb%3Fc/?q=a%26b&n=1", NULL);
  COR_CHECK_STR(sOf(corTreeLookup(respP, "body"), "id"), "a.b?c");
  COR_CHECK_STR(sOf(corTreeLookup(respP, "body"), "q"), "a&b");
  COR_CHECK_STR(sOf(corTreeLookup(respP, "body"), "n"), "1");

  respP = rawAsk(&r, 3, "GET", "/text", NULL);
  COR_CHECK_STR(sOf(respP, "text"), "plain");
  respP = rawAsk(&r, 4, "GET", "/empty", NULL);
  COR_CHECK_INT(iOf(respP, "status"), 204);
  COR_CHECK(corTreeLookup(respP, "body") == NULL);
  respP = rawAsk(&r, 5, "GET", "/nothing", NULL);
  COR_CHECK_INT(iOf(respP, "status"), 404);
  COR_CHECK_INT(iOf(corTreeLookup(respP, "body"), "status"), 404);
  respP = rawAsk(&r, 6, "FETCH", "/text", NULL);
  COR_CHECK_INT(iOf(respP, "status"), 400);

  //
  // Headers that are no strings, or no object of them: not seen
  //
  CorNode* reqP = corTreeObject(kaGet(), NULL);
  uint32_t correlation;

  corTreeChildAdd(reqP, corTreeString(kaGet(), "verb", "POST"));
  corTreeChildAdd(reqP, corTreeString(kaGet(), "path", "/echo"));
  corTreeChildAdd(reqP, corTreeObject(kaGet(), "headers"));
  corTreeChildAdd(corTreeLookup(reqP, "headers"), corTreeInteger(kaGet(), "X-Floor-Number", 7));
  rawSend(&r, REQUEST, 8, reqP);
  COR_CHECK_INT(rawRecv(&r, &correlation, &respP), RESPONSE);
  COR_CHECK_STR(sOf(corTreeLookup(respP, "headers"), "X-Floor"), "none");

  waitFor(&finished, 7);
  userDatasGone();
  rawClose(&r);
  kaEnd();
}



COR_TEST(helloRefused)
{
  serverStart(1);

  for (int ix = 0; ix < 9; ix++)
  {
    Raw      r;
    CorNode* treeP = helloMake((ix == 0)? 2 : 1, (ix == 1)? 401 : 400, 2);
    int      type  = HELLO;
    uint32_t correlation;

    r.fd = peerConnect(port);
    rawTables(&r);
    if (ix == 2) type = REQUEST;
    if (ix == 3) type = HELLO_ACK;
    if (ix == 4) treeP = corTreeObject(kaGet(), NULL);
    if (ix == 5) treeP = corTreeString(kaGet(), NULL, "hello");
    if (ix == 6) { treeP = corTreeObject(kaGet(), NULL); corTreeChildAdd(treeP, corTreeString(kaGet(), "version", "1")); }
    if (ix == 7) corTreeLookup(treeP, "terms")->type = CorNull;

    if (ix == 8)
      rawWrite(r.fd, "\xC0OR\x01\x01\0\0\0\0\0\0\0\2\0\0\0\xFF\xFF", 18);           // no tree
    else
      rawSend(&r, type, 0, treeP);
    COR_CHECK_INT(rawRecv(&r, &correlation, &treeP), 0);
    rawClose(&r);
  }

  //
  // No namespaces in it: none is preloaded, all else is the same
  //
  Raw      r     = { peerConnect(port), { { 0 } }, { { 0 } } };
  CorNode* treeP = helloMake(1, 400, 2);
  uint32_t correlation;

  corTreeBinTablesInit(&r.out, 1024, 8192);
  corTreeBinTablesInit(&r.in,  1024, 8192);
  corTreeLookup(treeP, "namespaces")->type = CorNull;
  rawSend(&r, HELLO, 0, treeP);
  COR_CHECK_INT(rawRecv(&r, &correlation, &treeP), HELLO_ACK);
  COR_CHECK_INT(iOf(rawAsk(&r, 1, "GET", "/path/a", NULL), "status"), 200);
  rawClose(&r);
  stillServes();
  kaEnd();
}



//
// A frame with something wrong ends the connection - and only that
//
COR_TEST(badFrames)
{
  serverStart(1);

  for (int ix = 0; ix < 17; ix++)
  {
    Raw      r     = rawConnect();
    CorNode* treeP = requestMake("GET", "/path/a", NULL);
    int      len;
    char*    frame;
    uint32_t bad   = 0;

    if (ix == 0) treeP = corTreeObject(kaGet(), NULL);
    if (ix == 1) corTreeLookup(treeP, "verb")->name = "word";
    if (ix == 2) corTreeLookup(treeP, "path")->name = "way";
    if (ix == 3) corTreeLookup(treeP, "path")->type = CorNull;
    if (ix == 4) corTreeLookup(treeP, "verb")->type = CorNull;

    frame = rawFrame(&r, REQUEST, 1, treeP, &len);
    if ((ix >= 5) && (ix < 9)) frame[ix - 5] ^= 1;                                // magic, version
    if (ix == 9)  frame[4] = HELLO;
    if (ix == 10) frame[4] = RESPONSE;
    if (ix == 11) frame[4] = 0;
    if (ix == 12) frame[4] = 99;
    if (ix == 13) bad = 64 * 1024 * 1024 + 1;
    if (ix == 14) bad = 0xFFFFFFFF;
    if (ix == 15) frame[16] = 0;                                                  // no value type
    if (bad != 0) memcpy(&frame[12], &bad, 4);
    if (ix == 16) memset(&frame[12], 0, 4);                                       // a frame of nothing

    rawWrite(r.fd, frame, (ix == 16)? 16 : len);
    if (closedByPeer(r.fd) == false)
      printf("  frame %d\n", ix);
    COR_CHECK(closedByPeer(r.fd));
    free(frame);
    rawClose(&r);
  }
  stillServes();
  kaEnd();
}



COR_TEST(cutFrames)
{
  serverStart(1);

  //
  // The connection ends after any byte of a HELLO and a request
  //
  Raw   r = { -1, { { 0 } }, { { 0 } } };
  int   helloLen;
  int   reqLen;

  rawTables(&r);

  char* hello = rawFrame(&r, HELLO, 0, helloMake(1, 400, 2), &helloLen);
  char* req   = rawFrame(&r, REQUEST, 1, requestMake("GET", "/path/a", NULL), &reqLen);
  char* all   = (char*) malloc(helloLen + reqLen);

  memcpy(all, hello, helloLen);
  memcpy(&all[helloLen], req, reqLen);
  for (int len = 0; len < helloLen + reqLen; len++)
  {
    int fd = peerConnect(port);

    rawWrite(fd, all, len);
    shutdown(fd, SHUT_WR);
    while (closedByPeer(fd) == false) { }                                         // past the HELLO_ACK
    close(fd);
  }

  //
  // And one byte at a time, it is served
  //
  uint32_t correlation;
  CorNode* treeP;

  r.fd = peerConnect(port);
  for (int ix = 0; ix < helloLen + reqLen; ix++)
  {
    rawWrite(r.fd, &all[ix], 1);
    usleep(200);
  }
  COR_CHECK_INT(rawRecv(&r, &correlation, &treeP), HELLO_ACK);
  COR_CHECK_INT(rawRecv(&r, &correlation, &treeP), RESPONSE);
  rawClose(&r);

  //
  // All in one piece, several requests in it, one of them bigger than the read buffer
  //
  r.fd = peerConnect(port);
  rawTables(&r);
  rawWrite(r.fd, hello, helloLen);
  COR_CHECK_INT(rawRecv(&r, &correlation, &treeP), HELLO_ACK);

  char* big = (char*) corAlloc(kaGet(), 100001);
  CorNode* bodyP = corTreeObject(kaGet(), NULL);
  char* frameV[5];
  int   lenV[5];
  int   total = 0;

  memset(big, 'x', 100000);
  corTreeChildAdd(bodyP, corTreeString(kaGet(), "big", big));
  for (int ix = 0; ix < 5; ix++)
  {
    CorNode* tP = (ix == 2)? requestMake("POST", "/echo", bodyP) : requestMake("GET", "/path/a", NULL);

    frameV[ix] = rawFrame(&r, REQUEST, 10 + ix, tP, &lenV[ix]);
    total += lenV[ix];
  }

  char* packet = (char*) malloc(total);
  int   offset = 0;

  for (int ix = 0; ix < 5; ix++)
  {
    memcpy(&packet[offset], frameV[ix], lenV[ix]);
    offset += lenV[ix];
    free(frameV[ix]);
  }
  rawWrite(r.fd, packet, total);
  for (int ix = 0; ix < 5; ix++)
  {
    COR_CHECK_INT(rawRecv(&r, &correlation, &treeP), RESPONSE);
    COR_CHECK_INT(correlation, 10 + ix);
  }
  rawClose(&r);
  free(packet);
  free(hello);
  free(req);
  free(all);
  kaEnd();
}



#if defined(__linux__)    // mocks
//
// Requests that wait: any number at once, answered as they finish - and each way its post-response phase can go
//
COR_TEST(multiplexed)
{
  serverStart(1);

  Raw      r = rawConnect();
  uint32_t correlation;
  CorNode* treeP;

  for (int round = 0; round < 3; round++)
  {
    finishInline = (round == 0);
    finishCo     = (round == 1);
    rawSend(&r, REQUEST, 1, requestMake("GET", "/wait/120", NULL));
    rawSend(&r, REQUEST, 2, requestMake("GET", "/wait/60",  NULL));
    rawSend(&r, REQUEST, 3, requestMake("GET", "/path/c", NULL));
    for (int ix = 3; ix > 0; ix--)
    {
      COR_CHECK_INT(rawRecv(&r, &correlation, &treeP), RESPONSE);
      COR_CHECK_INT(correlation, ix);
    }
    waitFor(&finished, 3 * round + 3);
  }

  corCoCreateMock = NULL;
  rawClose(&r);
  kaEnd();
}
#endif  // mocks


//
// The client leaves while its requests are on their way: they end as if it had not
//
COR_TEST(clientLeaves)
{
  serverStart(1);

  Raw r = rawConnect();

  rawSend(&r, REQUEST, 1, requestMake("GET", "/path/a", NULL));                   // the header's name is in the tables now
  rawSend(&r, REQUEST, 2, requestMake("GET", "/wait/gate", NULL));
  waitFor(&arrived, 1);
  rawClose(&r);
  peerSleepMs(50);

  void* v[200];                                                                   // memory given back is used again

  for (int ix = 0; ix < 200; ix++)
    v[ix] = memset(malloc(16 + ix % 40), 'z', 16);
  COR_CHECK_INT(write(gateV[1], "x", 1), 1);
  waitFor(&finished, 2);
  COR_CHECK(headerSeen);
  for (int ix = 0; ix < 200; ix++)
    free(v[ix]);
  userDatasGone();
  stillServes();
  kaEnd();
}



//
// ... while the loop has the end of its request and the end of its connection in the same round
//
COR_TEST(clientLeavesInTheSameRound)
{
  serverStart(1);

  Raw           other = rawConnect();
  struct linger none  = { 1, 0 };

  for (int ix = 0; ix < 5; ix++)
  {
    Raw r = rawConnect();

    arrived = 0;
    rawSend(&r, REQUEST, 1, requestMake("GET", "/wait/gate", NULL));
    waitFor(&arrived, 1);
    rawSend(&other, REQUEST, 1, requestMake("GET", "/busy/60", NULL));
    waitFor(&arrived, 2);
    COR_CHECK_INT(write(gateV[1], "x", 1), 1);                                    // the loop is busy: both wait for it
    setsockopt(r.fd, SOL_SOCKET, SO_LINGER, &none, sizeof(none));
    rawClose(&r);

    uint32_t correlation;
    CorNode* treeP;

    COR_CHECK_INT(rawRecv(&other, &correlation, &treeP), RESPONSE);
  }
  rawClose(&other);
  stillServes();
  kaEnd();
}



//
// No coroutine to be had: the connection gets a thread of its own - or, with other requests on their way, the loop waits
//
COR_TEST(dedicated)
{
  serverStart(1);
  coroutines = false;

  for (int ix = 0; ix < 4; ix++)
  {
    Raw      r     = rawConnect();
    CorNode* respP = rawAsk(&r, 1, "GET", "/wait/20", NULL);
    uint32_t correlation;

    COR_CHECK_STR(sOf(corTreeLookup(respP, "body"), "id"), "20");
    COR_CHECK_STR(sOf(corTreeLookup(rawAsk(&r, 2, "GET", "/path/b", NULL), "body"), "id"), "b");

    if (ix == 0)
      rawSend(&r, HELLO, 1, helloMake(1, 400, 2));                                // not a request
    else if (ix == 1)
      rawSend(&r, REQUEST, 1, corTreeObject(kaGet(), NULL));                      // an empty one
    else if (ix == 2)
      rawWrite(r.fd, "GET / HTTP/1.1\r\n\r\n", 18);
    if (ix < 3)
      COR_CHECK_INT(rawRecv(&r, &correlation, &respP), 0);
    rawClose(&r);
  }

  //
  // Two at once
  //
  Raw      r = rawConnect();
  uint32_t correlation;
  CorNode* treeP;

  coroutines = true;
  arrived    = 0;
  rawSend(&r, REQUEST, 1, requestMake("GET", "/wait/100", NULL));
  waitFor(&arrived, 1);
  coroutines = false;
  rawSend(&r, REQUEST, 2, requestMake("GET", "/wait/20", NULL));
  for (int ix = 0; ix < 2; ix++)
    COR_CHECK_INT(rawRecv(&r, &correlation, &treeP), RESPONSE);
  rawClose(&r);
  waitFor(&finished, 4 * 2 + 2);

  //
  // The response cannot be sent, or not be made: the thread ends
  //
  r = rawConnect();
  rawAsk(&r, 1, "GET", "/wait/1", NULL);
  rawSend(&r, REQUEST, 2, requestMake("GET", "/busy/50", NULL));
  rawClose(&r);
  waitFor(&finished, 12);
  userDatasGone();
  kaEnd();
}

#if defined(__linux__)    // mocks
static int noThread(pthread_t* t, const pthread_attr_t* aP, void* (*fn)(void*), void* arg) { return EAGAIN; }

COR_TEST(dedicatedNoThread)
{
  serverStart(1);
  coroutines         = false;
  pthread_createMock = noThread;

  Raw r = rawConnect();

  COR_CHECK_INT(iOf(rawAsk(&r, 1, "GET", "/wait/20", NULL), "status"), 200);      // on the loop, then
  COR_CHECK_INT(iOf(rawAsk(&r, 2, "GET", "/wait/20", NULL), "status"), 200);
  COR_CHECK_INT(iOf(rawAsk(&r, 3, "GET", "/path/a", NULL), "status"), 200);
  rawClose(&r);
  waitFor(&finished, 3);
  userDatasGone();
  kaEnd();
}
#endif  // mocks


//
// A response that the client is slow to read: it waits in the connection's queue, the loop goes on
//
COR_TEST(slowReader)
{
  serverStart(1);

  Raw      r = rawConnect();
  uint32_t correlation;
  CorNode* treeP;

  rawSend(&r, REQUEST, 1, requestMake("GET", "/big", NULL));
  rawSend(&r, REQUEST, 2, requestMake("GET", "/big", NULL));
  rawSend(&r, REQUEST, 3, requestMake("GET", "/path/a", NULL));
  waitFor(&finished, 3);
  stillServes();
  for (int ix = 1; ix <= 3; ix++)
  {
    COR_CHECK_INT(rawRecv(&r, &correlation, &treeP), RESPONSE);
    COR_CHECK_INT(correlation, ix);
    if (ix < 3)
      COR_CHECK_INT(strlen(sOf(corTreeLookup(treeP, "body"), "big")), 6 * 1024 * 1024);
  }

  //
  // It leaves before it has read all
  //
  rawSend(&r, REQUEST, 1, requestMake("GET", "/big", NULL));
  waitFor(&finished, 5);
  rawClose(&r);
  stillServes();
  kaEnd();
}



//
// The worker pool is down (corRestStop): the post-response phase is run all the same
//
COR_TEST(poolDown)
{
  serverStart(1);
  finishInline = false;

  Raw r = rawConnect();

  rawAsk(&r, 1, "GET", "/path/a", NULL);
  waitFor(&finished, 1);
  corRestWorkerPoolStop();
  rawAsk(&r, 2, "GET", "/path/a", NULL);
  waitFor(&finished, 2);
  rawClose(&r);
  kaEnd();
}



//
// corRestStop waits for the requests in flight - on a loop, on a thread of its own - and lets no more in
//
static volatile int stopped;
static void* stopThread(void* arg) { corRestStop(); __atomic_store_n(&stopped, 1, __ATOMIC_RELEASE); return NULL; }

static void stopWaits(void)
{
  serverStart(1);

  Raw       idle = rawConnect();
  Raw       r    = rawConnect();
  uint32_t  c    = 0;
  CorNode*  treeP;
  pthread_t tid;

  arrived  = 0;
  finished = 0;
  rawSend(&r, REQUEST, 7, requestMake("GET", "/wait/gate", NULL));
  waitFor(&arrived, 1);

  COR_CHECK_INT(pthread_create(&tid, NULL, stopThread, NULL), 0);
  usleep(200000);
  COR_CHECK_INT(__atomic_load_n(&stopped, __ATOMIC_ACQUIRE), 0);

  rawSend(&idle, REQUEST, 8, requestMake("GET", "/path/a", NULL));                 // too late
  COR_CHECK(closedByPeer(idle.fd));

  COR_CHECK_INT(write(gateV[1], "x", 1), 1);
  COR_CHECK_INT(rawRecv(&r, &c, &treeP), RESPONSE);
  COR_CHECK_INT(c, 7);
  COR_CHECK_INT(iOf(treeP, "status"), 200);
  pthread_join(tid, NULL);
  COR_CHECK_INT(finished, 1);                                                      // its post-response phase too
  rawClose(&idle);
  rawClose(&r);
}

COR_TEST(stopWaitsForLoop)   { coroutines = true;  stopWaits(); }
COR_TEST(stopWaitsForThread) { coroutines = false; stopWaits(); }



#if defined(__linux__)    // mocks
//
// Out of memory at any point: the connection is closed, or the request answered - never left waiting
//
static volatile int allocations;
static volatile int refused;
static bool  mayAlloc(void)
{
  if ((testThread == true) || (__atomic_sub_fetch(&allocations, 1, __ATOMIC_RELAXED) >= 0))
    return true;
  __atomic_add_fetch(&refused, 1, __ATOMIC_RELAXED);
  return false;
}
static void* mallocSome(size_t size)              { return mayAlloc()? __real_malloc(size) : NULL; }
static void* callocSome(size_t n, size_t size)    { return mayAlloc()? __real_calloc(n, size) : NULL; }
static void* reallocSome(void* p, size_t size)    { return mayAlloc()? __real_realloc(p, size) : NULL; }
static char* corAllocSome(CorAlloc* kaP, unsigned long long size) { return mayAlloc()? __real_corAlloc(kaP, size) : NULL; }
static char* corAllocNoZeroSome(CorAlloc* kaP, unsigned long long size) { return mayAlloc()? __real_corAllocNoZero(kaP, size) : NULL; }

static void allocsFail(bool on)
{
  mallocMock         = on? mallocSome : NULL;
  callocMock         = on? callocSome : NULL;
  reallocMock        = on? reallocSome : NULL;
  corAllocMock       = on? corAllocSome : NULL;
  corAllocNoZeroMock = on? corAllocNoZeroSome : NULL;
}


COR_TEST(outOfMemory)
{
  serverStart(1);

  int allowed;

  for (allowed = 0; allowed < 400; allowed++)
  {
    Raw      r;
    CorNode* treeP = NULL;
    uint32_t correlation;
    int      type;

    refused     = 0;
    allocations = allowed;
    allocsFail(true);
    r.fd = peerConnect(port);
    rawTables(&r);
    rawSend(&r, HELLO, 0, helloMake(1, 400, 2));
    type = rawRecv(&r, &correlation, &treeP);
    if (type == HELLO_ACK)
    {
      rawSend(&r, REQUEST, 1, requestMake("GET", "/path/a?b=1", NULL));
      type = rawRecv(&r, &correlation, &treeP);
    }
    if (type == -1)
      printf("  %d allocations: no answer\n", allowed);
    COR_CHECK(type != -1);
    rawClose(&r);
    kaEnd();
    allocsFail(false);
    if ((refused == 0) && (type == RESPONSE))
      break;
  }
  COR_CHECK((allowed > 5) && (allowed < 400));
  userDatasGone();
  stillServes();
  kaEnd();
}



static int acceptCalls;
static int acceptFails(int fd, struct sockaddr* addrP, socklen_t* lenP)
{
  errno = (++acceptCalls == 1)? EINTR : EMFILE;
  return -1;
}
static int noEpollCtl(int e, int op, int fd, struct epoll_event* evP) { return (op == EPOLL_CTL_ADD)? -1 : __real_epoll_ctl(e, op, fd, evP); }
static int noEpoll(int flags) { return -1; }
static int noSocket(int family, int type, int protocol) { return -1; }
static int threadsLeft;
static int threadSome(pthread_t* t, const pthread_attr_t* aP, void* (*fn)(void*), void* arg) { return (threadsLeft-- > 0)? __real_pthread_create(t, aP, fn, arg) : EAGAIN; }

COR_TEST(noDescriptors)
{
  acceptMock = acceptFails;
  serverStart(1);
  peerSleepMs(300);
  COR_CHECK((acceptCalls >= 2) && (acceptCalls < 20));                            // no loop that burns a CPU
  acceptMock = NULL;
  peerSleepMs(150);
  epoll_ctlMock = noEpollCtl;

  int fd = peerConnect(port);

  COR_CHECK(closedByPeer(fd));
  epoll_ctlMock = NULL;
  close(fd);
  stillServes();
  kaEnd();
}

COR_TEST(listenFails)
{
  unsigned short used;
  int            fd = peerListen(&used);

  corRestCorInit(NULL, namespaceV, 2, 400);
  COR_CHECK(corRestCorListen(used, 1) == false);
  close(fd);

  socketMock = noSocket;
  COR_CHECK(corRestCorListen(0, 1) == false);
  socketMock = NULL;

  epoll_create1Mock = noEpoll;
  COR_CHECK(corRestCorListen(0, 1) == false);
  epoll_create1Mock = NULL;
  COR_CHECK_INT(peerPort(NULL, 0), 0);                                            // nothing listens

  pthread_createMock = threadSome;
  for (int ix = 0; ix < 2; ix++)
  {
    threadsLeft = ix;                                                             // the loop's, the listener's
    COR_CHECK(corRestCorListen(0, 0) == false);
    COR_CHECK_INT(peerPort(NULL, 0), 0);
  }
  pthread_createMock = NULL;
  COR_CHECK(corRestCorListen(0, 99));
}


// ----------------------------------------------------------------------------------------------------------------------------
//
// The client and the server
//
static CorRestCorResponse resp;
static const char*        error;
static char               url[64];

static bool ask(CorRestVerb verb, const char* path, const char* body, int timeoutMs)
{
  CorRestKeyValue hV[2] = { { "X-Floor-Number", "3" }, { "X-Nothing", NULL } };

  return corRestCorSend(url, verb, path, hV, 2, NULL, body, timeoutMs, kaGet(), &resp, &error);
}

static const char* headerOf(const char* name)
{
  for (int ix = 0; ix < resp.headerCount; ix++)
  {
    if (strcmp(resp.headerV[ix].key, name) == 0)
      return resp.headerV[ix].value;
  }
  return "(none)";
}

static void clientCalls(void)
{
  COR_CHECK(ask(CorVerbPost, "/echo", "{\"a\":\"b\"}", 0));
  COR_CHECK_INT(resp.status, 200);
  COR_CHECK_STR(sOf(resp.bodyTree, "a"), "b");
  COR_CHECK_STR(headerOf("X-Floor"), "3");
  COR_CHECK(resp.receivedMs > 0);

  static const char* urlV[] = { "cor://localhost:%d/x", "cor://127.0.0.1:%d?x", "cor://127.0.0.1:%d#x", "cor://[::1]:%d", "cor://[::1]:%d/ngsi-ld" };

  for (int ix = 0; ix < 5; ix++)
  {
    snprintf(url, sizeof(url), urlV[ix], port);
    COR_CHECK(ask(CorVerbGet, "/path/b", NULL, 2000));
    COR_CHECK_STR(sOf(resp.bodyTree, "id"), "b");
  }

  COR_CHECK(ask(CorVerbGet, "/text", NULL, 2000));
  COR_CHECK_STR(resp.bodyText, "plain");
  COR_CHECK(resp.bodyTree == NULL);
  COR_CHECK(ask(CorVerbGet, "/empty", "", 2000));
  COR_CHECK_INT(resp.status, 204);
  COR_CHECK(resp.bodyText == NULL);
  COR_CHECK(ask(CorVerbGet, "/big", NULL, 5000));
  COR_CHECK_INT(strlen(sOf(resp.bodyTree, "big")), 6 * 1024 * 1024);

  COR_CHECK(ask(CorVerbPost, "/echo", "{\"a\":", 2000) == false);
  COR_CHECK_STR(error, "the request body is not JSON");

  //
  // A tree as body: the caller's again, as it was
  //
  CorNode* bodyP = corTreeObject(kaGet(), "name");
  CorNode* nextP = corTreeObject(kaGet(), "next");

  bodyP->next = nextP;
  corTreeChildAdd(bodyP, corTreeString(kaGet(), "a", "c"));
  COR_CHECK(corRestCorSend(url, CorVerbPost, "/echo", NULL, 0, bodyP, NULL, 2000, kaGet(), &resp, &error));
  COR_CHECK_STR(sOf(resp.bodyTree, "a"), "c");
  COR_CHECK_STR(bodyP->name, "name");
  COR_CHECK(bodyP->next == nextP);

  //
  // Several started, then waited for - in any order
  //
  CorRestCorCall*   callV[3];
  static const char* pathV[] = { "/wait/60", "/wait/30", "/path/1" };
  static const char* idV[]   = { "60", "30", "1" };

  for (int ix = 0; ix < 3; ix++)
    callV[ix] = corRestCorStart(url, CorVerbGet, pathV[ix], NULL, 0, NULL, NULL, 2000, kaGet(), &error);
  for (int ix = 0; ix < 3; ix++)
  {
    COR_CHECK(corRestCorWait(callV[ix], &resp, &error));
    COR_CHECK_STR(sOf(resp.bodyTree, "id"), idV[ix]);
  }
  waitFor(&finished, 13);
}

static void onLoop(void (*fn)(void));

COR_TEST(clientServer)
{
  serverStart(2);
  snprintf(url, sizeof(url), "cor://127.0.0.1:%d", port);
  onLoop(clientCalls);
  peerSleepMs(50);                                                                // the server closes its end
}



COR_TEST(clientUrls)
{
  static const char* v[] = { "", "http://127.0.0.1:1", "cor://", "cor://127.0.0.1", "cor://:80", "cor://127.0.0.1:", "cor://127.0.0.1:/x", "cor://127.0.0.1:12345678901234567",
                             "cor://[::1:80", "cor://[::1]", "cor://[::1]80", "cor://[]:80", "cor://a/b:80" };
  char longHost[200] = "cor://";

  memset(&longHost[6], 'h', 130);
  strcpy(&longHost[136], ":80");
  for (unsigned int ix = 0; ix <= sizeof(v) / sizeof(v[0]); ix++)
  {
    const char* u = (ix < sizeof(v) / sizeof(v[0]))? v[ix] : longHost;

    error = NULL;
    if (corRestCorSend(u, CorVerbGet, "/", NULL, 0, NULL, NULL, 100, kaGet(), &resp, &error) || (strcmp(error, "not a cor://host:port URL") != 0))
      COR_CHECK_STR(error, u);
  }

  error = NULL;
  COR_CHECK(corRestCorSend("cor://127.0.0.1:no", CorVerbGet, "/", NULL, 0, NULL, NULL, 100, kaGet(), &resp, &error) == false);
  COR_CHECK_STR(error, "cannot resolve the cor:// host");
  kaEnd();
}



// ----------------------------------------------------------------------------------------------------------------------------
//
// The client against a raw peer
//
typedef void (*Serve)(Raw* rP, int connection);                                   // what the peer does on a connection after HELLO

static int              peerFd;
static int              peerAccepted;
static Serve            peerServe;
static pthread_t        peerTid;

static void* rawPeerConn(void* arg)
{
  Raw      r  = *(Raw*) arg;
  int      no = __atomic_fetch_add(&peerAccepted, 1, __ATOMIC_RELAXED);
  uint32_t correlation;
  CorNode* treeP;

  free(arg);
  testThread = true;
  if ((rawRecv(&r, &correlation, &treeP) == HELLO) && (no >= 0))
    peerServe(&r, no);
  rawClose(&r);
  kaEnd();
  return NULL;
}

static void* rawPeerThread(void* arg)
{
  testThread = true;
  while (true)
  {
    int       fd = accept(peerFd, NULL, NULL);
    pthread_t tid;

    if (fd < 0)
      return NULL;

    Raw* rP = (Raw*) malloc(sizeof(Raw));

    rP->fd = fd;
    rawTables(rP);
    pthread_create(&tid, NULL, rawPeerConn, rP);
    pthread_detach(tid);
  }
}

static void rawPeerStart(Serve serve)
{
  testThread = true;
  corRestCorInit(NULL, namespaceV, 2, 400);
  peerServe = serve;
  peerFd    = peerListen(&port);
  snprintf(url, sizeof(url), "cor://127.0.0.1:%d", port);
  pthread_create(&peerTid, NULL, rawPeerThread, NULL);
}

static void rawPeerStop(void)
{
  shutdown(peerFd, SHUT_RDWR);
  pthread_join(peerTid, NULL);
  close(peerFd);
  peerSleepMs(20);
  kaEnd();
}

static bool peerAsked(Raw* rP, uint32_t* correlationP, const char** pathP)         // the next request; false: closed
{
  CorNode* treeP;

  if (rawRecv(rP, correlationP, &treeP) != REQUEST)
    return false;
  *pathP = sOf(treeP, "path");
  return true;
}

static void ack(Raw* rP) { rawSend(rP, HELLO_ACK, 0, helloMake(1, 400, 2)); }



static int  badAck;
static void serveBadAck(Raw* rP, int connection)
{
  switch (badAck)
  {
  case 0: return;                                                                 // closed
  case 1: rawSend(rP, HELLO_ACK, 0, helloMake(2, 400, 2));  break;
  case 2: rawSend(rP, HELLO_ACK, 0, helloMake(1, 1, 2));    break;
  case 3: rawSend(rP, RESPONSE,  0, helloMake(1, 400, 2));  break;
  case 4: rawWrite(rP->fd, "HTTP/1.1 400 Bad Request\r\n\r\n", 28); break;
  case 5: rawWrite(rP->fd, "\xC0OR\x01\x02\0\0\0\0\0\0\0\xFF\xFF\xFF\xFF", 16); break;
  case 6: rawWrite(rP->fd, "\xC0OR\x01\x02\0\0\0\0\0\0\0\x09\0\0\0abc", 19); break;
  case 7: rawWrite(rP->fd, "\xC0OR\x01\x02\0\0\0\0\0\0\0\2\0\0\0\xFF\xFF", 18); break;
  }
  if (badAck != 6)
    peerSleepMs((badAck == 8)? 400 : 50);
}

COR_TEST(clientHello)
{
  static const char* errorV[] =
  {
    "connection closed", "unsupported cor:// version", "the peer's core-term table differs from ours", "no HELLO_ACK", "not a cor:// frame (bad magic)",
    "frame too large", "connection closed in the middle of a frame", "no HELLO_ACK", "timed out"
  };

  rawPeerStart(serveBadAck);
  for (badAck = 0; badAck < 9; badAck++)
  {
    error = NULL;
    COR_CHECK(ask(CorVerbGet, "/a", NULL, 200) == false);
    COR_CHECK_STR(error, errorV[badAck]);
  }
  rawPeerStop();

  error = NULL;                                                                   // nobody there any more
  COR_CHECK(ask(CorVerbGet, "/a", NULL, 200) == false);
  COR_CHECK_STR(error, "cannot connect to the cor:// endpoint");

  snprintf(url, sizeof(url), "cor://127.0.0.1:%d", peerFull());

  long long start = peerNowMs();

  COR_CHECK(ask(CorVerbGet, "/a", NULL, 100) == false);
  COR_CHECK_STR(error, "cannot connect to the cor:// endpoint");
  COR_CHECK(peerNowMs() - start < 1000);
  kaEnd();
}



//
// Connections kept, dropped by the peer, and made again
//
static volatile int served;
static void serveOne(Raw* rP, int connection)                                     // one answer a connection
{
  uint32_t    correlation;
  const char* path;

  ack(rP);
  if (peerAsked(rP, &correlation, &path))
  {
    __atomic_add_fetch(&served, 1, __ATOMIC_RELAXED);
    rawSend(rP, RESPONSE, correlation, responseMake(200, path));
  }
}

COR_TEST(clientReconnects)
{
  rawPeerStart(serveOne);
  for (int ix = 0; ix < 4; ix++)
  {
    COR_CHECK(ask(CorVerbGet, "/a", NULL, 1000));
    COR_CHECK_STR(sOf(resp.bodyTree, "temperatureOfTheRoom"), "/a");
    if (ix % 2 == 0)
      peerSleepMs(20);                                                            // the peer has closed when the next one is sent
  }
  COR_CHECK_INT(served, 4);
  COR_CHECK_INT(peerAccepted, 4);
  rawPeerStop();
}



//
// A connection that breaks in the middle of the response: the request was executed - not sent again
//
static void serveHalf(Raw* rP, int connection)
{
  uint32_t    correlation;
  const char* path;
  int         len;

  ack(rP);
  while (peerAsked(rP, &correlation, &path))
  {
    char* frame = rawFrame(rP, RESPONSE, correlation, responseMake(200, path), &len);
    int   half  = (strcmp(path, "/header") == 0)? 7 : (strcmp(path, "/body") == 0)? 30 : len;

    __atomic_add_fetch(&served, 1, __ATOMIC_RELAXED);
    rawWrite(rP->fd, frame, half);
    free(frame);
    if (half != len)
      return;
  }
}

COR_TEST(clientNotTwice)
{
  static const char* pathV[] = { "/header", "/body" };

  rawPeerStart(serveHalf);
  for (int ix = 0; ix < 2; ix++)
  {
    served = 0;
    COR_CHECK(ask(CorVerbGet, "/a", NULL, 1000));                                 // so that the connection is an old one
    COR_CHECK(ask(CorVerbPost, pathV[ix], "{}", 1000) == false);
    COR_CHECK_STR(error, "connection closed in the middle of a frame");
    COR_CHECK_INT(served, 2);
  }
  rawPeerStop();
}



//
// The time a call has is its own: whatever the peer does with its bytes
//
static void serveSlowly(Raw* rP, int connection)
{
  uint32_t    correlation;
  const char* path;
  int         len;

  ack(rP);
  while (peerAsked(rP, &correlation, &path))
  {
    char* frame = rawFrame(rP, RESPONSE, correlation, responseMake(200, path), &len);

    if (strcmp(path, "/late") == 0)
      peerSleepMs(1000);
    if ((strcmp(path, "/header") == 0) || (strcmp(path, "/body") == 0))           // a part of it, and the rest later
    {
      int part = (path[1] == 'h')? 5 : 40;

      rawWrite(rP->fd, frame, part);
      peerSleepMs(1000);
      rawWrite(rP->fd, &frame[part], len - part);
    }
    else
      rawWrite(rP->fd, frame, len);
    free(frame);
  }
}

COR_TEST(clientTimeout)
{
  static const char* pathV[] = { "/late", "/header", "/body" };

  rawPeerStart(serveSlowly);
  for (int ix = 0; ix < 3; ix++)
  {
    long long start = peerNowMs();

    error = NULL;
    COR_CHECK(ask(CorVerbGet, pathV[ix], NULL, 100) == false);
    COR_CHECK_STR(error, "timed out");
    COR_CHECK(peerNowMs() - start < 900);

    COR_CHECK(ask(CorVerbGet, "/next", NULL, 10000));                              // the one before is dropped, the tables in step
    COR_CHECK_STR(sOf(resp.bodyTree, "temperatureOfTheRoom"), "/next");
    COR_CHECK_STR(headerOf("X-Building-Number"), "/next");
  }
  COR_CHECK_INT(peerAccepted, 1);

  //
  // Waited for late, but arrived: an answer in time
  //
  CorRestCorCall* callP = corRestCorStart(url, CorVerbGet, "/a", NULL, 0, NULL, NULL, 50, kaGet(), &error);

  peerSleepMs(100);
  COR_CHECK(corRestCorWait(callP, &resp, &error));
  rawPeerStop();
}



static int  badResponse;
static void serveBadly(Raw* rP, int connection)
{
  uint32_t    correlation;
  const char* path;
  int         len;

  ack(rP);
  if (peerAsked(rP, &correlation, &path) == false)
    return;

  char*    frame = rawFrame(rP, RESPONSE, correlation, responseMake(200, path), &len);
  uint32_t huge  = 0xFFFFFFF0;

  if (badResponse == 0) frame[0] = 'H';
  if (badResponse == 1) frame[4] = REQUEST;
  if (badResponse == 2) memcpy(&frame[12], &huge, 4);
  if (badResponse == 3) frame[16] = 0;
  if (badResponse == 4) memset(&frame[12], 0, 4);
  rawWrite(rP->fd, frame, len);
  free(frame);
  peerSleepMs(100);
}

COR_TEST(clientBadResponse)
{
  rawPeerStart(serveBadly);
  for (badResponse = 0; badResponse < 5; badResponse++)
  {
    error = NULL;
    COR_CHECK(ask(CorVerbGet, "/a", NULL, 1000) == false);
    COR_CHECK_STR((badResponse < 3)? error : "unexpected frame in answer", "unexpected frame in answer");
    COR_CHECK((error != NULL) && (strcmp(error, "connection closed") != 0));
  }
  COR_CHECK_INT(peerAccepted, 5);
  rawPeerStop();
}



//
// A response with nothing that a response has: 500, no headers, no body
//
static void serveOddly(Raw* rP, int connection)
{
  uint32_t    correlation;
  const char* path;

  ack(rP);
  while (peerAsked(rP, &correlation, &path))
  {
    CorNode* treeP = corTreeObject(kaGet(), NULL);

    if (strcmp(path, "/types") == 0)
    {
      corTreeChildAdd(treeP, corTreeString(kaGet(), "status", "200"));
      corTreeChildAdd(treeP, corTreeObject(kaGet(), "headers"));
      corTreeChildAdd(corTreeLookup(treeP, "headers"), corTreeInteger(kaGet(), "a", 1));
      corTreeChildAdd(corTreeLookup(treeP, "headers"), corTreeString(kaGet(), "b", "2"));
      corTreeChildAdd(treeP, corTreeInteger(kaGet(), "text", 1));
    }
    rawSend(rP, RESPONSE, correlation + 100, responseMake(200, "/nobody"));       // a response nobody asked for
    rawSend(rP, RESPONSE, correlation, treeP);
  }
}

COR_TEST(clientOddResponse)
{
  rawPeerStart(serveOddly);
  COR_CHECK(ask(CorVerbGet, "/empty", NULL, 1000));
  COR_CHECK_INT(resp.status, 500);
  COR_CHECK_INT(resp.headerCount, 0);
  COR_CHECK((resp.bodyTree == NULL) && (resp.bodyText == NULL));
  COR_CHECK(ask(CorVerbGet, "/types", NULL, 1000));
  COR_CHECK_INT(resp.status, 500);
  COR_CHECK_INT(resp.headerCount, 1);
  COR_CHECK_STR(headerOf("b"), "2");
  COR_CHECK(resp.bodyText == NULL);
  rawPeerStop();
}



//
// The peer reads nothing: a request that does not fit in the socket ends with its time
//
static void serveDeaf(Raw* rP, int connection)
{
  ack(rP);
  peerSleepMs(1500);
}

COR_TEST(clientNotRead)
{
  int      size  = 20 * 1024 * 1024;
  char*    big   = (char*) malloc(size + 1);
  CorNode* bodyP = corTreeObject(kaGet(), NULL);

  memset(big, 'b', size);
  big[size] = 0;
  corTreeChildAdd(bodyP, corTreeString(kaGet(), "big", big));
  rawPeerStart(serveDeaf);

  long long start = peerNowMs();

  COR_CHECK(corRestCorSend(url, CorVerbPost, "/a", NULL, 0, bodyP, NULL, 200, kaGet(), &resp, &error) == false);
  COR_CHECK(peerNowMs() - start < 1200);
  free(big);
  rawPeerStop();
}



//
// A response is the caller's: it lives as long as the memory it was asked to be put in, not as long as the connection
//
static void serveNames(Raw* rP, int connection)                                   // its second answer has its names from the tables
{
  uint32_t    correlation;
  const char* path;

  ack(rP);
  while (peerAsked(rP, &correlation, &path))
  {
    rawSend(rP, RESPONSE, correlation, responseMake(200, path));
    if (strcmp(path, "/last") == 0)
      return;
  }
}

COR_TEST(clientResponseLives)
{
  rawPeerStart(serveNames);
  COR_CHECK(ask(CorVerbGet, "/a", NULL, 1000));
  COR_CHECK(ask(CorVerbGet, "/last", NULL, 1000));

  CorRestCorResponse kept = resp;

  peerSleepMs(20);
  COR_CHECK(ask(CorVerbGet, "/b", NULL, 1000));                                   // a new connection: the old one's memory is given back

  void* v[200];

  for (int ix = 0; ix < 200; ix++)
    v[ix] = memset(malloc(16 + ix % 40), 'z', 16);
  resp = kept;
  COR_CHECK_STR(sOf(resp.bodyTree, "temperatureOfTheRoom"), "/last");
  COR_CHECK_STR(headerOf("X-Building-Number"), "/last");
  for (int ix = 0; ix < 200; ix++)
    free(v[ix]);
  rawPeerStop();
}



//
// More peers than a thread keeps connections; and the connections of a thread end with it
//
static volatile int connectionsEnded;
static void serveMany(Raw* rP, int connection)
{
  uint32_t    correlation;
  const char* path;

  ack(rP);
  while (peerAsked(rP, &correlation, &path))
    rawSend(rP, RESPONSE, correlation, responseMake(200, path));
  __atomic_add_fetch(&connectionsEnded, 1, __ATOMIC_RELAXED);
}

static void* manyThread(void* arg)
{
  CorRestCorCall* callV[12];
  char            pathV[12][20];
  char            u[64];

  testThread = true;
  for (int round = 0; round < 2; round++)
  {
    for (int ix = 0; ix < 12; ix++)                                               // the same peer by twelve names
    {
      snprintf(u, sizeof(u), "cor://127.0.0.%d:%d", ix + 1, port);
      snprintf(pathV[ix], sizeof(pathV[ix]), "/%d", ix);
      callV[ix] = corRestCorStart(u, CorVerbGet, pathV[ix], NULL, 0, NULL, NULL, 2000, kaGet(), &error);
      COR_CHECK(callV[ix] != NULL);
      if (round == 1)
      {
        COR_CHECK(corRestCorWait(callV[ix], &resp, &error));
        COR_CHECK_STR(sOf(resp.bodyTree, "temperatureOfTheRoom"), pathV[ix]);
      }
    }
    for (int ix = 0; (ix < 12) && (round == 0); ix++)
    {
      COR_CHECK(corRestCorWait(callV[ix], &resp, &error));
      COR_CHECK_STR(sOf(resp.bodyTree, "temperatureOfTheRoom"), pathV[ix]);
    }
  }
  kaEnd();
  return NULL;
}

COR_TEST(clientManyPeers)
{
  pthread_t tid;

  corRestCorInit(NULL, namespaceV, 2, 400);
  peerServe = serveMany;

  struct sockaddr_in addr;                                                        // all of 127.0.0.0/8
  socklen_t          len = sizeof(addr);
  int                on  = 1;

  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  peerFd = socket(AF_INET, SOCK_STREAM, 0);
  setsockopt(peerFd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
  COR_CHECK_INT(bind(peerFd, (struct sockaddr*) &addr, sizeof(addr)), 0);
  COR_CHECK_INT(listen(peerFd, 50), 0);
  getsockname(peerFd, (struct sockaddr*) &addr, &len);
  port = ntohs(addr.sin_port);
  pthread_create(&peerTid, NULL, rawPeerThread, NULL);

  pthread_create(&tid, NULL, manyThread, NULL);
  pthread_join(tid, NULL);
  peerSleepMs(50);
  COR_CHECK(peerAccepted > 12);
  COR_CHECK_INT(connectionsEnded, peerAccepted);                                  // every one closed
  rawPeerStop();
}



COR_TEST(clientOutOfMemory)
{
  serverStart(1);
  snprintf(url, sizeof(url), "cor://127.0.0.1:%d", port);

  int allowed;

  for (allowed = 0; allowed < 400; allowed++)
  {
    pthread_t tid;

    __sync_synchronize();
    allocations = allowed;
    refused     = 0;

    extern void* oomClient(void* arg);

    pthread_create(&tid, NULL, oomClient, NULL);
    pthread_join(tid, NULL);
    allocsFail(false);
    if (refused == 0)
      break;
  }
  COR_CHECK((allowed > 5) && (allowed < 400));
}

static __thread CorAlloc oomKa;
void* oomClient(void* arg)
{
  static char     buf[512];
  CorNode         body;
  CorNode         member;
  CorRestKeyValue h = { "a", "b" };

  memset(&body, 0, sizeof(body));
  memset(&member, 0, sizeof(member));
  body.type       = CorObject;
  member.type     = CorString;
  member.name     = "a";
  member.value.s  = "b";
  body.value.head = body.value.tail = &member;
  corAllocBufferInit(&oomKa, buf, sizeof(buf), 1024, NULL, "test");
  error = NULL;

  allocsFail(true);
  bool ok = corRestCorSend(url, CorVerbPost, "/echo", &h, 1, (allocations % 2)? &body : NULL, "{\"a\":\"b\"}", 1000, &oomKa, &resp, &error);
  allocsFail(false);
  COR_CHECK((ok == true) || (error != NULL));
  if ((ok == true) && (refused == 0))
    COR_CHECK_STR(sOf(resp.bodyTree, "a"), "b");
  COR_CHECK((body.name == NULL) && (body.value.tail == &member));
  corAllocBufferReset(&oomKa, false);
  return NULL;
}



// ----------------------------------------------------------------------------------------------------------------------------
//
// Coroutines of a loop: they share the thread's connection
//
static int  loopFd;
static int  running;

typedef struct Co
{
  const char* url;
  const char* path;
  int         timeoutMs;
  int         bodySize;
  bool        ok;
  char        id[40];
  char        why[80];
} Co;

static void coAsk(void* arg)
{
  Co*                coP  = (Co*) arg;
  CorAlloc           coKa;
  char               buf[2048];
  CorRestCorResponse r;
  const char*        e    = NULL;
  char*              body = NULL;

  corAllocBufferInit(&coKa, buf, sizeof(buf), 16 * 1024, NULL, "test");
  if (coP->bodySize != 0)
  {
    body = (char*) malloc(coP->bodySize + 20);
    strcpy(body, "{\"big\":\"");
    memset(&body[8], 'b', coP->bodySize);
    strcpy(&body[8 + coP->bodySize], "\"}");
  }

  coP->ok = corRestCorSend(coP->url, (body != NULL)? CorVerbPost : CorVerbGet, coP->path, NULL, 0, NULL, body, coP->timeoutMs, &coKa, &r, &e);
  if (coP->ok)
  {
    const char* id = sOf(r.bodyTree, (body != NULL)? "big" : "id");

    if (strcmp(id, "(none)") == 0)
      id = sOf(r.bodyTree, "temperatureOfTheRoom");
    snprintf(coP->id, sizeof(coP->id), "%s", id);
  }
  snprintf(coP->why, sizeof(coP->why), "%s", (e != NULL)? e : "");
  if (body != NULL)
    free(body);
  corAllocBufferReset(&coKa, false);
  --running;
}

static void loopRound(void)
{
  struct epoll_event evV[16];
  int                ms = corCoLoopTimeoutMs();
  int                n  = epoll_wait(loopFd, evV, 16, ((ms >= 0) && (ms < 20))? ms : 20);

  for (int ix = 0; ix < n; ix++)
    corCoLoopEvent(evV[ix].data.ptr, evV[ix].events);
  corCoLoopExpire();
}

static void coStart(Co* coP)
{
  ++running;
  corCoLoopResume(corCoCreate(coAsk, coP));
}

static void* loopThread(void* arg)                                                // a thread, so that its connections end with it
{
  testThread = true;
  loopFd     = epoll_create1(0);
  corRestCoLoopInit(loopFd);
  ((void (*)(void)) arg)();
  close(loopFd);
  kaEnd();
  return NULL;
}

static void onLoop(void (*fn)(void))
{
  pthread_t tid;

  pthread_create(&tid, NULL, loopThread, (void*) fn);
  pthread_join(tid, NULL);
}



static void coShare(void)
{
  Co   coV[30];
  char pathV[30][30];

  memset(coV, 0, sizeof(coV));
  for (int ix = 0; ix < 30; ix++)
  {
    snprintf(pathV[ix], sizeof(pathV[ix]), (ix % 3 == 0)? "/wait/%d" : "/path/%d", 60 - ix);
    coV[ix].url       = url;
    coV[ix].path      = (ix % 7 == 3)? "/echo" : pathV[ix];
    coV[ix].bodySize  = (ix % 7 == 3)? 3000000 : 0;                               // does not fit in the socket: written in several turns of the loop
    coV[ix].timeoutMs = 10000;
    coStart(&coV[ix]);
  }
  while (running > 0)
    loopRound();
  for (int ix = 0; ix < 30; ix++)
  {
    if (coV[ix].ok == false)
      COR_CHECK_STR(coV[ix].why, "");
    if (coV[ix].bodySize == 0)
      COR_CHECK_STR(coV[ix].id, strrchr(pathV[ix], '/') + 1);
    else
      COR_CHECK_INT(strlen(coV[ix].id), sizeof(coV[ix].id) - 1);
  }
}

COR_TEST(coroutinesShare)
{
  serverStart(1);
  snprintf(url, sizeof(url), "cor://127.0.0.1:%d", port);
  onLoop(coShare);
  waitFor(&finished, 30);
}



//
// One call's time runs out while another reads, and one that reads is done first: the turn goes on
//
static void coTurns(void)
{
  Co  coV[4] = { { url, "/wait/50", 2000, 0, false, "", "" }, { url, "/wait/300", 100, 0, false, "", "" }, { url, "/wait/200", 2000, 0, false, "", "" }, { url, "/wait/150", 2000, 0, false, "", "" } };

  coStart(&coV[0]);
  while (__atomic_load_n(&arrived, __ATOMIC_RELAXED) < 1)
    loopRound();
  for (int ix = 1; ix < 4; ix++)
    coStart(&coV[ix]);

  //
  // The loop itself, meanwhile: on a connection of its own
  //
  COR_CHECK(ask(CorVerbGet, "/path/loop", NULL, 1000));
  COR_CHECK_STR(sOf(resp.bodyTree, "id"), "loop");

  while (running > 0)
    loopRound();
  COR_CHECK_STR(coV[0].id, "50");
  COR_CHECK_STR(coV[1].why, "timed out");
  COR_CHECK_STR(coV[2].id, "200");
  COR_CHECK_STR(coV[3].id, "150");

  //
  // The peer goes away under them: every call ends
  //
  Co goneV[3] = { { url, "/wait/500", 9000, 0, false, "", "" }, { url, "/wait/500", 9000, 0, false, "", "" }, { url, "/wait/500", 9000, 0, false, "", "" } };

  for (int ix = 0; ix < 3; ix++)
    coStart(&goneV[ix]);
  for (int ix = 0; ix < 5; ix++)
    loopRound();
  corCoLoopCancel();                                                              // the loop is stopped
  long long start = peerNowMs();
  while ((running > 0) && (peerNowMs() - start < 3000))
    loopRound();
  COR_CHECK_INT(running, 0);
  for (int ix = 0; ix < 3; ix++)
    COR_CHECK(goneV[ix].ok == false);
}

COR_TEST(coroutinesTurns)
{
  serverStart(1);
  snprintf(url, sizeof(url), "cor://127.0.0.1:%d", port);
  onLoop(coTurns);
  waitFor(&finished, 8);
}



//
// The loop is stopped while a coroutine writes and others wait for their turn to
//
static void coCancelled(void)
{
  Co coV[4];

  memset(coV, 0, sizeof(coV));
  for (int ix = 0; ix < 4; ix++)
  {
    coV[ix].url       = url;
    coV[ix].path      = "/a";
    coV[ix].bodySize  = 20000000;
    coV[ix].timeoutMs = 2000;
    coStart(&coV[ix]);
  }
  for (int ix = 0; ix < 5; ix++)
    loopRound();
  corCoLoopCancel();
  while (running > 0)
    loopRound();
  for (int ix = 0; ix < 4; ix++)
    COR_CHECK(coV[ix].ok == false);
}

COR_TEST(coroutinesCancelled)
{
  rawPeerStart(serveDeaf);
  onLoop(coCancelled);
  rawPeerStop();
}



//
// A coroutine that waited for the connection to a peer that could not be had is not given another peer's
//
static char otherUrl[64];
static void coOtherPeer(void)
{
  Co   coV[3];
  char u[9][64];

  //
  // Seven of the thread's eight places are taken
  //
  for (int ix = 0; ix < 7; ix++)
  {
    snprintf(u[ix], sizeof(u[ix]), "cor://127.0.0.1:%d", port);
    snprintf(url, sizeof(url), "cor://127.0.0.1:%d", port);
  }

  memset(coV, 0, sizeof(coV));
  coV[0].url = coV[1].url = otherUrl;                                             // refused, after a moment: one connects, one waits for it
  coV[2].url = url;
  for (int ix = 0; ix < 3; ix++)
  {
    coV[ix].path      = "/a";
    coV[ix].timeoutMs = 500;
  }
  coStart(&coV[0]);
  coStart(&coV[1]);
  while (running > 1)
  {
    loopRound();
    if ((running == 1) && (coV[2].ok == false))
      break;
  }
  coStart(&coV[2]);
  while (running > 0)
    loopRound();
  COR_CHECK(coV[0].ok == false);
  COR_CHECK(coV[1].ok == false);
  COR_CHECK(coV[2].ok);
}

COR_TEST(coroutinesOtherPeer)
{
  rawPeerStart(serveNames);
  snprintf(otherUrl, sizeof(otherUrl), "cor://127.0.0.1:%d", peerFull());
  onLoop(coOtherPeer);
  rawPeerStop();
}




//
// Bodies larger than the connection's read buffer, on every path that reads one - and calls that a signal interrupts
//
static volatile int interrupts;

static ssize_t readInterrupted(int fd, void* buf, size_t n)
{
  if ((testThread == false) && (__atomic_add_fetch(&interrupts, 1, __ATOMIC_RELAXED) % 2 == 1))
  {
    errno = EINTR;
    return -1;
  }
  return __real_read(fd, buf, n);
}

static ssize_t sendInterrupted(int fd, const void* buf, size_t n, int flags)
{
  if ((testThread == false) && (__atomic_add_fetch(&interrupts, 1, __ATOMIC_RELAXED) % 2 == 1))
  {
    errno = EINTR;
    return -1;
  }
  return __real_send(fd, buf, n, flags);
}

COR_TEST(bigBodies)
{
  char* text = (char*) malloc(300001);

  memset(text, 'b', 300000);
  text[300000] = 0;
  testThread   = true;
  serverStart(1);

  for (int round = 0; round < 2; round++)                                         // the loop's connection, one with a thread of its own
  {
    Raw r = rawConnect();

    coroutines = (round == 0);
    if (round == 1)
      rawAsk(&r, 1, "GET", "/wait/1", NULL);
    readMock = readInterrupted;
    sendMock = sendInterrupted;
    for (int ix = 0; ix < 3; ix++)
    {
      CorNode* bodyP = corTreeObject(kaGet(), NULL);

      corTreeChildAdd(bodyP, corTreeString(kaGet(), "t", text));

      CorNode* respP = rawAsk(&r, 2 + ix, "POST", "/echo", bodyP);

      COR_CHECK_INT(iOf(respP, "status"), 200);
      COR_CHECK(strcmp(sOf(corTreeLookup(respP, "body"), "t"), text) == 0);
    }
    readMock = NULL;
    sendMock = NULL;
    rawClose(&r);
  }
  waitFor(&finished, 7);
  free(text);
  kaEnd();
}
#endif  // mocks
#endif  // COR_WITH_COR_PROTOCOL
