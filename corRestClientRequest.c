//
// FILE            corRestClientRequest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// A client request as it goes on the wire - of both engines (corRestClient.c, corRestClientMulti.c)
//
#include <limits.h>                                    // INT_MAX
#include <stdbool.h>                                   // bool
#include <stdio.h>                                     // snprintf
#include <stdlib.h>                                    // malloc
#include <string.h>                                    // memcpy, strchr, strcmp, strcspn, strlen

#include "corBase/corMemory.h"                         // corMalloc

#include "corRest/corRestClient.h"                     // CorRestClientRequest
#if COR_WITH_CLIENT_PROXY
#include "corRest/corRestClientProxy.h"                // corRestClientProxyFor
#endif



// -----------------------------------------------------------------------------
//
// put - a string appended; where the next one goes
//
static inline char* put(char* to, const char* s, size_t len)
{
  memcpy(to, s, len);
  return to + len;
}



// -----------------------------------------------------------------------------
//
// controlAt - where the first control character is, -1: there is none; a tab is one unless tabOk
//
static int controlAt(const char* s, size_t len, bool tabOk)
{
  for (size_t ix = 0; ix < len; ix++)
  {
    unsigned char c = (unsigned char) s[ix];

    if (((c < 0x20) && ((c != '\t') || (tabOk == false))) || (c == 0x7f))
      return (int) ix;
  }

  return -1;
}



// -----------------------------------------------------------------------------
//
// corRestClientRequestRender - the request, header and body, in a malloc'd buffer (*bufP); its length
//
// The path is sent without its fragment (RFC 9110 § 7.1), and with a "/" before a query that has no path. The Host
// header has the port unless it is the scheme's own, and an IPv6 address in brackets.
//
// < 0: none was made, and why (CORR_ERR_*, and a text in 'why'). A control character in a header is refused
// (RFC 9110 § 5.5): what follows a line break would be a header of its own, or another request. The URL has none
// (corRestClientUrlParse).
//
int corRestClientRequestRender(CorRestClientRequest* req, const char* body, int bodyLen, char** bufP, char* why, int whyLen)
{
  const char*  verb     = corRestVerbToString(req->verb);
  int          verbLen  = strlen(verb);
  int          pathLen  = strcspn(req->path, "#");
  const char*  slash    = (req->path[0] == '/')? "" : "/";
  bool         tls      = (strcmp(req->scheme, "https") == 0);
  bool         v6       = (strchr(req->host, ':') != NULL);
  int          agentLen = strlen(corRestClientUserAgent);
  char         host[sizeof(req->host) + 16];
  char         number[16];
  int          hostLen;
  const char*  auth     = "";

  if (req->port == (tls? 443 : 80))
    hostLen = snprintf(host, sizeof(host), "%s%s%s", v6? "[" : "", req->host, v6? "]" : "");
  else
    hostLen = snprintf(host, sizeof(host), "%s%s%s:%d", v6? "[" : "", req->host, v6? "]" : "", req->port);

  int numberLen = snprintf(number, sizeof(number), "%d", bodyLen);

  //
  // Through an http proxy: the absolute URI (RFC 9112 § 3.2.2) - an https request goes through a tunnel, as is
  //
#if COR_WITH_CLIENT_PROXY
  CorRestClientProxyRoute route;
  bool                    viaProxy = (tls == false) && corRestClientProxyFor(false, req->host, &route);

  if (viaProxy)
    auth = route.auth;
#else
  bool                    viaProxy = false;
#endif

  int authLen = strlen(auth);

  //
  // Its size: the literals of all of it are less than 128 bytes together
  //
  size_t size = 128 + verbLen + pathLen + 2 * (size_t) hostLen + agentLen + authLen + numberLen + (size_t) bodyLen;

  if (controlAt(corRestClientUserAgent, agentLen, true) >= 0)
  {
    snprintf(why, whyLen, "A control character in the header 'User-Agent'");
    return CORR_ERR_HEADER;
  }

  for (int ix = 0; ix < req->headerCount; ix++)
  {
    const char* key      = req->headerV[ix].key;
    const char* value    = (req->headerV[ix].value != NULL)? req->headerV[ix].value : "";
    size_t      keyLen   = strlen(key);
    size_t      valueLen = strlen(value);
    int         bad      = controlAt(key, keyLen, false);

    if ((bad >= 0) || (controlAt(value, valueLen, true) >= 0))
    {
      snprintf(why, whyLen, "A control character in the header '%.*s'", (bad >= 0)? bad : (int) keyLen, key);
      return CORR_ERR_HEADER;
    }

    size += keyLen + valueLen + 4;
  }

  char* buf = (size <= INT_MAX)? (char*) corMalloc(size) : NULL;

  if (buf == NULL)
  {
    snprintf(why, whyLen, "No memory for a request of %zu bytes", size);
    return CORR_ERR_ALLOC;
  }

  char* p = put(buf, verb, verbLen);

  *p++ = ' ';
  if (viaProxy)
  {
    p = put(p, "http://", sizeof("http://") - 1);
    p = put(p, host, hostLen);
  }
  p = put(p, slash, strlen(slash));
  p = put(p, req->path, pathLen);
  p = put(p, " HTTP/1.1\r\n", sizeof(" HTTP/1.1\r\n") - 1);

  if (authLen != 0)
  {
    p = put(p, "Proxy-Authorization: ", sizeof("Proxy-Authorization: ") - 1);
    p = put(p, auth, authLen);
    p = put(p, "\r\n", 2);
  }

  p = put(p, "Host: ", 6);
  p = put(p, host, hostLen);
  p = put(p, "\r\nUser-Agent: ", sizeof("\r\nUser-Agent: ") - 1);
  p = put(p, corRestClientUserAgent, agentLen);
  p = put(p, "\r\n", 2);

  for (int ix = 0; ix < req->headerCount; ix++)
  {
    const char* key   = req->headerV[ix].key;
    const char* value = (req->headerV[ix].value != NULL)? req->headerV[ix].value : "";

    p = put(p, key, strlen(key));
    p = put(p, ": ", 2);
    p = put(p, value, strlen(value));
    p = put(p, "\r\n", 2);
  }

  if (bodyLen > 0)
  {
    p = put(p, "Content-Length: ", sizeof("Content-Length: ") - 1);
    p = put(p, number, numberLen);
    p = put(p, "\r\n", 2);
  }

  p = put(p, "\r\n", 2);
  if (bodyLen > 0)
    p = put(p, body, bodyLen);

  *bufP = buf;
  return (int) (p - buf);
}
