//
// FILE            corRestServiceLookupTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// Which route a path is for, and what its wildcards are
//
#include <stdio.h>                                // printf, snprintf
#include <stdlib.h>                               // malloc, free
#include <string.h>                               // memset, strcmp

#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*
#include "corRest/corRest.h"                      // corRest
#include "corRest/corRestInit.h"                  // corRestPrepare
#include "corRest/corRestServiceLookup.h"
#include "corRest/corRestStateInit.h"             // corRestStateInit
#include "corRest/corRestStop.h"                  // corRestStop

extern CorRestServiceVector corRestServiceV[];

static bool routine(void) { return true; }

#define ROUTE(u)  { CorVerbGet, u, routine, 0, 0, NULL, { { 0 }, { 0 } }, NULL, NULL, 0 }

#define X10  "xxxxxxxxxx"
#define X70  X10 X10 X10 X10 X10 X10 X10

static CorRestServiceSimplified routes[] =
{
  ROUTE("/"),
  ROUTE("/version"),
  ROUTE("/ngsi-ld/v1/entities"),
  ROUTE("/ngsi-ld/v1/entities/*"),
  ROUTE("/ngsi-ld/v1/entities/*/attrs"),
  ROUTE("/ngsi-ld/v1/entities/*/attrs/*"),
  ROUTE("/ngsi-ld/v1/entities/*/attrs/*/value"),
  ROUTE("/ngsi-ld/v1/temporal/entities/*/attrs/*/*"),
  ROUTE("/files/**"),
  ROUTE("/tree/**/leaf"),
  ROUTE("/pair/**/of/*"),
  ROUTE("/three/**/x/*/y/*"),
  ROUTE("/four/*/x/*/y/*/end"),
  ROUTE("/" X70 "/a"),
  ROUTE("/" X70 "/b/*"),
  ROUTE("/" X70 "/c/*/d/*"),
  ROUTE("/" X70 "/e/*/f/*/g/*"),
  ROUTE("/long/*/a-literal-of-more-than-sixteen-characters"),
  ROUTE("/long/*/another-literal-of-more-than-sixteen/*"),
  ROUTE("/long/*/a/*/the-end-of-more-than-sixteen-characters"),
  ROUTE("/long/*/b/*/third-literal-of-more-than-sixteen/*")
};

//
// ask - the route's url, and its wildcards: "url|w0|w1|w2"; "(none)" if there is no route
//
static const char* ask(const char* path)
{
  static char     out[2000];
  CorRestState    state;

  corRestP = &state;
  corRestStateInit(NULL, path, "GET");

  CorRestService* serviceP = corRestServiceLookup(&corRestServiceV[CorVerbGet]);

  if (serviceP == NULL)
  {
    snprintf(out, sizeof(out), "(none)");
    if (strcmp(corRest.in.urlPath, path) != 0)                                    // left as it was, for the next verb's routes
      snprintf(out, sizeof(out), "(none) and the path is %s", corRest.in.urlPath);
  }
  else
  {
    int len = snprintf(out, sizeof(out), "%s", serviceP->url);

    for (int ix = 0; ix < serviceP->wildcards; ix++)
      len += snprintf(&out[len], sizeof(out) - len, "|%s", corRest.in.wildcard[ix]);
  }

  corRestStateRelease();
  corRestP = NULL;
  return out;
}



COR_TEST(lookup)
{
  static const struct { const char* path; const char* answer; } v[] =
  {
    { "/",                                                        "/" },
    { "/version",                                                 "/version" },
    { "/versiom",                                                 "(none)" },
    { "/noisrev",                                                 "(none)" },      // the same characters
    { "/versio",                                                  "(none)" },
    { "/ngsi-ld/v1/entities",                                     "/ngsi-ld/v1/entities" },
    { "/ngsi-ld/v1/entities/urn:a:b",                             "/ngsi-ld/v1/entities/*|urn:a:b" },
    { "/ngsi-ld/v1/entities/https://a.example/x/y",               "/ngsi-ld/v1/entities/*|https://a.example/x/y" },
    { "/ngsi-ld/v1/entities/urn:a:https://a.example/x",           "/ngsi-ld/v1/entities/*|urn:a:https://a.example/x" },
    { "/ngsi-ld/v1/entities/a/b",                                 "(none)" },
    { "/ngsi-ld/v1/entities/urn:a/b",                             "(none)" },
    { "/ngsi-ld/v1/entities/ab/",                                 "/ngsi-ld/v1/entities/*|ab" },
    { "/ngsi-ld/v1/entities/9a://b",                              "(none)" },
    { "/ngsi-ld/v1/entities/a/:",                                 "(none)" },
    { "/ngsi-ld/v1/entities/a+b.c-9://b",                         "/ngsi-ld/v1/entities/*|a+b.c-9://b" },
    { "/ngsi-ld/v1/entities/a/attrs",                             "/ngsi-ld/v1/entities/*/attrs|a" },
    { "/ngsi-ld/v1/entities/a/b/attrs",                           "(none)" },
    { "/ngsi-ld/v1/entities/a/attrs/t",                           "/ngsi-ld/v1/entities/*/attrs/*|a|t" },
    { "/ngsi-ld/v1/entities/a/attrs/t/value",                     "/ngsi-ld/v1/entities/*/attrs/*/value|a|t" },
    { "/ngsi-ld/v1/entities/a/attrs/t/valua",                     "(none)" },
    { "/ngsi-ld/v1/entities/a/attrs/http://x/t",                  "/ngsi-ld/v1/entities/*/attrs/*|a|http://x/t" },
    { "/ngsi-ld/v1/entities/a/attrs/t/u",                         "(none)" },
    { "/ngsi-ld/v1/entities/a/b/attrs/t",                         "(none)" },
    { "/seitilne/1v/dl-isgn/a/attrs/t",                           "(none)" },      // the prefix's characters in another order
    { "/ngsi-ld/v1/seititne/a/attrs/t",                           "(none)" },
    { "/ngsi-ld/v1/temporal/seititne/a/attrs/t/i",                "(none)" },
    { "/ngsi-ld/v1/temporal/entities/a/attrs/t/i",                "/ngsi-ld/v1/temporal/entities/*/attrs/*/*|a|t|i" },
    { "/ngsi-ld/v1/temporal/entities/http://a/b/attrs/t/i",       "/ngsi-ld/v1/temporal/entities/*/attrs/*/*|http://a/b|t|i" },
    { "/ngsi-ld/v1/temporal/entities/a/b/attrs/t/i",              "(none)" },
    { "/ngsi-ld/v1/temporal/entities/a/attrs/t/i/j",              "(none)" },
    { "/ngsi-ld/v1/temporal/entities/a/attrs/t",                  "(none)" },
    { "/ngsi-ld/v1/temporal/entities/a/x",                        "(none)" },
    { "/files/a/b/c",                                             "/files/**|a/b/c" },
    { "/files/",                                                  "(none) and the path is /files" },                              // the path of "/files"
    { "/tree/a/b/leaf",                                           "/tree/**/leaf|a/b" },
    { "/tree/a/b/leaves",                                         "(none)" },
    { "/tree/leaf",                                               "(none)" },
    { "/pair/a/b/of/c/d",                                         "/pair/**/of/*|a/b|c/d" },
    { "/three/a/b/x/c/y/d/e",                                     "/three/**/x/*/y/*|a/b|c|d/e" },
    { "/four/a/x/b/y/c/end",                                      "/four/*/x/*/y/*/end|a|b|c" },
    { "/four/a/x/b/y/c",                                          "(none)" },
    { "/four/a/x/b/y//end",                                       "(none)" },
    { "/" X70 "/a",                                               "/" X70 "/a" },
    { "/" X70 "/z",                                               "(none)" },
    { "/" X70 "/b/1",                                             "/" X70 "/b/*|1" },
    { "/" X70 "/c/1/d/2",                                         "/" X70 "/c/*/d/*|1|2" },
    { "/" X70 "/e/1/f/2/g/3",                                     "/" X70 "/e/*/f/*/g/*|1|2|3" },
    { "/" X70 "/q/1/f/2/g/3",                                     "(none)" },
    { "/long/1/a-literal-of-more-than-sixteen-characters",        "/long/*/a-literal-of-more-than-sixteen-characters|1" },
    { "/long/1/b-literal-of-more-than-sixteen-characters",        "(none)" },
    { "/long/1/another-literal-of-more-than-sixteen/2",           "/long/*/another-literal-of-more-than-sixteen/*|1|2" },
    { "/long/1/another-literal-of-more-than-sixty/2",             "(none)" },
    { "/long/1/a/2/the-end-of-more-than-sixteen-characters",      "/long/*/a/*/the-end-of-more-than-sixteen-characters|1|2" },
    { "/long/1/a/2/not-the-end-of-more-than-sixteen-char",        "(none)" },
    { "/long/1/b/2/third-literal-of-more-than-sixteen/3",         "/long/*/b/*/third-literal-of-more-than-sixteen/*|1|2|3" },
    { "/long/1/b/2/another-of-more-than-sixteen-letter/3",        "(none)" }
  };

  COR_CHECK_INT(corRestPrepare(routes, sizeof(routes) / sizeof(routes[0]), 1), 0);
  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    const char* got = ask(v[ix].path);

    if (strcmp(got, v[ix].answer) != 0)
      printf("  %s\n", v[ix].path);
    COR_CHECK_STR(got, v[ix].answer);
  }
  corRestStop();
}



//
// Paths of every length, against routes of every length
//
COR_TEST(lengths)
{
  CorRestServiceSimplified* v    = (CorRestServiceSimplified*) calloc(600, sizeof(CorRestServiceSimplified));
  int                       n    = 0;
  static char               urlV[600][220];
  char                      path[260];

  for (int len = 1; len < 150; len++)
  {
    for (int kind = 0; kind < 4; kind++)
    {
      static const char* tailV[] = { "", "/*", "/*/m/*", "/*/n/*/o/*" };

      memset(urlV[n], 'a' + kind, len);
      urlV[n][0] = '/';
      strcpy(&urlV[n][len], tailV[kind]);
      if ((kind == 0) && (len == 1))
        continue;
      v[n].verb           = CorVerbGet;
      v[n].url            = urlV[n];
      v[n].serviceRoutine = routine;
      ++n;
    }
  }

  COR_CHECK_INT(corRestPrepare(v, n, 1), 0);
  for (int ix = 0; ix < n; ix++)
  {
    char want[300];
    int  stars = 0;
    int  o     = 0;

    for (const char* p = urlV[ix]; *p != 0; p++)
      path[o++] = (*p == '*')? '1' + stars++ : *p;
    path[o] = 0;
    snprintf(want, sizeof(want), "%.219s%s%s%s", urlV[ix], (stars > 0)? "|1" : "", (stars > 1)? "|2" : "", (stars > 2)? "|3" : "");
    COR_CHECK_STR(ask(path), want);

    int prefixLen = strcspn(urlV[ix], "*");                                       // another character in there: no route

    if (prefixLen > 3)
    {
      path[prefixLen - 3] = '#';
      COR_CHECK_STR(ask(path), "(none)");
    }
  }
  corRestStop();
  free(v);
}



COR_TEST(noRoutes)
{
  CorRestServiceSimplified star = ROUTE("*");

  COR_CHECK_STR(ask("/a"), "(none)");
  COR_CHECK_STR(ask(""), "(none)");
  COR_CHECK_INT(corRestPrepare(&star, 1, 1), 0);
  COR_CHECK_STR(ask("abc"), "*|abc");
  COR_CHECK_STR(ask(""), "(none)");
  corRestStop();
}
