//
// FILE            corRestClientParse.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// HTTP response parsing for the client.
//

#include <limits.h>                              // INT_MAX
#include <stdbool.h>                             // bool, true, false
#include <stdlib.h>                              // malloc, free
#include <string.h>                              // memchr, memcpy, memmove, strncmp
#include <strings.h>                             // strncasecmp

#include "corBase/corMemory.h"                   // corMalloc

#include "corRest/corRestClient.h"                 // CorRestClientConn, CorRestClientResponse
#include "corAlloc/CorAlloc.h"                   // CorAlloc
#include "corAlloc/corAlloc.h"                   // corAlloc



// -----------------------------------------------------------------------------
//
// ResponseScan - where the parts of a response are, in the connection's buffer
//
typedef struct ResponseScan
{
  int   start;       // the status line: of the final response, after any interim (1xx) ones
  int   headers;     // the first header line
  int   body;        // what follows the header
  int   end;         // what follows the response
  int   statusCode;
  int   bodyLen;     // without the chunk framing. -1: the response has no body (which is not one of 0 bytes)
  bool  chunked;
  bool  keepAlive;
} ResponseScan;



// -----------------------------------------------------------------------------
//
// lineEnd - the line that starts at 'from': its length without CRLF (or LF) in *lineLenP, the offset of the next line returned
//
// -1: the end of the line is not in the buffer.
//
static inline int lineEnd(const char* buf, int len, int from, int* lineLenP)
{
  const char* p = (from < len)? (const char*) memchr(&buf[from], '\n', len - from) : NULL;

  *lineLenP = 0;
  if (p == NULL)
    return -1;

  int next = (int) (p - buf) + 1;

  *lineLenP = next - from - 1;
  if ((*lineLenP > 0) && (p[-1] == '\r'))
    --(*lineLenP);

  return next;
}



// -----------------------------------------------------------------------------
//
// lengthAdd - the value of a Content-Length: digits, and nothing over what an int holds. false: malformed
//
// The same number several times - in one header ("5, 5") or in several - is that number; two that differ are
// malformed (RFC 9112 § 6.3 item 5). *lengthP is -1 before the first.
//
static bool lengthAdd(const char* value, int len, int* lengthP)
{
  int ix = 0;

  while (true)
  {
    long long length = 0;
    int       digits = 0;

    while ((ix < len) && ((value[ix] == ' ') || (value[ix] == '\t')))
      ++ix;

    for (; (ix < len) && (value[ix] >= '0') && (value[ix] <= '9'); ix++, digits++)
    {
      length = length * 10 + (value[ix] - '0');
      if (length > INT_MAX)
        return false;
    }

    if ((digits == 0) || ((*lengthP != -1) && (*lengthP != length)))
      return false;
    *lengthP = (int) length;

    while ((ix < len) && ((value[ix] == ' ') || (value[ix] == '\t')))
      ++ix;

    if (ix == len)
      return true;
    if (value[ix++] != ',')
      return false;
  }
}



// -----------------------------------------------------------------------------
//
// listHas - is the token in the comma-separated list?
//
static bool listHas(const char* list, int len, const char* token, int tokenLen)
{
  int ix = 0;

  while (ix < len)
  {
    while ((ix < len) && ((list[ix] == ' ') || (list[ix] == '\t') || (list[ix] == ',')))
      ++ix;

    int start = ix;

    while ((ix < len) && (list[ix] != ',') && (list[ix] != ' ') && (list[ix] != '\t'))
      ++ix;

    if ((ix - start == tokenLen) && (strncasecmp(&list[start], token, tokenLen) == 0))
      return true;
  }

  return false;
}



// -----------------------------------------------------------------------------
//
// chunkSize - the size on a chunk's first line; -1: malformed, or more than an int holds
//
// Hexadecimal digits, then blanks and an extension, which are skipped.
//
static int chunkSize(const char* line, int len)
{
  long long size = 0;
  int       ix;

  for (ix = 0; ix < len; ix++)
  {
    char c = line[ix];

    if ((c >= '0') && (c <= '9'))
      size = size * 16 + (c - '0');
    else if ((c >= 'a') && (c <= 'f'))
      size = size * 16 + (c - 'a' + 10);
    else if ((c >= 'A') && (c <= 'F'))
      size = size * 16 + (c - 'A' + 10);
    else
      break;

    if (size > INT_MAX)
      return -1;
  }

  if (ix == 0)
    return -1;

  while ((ix < len) && ((line[ix] == ' ') || (line[ix] == '\t')))
    ++ix;

  return ((ix == len) || (line[ix] == ';'))? (int) size : -1;
}



// -----------------------------------------------------------------------------
//
// chunksScan - the chunked body that starts at sP->body: its length and its end
//
// 0: all of it is in the buffer. 1: it is not. 2: all but the end of its trailers. -1: malformed.
//
static int chunksScan(const char* buf, int len, ResponseScan* sP)
{
  int       pos   = sP->body;
  long long total = 0;
  int       lineLen;

  while (true)
  {
    int next = lineEnd(buf, len, pos, &lineLen);

    if (next == -1)
      return 1;

    int size = chunkSize(&buf[pos], lineLen);

    if ((size == -1) || (total + size > INT_MAX))
      return -1;

    pos = next;
    if (size == 0)
      break;

    total += size;
    if (len - pos <= size)
      return 1;

    pos += size;
    if (buf[pos] == '\r')
    {
      if (++pos == len)
        return 1;
    }
    if (buf[pos++] != '\n')
      return -1;
  }

  sP->bodyLen = (int) total;

  //
  // The trailers: up to an empty line
  //
  do
  {
    pos = lineEnd(buf, len, pos, &lineLen);
    if (pos == -1)
      return 2;
  } while (lineLen != 0);

  sP->end = pos;
  return 0;
}



// -----------------------------------------------------------------------------
//
// statusLine - the status code of a status line, "HTTP/<version> <three digits>[ <reason>]"; -1: it is none
//
static int statusLine(const char* line, int len)
{
  const char* p   = (const char*) memchr(line, ' ', len);
  const char* end = &line[len];

  if ((p == NULL) || (end - p < 4))
    return -1;

  if ((p[1] < '1') || (p[1] > '9') || (p[2] < '0') || (p[2] > '9') || (p[3] < '0') || (p[3] > '9') || ((end - p > 4) && (p[4] != ' ')))
    return -1;

  return (p[1] - '0') * 100 + (p[2] - '0') * 10 + (p[3] - '0');
}



// -----------------------------------------------------------------------------
//
// responseScan - find the response in the connection's buffer, without changing the buffer
//
// 0: all of the response is in the buffer. 1: it is not. 2: it is if the peer has closed the connection - a body
// without a length ends there (RFC 9112 § 6.3 item 8). -1: malformed.
//
static int responseScan(const CorRestClientConn* conn, ResponseScan* sP)
{
  const char* buf  = conn->buf;
  int         len  = conn->bufLen;
  int         next = 0;
  int         lineLen;
  int         contentLength;
  bool        close;
  bool        keepAlive;

  //
  // Interim responses (1xx) are headers only, and come before the response they announce (RFC 9110 § 15.2).
  // 101 is a final one: another protocol follows.
  //
  do
  {
    sP->start = next;

    int prefix = (len - next < 5)? len - next : 5;

    if (strncmp(&buf[next], "HTTP/", prefix) != 0)
      return -1;

    next = lineEnd(buf, len, next, &lineLen);
    if (next == -1)
      return 1;

    sP->statusCode = statusLine(&buf[sP->start], lineLen);
    if (sP->statusCode == -1)
      return -1;

    sP->headers    = next;
    sP->chunked    = false;
    contentLength  = -1;
    close          = false;
    keepAlive      = (strncmp(&buf[sP->start], "HTTP/1.0", 8) != 0);   // RFC 9112 § 9.3: HTTP/1.0 persists only on "keep-alive"

    while (true)
    {
      const char* line = &buf[next];

      next = lineEnd(buf, len, next, &lineLen);
      if (next == -1)
        return 1;
      if (lineLen == 0)
        break;

      const char* colon = (const char*) memchr(line, ':', lineLen);

      if (colon == NULL)
        continue;

      int         nameLen  = (int) (colon - line);
      const char* value    = &colon[1];
      int         valueLen = lineLen - nameLen - 1;

      if ((nameLen == 14) && (strncasecmp(line, "Content-Length", 14) == 0))
      {
        if (lengthAdd(value, valueLen, &contentLength) == false)
          return -1;
      }
      else if ((nameLen == 17) && (strncasecmp(line, "Transfer-Encoding", 17) == 0))
        sP->chunked = sP->chunked || listHas(value, valueLen, "chunked", 7);
      else if ((nameLen == 10) && (strncasecmp(line, "Connection", 10) == 0))
      {
        close     = close     || listHas(value, valueLen, "close", 5);
        keepAlive = keepAlive || listHas(value, valueLen, "keep-alive", 10);
      }
    }
  } while ((sP->statusCode < 200) && (sP->statusCode != 101));

  sP->body      = next;
  sP->end       = next;
  sP->bodyLen   = -1;
  sP->keepAlive = keepAlive && (close == false);

  if (conn->head || (sP->statusCode < 200) || (sP->statusCode == 204) || (sP->statusCode == 304))
  {
    sP->chunked = false;       // no body, whatever the header says of one
    return 0;
  }

  if (sP->chunked)
    return chunksScan(buf, len, sP);

  if (contentLength >= 0)
  {
    if (len - sP->body < contentLength)
      return 1;

    sP->bodyLen = contentLength;
    sP->end     = sP->body + contentLength;
    return 0;
  }

  if (sP->keepAlive == false)
  {
    sP->bodyLen = len - sP->body;
    sP->end     = len;
    return 2;
  }

  return 0;
}



// -----------------------------------------------------------------------------
//
// corRestClientResponseComplete - Read-only check: is the full response in the buffer?
//
// 0: it is. 1: not yet - or the end of the connection will tell. -1: malformed.
//
int corRestClientResponseComplete(CorRestClientConn* conn)
{
  ResponseScan scan;
  int          r = responseScan(conn, &scan);

  return (r == 2)? 1 : r;
}



// -----------------------------------------------------------------------------
//
// addResponseHeader - Add a header to response (dynamic array); false: out of memory
//
static bool addResponseHeader(CorRestClientResponse* resp, char* name, char* value)
{
  if (resp->headerCount >= resp->headerSize)
  {
    int              newSize = resp->headerSize * 2;
    CorRestKeyValue* newV    = (CorRestKeyValue*) corMalloc(newSize * sizeof(CorRestKeyValue));

    if (newV == NULL)
      return false;

    memcpy(newV, resp->headerV, resp->headerCount * sizeof(CorRestKeyValue));
    if (resp->headerV != resp->headers)
      free(resp->headerV);

    resp->headerV    = newV;
    resp->headerSize = newSize;
  }

  resp->headerV[resp->headerCount].key   = name;
  resp->headerV[resp->headerCount].value = value;
  resp->headerCount++;
  return true;
}



// -----------------------------------------------------------------------------
//
// headersSplit - the header lines of a scanned response, zero-terminated in place, into resp; false: out of memory
//
// Blanks around a value are not part of it (RFC 9112 § 5.1).
//
static bool headersSplit(char* buf, const ResponseScan* sP, CorRestClientResponse* resp)
{
  int pos = sP->headers;
  int lineLen;

  while (true)
  {
    char* line = &buf[pos];

    pos = lineEnd(buf, sP->body, pos, &lineLen);
    if (lineLen == 0)
      return true;

    char* colon = (char*) memchr(line, ':', lineLen);

    if (colon == NULL)
      continue;

    char* value = &colon[1];
    char* end   = &line[lineLen];

    while ((value < end) && ((*value == ' ') || (*value == '\t')))
      ++value;
    while ((end > value) && ((end[-1] == ' ') || (end[-1] == '\t')))
      --end;

    *colon = 0;
    *end   = 0;

    if (addResponseHeader(resp, line, value) == false)
      return false;
  }
}



// -----------------------------------------------------------------------------
//
// dechunk - a scanned chunked body, put together in place
//
static void dechunk(char* buf, const ResponseScan* sP)
{
  int from = sP->body;
  int to   = sP->body;
  int lineLen;

  while (to < sP->body + sP->bodyLen)
  {
    int next = lineEnd(buf, sP->end, from, &lineLen);
    int size = chunkSize(&buf[from], lineLen);

    memmove(&buf[to], &buf[next], size);
    to   += size;
    from  = next + size + ((buf[next + size] == '\r')? 2 : 1);
  }
}



// -----------------------------------------------------------------------------
//
// rebase - the same position in the response's copy as in the connection's buffer
//
static inline char* rebase(char* p, char* from, char* to)
{
  return (p == NULL) ? NULL : to + (p - from);
}



// -----------------------------------------------------------------------------
//
// responseDetach - the parsed response moved off the connection's buffer, onto a copy of its own
//
// Everything the parser hands out (statusText, the header names and values, body) points into
// conn->buf, and the connection is the pool's again - or closed and freed - before the caller reads
// the response. One copy of what was read, the pointers rebased onto it. From the allocator when the
// request has one, malloc'd otherwise (released by corRestClientResponseCleanup). The body is
// zero-terminated in the copy: it ends where what was read ends at the latest, and the copy is one
// byte longer than that.
//
static int responseDetach(CorRestClientConn* conn, CorRestClientResponse* resp, CorAlloc* allocP)
{
  int   len  = conn->bufLen;
  char* from = conn->buf;
  char* to   = (allocP != NULL) ? corAlloc(allocP, len + 1) : (char*) corMalloc(len + 1);

  if (to == NULL)
    return -2;

  memcpy(to, from, len);
  to[len] = 0;

  resp->statusText = rebase(resp->statusText, from, to);
  resp->body       = rebase(resp->body,       from, to);

  for (int i = 0; i < resp->headerCount; i++)
  {
    resp->headerV[i].key   = rebase(resp->headerV[i].key,   from, to);
    resp->headerV[i].value = rebase(resp->headerV[i].value, from, to);
  }

  if (resp->body != NULL)
    resp->body[resp->bodyLen] = 0;

  resp->buf         = to;
  resp->bufMalloced = (allocP == NULL);

  return 0;
}



// -----------------------------------------------------------------------------
//
// corRestClientParseResponse - Parse HTTP response from conn->buf (destructive)
//
// 0: parsed, and the response on a copy of its own (responseDetach); 1: incomplete; -1: malformed;
// -2: out of memory. Anything but 0 leaves the response empty.
//
// Called when corRestClientResponseComplete has said that all of it is there, or when the peer has closed the
// connection: a body without a length is complete then.
//
int corRestClientParseResponse(CorRestClientConn* conn, CorRestClientResponse* resp, CorAlloc* allocP)
{
  ResponseScan scan;
  char*        buf = conn->buf;

  resp->headerCount = 0;
  resp->headerV     = resp->headers;
  resp->headerSize  = COR_REST_INITIAL_KV_SLOTS;
  resp->statusCode  = 0;
  resp->statusText  = NULL;
  resp->body        = NULL;
  resp->bodyLen     = 0;

  int r = responseScan(conn, &scan);

  if ((r != 0) && (r != 2))
    return r;

  if (r == 2)
  {
    scan.end       = conn->bufLen;
    scan.keepAlive = false;
  }

  //
  // The status line: its reason, if it has one, is what follows "HTTP/1.1 200 "
  //
  int   lineLen;
  char* line = &buf[scan.start];

  lineEnd(buf, conn->bufLen, scan.start, &lineLen);

  char* reason = (char*) memchr(line, ' ', lineLen) + 5;

  if (reason < &line[lineLen])
  {
    resp->statusText = reason;
    line[lineLen]    = 0;
  }

  if (scan.chunked)
    dechunk(buf, &scan);

  if (scan.bodyLen >= 0)
  {
    resp->body    = &buf[scan.body];
    resp->bodyLen = scan.bodyLen;
  }

  if ((headersSplit(buf, &scan, resp) == false) || (responseDetach(conn, resp, allocP) != 0))
  {
    if (resp->headerV != resp->headers)
      free(resp->headerV);

    resp->headerCount = 0;
    resp->headerV     = resp->headers;
    resp->headerSize  = COR_REST_INITIAL_KV_SLOTS;
    resp->statusText  = NULL;
    resp->body        = NULL;
    resp->bodyLen     = 0;
    return -2;
  }

  resp->statusCode = scan.statusCode;
  conn->keepAlive  = scan.keepAlive && (scan.end == conn->bufLen);   // bytes after the response: of no request

  return 0;
}
