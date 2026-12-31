//
// FILE            corRestServiceLookup.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include <stdbool.h>                         // bool
#include <string.h>                          // memchr, memcmp, memmem

#include "corRest/CorRestState.h"              // corRest
#include "corRest/CorRestService.h"            // CorRestService, CorRestServiceVector
#include "corRest/corRestServiceLookup.h"      // Own interface



// -----------------------------------------------------------------------------
//
// isUrlForm - true if [s..end) is an IRI (it starts with "<scheme>:", RFC 3986 § 3.1) with a URL in it
// ("://"): a URL itself (https://acme.example/ids/x), or a URN that carries one
// (urn:ngsi-ld:AssetChannel:aas:https://acme.example/ids/x - a channel's id, its endpoint an AAS id)
//
// Used to let non-greedy wildcards accept such NGSI-LD identifiers in a single path segment: the HTTP
// server has decoded a %2F before the routing sees it. A plain URN (urn:ngsi-ld:T:1) has no '/' and passes the
// slash-check already - and urn:ngsi-ld:T:1/attrs/x, which has no "://", is still no one segment.
//
static bool isUrlForm(const char* s, const char* end)
{
  if (end - s < 4) return false;
  if (s[0] < 'a' || s[0] > 'z') return false;

  const char* p = s + 1;
  while (p < end &&
         ((*p >= 'a' && *p <= 'z') ||
          (*p >= '0' && *p <= '9') ||
          *p == '+' || *p == '.' || *p == '-'))
    p++;

  if ((p >= end) || (*p != ':'))
    return false;                            // no scheme: no IRI

  for (; p + 2 < end; p++)
  {
    if ((p[0] == ':') && (p[1] == '/') && (p[2] == '/'))
      return true;
  }

  return false;
}



// -----------------------------------------------------------------------------
//
// requestPrepare - compute character sums for fast URL matching
//
#define COR_REST_MAX_CHARS_BEFORE_WILDCARD 64

static void requestPrepare(const char* url, int* cSumV, int* cSumsP, int* sLenP)
{
  *cSumsP = 0;

  if (url[0] == 0)
  {
    *sLenP = 0;
    return;
  }

  cSumV[0] = url[0];

  int ix = 1;

  while ((url[ix] != 0) && (ix < COR_REST_MAX_CHARS_BEFORE_WILDCARD))
  {
    cSumV[ix] = cSumV[ix - 1] + url[ix];
    ++ix;
  }
  *cSumsP = ix;

  while (url[ix] != 0)
    ++ix;

  *sLenP = ix;
}



// -----------------------------------------------------------------------------
//
// prefixMatch - the path starts with what the route has before its first wildcard (all of it, for a route without)
//
// The character sum first: it tells most of the routes that do not match apart without a look at the characters.
//
static inline bool prefixMatch(CorRestService* serviceP, const char* path, int* cSumV, int cSums)
{
  int len = serviceP->charsBeforeFirstWildcard;

  if ((len > 0) && (len <= cSums) && (cSumV[len - 1] != serviceP->charsBeforeFirstWildcardSum))
    return false;

  return memcmp(serviceP->url, path, len) == 0;
}



// -----------------------------------------------------------------------------
//
// segment - true if [s..end) can be the value of a '*': no '/' in it - or an identifier that is a URL (isUrlForm),
//           which counts as one segment: NGSI-LD ids are URIs, and attribute names may be IRIs (§ 5.2.2.3)
//
static inline bool segment(const char* s, const char* end)
{
  return (memchr(s, '/', end - s) == NULL) || (isUrlForm(s, end) == true);
}



// -----------------------------------------------------------------------------
//
// corRestServiceLookup -
//
// The path is written - zeroes after the wildcards' values - only once a route matches: cut short for a route that then
// does not match, it would be the wrong path for the routes after it.
//
CorRestService* corRestServiceLookup(CorRestServiceVector* serviceV)
{
  char* path = corRest.in.urlPath;
  int   cSumV[COR_REST_MAX_CHARS_BEFORE_WILDCARD];
  int   cSums;
  int   sLen;

  requestPrepare(path, cSumV, &cSums, &sLen);

  char* pathEnd = &path[sLen];

  for (int ix = 0; ix < serviceV->services; ix++)
  {
    CorRestService* serviceP = &serviceV->serviceV[ix];
    int             prefix   = serviceP->charsBeforeFirstWildcard;

    if (serviceP->wildcards == 0)
    {
      if ((prefix == sLen) && (prefixMatch(serviceP, path, cSumV, cSums) == true))
        return serviceP;
      continue;
    }

    if ((prefix >= sLen) || (prefixMatch(serviceP, path, cSumV, cSums) == false))
      continue;

    char* wc0 = &path[prefix];

    if (serviceP->wildcards == 1)
    {
      //
      // /prefix/* or /prefix/*/suffix
      //
      char* wc0End = pathEnd - serviceP->matchForSecondWildcardLen;

      if ((wc0End <= wc0) || (memcmp(wc0End, serviceP->matchForSecondWildcard, serviceP->matchForSecondWildcardLen) != 0))
        continue;

      if ((serviceP->greedy == false) && (segment(wc0, wc0End) == false))
        continue;

      corRest.in.wildcard[0] = wc0;
      *wc0End = 0;                                   // a no-op without a suffix: the path's own end
      return serviceP;
    }

    //
    // /prefix/*/second/* or /prefix/*/second/*/third/*, and perhaps a suffix after the last one
    //
    char* wc0End  = memmem(wc0, pathEnd - wc0, serviceP->matchForSecondWildcard, serviceP->matchForSecondWildcardLen);

    if (wc0End == NULL)
      continue;

    char* wc1     = wc0End + serviceP->matchForSecondWildcardLen;
    char* wc1End  = pathEnd;
    char* wc2     = NULL;
    char* lastEnd = pathEnd;

    if (serviceP->wildcards > 2)
    {
      if ((wc1End = memmem(wc1, pathEnd - wc1, serviceP->matchForThirdWildcard, serviceP->matchForThirdWildcardLen)) == NULL)
        continue;
      wc2 = wc1End + serviceP->matchForThirdWildcardLen;
    }

    if (serviceP->matchAfterLastWildcardLen > 0)
    {
      char* last = (wc2 != NULL) ? wc2 : wc1;

      if (pathEnd - last <= serviceP->matchAfterLastWildcardLen)
        continue;                                    // nothing left for the wildcard once the suffix is removed
      lastEnd -= serviceP->matchAfterLastWildcardLen;
      if (memcmp(lastEnd, serviceP->matchAfterLastWildcard, serviceP->matchAfterLastWildcardLen) != 0)
        continue;
      if (wc2 == NULL)
        wc1End = lastEnd;
    }

    if ((serviceP->greedy == false) &&
        ((segment(wc0, wc0End) == false) || (segment(wc1, wc1End) == false) || ((wc2 != NULL) && (segment(wc2, lastEnd) == false))))
      continue;

    corRest.in.wildcard[0] = wc0;
    corRest.in.wildcard[1] = wc1;
    corRest.in.wildcard[2] = wc2;
    *wc0End  = 0;
    *wc1End  = 0;
    *lastEnd = 0;
    return serviceP;
  }

  return NULL;
}
