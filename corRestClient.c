//
// FILE            corRestClient.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// HTTP client with connection pooling, TLS, redirects.
//

#include <stdio.h>                               // snprintf
#include <stdlib.h>                              // calloc, malloc, free
#include <string.h>                              // memset, memchr, memcpy, strlen, strcmp, strcspn, strspn, strerror
#include <stdbool.h>                             // bool, true, false
#include <unistd.h>                              // close, read, write
#include <errno.h>                               // errno, EAGAIN, ENOMEM
#include <limits.h>                              // INT_MAX
#include <strings.h>                             // strcasecmp, strncasecmp
#include <fcntl.h>                               // fcntl
#include <poll.h>                                // poll
#include <sys/socket.h>                          // socket, connect, getsockopt, send, MSG_NOSIGNAL
#include <netinet/in.h>                          // sockaddr_in
#include <netinet/tcp.h>                         // TCP_NODELAY
#include <netdb.h>                               // getaddrinfo, freeaddrinfo

#include "corBase/corLinux.h"                    // MSG_NOSIGNAL (macOS: 0, SIGPIPE ignored)
#include "corRest/corRestResolve.h"             // corRestResolve
#include "corRest/corRestWait.h"                // corRestWaitFd
#include "corRest/corRestClient.h"                 // CorRestClientConn, CorRestClientRequest, CorRestClientResponse
#if COR_WITH_CLIENT_PROXY
#include "corRest/corRestClientProxy.h"            // corRestClientProxyFor, corRestClientProxyTunnel
#endif
#include "corAlloc/corAlloc.h"                   // corAlloc
#include "corAlloc/CorAlloc.h"                     // CorAlloc
#include "corTree/CorNode.h"                     // CorNode
#include "corJson/corJsonRender.h"               // corJsonFastRender
#include "corJson/corJsonRenderSize.h"           // corJsonFastRenderSize



// -----------------------------------------------------------------------------
//
// corRestClientDefaultRequestTimeoutMs - boot-time default for every client
// request that doesn't call corRestClientRequestTimeout explicitly. coraine
// exposes this via the --distOpTimeout/-dtmo CLI flag.
//
int corRestClientDefaultRequestTimeoutMs = 5000;



// -----------------------------------------------------------------------------
//
// corRestClientUserAgent - the User-Agent every client path puts on the wire
//
// Set once at boot by corRestClientInit; the pool path and the multi path both
// read it, so a process speaks with a single identity no matter which path a
// request takes.
//
const char* corRestClientUserAgent = "Cor/1.0";



// -----------------------------------------------------------------------------
//
// corRestClientInit - Initialize the client subsystem
//
int corRestClientInit(int maxIdleConns, int idleTimeoutSec, const char* userAgent)
{
  if (userAgent != NULL)
    corRestClientUserAgent = userAgent;

  int s;

  s = corRestClientPoolInit(maxIdleConns > 0 ? maxIdleConns : 4,
                           idleTimeoutSec > 0 ? idleTimeoutSec : 30);
  if (s != 0)
    return s;

  return 0;
}



// -----------------------------------------------------------------------------
//
// corRestClientUrlParse - Parse URL into scheme, host, port, path
//
// Parses "http://host:port/path" and "https://host:port/path" by scanning
// the string directly.  Default port 80 for http, 443 for https. The scheme in any case.
// An IPv6 address is in brackets in the URL - req->host has it without them.
// The port is digits only, 1-65535 - "host:9026x", "host:", "host:99999" are malformed, as is a control
// character (a line break in the path would end the request line).
//
int corRestClientUrlParse(CorRestClientRequest* req)
{
  const char* url = req->url;

  if (url == NULL)
    return CORR_ERR_URL;

  for (const char* c = url; *c != 0; c++)
  {
    if (((unsigned char) *c < 0x20) || (*c == 0x7f))
      return CORR_ERR_URL;
  }

  // Parse scheme
  if (strncasecmp(url, "https://", 8) == 0)
  {
    memcpy(req->scheme, "https", 6);
    url += 8;
    req->port = 443;
  }
  else if (strncasecmp(url, "http://", 7) == 0)
  {
    memcpy(req->scheme, "http", 5);
    url += 7;
    req->port = 80;
  }
  else
  {
    return CORR_ERR_URL;
  }

  // Parse host[:port]
  const char* hostStart = url;
  const char* p         = &url[strcspn(url, "/?#")];
  const char* hostEnd;
  const char* colon;

  if (*url == '[')
  {
    ++hostStart;
    hostEnd = (const char*) memchr(hostStart, ']', p - hostStart);
    if ((hostEnd == NULL) || ((&hostEnd[1] != p) && (hostEnd[1] != ':')))
      return CORR_ERR_URL;
    colon = (&hostEnd[1] == p)? NULL : &hostEnd[1];
  }
  else
  {
    colon   = (const char*) memchr(hostStart, ':', p - hostStart);
    hostEnd = (colon != NULL)? colon : p;
  }

  int hostLen = (int) (hostEnd - hostStart);

  if ((hostLen <= 0) || (hostLen >= (int) sizeof(req->host)))
    return CORR_ERR_URL;

  if (colon != NULL)
  {
    long port = 0;
    for (const char* d = colon + 1; d < p; d++)
    {
      if (*d < '0' || *d > '9')
        return CORR_ERR_URL;
      port = port * 10 + (*d - '0');
      if (port > 65535)
        return CORR_ERR_URL;
    }
    if (port == 0)                               // "host:" or "host:0"
      return CORR_ERR_URL;

    req->port = (unsigned short)port;
  }

  memcpy(req->host, hostStart, hostLen);
  req->host[hostLen] = '\0';

  // Parse path
  req->path = (*p == '/' || *p == '?') ? (char*)p : (char*)"/";

  return 0;
}



// -----------------------------------------------------------------------------
//
// corRestClientRequestInit - Initialize a request
//
void corRestClientRequestInit(CorRestClientRequest* req, CorRestVerb verb, const char* url, CorAlloc* allocP)
{
  memset(req, 0, sizeof(CorRestClientRequest));

  req->verb             = verb;
  req->url              = (char*)url;
  req->headerV          = req->headers;
  req->headerSize       = COR_REST_INITIAL_KV_SLOTS;
  req->connectTimeoutMs = 5000;
  req->requestTimeoutMs = corRestClientDefaultRequestTimeoutMs;
  req->maxRedirects     = 5;
  req->allocP           = allocP;
}



// -----------------------------------------------------------------------------
//
// corRestClientRequestHeader - Add a header to the request (a NULL value: an empty one; a NULL name: none)
//
void corRestClientRequestHeader(CorRestClientRequest* req, const char* name, const char* value)
{
  if (name == NULL)
    return;

  if (req->headerCount >= req->headerSize)
  {
    int newSize = req->headerSize * 2;
    CorRestKeyValue* newV;

    if (req->allocP != NULL)
      newV = (CorRestKeyValue*)corAlloc(req->allocP, newSize * sizeof(CorRestKeyValue));
    else
      newV = (CorRestKeyValue*)malloc(newSize * sizeof(CorRestKeyValue));

    if (newV == NULL)
      return;

    memcpy(newV, req->headerV, req->headerCount * sizeof(CorRestKeyValue));

    //
    // The old vector is freed only if it was malloc'd: the inline one is part of the request, and one
    // taken from the allocator goes with the allocator. free() of an allocator's chunk is an invalid
    // free - a request with more than 15 headers (a registration's contextSourceInfo becomes headers
    // of every forwarded request) took the broker down.
    //
    if ((req->headerV != req->headers) && (req->allocP == NULL))
      free(req->headerV);

    req->headerV   = newV;
    req->headerSize = newSize;
  }

  req->headerV[req->headerCount].key  = (char*)name;
  req->headerV[req->headerCount].value = (char*)value;
  req->headerCount++;
}



// -----------------------------------------------------------------------------
//
// corRestClientRequestCleanup - release a request's heap-owned parts: the header vector, when it outgrew
// the inline one and the request has no allocator (then it was malloc'd). Idempotent.
//
void corRestClientRequestCleanup(CorRestClientRequest* req)
{
  if (req == NULL)
    return;

  if ((req->headerV != NULL) && (req->headerV != req->headers) && (req->allocP == NULL))
    free(req->headerV);

  req->headerV     = req->headers;
  req->headerSize  = COR_REST_INITIAL_KV_SLOTS;
  req->headerCount = 0;
}



// -----------------------------------------------------------------------------
//
// corRestClientRequestBody - Set request body
//
void corRestClientRequestBody(CorRestClientRequest* req, const char* body, int bodyLen)
{
  req->body    = (char*)body;
  req->bodyLen = bodyLen;
}



// -----------------------------------------------------------------------------
//
// corRestClientRequestTimeout - Set timeouts
//
void corRestClientRequestTimeout(CorRestClientRequest* req, int connectMs, int requestMs)
{
  if (connectMs > 0)
    req->connectTimeoutMs = connectMs;
  if (requestMs > 0)
    req->requestTimeoutMs = requestMs;
}



// -----------------------------------------------------------------------------
//
// responseInit - Initialize a response struct
//
static void responseInit(CorRestClientResponse* resp)
{
  memset(resp, 0, sizeof(CorRestClientResponse));
  resp->headerV    = resp->headers;
  resp->headerSize = COR_REST_INITIAL_KV_SLOTS;
}



// -----------------------------------------------------------------------------
//
// setError - Set error in response
//
static void setError(CorRestClientResponse* resp, int code, const char* detail)
{
  resp->error = code;
  if (detail != NULL)
    snprintf(resp->errorDetail, sizeof(resp->errorDetail), "%s", detail);
}



// -----------------------------------------------------------------------------
//
// tcpConnect - Non-blocking TCP connect with timeout
//
static int tcpConnect(const char* host, unsigned short port, int timeoutMs)
{
  struct addrinfo  hints;
  struct addrinfo* res    = NULL;
  struct addrinfo* rp     = NULL;
  char             portStr[8];

  memset(&hints, 0, sizeof(hints));
  hints.ai_family   = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  snprintf(portStr, sizeof(portStr), "%d", port);

  int r = corRestResolve(host, portStr, &hints, &res);
  if (r != 0 || res == NULL)
    return -1;

  int fd = -1;

  for (rp = res; rp != NULL; rp = rp->ai_next)
  {
    fd = socket(rp->ai_family, SOCK_STREAM, 0);
    if (fd < 0)
      continue;

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    r = connect(fd, rp->ai_addr, rp->ai_addrlen);

    //
    // The socket stays non-blocking: every wait on it is corRestWaitFd - a poll() on a thread, a yield
    // inside a coroutine, where a blocking write or read would stop the whole event loop
    //
    (void) flags;
    if (r == 0)
      break;

    if (errno == EINPROGRESS)
    {
      r = corRestWaitFd(fd, POLLOUT, timeoutMs, NULL);
      if (r > 0)
      {
        int err = 0;
        socklen_t errLen = sizeof(err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &errLen);
        if (err == 0)
          break;
      }
    }

    close(fd);
    fd = -1;
  }

  freeaddrinfo(res);

  if (fd < 0)
    return -1;

  int opt = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));

  return fd;
}



// -----------------------------------------------------------------------------
//
// connRead - Read from connection (dispatches plain/TLS)
//
static int connRead(CorRestClientConn* conn, char* buf, int len)
{
  if (conn->ssl != NULL)
    return corRestClientTlsRead(conn, buf, len);

  return (int)read(conn->fd, buf, len);
}



// -----------------------------------------------------------------------------
//
// connWrite - Write to connection (dispatches plain/TLS)
//
static int connWrite(CorRestClientConn* conn, const char* buf, int len)
{
  if (conn->ssl != NULL)
    return corRestClientTlsWrite(conn, buf, len);

  return (int)send(conn->fd, buf, len, MSG_NOSIGNAL);   // a receiver gone: EPIPE, not SIGPIPE
}



// -----------------------------------------------------------------------------
//
// connWriteAll - Write all bytes to connection; -1: failed (errno), -2: no room for more within timeoutMs
//
static int connWriteAll(CorRestClientConn* conn, const char* buf, int len, int timeoutMs)
{
  int totalSent = 0;

  while (totalSent < len)
  {
    int n = connWrite(conn, buf + totalSent, len - totalSent);

    if (n > 0)
    {
      totalSent += n;
      continue;
    }

    if ((n == 0) || ((errno != EAGAIN) && (errno != EWOULDBLOCK)))
      return -1;

    // a full send buffer: wait until there is room (a yield, inside a coroutine) - not spin
    int r = corRestWaitFd(conn->fd, POLLOUT, timeoutMs, NULL);
    if (r <= 0)
      return (r == 0)? -2 : -1;
  }

  return totalSent;
}



// -----------------------------------------------------------------------------
//
// connEnsureBuf - Ensure read buffer has at least 'needed' extra bytes
//
static int connEnsureBuf(CorRestClientConn* conn, int needed)
{
  if (conn->bufSize - conn->bufLen >= needed)
    return 0;

  if (conn->bufSize > INT_MAX / 2)
    return -1;                                   // a response over 1 GiB

  int   newSize = conn->bufSize * 2;
  char* newBuf = (char*)realloc(conn->buf, newSize);
  if (newBuf == NULL)
    return -1;

  conn->buf     = newBuf;
  conn->bufSize = newSize;

  return 0;
}



// -----------------------------------------------------------------------------
//
// connReadMore - Read more data into conn->buf
//
static int connReadMore(CorRestClientConn* conn, int timeoutMs)
{
  if (connEnsureBuf(conn, 4096) != 0)
  {
    errno = ENOMEM;
    return -1;
  }

  int n;

  while (true)
  {
    //
    // No wait when OpenSSL holds decrypted bytes already: the socket may have nothing more to say,
    // and a wait for it would stall the response until the timeout
    //
    if (corRestClientTlsPending(conn) == 0)
    {
      int r = corRestWaitFd(conn->fd, POLLIN, timeoutMs, NULL);
      if (r <= 0)
        return r == 0 ? -2 : -1;
    }

    n = connRead(conn, conn->buf + conn->bufLen, conn->bufSize - conn->bufLen);

    if ((n < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK)))   // ready, and then not: wait again
      continue;
    break;
  }

  if (n <= 0)
    return n == 0 ? -3 : -1;

  conn->bufLen += n;
  return n;
}



// Forward declarations
int corRestClientResponseComplete(CorRestClientConn* conn);
int corRestClientParseResponse(CorRestClientConn* conn, CorRestClientResponse* resp, CorAlloc* allocP);
int corRestClientRequestRender(CorRestClientRequest* req, const char* body, int bodyLen, char** bufP, char* why, int whyLen);



// -----------------------------------------------------------------------------
//
// corRestClientSendOnce - Send request on a connection, get response (no redirect)
//
static int corRestClientSendOnce(CorRestClientRequest* req, CorRestClientResponse* resp, CorRestClientConn* conn)
{
  char*  renderedBody    = NULL;
  int    renderedBodyLen = 0;

  if (req->bodyJson != NULL)
  {
    int size = corJsonFastRenderSize(req->bodyJson);
    renderedBody = (char*)malloc(size + 1);
    if (renderedBody == NULL)
    {
      setError(resp, CORR_ERR_ALLOC, "Failed to allocate JSON render buffer");
      return CORR_ERR_ALLOC;
    }
    corJsonFastRender(req->bodyJson, renderedBody);
    renderedBodyLen = (int)strlen(renderedBody);

    bool hasContentType = false;
    for (int i = 0; i < req->headerCount; i++)
    {
      if (strcasecmp(req->headerV[i].key, "Content-Type") == 0)
      {
        hasContentType = true;
        break;
      }
    }
    if (!hasContentType)
      corRestClientRequestHeader(req, "Content-Type", "application/json");
  }
  else if (req->body != NULL && req->bodyLen > 0)
  {
    renderedBody    = req->body;
    renderedBodyLen = req->bodyLen;
  }

  char* sendBuf;
  char  why[256];
  int   sendLen = corRestClientRequestRender(req, renderedBody, renderedBodyLen, &sendBuf, why, sizeof(why));

  if (req->bodyJson != NULL)
    free(renderedBody);

  if (sendLen < 0)
  {
    setError(resp, sendLen, why);
    return sendLen;
  }

  int sent = connWriteAll(conn, sendBuf, sendLen, req->requestTimeoutMs);

  free(sendBuf);

  if (sent == -2)
  {
    setError(resp, CORR_ERR_TIMEOUT, "Request timeout: the peer reads nothing");
    return CORR_ERR_TIMEOUT;
  }
  else if (sent < 0)
  {
    setError(resp, CORR_ERR_SEND, strerror(errno));
    return CORR_ERR_SEND;
  }

  // Read response
  conn->bufLen = 0;
  conn->head   = (req->verb == CorVerbHead);

  while (1)
  {
    int r = connReadMore(conn, req->requestTimeoutMs);
    if (r == -2)
    {
      setError(resp, CORR_ERR_TIMEOUT, "Request timeout");
      return CORR_ERR_TIMEOUT;
    }
    //
    // The peer closed: a response without Content-Length that is not chunked and not kept alive (HTTP/1.0, or
    // "Connection: close") ends right there - RFC 9112 § 6.3 item 8. The parse knows that case; anything else it
    // refuses is truncated. As corRestClientMulti does.
    //
    if ((r == -3) && (conn->bufLen > 0))
    {
      int parseResult = corRestClientParseResponse(conn, resp, req->allocP);

      if (parseResult == 0)
        return 0;
      if (parseResult == -2)
      {
        setError(resp, CORR_ERR_ALLOC, "Failed to allocate the response");
        return CORR_ERR_ALLOC;
      }
    }

    if (r < 0)
    {
      int code = (r == -3)? CORR_ERR_CLOSED : CORR_ERR_RECV;

      setError(resp, code, (r == -3)? "Connection closed" : strerror(errno));
      return code;
    }

    int completeResult = corRestClientResponseComplete(conn);
    if (completeResult == 0)
      break;
    if (completeResult < 0)
    {
      setError(resp, CORR_ERR_PARSE, "Malformed HTTP response");
      return CORR_ERR_PARSE;
    }
  }

  if (corRestClientParseResponse(conn, resp, req->allocP) != 0)      // complete, and so well-formed: out of memory
  {
    setError(resp, CORR_ERR_ALLOC, "Failed to allocate the response");
    return CORR_ERR_ALLOC;
  }

  return 0;
}



// -----------------------------------------------------------------------------
//
// connDestroy - Close and free a connection
//
static void connDestroy(CorRestClientConn* conn)
{
  if (conn == NULL)
    return;

  if (conn->ssl != NULL)
    corRestClientTlsClose(conn);

  if (conn->fd >= 0)
    close(conn->fd);

  free(conn->buf);
  free(conn);
}



// -----------------------------------------------------------------------------
//
// connCreate - Create a new connection to host:port
//
static CorRestClientConn* connCreate(const char* host, unsigned short port, bool tls, int timeoutMs, char* why, int whyLen)
{
#if COR_WITH_CLIENT_PROXY
  //
  // Through a proxy: connected to it; for https, a tunnel to the host - TLS then goes through it
  //
  CorRestClientProxyRoute route;
  bool                    viaProxy = corRestClientProxyFor(tls, host, &route);
  int                     fd       = viaProxy ? tcpConnect(route.host, route.port, timeoutMs) : tcpConnect(host, port, timeoutMs);

  if ((fd < 0) && viaProxy)
    snprintf(why, whyLen, "Connection to the proxy %.200s:%d failed", route.host, route.port);
  if (fd < 0)
    return NULL;

  if (viaProxy && tls && (corRestClientProxyTunnel(fd, host, port, &route, timeoutMs, why, whyLen) != 0))
  {
    close(fd);
    return NULL;
  }
#else
  (void) why;
  (void) whyLen;

  int fd = tcpConnect(host, port, timeoutMs);
  if (fd < 0)
    return NULL;
#endif

  CorRestClientConn* conn = (CorRestClientConn*)calloc(1, sizeof(CorRestClientConn));
  if (conn == NULL)
  {
    close(fd);
    return NULL;
  }

  conn->fd               = fd;
  conn->tls              = tls;
  conn->port             = port;
  conn->connectTimeoutMs = timeoutMs;
  conn->keepAlive        = true;
  conn->bufSize          = 8192;
  conn->buf              = (char*)malloc(conn->bufSize);
  snprintf(conn->host, sizeof(conn->host), "%s", host);

  if (conn->buf == NULL)
  {
    connDestroy(conn);
    return NULL;
  }

  if (tls && (corRestClientTlsConnect(conn) != 0))
  {
    snprintf(why, whyLen, "TLS with %.200s failed", host);
    connDestroy(conn);
    return NULL;
  }

  return conn;
}



// -----------------------------------------------------------------------------
//
// redirectUrl - the URL a Location says (RFC 3986 § 4.2, 5.2): absolute, or relative to the request's; malloc'd
//
static char* redirectUrl(const CorRestClientRequest* req, const char* location)
{
  const char* path    = req->path;
  int         pathLen = 0;                                             // how much of the request's path stays
  bool        v6      = (strchr(req->host, ':') != NULL);
  int         size    = strlen(location) + strlen(path) + sizeof(req->host) + 32;
  char*       url     = (char*) malloc(size);

  if (url == NULL)
    return NULL;

  int schemeLen = strspn(location, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+-.");

  if ((schemeLen > 0) && (location[schemeLen] == ':'))
    strcpy(url, location);
  else if ((location[0] == '/') && (location[1] == '/'))
    snprintf(url, size, "%s:%s", req->scheme, location);
  else
  {
    if (location[0] != '/')
    {
      pathLen = strcspn(path, "?#");
      while ((location[0] != '?') && (pathLen > 0) && (path[pathLen - 1] != '/'))
        --pathLen;
    }

    snprintf(url, size, "%s://%s%s%s:%d%.*s%s%s", req->scheme, v6? "[" : "", req->host, v6? "]" : "", req->port, pathLen, path,
             ((pathLen == 0) && (location[0] != '/'))? "/" : "", location);
  }

  return url;
}



// -----------------------------------------------------------------------------
//
// sendFollow - Send request, receive response (with redirects and pooling)
//
// A connection from the pool that turns out to be closed: the request goes again, on a new one - unless some of
// its response has come. Then the peer had the request, and it is not sent twice.
//
// A redirect's Location is in the response, which the next attempt replaces: the URL is copied to
// *redirectUrlP first (malloc'd, freed by corRestClientSend).
//
static int sendFollow(CorRestClientRequest* req, CorRestClientResponse* resp, char** redirectUrlP)
{
  int s = corRestClientUrlParse(req);
  if (s != 0)
  {
    setError(resp, CORR_ERR_URL, "Malformed URL");
    return CORR_ERR_URL;
  }

  bool isTls = (strcmp(req->scheme, "https") == 0) ? true : false;

  int redirects = 0;

  while (1)
  {
    CorRestClientConn* conn = corRestClientPoolGet(req->host, req->port, isTls);
    bool fromPool = (conn != NULL) ? true : false;

    if (conn == NULL)
    {
      char why[256] = "";

      conn = connCreate(req->host, req->port, isTls, req->connectTimeoutMs, why, sizeof(why));
      if (conn == NULL)
      {
        setError(resp, CORR_ERR_CONNECT, (why[0] != 0) ? why : "Connection failed");
        return CORR_ERR_CONNECT;
      }
    }

    s = corRestClientSendOnce(req, resp, conn);

    if (s != 0)
    {
      bool answered = (conn->bufLen > 0);

      connDestroy(conn);

      if (fromPool && (answered == false) && (s == CORR_ERR_SEND || s == CORR_ERR_RECV || s == CORR_ERR_CLOSED))
      {
        char why[256] = "";

        conn = connCreate(req->host, req->port, isTls, req->connectTimeoutMs, why, sizeof(why));
        if (conn == NULL)
        {
          setError(resp, CORR_ERR_CONNECT, (why[0] != 0) ? why : "Retry connection failed");
          return CORR_ERR_CONNECT;
        }

        responseInit(resp);
        s = corRestClientSendOnce(req, resp, conn);
        if (s != 0)
        {
          connDestroy(conn);
          return s;
        }
      }
      else
      {
        return s;
      }
    }

    // Check for redirect
    if (resp->statusCode == 301 || resp->statusCode == 302 ||
        resp->statusCode == 307 || resp->statusCode == 308)
    {
      if (++redirects > req->maxRedirects)
      {
        connDestroy(conn);
        setError(resp, CORR_ERR_TOO_MANY_REDIR, "Too many redirects");
        return CORR_ERR_TOO_MANY_REDIR;
      }

      const char* location = corRestClientResponseHeader(resp, "Location");
      if (location == NULL)
      {
        connDestroy(conn);
        setError(resp, CORR_ERR_PARSE, "Redirect without Location header");
        return CORR_ERR_PARSE;
      }

      if (conn->keepAlive)
        corRestClientPoolPut(conn);
      else
        connDestroy(conn);

      //
      // RFC 9110 § 15.4.2, 15.4.3: a POST becomes a GET - no other method changes
      //
      if (((resp->statusCode == 301) || (resp->statusCode == 302)) && (req->verb == CorVerbPost))
      {
        req->verb    = CorVerbGet;
        req->body    = NULL;
        req->bodyLen = 0;
        req->bodyJson = NULL;
      }

      char* url = redirectUrl(req, location);
      if (url == NULL)
      {
        setError(resp, CORR_ERR_ALLOC, "Failed to allocate the redirect URL");
        return CORR_ERR_ALLOC;
      }

      free(*redirectUrlP);
      *redirectUrlP = url;

      corRestClientResponseCleanup(resp);
      responseInit(resp);

      req->url = url;
      s = corRestClientUrlParse(req);
      if (s != 0)
      {
        setError(resp, CORR_ERR_URL, "Malformed redirect URL");
        return CORR_ERR_URL;
      }

      isTls = (strcmp(req->scheme, "https") == 0) ? true : false;

      continue;
    }

    if (conn->keepAlive)
      corRestClientPoolPut(conn);
    else
      connDestroy(conn);

    break;
  }

  // No auto-parse of JSON responses - caller can parse manually if needed

  return 0;
}



// -----------------------------------------------------------------------------
//
// corRestClientSend - Send request, receive response (with redirects and pooling)
//
// The request is as the caller made it when this returns: a redirect changes its URL (the last Location was a copy
// that is freed here), and may change its method and take its body.
//
int corRestClientSend(CorRestClientRequest* req, CorRestClientResponse* resp)
{
  char*       url      = req->url;
  CorRestVerb verb     = req->verb;
  char*       body     = req->body;
  int         bodyLen  = req->bodyLen;
  CorNode*    bodyJson = req->bodyJson;
  char*       location = NULL;

  responseInit(resp);

  int s = sendFollow(req, resp, &location);

  if (location != NULL)
  {
    req->url      = url;
    req->verb     = verb;
    req->body     = body;
    req->bodyLen  = bodyLen;
    req->bodyJson = bodyJson;
    corRestClientUrlParse(req);
    free(location);
  }

  return s;
}



// -----------------------------------------------------------------------------
//
// corRestClientResponseHeader - Lookup a response header by name (case-insensitive)
//
const char* corRestClientResponseHeader(CorRestClientResponse* resp, const char* name)
{
  int nameLen = strlen(name);

  for (int i = 0; i < resp->headerCount; i++)
  {
    if (resp->headerV[i].key != NULL &&
        strncasecmp(resp->headerV[i].key, name, nameLen) == 0 &&
        resp->headerV[i].key[nameLen] == '\0')
    {
      return resp->headerV[i].value;
    }
  }

  return NULL;
}



// -----------------------------------------------------------------------------
//
// corRestClientResponseCleanup - release the response's heap-owned parts
//
// The header vector, when it outgrew the inline 'headers' array and was malloc'd
// (the parser mallocs a grown vector whether or not the request has an allocator),
// and the response's copy of what was read, when it was malloc'd (a request with no
// allocator). Idempotent. Call once per completed corRestClientSend.
//
void corRestClientResponseCleanup(CorRestClientResponse* resp)
{
  if (resp == NULL)
    return;

  if ((resp->headerV != NULL) && (resp->headerV != resp->headers))
  {
    free(resp->headerV);
    resp->headerV    = resp->headers;
    resp->headerSize = COR_REST_INITIAL_KV_SLOTS;
    resp->headerCount = 0;
  }

  if (resp->bufMalloced == true)
  {
    free(resp->buf);
    resp->bufMalloced = false;
  }
  resp->buf = NULL;
}
