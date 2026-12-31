//
// FILE            corRestClientPoolTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// The pool of idle connections. corRestClientPool.c is part of this file for its static variables: time passes in 'lastUsed'.
//
#include <stdlib.h>                               // calloc, malloc
#include <string.h>                               // strcpy
#include <sys/socket.h>                           // socketpair
#include <unistd.h>                               // close

#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*

#include "../corRestClientPool.c"

#if defined(__linux__)
#include "mocks.h"                                // socketMock
#endif



static int farV[16];                                                              // the other ends
static int fars;

static CorRestClientConn* connNew(const char* host, unsigned short port, bool tls)
{
  CorRestClientConn* conn = (CorRestClientConn*) calloc(1, sizeof(CorRestClientConn));
  int                fdV[2];

  socketpair(AF_UNIX, SOCK_STREAM, 0, fdV);
  conn->fd     = fdV[0];
  farV[fars++] = fdV[1];
  conn->port   = port;
  conn->tls    = tls;
  conn->buf    = (char*) malloc(10);
  conn->bufLen = 5;
  strcpy(conn->host, host);
  return conn;
}

static bool open_(int far)                                                        // is the other side still open?
{
  char c;

  return recv(farV[far], &c, 1, MSG_PEEK | MSG_DONTWAIT) == -1;
}



COR_TEST(getAndPut)
{
  COR_CHECK(corRestClientPoolGet("a", 80, false) == NULL);                        // no pool yet
  corRestClientPoolPut(NULL);
  corRestClientPoolPut(connNew("a", 80, false));
  COR_CHECK(open_(0) == false);

  COR_CHECK_INT(corRestClientPoolInit(2, 30), 0);
  COR_CHECK(corRestClientPoolGet("a", 80, false) == NULL);

  CorRestClientConn* oneP = connNew("a", 80, false);

  corRestClientPoolPut(oneP);
  COR_CHECK_INT(oneP->bufLen, 0);
  COR_CHECK(corRestClientPoolGet("a", 81, false) == NULL);
  COR_CHECK(corRestClientPoolGet("b", 80, false) == NULL);
  COR_CHECK(corRestClientPoolGet("a", 80, true)  == NULL);
  COR_CHECK(corRestClientPoolGet("a", 80, false) == oneP);
  COR_CHECK(corRestClientPoolGet("a", 80, false) == NULL);                        // it is out

  corRestClientPoolPut(oneP);
  corRestClientPoolPut(connNew("a", 80, false));
  COR_CHECK_INT(pool.totalIdle, 2);
  corRestClientPoolPut(connNew("a", 80, false));                                  // one too many
  COR_CHECK_INT(pool.totalIdle, 2);
  COR_CHECK(open_(1));
  COR_CHECK(open_(2));
  COR_CHECK(open_(3) == false);

  CorRestClientConn* noFdP = connNew("a", 80, false);

  close(noFdP->fd);
  noFdP->fd = -1;
  corRestClientPoolPut(noFdP);
  COR_CHECK_INT(pool.totalIdle, 2);

  pool.idleTimeoutSec = 0;                                                        // the end: close them all
  peerSleep: usleep(2000);
  COR_CHECK(corRestClientPoolGet("z", 80, false) == NULL);
  COR_CHECK_INT(pool.totalIdle, 0);
  if (pool.totalIdle != 0)
    goto peerSleep;
}



//
// Two hosts in one bucket
//
COR_TEST(sameBucket)
{
  unsigned short port = 81;

  while (bucketHash("a", port, false) != bucketHash("a", 80, false))
    ++port;

  corRestClientPoolInit(2, 30);

  CorRestClientConn* oneP = connNew("a", 80, false);
  CorRestClientConn* twoP = connNew("a", port, false);

  corRestClientPoolPut(oneP);
  corRestClientPoolPut(twoP);
  COR_CHECK(corRestClientPoolGet("a", 80, false) == oneP);
  COR_CHECK(corRestClientPoolGet("a", port, false) == twoP);
  corRestClientConnFree(oneP);
  corRestClientConnFree(twoP);
}



//
// Closed by the peer, or with bytes nobody asked for: not given out
//
COR_TEST(stale)
{
  corRestClientPoolInit(2, 30);
  corRestClientPoolPut(connNew("a", 80, false));
  close(farV[0]);
  COR_CHECK(corRestClientPoolGet("a", 80, false) == NULL);
  COR_CHECK_INT(pool.totalIdle, 0);

  corRestClientPoolPut(connNew("a", 80, false));
  COR_CHECK_INT(write(farV[1], "x", 1), 1);
  COR_CHECK(corRestClientPoolGet("a", 80, false) == NULL);

  CorRestClientConn* conn = connNew("a", 80, false);

  corRestClientPoolPut(conn);
  close(conn->fd);
  COR_CHECK(corRestClientPoolGet("a", 80, false) == NULL);                        // no socket behind it
}



//
// Idle for too long: closed at the next get, whatever host that is for
//
COR_TEST(expired)
{
  corRestClientPoolInit(4, 30);

  CorRestClientConn* oldP = connNew("a", 80, false);
  CorRestClientConn* newP = connNew("a", 80, false);

  corRestClientPoolPut(oldP);
  corRestClientPoolPut(newP);
  oldP->lastUsed -= 30001;
  COR_CHECK(corRestClientPoolGet("b", 80, false) == NULL);
  COR_CHECK(open_(0) == false);
  COR_CHECK(open_(1));
  COR_CHECK(corRestClientPoolGet("a", 80, false) == newP);
  corRestClientConnFree(newP);
  corRestClientConnFree(NULL);
}



//
// Several, some of them closed by the peer: the first that is not closed is given out, and the closed ones are gone
//
COR_TEST(closedOnesSkipped)
{
  corRestClientPoolInit(4, 30);

  CorRestClientConn* goodP = connNew("a", 80, false);

  corRestClientPoolPut(goodP);                                                    // the last to be looked at
  corRestClientPoolPut(connNew("a", 80, false));
  corRestClientPoolPut(connNew("b", 80, false));
  corRestClientPoolPut(connNew("a", 80, false));
  close(farV[1]);
  close(farV[3]);

  COR_CHECK(corRestClientPoolGet("a", 80, false) == goodP);
  COR_CHECK_INT(pool.totalIdle, 1);                                               // b's
  corRestClientConnFree(goodP);
}



COR_TEST(sweep)
{
  corRestClientPoolSweep();                                                       // no pool yet: nothing
  corRestClientPoolInit(4, 30);

  CorRestClientConn* oldP = connNew("a", 80, false);

  corRestClientPoolPut(oldP);
  corRestClientPoolPut(connNew("a", 80, false));
  corRestClientPoolSweep();
  COR_CHECK_INT(pool.totalIdle, 2);

  oldP->lastUsed -= 30001;
  corRestClientPoolSweep();
  COR_CHECK_INT(pool.totalIdle, 1);
  COR_CHECK(open_(0) == false);
  COR_CHECK(open_(1));
}



#if defined(__linux__)
static int refusals;                                                              // so many times there is none
static int refusedWith;

static int noSocket(int family, int type, int protocol)
{
  if (refusals == 0)
    return __real_socket(family, type, protocol);

  --refusals;
  errno = refusedWith;
  return -1;
}

//
// No descriptor left: the idle connections' are taken
//
COR_TEST(outOfDescriptors)
{
  socketMock = noSocket;

  refusals    = 1;                                                                // no pool yet
  refusedWith = EMFILE;
  int fd      = corRestClientSocket(AF_INET);
  COR_CHECK(fd >= 0);
  close(fd);

  corRestClientPoolInit(4, 30);
  corRestClientPoolPut(connNew("a", 80, false));
  corRestClientPoolPut(connNew("b", 80, false));

  refusals    = 1;                                                                // another error: they stay
  refusedWith = EAFNOSUPPORT;
  COR_CHECK_INT(corRestClientSocket(AF_INET), -1);
  COR_CHECK_INT(errno, EAFNOSUPPORT);
  COR_CHECK_INT(pool.totalIdle, 2);

  refusals    = 1;
  refusedWith = EMFILE;
  fd          = corRestClientSocket(AF_INET);
  COR_CHECK(fd >= 0);
  close(fd);
  COR_CHECK_INT(pool.totalIdle, 0);
  COR_CHECK(open_(0) == false);
  COR_CHECK(open_(1) == false);

  refusals    = 2;                                                                // none after that either
  refusedWith = ENFILE;
  COR_CHECK_INT(corRestClientSocket(AF_INET), -1);
}
#endif
