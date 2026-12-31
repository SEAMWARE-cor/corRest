//
// FILE            corRestClientParseTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include <stdio.h>                                // snprintf
#include <stdlib.h>                               // malloc, free
#include <string.h>                               // memcpy, strlen

#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*
#include "corAlloc/CorAlloc.h"                    // CorAlloc
#include "corAlloc/corAllocBufferInit.h"          // corAllocBufferInit
#include "corAlloc/corAllocBufferReset.h"         // corAllocBufferReset
#include "corRest/corRestClient.h"

#include "mocks.h"                                // mallocMock

extern int corRestClientResponseComplete(CorRestClientConn* conn);
extern int corRestClientParseResponse(CorRestClientConn* conn, CorRestClientResponse* resp, CorAlloc* allocP);



static CorRestClientConn     conn;
static CorRestClientResponse resp;

//
// connSet - the first len bytes of what a peer sent, in a buffer that is not a byte longer
//
static void connSet(const char* bytes, int len)
{
  free(conn.buf);
  memset(&conn, 0, sizeof(conn));
  conn.buf     = (char*) malloc(len);
  conn.bufSize = len;
  conn.bufLen  = len;
  memcpy(conn.buf, bytes, len);
}

static int complete(const char* bytes)
{
  connSet(bytes, strlen(bytes));
  return corRestClientResponseComplete(&conn);
}

static int parse(const char* bytes)
{
  corRestClientResponseCleanup(&resp);
  connSet(bytes, strlen(bytes));
  return corRestClientParseResponse(&conn, &resp, NULL);
}

static const char* header(const char* name)
{
  const char* value = corRestClientResponseHeader(&resp, name);
  return (value == NULL)? "(none)" : value;
}

static void end(void)
{
  corRestClientResponseCleanup(&resp);
  free(conn.buf);
  conn.buf = NULL;
}



//
// arriving - a response is complete with its last byte, not before; then it is parsed
//
static void arriving(const char* bytes)
{
  int len = strlen(bytes);

  for (int ix = 1; ix < len; ix++)
  {
    connSet(bytes, ix);
    if (corRestClientResponseComplete(&conn) != 1)
    {
      printf("  complete after %d of %d bytes: %.*s\n", ix, len, ix, bytes);
      COR_CHECK_INT(ix, len);
      break;
    }
  }

  COR_CHECK_INT(complete(bytes), 0);
  COR_CHECK_INT(parse(bytes), 0);
}



COR_TEST(contentLength)
{
  arriving("HTTP/1.1 200 All well\r\nContent-Type: text/plain\r\ncontent-length:   5  \r\nX-Empty:\r\n\r\nhello");
  COR_CHECK_INT(resp.statusCode, 200);
  COR_CHECK_STR(resp.statusText, "All well");
  COR_CHECK_INT(resp.headerCount, 3);
  COR_CHECK_STR(header("content-type"), "text/plain");
  COR_CHECK_STR(header("Content-Length"), "5");
  COR_CHECK_STR(header("X-Empty"), "");
  COR_CHECK_STR(header("X-Emp"), "(none)");
  COR_CHECK_INT(resp.bodyLen, 5);
  COR_CHECK_STR(resp.body, "hello");
  COR_CHECK_INT(conn.keepAlive, true);

  arriving("HTTP/1.1 200\nContent-Length: 2\n\nab");                             // LF alone, no reason
  COR_CHECK_INT(resp.statusCode, 200);
  COR_CHECK(resp.statusText == NULL);
  COR_CHECK_STR(resp.body, "ab");

  arriving("HTTP/1.1 201 Created\r\nContent-Length: 0\r\n\r\n");
  COR_CHECK_INT(resp.bodyLen, 0);
  COR_CHECK_STR(resp.body, "");

  arriving("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\nab");
  COR_CHECK_INT(resp.bodyLen, 2);
  end();
}



//
// RFC 9112 § 6.3 item 5: a Content-Length that is no number, or two that differ, is unrecoverable
//
COR_TEST(contentLengthMalformed)
{
  static const char* v[] = { "", "x", "5x", "-5", "+5", "0x5", "2147483648", "4294967298", "99999999999999999999999", "5, 6", "5,", "5 5" };

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    char bytes[200];

    snprintf(bytes, sizeof(bytes), "HTTP/1.1 200 OK\r\nContent-Length: %s\r\n\r\nhello", v[ix]);
    if (complete(bytes) != -1)
      printf("  Content-Length: %s\n", v[ix]);
    COR_CHECK_INT(complete(bytes), -1);
    COR_CHECK_INT(parse(bytes), -1);
    COR_CHECK_INT(resp.statusCode, 0);
  }

  COR_CHECK_INT(complete("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\nhello"), -1);
  COR_CHECK_INT(complete("HTTP/1.1 200 OK\r\nContent-Length: 5, 5\r\n\r\nhello"), 0);
  end();
}



COR_TEST(chunked)
{
  arriving("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n00;last\r\n\r\n");
  COR_CHECK_INT(resp.bodyLen, 5);
  COR_CHECK_STR(resp.body, "hello");

  arriving("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip , CHUNKED\r\n\r\na;x=\"y\"\r\n0123456789\r\nB  \r\nabcdefghijk\r\n1 ;z\r\n!\r\n0\r\nX-T: 1\r\nX-U: 2\r\n\r\n");
  COR_CHECK_INT(resp.bodyLen, 22);
  COR_CHECK_STR(resp.body, "0123456789abcdefghijk!");
  COR_CHECK_INT(resp.headerCount, 1);

  arriving("HTTP/1.1 200 OK\nTransfer-Encoding: chunked\n\n2\nab\n0\n\n");
  COR_CHECK_STR(resp.body, "ab");

  arriving("HTTP/1.1 200 OK\r\nContent-Length: 3\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nab\r\n0\r\n\r\n");   // § 6.3 item 3: chunked rules
  COR_CHECK_STR(resp.body, "ab");

  arriving("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n");
  COR_CHECK_INT(resp.bodyLen, 0);
  end();
}



COR_TEST(chunkedMalformed)
{
  static const char* v[] =
  {
    "\r\n", "x\r\nab\r\n", "-1\r\nab\r\n", "0x2\r\nab\r\n", ";x\r\n", " 2\r\nab\r\n", "2 2\r\nab\r\n",
    "80000000\r\nab\r\n", "7fffffffffffffff\r\nab\r\n", "8000000000000000\r\nab\r\n", "fffffffffffffffe\r\nab\r\n", "10000000000000002\r\nab\r\n",
    "2\r\nabc\r\n0\r\n\r\n", "2\r\nab0\r\n\r\n", "2\r\nab\rx0\r\n\r\n"
  };

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    char bytes[200];

    snprintf(bytes, sizeof(bytes), "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n%s", v[ix]);
    if (complete(bytes) != -1)
      printf("  chunk: %s\n", v[ix]);
    COR_CHECK_INT(complete(bytes), -1);
    COR_CHECK_INT(parse(bytes), -1);
  }

  //
  // Two chunks that are more together than a response can be
  //
  COR_CHECK_INT(complete("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nab\r\n7fffffff\r\nab"), -1);
  end();
}



//
// RFC 9112 § 6.3 item 1: these end with their header, whatever it says
//
COR_TEST(noBody)
{
  arriving("HTTP/1.1 204 No Content\r\n\r\n");
  COR_CHECK_INT(resp.statusCode, 204);
  COR_CHECK(resp.body == NULL);
  COR_CHECK_INT(conn.keepAlive, true);

  arriving("HTTP/1.1 304 Not Modified\r\nContent-Length: 500\r\nETag: x\r\n\r\n");
  COR_CHECK_INT(resp.statusCode, 304);
  COR_CHECK(resp.body == NULL);
  COR_CHECK_STR(header("Content-Length"), "500");

  arriving("HTTP/1.1 204 No Content\r\nTransfer-Encoding: chunked\r\n\r\n");
  arriving("HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n");
  COR_CHECK_INT(conn.keepAlive, false);

  arriving("HTTP/1.1 101 Switching Protocols\r\nUpgrade: x\r\n\r\n");
  COR_CHECK_INT(resp.statusCode, 101);
  end();
}



//
// RFC 9110 § 15.2: any number of interim responses may come before the final one
//
COR_TEST(interim)
{
  arriving("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Early Hints\r\nLink: x\r\nContent-Length: 7\r\n\r\nHTTP/1.1 201 Created\r\nLocation: /b/1\r\nContent-Length: 1\r\n\r\nx");
  COR_CHECK_INT(resp.statusCode, 201);
  COR_CHECK_STR(resp.statusText, "Created");
  COR_CHECK_INT(resp.headerCount, 2);
  COR_CHECK_STR(header("Location"), "/b/1");
  COR_CHECK_STR(resp.body, "x");
  end();
}



COR_TEST(statusLineMalformed)
{
  static const char* v[] =
  {
    "\r\n", "x\r\n", "HTTP/1.1\r\n", "HTTP/1.1 \r\n", "HTTP/1.1 20\r\n", "HTTP/1.1 2x0 OK\r\n", "HTTP/1.1 2000 OK\r\n", "HTTP/1.1 099 Low\r\n",
    "SSH-2.0-OpenSSH_9 200 x\r\n", "http/1.1 200 OK\r\n", " HTTP/1.1 200 OK\r\n"
  };

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    char bytes[100];

    snprintf(bytes, sizeof(bytes), "%sContent-Length: 0\r\n\r\n", v[ix]);
    if (complete(bytes) != -1)
      printf("  status line: %s\n", v[ix]);
    COR_CHECK_INT(complete(bytes), -1);
    COR_CHECK_INT(parse(bytes), -1);
    COR_CHECK_INT(resp.statusCode, 0);
  }

  COR_CHECK_INT(complete("\x15\x03\x01"), -1);                                    // not HTTP: seen without waiting for a line
  end();
}



//
// The end of a response that only the end of the connection tells - RFC 9112 § 6.3 item 8
//
COR_TEST(untilClose)
{
  static const char* closeV[] =
  {
    "HTTP/1.0 200 OK\r\n\r\nall of it", "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nall of it", "HTTP/1.1 200 OK\r\nConnection: TE , Close\r\n\r\nall of it",
    "HTTP/1.1 200 OK\r\nConnection: TE\r\nConnection: close\r\nConnection: keep-alive\r\n\r\nall of it"
  };

  for (int ix = 0; ix < 4; ix++)
  {
    COR_CHECK_INT(complete(closeV[ix]), 1);
    COR_CHECK_INT(parse(closeV[ix]), 0);
    COR_CHECK_STR(resp.body, "all of it");
    COR_CHECK_INT(resp.bodyLen, 9);
    COR_CHECK_INT(conn.keepAlive, false);
  }

  arriving("HTTP/1.0 200 OK\r\nConnection: Keep-Alive\r\nContent-Length: 0\r\n\r\n");
  COR_CHECK_INT(conn.keepAlive, true);
  arriving("HTTP/1.0 200 OK\r\nContent-Length: 0\r\n\r\n");
  COR_CHECK_INT(conn.keepAlive, false);

  COR_CHECK_INT(parse("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nab\r\n0\r\n"), 0);   // all of the body: only the end of the trailers missing
  COR_CHECK_STR(resp.body, "ab");
  COR_CHECK_INT(conn.keepAlive, false);
  end();
}



//
// The connection ended before the response did
//
COR_TEST(truncated)
{
  static const char* v[] =
  {
    "H", "HTTP/1.1 200", "HTTP/1.1 200 OK\r\n", "HTTP/1.1 200 OK\r\nContent-Le", "HTTP/1.1 200 OK\r\nConnection: close\r\n", "HTTP/1.1 100 Continue\r\n\r\n",
    "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhell", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n",
    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhell", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello",
    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n"
  };

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    COR_CHECK_INT(complete(v[ix]), 1);
    COR_CHECK_INT(parse(v[ix]), 1);
    COR_CHECK_INT(resp.statusCode, 0);
  }
  end();
}



//
// Bytes after the end of the response: they are not the next response's, whoever sent them
//
COR_TEST(bytesAfter)
{
  COR_CHECK_INT(parse("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nabHTTP/1.1 500 x\r\n"), 0);
  COR_CHECK_STR(resp.body, "ab");
  COR_CHECK_INT(conn.keepAlive, false);
  end();
}



COR_TEST(odd)
{
  COR_CHECK_INT(parse("HTTP/1.1 200 OK\r\nno colon here\r\n: no name\r\nContent-Length: 1\r\nX:\t a b \t\r\n\r\nx"), 0);
  COR_CHECK_STR(header("X"), "a b");
  COR_CHECK_STR(resp.body, "x");

  COR_CHECK_INT(parse("HTTP/1.1 200 \r\nContent-Length: 0\r\n\r\n"), 0);
  COR_CHECK(resp.statusText == NULL);
  end();
}



static char* manyHeaders(void)
{
  char* bytes = (char*) malloc(100 * 20 + 100);
  char* p     = bytes;

  p += sprintf(p, "HTTP/1.1 200 OK\r\n");
  for (int ix = 0; ix < 100; ix++)
    p += sprintf(p, "h%d: %d\r\n", ix, ix);
  sprintf(p, "Content-Length: 2\r\n\r\nab");
  return bytes;
}

COR_TEST(headersMany)
{
  char* bytes = manyHeaders();

  COR_CHECK_INT(parse(bytes), 0);
  COR_CHECK_INT(resp.headerCount, 101);
  COR_CHECK_STR(header("H0"), "0");
  COR_CHECK_STR(header("h99"), "99");
  COR_CHECK_STR(resp.body, "ab");

  corRestClientResponseCleanup(&resp);
  corRestClientResponseCleanup(&resp);
  corRestClientResponseCleanup(NULL);
  COR_CHECK(corRestClientResponseHeader(&resp, "h1") == NULL);
  free(bytes);
  end();
}



COR_TEST(allocator)
{
  static CorAlloc ka;
  static char     buf[1024];

  corAllocBufferInit(&ka, buf, sizeof(buf), 1024, NULL, "test");
  connSet("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nab", 40);
  COR_CHECK_INT(corRestClientParseResponse(&conn, &resp, &ka), 0);
  COR_CHECK_STR(resp.body, "ab");
  COR_CHECK_INT(resp.bufMalloced, false);
  corAllocBufferReset(&ka, false);
  end();
}



#if defined(__linux__)    // mocks
static int   mallocsLeft;
static void* mallocSome(size_t size) { return (mallocsLeft-- > 0)? __real_malloc(size) : NULL; }

COR_TEST(outOfMemory)
{
  char* bytes = manyHeaders();
  int   r     = -2;

  for (int allowed = 0; r != 0; allowed++)
  {
    memset(&resp, 0, sizeof(resp));
    connSet(bytes, strlen(bytes));
    mallocsLeft = allowed;
    mallocMock  = mallocSome;
    r           = corRestClientParseResponse(&conn, &resp, NULL);
    mallocMock  = NULL;

    COR_CHECK((r == 0) || (r == -2));
    COR_CHECK_INT(resp.statusCode, (r == 0)? 200 : 0);
    COR_CHECK_INT(resp.headerCount, (r == 0)? 101 : 0);
    COR_CHECK(allowed < 100);
  }

  free(bytes);
  end();
}
#endif  // mocks
