//
// FILE            corMimeType.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// Media-type classification for the rest layer: the single CorMimeType enum
// (CorRestIn.h) plus the two parsers that produce it —
//   - corMimeTypeParse : a single request Content-Type value (415 gate),
//   - corAcceptParse    : a q-weighted Accept header (content negotiation).
//
#include <stddef.h>                                      // NULL
#include <stdbool.h>                                     // bool
#include <stdlib.h>                                      // strtod
#include <string.h>                                      // strncasecmp, strlen

#include "corRest/CorRestIn.h"                             // CorMimeType, own interface



// -----------------------------------------------------------------------------
//
// corMimeTypeParse - classify a Content-Type header value into CorMimeType
//
// Done once on reception so the request path compares an enum rather than
// repeatedly strcasecmp-ing the header. A trailing charset/boundary parameter
// (e.g. "; charset=utf-8") is tolerated; anything outside the JSON family (or a
// NULL header) is CorMimeNone.
//
CorMimeType corMimeTypeParse(const char* contentType)
{
  if (contentType == NULL)
    return CorMimeNone;

  // longest first so "ld+json"/"geo+json" win over a "json" prefix test
  if (strncasecmp(contentType, "application/merge-patch+json", 28) == 0 &&
      (contentType[28] == 0 || contentType[28] == ';' || contentType[28] == ' ' || contentType[28] == '\t'))
    return CorMimeMergePatchJson;
  if (strncasecmp(contentType, "application/geo+json", 20) == 0 &&
      (contentType[20] == 0 || contentType[20] == ';' || contentType[20] == ' ' || contentType[20] == '\t'))
    return CorMimeGeoJson;
  if (strncasecmp(contentType, "application/ld+json", 19) == 0 &&
      (contentType[19] == 0 || contentType[19] == ';' || contentType[19] == ' ' || contentType[19] == '\t'))
    return CorMimeLdJson;
  if (strncasecmp(contentType, "application/json", 16) == 0 &&
      (contentType[16] == 0 || contentType[16] == ';' || contentType[16] == ' ' || contentType[16] == '\t'))
    return CorMimeJson;

  return CorMimeNone;
}



// -----------------------------------------------------------------------------
//
// corMimeString - the canonical media-type string for a CorMimeType
//
// The reverse of corMimeTypeParse/corAcceptParse: the broker carries the media
// type as the enum and turns it into a string only here, at the point a
// response Content-Type is emitted. CorMimeNone falls back to application/json.
//
const char* corMimeString(CorMimeType mime)
{
  switch (mime)
  {
  case CorMimeLdJson:          return "application/ld+json";
  case CorMimeGeoJson:         return "application/geo+json";
  case CorMimeMergePatchJson:  return "application/merge-patch+json";
  case CorMimeJson:
  case CorMimeNone:
  default:                    return "application/json";
  }
}



// -----------------------------------------------------------------------------
//
// trimSpaces - advance past leading whitespace
//
static const char* trimSpaces(const char* s)
{
  while (*s == ' ' || *s == '\t')
    s++;
  return s;
}



// -----------------------------------------------------------------------------
//
// nameMatches - case-insensitive prefix-equality of mediaType against full,
//               with end-of-token guard. tokenEnd points one past the last
//               char of mediaType in the source string.
//
static bool nameMatches(const char* tokenStart, const char* tokenEnd, const char* full)
{
  int mLen = (int)(tokenEnd - tokenStart);
  int fLen = (int) strlen(full);
  if (mLen != fLen) return false;
  return strncasecmp(tokenStart, full, mLen) == 0;
}



// -----------------------------------------------------------------------------
//
// extractQ - parse the q= parameter (if any) of a single Accept entry.
//
// `params` points just past the media type, at the first ';' or end. Default
// q = 1.0 when no q= is present. Out-of-range q values are clamped to [0,1].
//
static double extractQ(const char* params, const char* entryEnd)
{
  const char* p = params;
  while (p < entryEnd)
  {
    while (p < entryEnd && (*p == ' ' || *p == '\t' || *p == ';')) p++;

    if (p + 2 < entryEnd && (p[0] == 'q' || p[0] == 'Q') && p[1] == '=')
    {
      char buf[16];
      int  bn = 0;
      const char* v = p + 2;
      while (v < entryEnd && bn < (int)(sizeof(buf) - 1) && *v != ';' && *v != ' ' && *v != '\t')
        buf[bn++] = *v++;
      buf[bn] = 0;
      double q = strtod(buf, NULL);
      if (q < 0) q = 0;
      if (q > 1) q = 1;
      return q;
    }

    // Skip until next ';' or end
    while (p < entryEnd && *p != ';') p++;
  }

  return 1.0;
}



// -----------------------------------------------------------------------------
//
// AcceptWeight - what an Accept header says about one of the media types
//
typedef struct AcceptWeight
{
  int    specific;   // How precise the media range is that the weight is from: 3 the type itself, 2 application/*, 1 */*, 0 none
  double q;
  int    entry;      // The entry of the header it is from
} AcceptWeight;



// -----------------------------------------------------------------------------
//
// acceptWeight - a media range that matches the type: it counts if no more precise one has, or, as precise, a higher weight
//
static void acceptWeight(AcceptWeight* wP, int specific, double q, int entry)
{
  if ((specific > wP->specific) || ((specific == wP->specific) && (q > wP->q)))
  {
    wP->specific = specific;
    wP->q        = q;
    wP->entry    = entry;
  }
}



// -----------------------------------------------------------------------------
//
// corAcceptParse - q-weighted Accept-header parsing for the three NGSI-LD media types
//
// The weight of a type is that of the most specific media range that matches it (RFC 9110 § 12.5.1): the type itself,
// then "application/*", then "*/*". Highest weight wins; equal weights: the first listed wins, and of the types that one
// wildcard stands for json, ld+json, geo+json, in that order (TS 104-176 § 6.2.2). Weight 0 excludes a type.
//
//   - NULL or empty Accept            -> CorMimeJson (TS 104-176 § 6.2.2: default)
//   - one of the three is acceptable  -> that type
//   - none of the three is acceptable -> CorMimeNone (TS 104-176 § 6.2.2: 406)
//
// geo+json by itself counts as "acceptable" here; the route layer enforces the
// "geo+json-only is 406 outside Retrieve/Query Entity" rule.
//
CorMimeType corAcceptParse(const char* acceptHeader)
{
  if (acceptHeader == NULL || *acceptHeader == 0)
    return CorMimeJson;

  static const CorMimeType typeV[3] = { CorMimeJson, CorMimeLdJson, CorMimeGeoJson };
  AcceptWeight             weightV[3];
  const char*              p     = acceptHeader;
  int                      entry = 0;

  memset(weightV, 0, sizeof(weightV));

  while (*p != 0)
  {
    p = trimSpaces(p);
    if (*p == 0) break;

    // Locate end of this entry (next comma or end-of-string).
    const char* entryEnd = p;
    while (*entryEnd != 0 && *entryEnd != ',') entryEnd++;

    // Locate end of media-type name (within the entry: up to ';' or entryEnd).
    const char* nameEnd = p;
    while (nameEnd < entryEnd && *nameEnd != ';' && *nameEnd != ' ' && *nameEnd != '\t') nameEnd++;

    double q        = extractQ(nameEnd, entryEnd);
    int    wildcard = 0;

    if      (nameMatches(p, nameEnd, "application/geo+json")) acceptWeight(&weightV[2], 3, q, entry);
    else if (nameMatches(p, nameEnd, "application/ld+json"))  acceptWeight(&weightV[1], 3, q, entry);
    else if (nameMatches(p, nameEnd, "application/json"))     acceptWeight(&weightV[0], 3, q, entry);
    else if (nameMatches(p, nameEnd, "application/*"))        wildcard = 2;
    else if (nameMatches(p, nameEnd, "*/*"))                  wildcard = 1;

    for (int ix = 0; (wildcard != 0) && (ix < 3); ix++)
      acceptWeight(&weightV[ix], wildcard, q, entry);

    p = entryEnd;
    if (*p == ',') p++;
    entry++;
  }

  int best = -1;

  for (int ix = 0; ix < 3; ix++)
  {
    if (weightV[ix].q == 0)
      continue;            // not in the header, or excluded by it

    if ((best == -1) || (weightV[ix].q > weightV[best].q) || ((weightV[ix].q == weightV[best].q) && (weightV[ix].entry < weightV[best].entry)))
      best = ix;
  }

  return (best == -1)? CorMimeNone : typeV[best];
}
