//
// FILE            corRestClientPool.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// Connection pool for the HTTP client.
//

#include <stdio.h>                               // snprintf
#include <stdlib.h>                              // calloc, malloc, free
#include <netdb.h>                               // freeaddrinfo
#include <string.h>                              // memset, strcmp, strerror
#include <stdbool.h>                             // bool, true, false
#include <unistd.h>                              // close
#include <time.h>                                // clock_gettime
#include <errno.h>                               // errno, EAGAIN, EWOULDBLOCK, EMFILE, ENFILE
#include <sys/socket.h>                          // socket, recv, MSG_PEEK, MSG_DONTWAIT

#include "corLog/corLog.h"                         // COR_E

#include "corRest/corRestClient.h"                 // CorRestClientConn, CorRestClientPool



// -----------------------------------------------------------------------------
//
// Global pool
//
static CorRestClientPool pool;
static bool             poolInited = false;



// -----------------------------------------------------------------------------
//
// corRestClientConnFree - close a connection and free all of it (NULL: nothing)
//
void corRestClientConnFree(CorRestClientConn* conn)
{
  if (conn == NULL)
    return;

  if (conn->ssl != NULL)
    corRestClientTlsClose(conn);
  if (conn->fd >= 0)
    close(conn->fd);
  if (conn->aiList != NULL)
    freeaddrinfo(conn->aiList);
  if (conn->buf != NULL)
    free(conn->buf);
  free(conn);
}



// -----------------------------------------------------------------------------
//
// nowMs - Current time in milliseconds
//
static uint64_t nowMs(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}



// -----------------------------------------------------------------------------
//
// bucketHash - Hash host:port:tls to a bucket index
//
static int bucketHash(const char* host, unsigned short port, bool tls)
{
  unsigned int h = 5381;
  const char*  p = host;

  while (*p)
    h = h * 33 + (unsigned char)*p++;

  h = h * 33 + port;
  h = h * 33 + tls;

  return (int)(h & (CORR_POOL_BUCKETS - 1));
}



// -----------------------------------------------------------------------------
//
// connMatch - Check if a pooled connection matches host:port:tls
//
static bool connMatch(CorRestClientConn* conn, const char* host, unsigned short port, bool tls)
{
  return (conn->port == port &&
          conn->tls  == tls  &&
          strcmp(conn->host, host) == 0) ? true : false;
}



// -----------------------------------------------------------------------------
//
// evictExpired - close every idle connection of the pool, in any bucket, unused for longer than the idle timeout
//
// Called on every get and by corRestClientPoolSweep, under the pool mutex: a host never contacted again has its idle
// connections closed too (a bucket swept only when its own host is asked for kept them - and, once the peer had
// closed them, their sockets in CLOSE_WAIT - for good).
//
static void evictExpired(uint64_t now)
{
  if (pool.totalIdle == 0)
    return;

  uint64_t maxIdleMs = (uint64_t) pool.idleTimeoutSec * 1000;

  for (int bucket = 0; bucket < CORR_POOL_BUCKETS; bucket++)
  {
    CorRestClientConn** pp = &pool.buckets[bucket].head;

    while (*pp != NULL)
    {
      CorRestClientConn* c = *pp;

      if ((now - c->lastUsed) <= maxIdleMs)
      {
        pp = &c->next;
        continue;
      }

      *pp = c->next;
      pool.buckets[bucket].count--;
      pool.totalIdle--;

      corRestClientConnFree(c);
    }
  }
}



// -----------------------------------------------------------------------------
//
// corRestClientPoolInit - Initialize the connection pool
//
int corRestClientPoolInit(int maxIdlePerHost, int idleTimeoutSec)
{
  if (poolInited == true)                 // again: with the new limits, and no connections from before
  {
    for (int bucket = 0; bucket < CORR_POOL_BUCKETS; bucket++)
    {
      while (pool.buckets[bucket].head != NULL)
      {
        CorRestClientConn* c = pool.buckets[bucket].head;

        pool.buckets[bucket].head = c->next;
        corRestClientConnFree(c);
      }
    }

    pthread_mutex_destroy(&pool.mutex);
    poolInited = false;
  }

  memset(&pool, 0, sizeof(pool));

  pool.maxIdlePerHost = maxIdlePerHost;
  pool.idleTimeoutSec = idleTimeoutSec;

  if (pthread_mutex_init(&pool.mutex, NULL) != 0)
    return -1;

  poolInited = true;

  return 0;
}



// -----------------------------------------------------------------------------
//
// connIsAlive - peek at the socket; returns false on EOF (peer FIN'd) or
// any error other than "would-block". A pooled connection that has been
// half-closed by the remote end will return EOF here, letting us evict it
// before the caller writes a request and waits the full requestTimeout
// (typically 10 s) for a recv that never comes.
//
static bool connIsAlive(int fd)
{
  char    peek;
  ssize_t n = recv(fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);

  if (n == 0)                             // FIN received
    return false;
  if (n > 0)                              // data already buffered (stale response)
    return false;
  if (errno == EAGAIN || errno == EWOULDBLOCK)
    return true;                          // alive, no data yet — normal

  return false;                           // any other error: socket is bad
}



// -----------------------------------------------------------------------------
//
// corRestClientPoolGet - Get a pooled connection matching host:port:tls
//
CorRestClientConn* corRestClientPoolGet(const char* host, unsigned short port, bool tls)
{
  if (!poolInited)
    return NULL;

  int bucket = bucketHash(host, port, tls);

  while (true)
  {
    CorRestClientConn*   c;
    CorRestClientConn**  pp = &pool.buckets[bucket].head;

    pthread_mutex_lock(&pool.mutex);
    evictExpired(nowMs());

    while ((*pp != NULL) && (connMatch(*pp, host, port, tls) == false))
      pp = &(*pp)->next;

    c = *pp;
    if (c != NULL)
    {
      *pp     = c->next;
      c->next = NULL;
      pool.buckets[bucket].count--;
      pool.totalIdle--;
    }
    pthread_mutex_unlock(&pool.mutex);

    //
    // One that the peer has closed is no use: the caller would wait the full requestTimeout for a response that is
    // never coming. It is closed here too, and the next one is looked at.
    //
    if ((c == NULL) || (connIsAlive(c->fd) == true))
      return c;

    corRestClientConnFree(c);
  }
}



// -----------------------------------------------------------------------------
//
// corRestClientPoolSweep - the connections idle for too long are closed, with nobody asking for one
//
void corRestClientPoolSweep(void)
{
  if (!poolInited)
    return;

  pthread_mutex_lock(&pool.mutex);
  evictExpired(nowMs());
  pthread_mutex_unlock(&pool.mutex);
}



// -----------------------------------------------------------------------------
//
// idleClose - every idle connection closed: how many
//
static int idleClose(void)
{
  int closed = 0;

  if (!poolInited)
    return 0;

  pthread_mutex_lock(&pool.mutex);

  for (int bucket = 0; bucket < CORR_POOL_BUCKETS; bucket++)
  {
    while (pool.buckets[bucket].head != NULL)
    {
      CorRestClientConn* c = pool.buckets[bucket].head;

      pool.buckets[bucket].head = c->next;
      corRestClientConnFree(c);
      ++closed;
    }
    pool.buckets[bucket].count = 0;
  }
  pool.totalIdle = 0;

  pthread_mutex_unlock(&pool.mutex);

  return closed;
}



// -----------------------------------------------------------------------------
//
// corRestClientSocket - a TCP socket, -1: none (errno)
//
// No descriptor left: the idle connections have some, and are closed for it. Said in the log, once a minute at most.
//
int corRestClientSocket(int family)
{
  static pthread_mutex_t saidMutex = PTHREAD_MUTEX_INITIALIZER;
  static uint64_t        saidAt    = 0;
  int                    fd        = socket(family, SOCK_STREAM, 0);

  if ((fd >= 0) || ((errno != EMFILE) && (errno != ENFILE)))
    return fd;

  int err    = errno;
  int closed = idleClose();

  pthread_mutex_lock(&saidMutex);
  if ((saidAt == 0) || (nowMs() - saidAt > 60000))
  {
    COR_E("HTTP client: %s - %d idle connections closed. The limit on open files (ulimit -n) is too low", strerror(err), closed);
    saidAt = nowMs();
  }
  pthread_mutex_unlock(&saidMutex);

  return socket(family, SOCK_STREAM, 0);
}



// -----------------------------------------------------------------------------
//
// corRestClientPoolPut - Return a keep-alive connection to the pool
//
void corRestClientPoolPut(CorRestClientConn* conn)
{
  if (!poolInited || conn == NULL || conn->fd < 0)
  {
    corRestClientConnFree(conn);
    return;
  }

  int bucket = bucketHash(conn->host, conn->port, conn->tls);

  pthread_mutex_lock(&pool.mutex);

  if (pool.buckets[bucket].count >= pool.maxIdlePerHost)
  {
    pthread_mutex_unlock(&pool.mutex);

    corRestClientConnFree(conn);
    return;
  }

  conn->bufLen  = 0;
  conn->lastUsed = nowMs();
  conn->next     = pool.buckets[bucket].head;

  pool.buckets[bucket].head = conn;
  pool.buckets[bucket].count++;
  pool.totalIdle++;

  pthread_mutex_unlock(&pool.mutex);
}
