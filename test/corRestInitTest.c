//
// FILE            corRestInitTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// A request through the services: what is checked, in which order, and what is answered (corRestInit.c) - run by
// corRestRunJson and corRestProcessInProcess, without an HTTP server
//
#include <errno.h>                                // EAGAIN
#include <limits.h>                               // INT_MAX
#include <pthread.h>                              // pthread_t
#include <stdio.h>                                // snprintf
#include <stdlib.h>                               // malloc, free
#include <string.h>                               // memcpy, strcmp, strlen, strstr
#include <strings.h>                              // strcasecmp

#include "corAlloc/corAlloc.h"                    // corAlloc
#include "corAlloc/corAllocBufferInit.h"          // corAllocBufferInit
#include "corAlloc/corAllocBufferReset.h"         // corAllocBufferReset
#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*
#include "corRest/corRest.h"                      // corRest
#include "corRest/corRestBackend.h"               // corRestResponseHeaderVBuild, corRestAsync...
#include "corRest/corRestHooks.h"                 // corRestSet...Hook
#include "corRest/corRestInHeader.h"              // corRestInHeader
#include "corRest/corRestInit.h"
#include "corRest/corRestOutHeader.h"             // corRestOutHeaderAdd
#include "corRest/corRestParamRegistry.h"         // corRestParamInit, corRestParamExtAdd
#include "corRest/corRestProblem.h"               // corRestProblem, corRestProblemLate
#include "corRest/corRestRun.h"                   // corRestRunJson
#include "corRest/corRestStateInit.h"             // corRestStateInit
#include "corRest/corRestStop.h"                  // corRestStop
#include "corRest/corRestStream.h"                // corRestStreamResponse
#include "corTree/corTreeBuilder.h"               // corTreeObject, ...
#include "corTree/corTreeLookup.h"                // corTreeLookup

#include "mocks.h"                                // corAllocMock, ...
#include "peer.h"                                 // peerSleepMs



// ----------------------------------------------------------------------------------------------------------------------------
//
// The services
//
static int   calls;                                // of a service routine
static char  seen[1000];                           // what the hooks and services saw, in order

static void see(const char* what)
{
  strncat(seen, what, sizeof(seen) - strlen(seen) - 1);
  strncat(seen, ";", sizeof(seen) - strlen(seen) - 1);
}

static bool getS(void)
{
  ++calls;
  corRest.out.responseTree = corTreeObject(corRest.kallocP, NULL);
  corTreeChildAdd(corRest.out.responseTree, corTreeString(corRest.kallocP, "a", "b"));
  corTreeChildAdd(corRest.out.responseTree, corTreeArray(corRest.kallocP, "c"));
  return true;
}

static bool echoS(void)
{
  ++calls;
  corRest.out.responseTree = corRest.in.requestTree;
  return true;
}

static bool rawS(void)
{
  ++calls;
  corRest.out.payload     = (corRest.in.payload != NULL)? corRest.in.payload : "nothing";
  corRest.out.payloadSize = strlen(corRest.out.payload);
  corRest.out.contentType = "text/plain";
  return true;
}

static bool createdS(void)
{
  ++calls;
  getS();
  corRest.out.httpStatusCode = 201;
  corRest.out.contentType    = "application/ld+json";
  return true;
}

static bool problemS(void)
{
  ++calls;
  corRestOutHeaderAdd("X-Kept", "1");
  corRestProblem(403, "urn:t", "T", "detail %d", 7);
  corRest.out.problemExtras = corTreeObject(corRest.kallocP, NULL);
  corTreeChildAdd(corRest.out.problemExtras, corTreeString(corRest.kallocP, "registrationId", "urn:r"));
  corTreeChildAdd(corRest.out.problemExtras, corTreeInteger(corRest.kallocP, "n", 2));
  return false;
}

static bool noStatusS(void)
{
  corRest.out.problemType  = "urn:t";
  corRest.out.problemTitle = "T";
  return false;
}

static bool lateS(void)
{
  corRestOutHeaderAdd("Location", "/x");
  getS();
  corRestProblemLate(503, "urn:late", "Late", "first");
  corRestProblemLate(500, "urn:late2", "Late2", "second");
  return true;
}

static bool payloadBad(void)
{
  see("check");
  if (corTreeLookup(corRest.in.requestTree, "bad") != NULL)
    corRestProblem(400, COR_REST_ERROR_BAD_REQUEST, "Bad", "bad");
  return true;
}

static void ownRender(void)
{
  corRest.out.responseTree = corTreeObject(corRest.kallocP, NULL);
  corTreeChildAdd(corRest.out.responseTree, corTreeString(corRest.kallocP, "error", corRest.out.problemTitle));
}

static void ownParam(const char* name, const char* value) { see("own"); see(name); see(value); }

#define ALL  (~(uint64_t) 0)
#define S(verb, url, fn, params, op, check, features, render, paramHook, ext)  { verb, url, fn, params, op, check, { { 0 }, features }, render, paramHook, ext }

static CorRestServiceSimplified serviceV[] =
{
  S(CorVerbGet,     "/get",               getS,      ALL, 0, NULL,       { 0 }, NULL, NULL, 0),
  S(CorVerbGet,     "/get/*",             rawS,      ALL, 0, NULL,       { 0 }, NULL, NULL, 0),
  S(CorVerbDelete,  "/get/*",             getS,      ALL, 0, NULL,       { 0 }, NULL, NULL, 0),
  S(CorVerbDelete,  "/get/*/parts/*",     getS,      ALL, 0, NULL,       { 0 }, NULL, NULL, 0),
  S(CorVerbGet,     "/params",            getS,      3,   0, NULL,       { 0 }, NULL, NULL, 1),
  S(CorVerbGet,     "/params/own",        getS,      1,   0, NULL,       { 0 }, NULL, ownParam, 0),
  S(CorVerbPost,    "/admin/echo",        echoS,     ALL, 0, NULL,       { 0 }, NULL, NULL, 0),
  S(CorVerbPost,    "/admin/raw",         rawS,      ALL, 0, NULL,       { 0 }, NULL, NULL, 0),
  S(CorVerbPost,    "/op",                echoS,     ALL, 1, payloadBad, { 0 }, NULL, NULL, 0),
  S(CorVerbPost,    "/ngsi-ld/v1/echo",   echoS,     ALL, 0, NULL,       { 0 }, NULL, NULL, 0),
  S(CorVerbPut,     "/ngsi-ld/v1/echo",   echoS,     ALL, 0, NULL,       { 0 }, NULL, NULL, 0),
  S(CorVerbPatch,   "/ngsi-ld/v1/echo",   echoS,     ALL, 0, NULL,       { 0 }, NULL, NULL, 0),
  S(CorVerbPost,    "/ngsi-ld/v1/text",   rawS,      ALL, 0, NULL,       { .textBody = 1 }, NULL, NULL, 0),
  S(CorVerbGet,     "/created",           createdS,  ALL, 0, NULL,       { 0 }, NULL, NULL, 0),
  S(CorVerbGet,     "/problem",           problemS,  ALL, 0, NULL,       { 0 }, NULL, NULL, 0),
  S(CorVerbGet,     "/problem/own",       problemS,  0,   0, NULL,       { 0 }, ownRender, NULL, 0),
  S(CorVerbGet,     "/problem/nostatus",  noStatusS, ALL, 0, NULL,       { 0 }, NULL, NULL, 0),
  S(CorVerbGet,     "/late",              lateS,     ALL, 0, NULL,       { 0 }, NULL, NULL, 0),
  S(CorVerbOptions, "/own/options",       createdS,  ALL, 0, NULL,       { 0 }, NULL, NULL, 0),
  S(CorVerbs,       "/no/verb",           createdS,  ALL, 0, NULL,       { 0 }, NULL, NULL, 0)
};

static const CorRestParam params[]    = { { "limit", 1 }, { "offset", 2 }, { "type", 4 }, { NULL, 0 } };
static const CorRestParam extParams[] = { { "level", 1 }, { "quiet", 2 }, { NULL, 0 } };



// ----------------------------------------------------------------------------------------------------------------------------
//
// ask - one request; its answer in status, headers, body
//
static int   status;
static char  headers[1000];                        // "key: value\n"
static char  body[4000];
static int   bodyLen;
static int   answers;

static void respond(int s, CorRestKeyValue* headerV, int n, const char* b, int len, void* ctx)
{
  ++answers;
  status     = s;
  headers[0] = 0;
  for (int ix = 0; ix < n; ix++)
    snprintf(&headers[strlen(headers)], sizeof(headers) - strlen(headers), "%s: %s\n", headerV[ix].key, headerV[ix].value);
  bodyLen = len;
  snprintf(body, sizeof(body), "%.*s", len, (len > 0)? b : "");
}

static int askWith(const char* verb, const char* path, const char* type, const char* b, CorRestKeyValue* extraV, int extras)
{
  CorRestKeyValue hV[60];
  int             n = 0;

  if (type != NULL)
    hV[n++] = (CorRestKeyValue) { "Content-Type", (char*) type };
  for (int ix = 0; ix < extras; ix++)
    hV[n++] = extraV[ix];
  calls   = 0;
  answers = 0;
  seen[0] = 0;
  corRestRunJson(verb, path, hV, n, b, (b != NULL)? strlen(b) : 0, respond, NULL);
  COR_CHECK_INT(answers, 1);
  return status;
}

static int ask(const char* verb, const char* path, const char* type, const char* b) { return askWith(verb, path, type, b, NULL, 0); }

static void start(void)
{
  corRestParamInit(params);
  corRestParamExtAdd(extParams);
  COR_CHECK_INT(corRestPrepare(serviceV, sizeof(serviceV) / sizeof(serviceV[0]), 1), 0);
}

static void end(void)
{
  corRestStop();
}

#define JSON "application/json"



COR_TEST(verbsAndPaths)
{
  start();
  COR_CHECK_INT(ask("GET", "/get", NULL, NULL), 200);
  COR_CHECK_STR(body, "{\"a\":\"b\",\"c\":[]}");
  COR_CHECK_STR(headers, "Content-Type: application/json\n");
  COR_CHECK_INT(ask("GET", "/get/", NULL, NULL), 200);
  COR_CHECK_INT(ask("HEAD", "/get", NULL, NULL), 200);
  COR_CHECK_INT(calls, 1);

  COR_CHECK_INT(ask("GET", "/nothing", NULL, NULL), 404);
  COR_CHECK_STR(body, "{\"type\":\"https://uri.etsi.org/ngsi-ld/errors/ResourceNotFound\",\"title\":\"Unknown resource\",\"status\":404,\"detail\":\"GET /nothing is not a recognized resource\"}");
  COR_CHECK_INT(ask("GET", "/get//x", NULL, NULL), 400);
  COR_CHECK(strstr(body, "empty path segment in '/get//x'") != NULL);

  COR_CHECK_INT(ask("POST", "/get", NULL, NULL), 405);
  COR_CHECK_STR(headers, "Content-Type: application/json\nAllow: GET, HEAD, OPTIONS\n");
  COR_CHECK(strstr(body, "POST /get") != NULL);
  COR_CHECK_INT(ask("PATCH", "/get/1/parts/2", NULL, NULL), 405);                 // the whole path is asked for with every verb
  COR_CHECK_STR(headers, "Content-Type: application/json\nAllow: DELETE, OPTIONS\n");
  COR_CHECK(strstr(body, "/get/1/parts/2") != NULL);

  COR_CHECK_INT(ask("TRACE", "/get", NULL, NULL), 405);
  COR_CHECK_INT(ask("CONNECT", "/get", NULL, NULL), 405);
  COR_CHECK_INT(ask("CONNECT", "/nothing", NULL, NULL), 404);
  COR_CHECK_INT(ask("FETCH", "/get", NULL, NULL), 400);
  COR_CHECK(strstr(body, "'FETCH'") != NULL);
  COR_CHECK_INT(ask("GET", "/no/verb", NULL, NULL), 405);                         // its OPTIONS

  COR_CHECK_INT(ask("OPTIONS", "/get/1", NULL, NULL), 204);
  COR_CHECK_STR(headers, "Allow: GET, DELETE, HEAD, OPTIONS\n");
  COR_CHECK_INT(ask("OPTIONS", "/get/1?anything=1", NULL, NULL), 204);
  COR_CHECK_INT(ask("OPTIONS", "/own/options", NULL, NULL), 201);                 // a route's own

  COR_CHECK_INT(ask("GET", "/get/a%2Fb", NULL, NULL), 404);
  COR_CHECK_INT(ask("GET", "/get/a%3Fb", NULL, NULL), 200);
  end();
}



//
// Every header before the 405's: it is there all the same (the hooks may have added any number)
//
static void tenHeaders(void)
{
  for (int ix = 0; ix < 10; ix++)
    corRestOutHeaderAdd("X-H", "1");
}

COR_TEST(manyHeaders)
{
  start();
  corRestSetPreDispatchHook(tenHeaders);
  COR_CHECK_INT(ask("POST", "/get", NULL, NULL), 405);
  COR_CHECK(strstr(headers, "Allow: GET, HEAD, OPTIONS\n") != NULL);
  COR_CHECK(strstr(headers, "X-H: 1\n") != NULL);
  COR_CHECK_INT(ask("OPTIONS", "/get", NULL, NULL), 204);
  COR_CHECK(strstr(headers, "Allow: GET, HEAD, OPTIONS\n") != NULL);
  corRestSetPreDispatchHook(NULL);

  CorRestKeyValue hV[50];

  for (int ix = 0; ix < 50; ix++)
    hV[ix] = (CorRestKeyValue) { (ix == 49)? "Accept" : "X-In", "z" };
  COR_CHECK_INT(askWith("GET", "/get", NULL, NULL, hV, 50), 200);
  end();
}



COR_TEST(contentTypes)
{
  static const struct { const char* verb; const char* path; const char* type; const char* b; int status; } v[] =
  {
    { "POST",  "/admin/echo",      JSON,                               "{\"a\":1}",  200 },
    { "POST",  "/admin/echo",      "application/ld+json",              "{\"a\":1}",  200 },
    { "POST",  "/admin/echo",      NULL,                               "{\"a\":1}",  200 },
    { "POST",  "/admin/echo",      "application/geo+json",             "{\"a\":1}",  415 },
    { "POST",  "/admin/echo",      "text/plain",                       "{\"a\":1}",  415 },
    { "POST",  "/admin/echo",      "application/merge-patch+json",     "{\"a\":1}",  415 },
    { "PUT",   "/ngsi-ld/v1/echo", "application/merge-patch+json",     "{\"a\":1}",  415 },
    { "PATCH", "/ngsi-ld/v1/echo", "application/merge-patch+json",     "{\"a\":1}",  200 },
    { "PATCH", "/ngsi-ld/v1/echo", JSON "; charset=utf-8",             "{\"a\":1}",  200 },
    { "DELETE", "/get/1",          "text/plain",                       "{\"a\":1}",  200 },
    { "POST",  "/ngsi-ld/v1/echo", JSON,                               "{\"a\":",    400 },
    { "POST",  "/op",              JSON,                               "{\"a\":",    400 },
    { "POST",  "/op",              JSON,                               NULL,         400 },
    { "POST",  "/admin/echo",      JSON,                               NULL,         200 },
    { "POST",  "/admin/echo",      JSON,                               "{\"a\":",    200 },    // its own business
    { "POST",  "/ngsi-ld/v1/echo", JSON,                               NULL,         411 },
    { "POST",  "/ngsi-ld/v1/text", "text/plain",                       "23.5",       200 },
    { "POST",  "/ngsi-ld/v1/text", "text/plain; charset=utf-8",        "23.5",       200 },
    { "POST",  "/ngsi-ld/v1/text", "text/html",                        "23.5",       415 },
    { "POST",  "/ngsi-ld/v1/text", JSON,                               "23.",        400 }
  };

  start();
  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    int got = ask(v[ix].verb, v[ix].path, v[ix].type, v[ix].b);

    if (got != v[ix].status)
      printf("  %s %s %s %s\n", v[ix].verb, v[ix].path, (v[ix].type != NULL)? v[ix].type : "-", (v[ix].b != NULL)? v[ix].b : "-");
    COR_CHECK_INT(got, v[ix].status);
    if ((got == 415) || (got == 411))
      COR_CHECK_INT(bodyLen, 0);
  }

  ask("POST", "/ngsi-ld/v1/text", "text/plain", "23.5");
  COR_CHECK_STR(body, "23.5");
  COR_CHECK_STR(headers, "Content-Type: text/plain\n");
  ask("POST", "/op", JSON, "{\"a\":");
  COR_CHECK(strstr(body, "request body is not valid JSON") != NULL);
  ask("POST", "/op", JSON, NULL);
  COR_CHECK(strstr(body, "no payload") != NULL);

  char deep[400];

  memset(deep, '[', 300);
  memset(&deep[150], ']', 150);
  deep[300] = 0;
  COR_CHECK_INT(ask("POST", "/op", JSON, deep), 400);
  COR_CHECK(strstr(body, "nested deeper than") != NULL);

  //
  // A receiver of notifications
  //
  corRestAcceptGeoJsonInputSet(true);
  COR_CHECK_INT(ask("POST", "/admin/echo", "application/geo+json", "{\"a\":1}"), 200);
  COR_CHECK_INT(ask("POST", "/admin/echo", "text/plain", "{\"a\":1}"), 415);
  corRestAcceptGeoJsonInputSet(false);
  corRestAcceptAnyInputSet(true);
  COR_CHECK_INT(ask("POST", "/admin/raw", "text/plain", "anything"), 200);
  COR_CHECK_STR(body, "anything");
  COR_CHECK_INT(ask("POST", "/admin/echo", "application/geo+json", "{\"a\":1}"), 200);
  COR_CHECK_STR(body, "{\"a\":1}");
  corRestAcceptAnyInputSet(false);
  end();
}



COR_TEST(bodySize)
{
  start();
  corRestSetMaxRequestSize(10);
  COR_CHECK_INT(ask("POST", "/ngsi-ld/v1/echo", JSON, "{\"a\":1}"), 200);
  COR_CHECK_INT(ask("POST", "/ngsi-ld/v1/echo", JSON, "{\"a\":123456}"), 413);
  COR_CHECK_INT(calls, 0);
  COR_CHECK(strstr(body, "request body of 12 bytes exceeds broker limit of 10 bytes") != NULL);
  COR_CHECK_INT(ask("GET", "/ngsi-ld/v1/echo", JSON, "{\"a\":123456}"), 405);
  corRestSetMaxRequestSize(0);                                                    // none
  COR_CHECK_INT(ask("POST", "/ngsi-ld/v1/echo", JSON, "{\"a\":123456}"), 200);
  end();
}



//
// URL parameters
//
static void paramHook(const char* name, const char* value) { see(name); see(value); }

COR_TEST(urlParameters)
{
  start();
  corRestSetParamHook(paramHook);
  COR_CHECK_INT(ask("GET", "/params?limit=1&off%73et=%32%20&level", NULL, NULL), 200);
  COR_CHECK_STR(seen, "limit;1;offset;2 ;level;;");
  COR_CHECK_INT(ask("GET", "/params?", NULL, NULL), 200);
  COR_CHECK_INT(ask("GET", "/params?type=T", NULL, NULL), 400);
  COR_CHECK(strstr(body, "Unknown/unsupported URL parameter: type") != NULL);
  COR_CHECK_INT(calls, 0);
  COR_CHECK_INT(ask("GET", "/params?quiet=T", NULL, NULL), 400);
  COR_CHECK_INT(ask("GET", "/params?what=T", NULL, NULL), 400);
  COR_CHECK_INT(ask("GET", "/params?=T", NULL, NULL), 400);
  COR_CHECK_INT(ask("GET", "/params?&", NULL, NULL), 400);
  COR_CHECK_INT(ask("GET", "/params/own?limit=a=b", NULL, NULL), 200);
  COR_CHECK_STR(seen, "own;limit;a=b;");
  corRestSetParamHook(NULL);
  COR_CHECK_INT(ask("GET", "/params?limit=1", NULL, NULL), 200);
  COR_CHECK_INT(ask("GET", "/get?what=T", NULL, NULL), 200);
  end();
}



//
// A query of very many parameters: memory for them, not for the square of them
//
COR_TEST(manyParameters)
{
  CorRestState state;
  int          n   = 20000;
  char*        url = (char*) malloc(3 * n + 10);
  int          o   = sprintf(url, "/get?");

  for (int ix = 0; ix < n; ix++)
    o += sprintf(&url[o], "a&");

  corRestP = &state;
  corRestStateInit(NULL, url, "GET");
  corRestUriParamsParse();
  COR_CHECK_INT(corRest.in.uriParamCount, n);
  for (int ix = 0; ix < n; ix++)
    corRestHttpHeaderAdd("X-In", "z");
  COR_CHECK_INT(corRest.in.httpHeaderCount, n);
  for (int ix = 0; ix < n; ix++)
    COR_CHECK(corRestOutHeaderAdd("X-Out", "z"));
  COR_CHECK_INT(corRest.out.headerCount, n);
  COR_CHECK((corRest.kalloc.bytesUsed > 3 * n * (int) sizeof(CorRestKeyValue)) && (corRest.kalloc.bytesUsed < 12 * n * (int) sizeof(CorRestKeyValue)));
  corRestStateRelease();
  corRestP = NULL;
  free(url);
}



COR_TEST(pretty)
{
  static const struct { const char* value; int spaces; } v[] =
  {
    { "2", 2 }, { "1", 1 }, { "16", 16 }, { "17", 16 }, { "2000000", 16 }, { "2147483647", 16 }, { "2147483648", 16 }, { "4294967298", 16 },
    { "99999999999999999999999", 16 }, { "0", 0 }, { "-1", 0 }, { "-2147483648", 0 }, { "-99999999999999999999999", 0 }, { "", 0 }, { "x", 0 }, { "3x", 3 }
  };
  char path[100];

  start();
  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    char want[100];

    snprintf(path, sizeof(path), "/get?pretty=%s", v[ix].value);
    COR_CHECK_INT(ask("GET", path, NULL, NULL), 200);
    if (v[ix].spaces == 0)
      snprintf(want, sizeof(want), "{\"a\":\"b\",\"c\":[]}");
    else
      snprintf(want, sizeof(want), "{\n%*s\"a\": \"b\",\n", v[ix].spaces, "");
    if (strncmp(body, want, strlen(want)) != 0)
    {
      printf("  pretty=%s\n", v[ix].value);
      COR_CHECK_STR(body, want);
    }
  }

  //
  // It is no parameter for the service - wherever it is, and as often as it is there
  //
  COR_CHECK_INT(ask("GET", "/params?pretty=1&limit=1&pretty=2", NULL, NULL), 200);
  COR_CHECK_INT(ask("GET", "/params?limit=1&pretty=2&offset=1", NULL, NULL), 200);

  corRestSetPrettySpaces(3);
  COR_CHECK_INT(ask("GET", "/get", NULL, NULL), 200);
  COR_CHECK(strncmp(body, "{\n   \"a\"", 8) == 0);
  COR_CHECK_INT(ask("GET", "/get?pretty=0", NULL, NULL), 200);
  COR_CHECK_STR(body, "{\"a\":\"b\",\"c\":[]}");
  corRestSetPrettySpaces(0);
  end();
}

#if defined(__linux__)    // mocks
static int sizeAnswer;
static int hugeSize(CorJson* cjP, CorNode* nodeP) { return sizeAnswer; }
static int hugeFastSize(CorNode* nodeP)           { return sizeAnswer; }

COR_TEST(tooBigToRender)
{
  static const int sizeV[] = { INT_MAX, INT_MAX - 1, -1, INT_MIN };

  start();
  corJsonRenderSizeMock     = hugeSize;
  corJsonFastRenderSizeMock = hugeFastSize;
  for (int ix = 0; ix < 8; ix++)
  {
    if (ix % 4 == 1)
      continue;                                                                   // 2 GB, if there is that much
    sizeAnswer = sizeV[ix % 4];
    COR_CHECK_INT(ask("GET", (ix < 4)? "/get" : "/get?pretty=2", NULL, NULL), 500);
    COR_CHECK_INT(bodyLen, 0);
  }
  corJsonRenderSizeMock     = NULL;
  corJsonFastRenderSizeMock = NULL;
  end();
}
#endif  // mocks



// ----------------------------------------------------------------------------------------------------------------------------
//
// The hooks
//
static bool refuseAdmission;
static bool admit(void)
{
  see("admit");
  if (refuseAdmission)
    corRestProblem(401, "urn:t", "Who", "are you");
  return !refuseAdmission;
}
static bool preRefuse;
static void preDispatch(void)  { see("dispatch"); }
static void preParse(void)     { see("preParse"); }
static void parse(void)        { see("parse"); }
static bool preService(void)   { see("preService"); return !preRefuse; }
static void render(void)       { see("render"); }
static void after(void)        { see("after"); }
static int  datas;
static void* dataAlloc(void)   { ++datas; return malloc(1); }
static void dataFree(void* p)  { --datas; free(p); }

COR_TEST(hooks)
{
  CorRestKeyValue preflight[] = { { "Origin", "https://a.example" }, { "Access-Control-Request-Method", "GET" } };

  start();
  COR_CHECK(corRestPreDispatchHookGet() != NULL);
  COR_CHECK(corRestPayloadRenderHookGet() != NULL);
  corRestSetPreDispatchHook(preDispatch);
  corRestSetAdmitHook(admit);
  corRestSetPrePayloadParseHook(preParse);
  corRestSetPayloadParseHook(parse);
  corRestSetPreServiceHook(preService);
  corRestSetPayloadRenderHook(render);
  corRestSetPostResponseHook(after);
  corRestSetUserDataHooks(dataAlloc, dataFree);
  COR_CHECK(corRestPreDispatchHookGet() == preDispatch);
  COR_CHECK(corRestPayloadRenderHookGet() == render);

  COR_CHECK_INT(ask("POST", "/op", JSON, "{\"a\":1}"), 200);
  COR_CHECK_STR(seen, "dispatch;admit;preParse;parse;preService;check;render;after;");
  COR_CHECK_INT(ask("POST", "/op", JSON, "{\"bad\":1}"), 400);
  COR_CHECK_INT(calls, 0);
  COR_CHECK_INT(datas, 0);

  refuseAdmission = true;
  COR_CHECK_INT(ask("POST", "/op", JSON, "{\"a\":1}"), 401);
  COR_CHECK_STR(seen, "dispatch;admit;after;");
  COR_CHECK_INT(ask("GET", "/nothing", NULL, NULL), 401);

  CorRestCorsConfig cors = { "*", NULL, NULL, 0 };

  COR_CHECK_INT(askWith("OPTIONS", "/get", NULL, NULL, preflight, 2), 401);
  corRestCorsConfig(&cors);
  COR_CHECK_INT(askWith("OPTIONS", "/get", NULL, NULL, preflight, 2), 204);       // a preflight: a browser sends no credentials with it
  COR_CHECK_INT(askWith("OPTIONS", "/get", NULL, NULL, preflight, 1), 401);
  COR_CHECK_INT(askWith("OPTIONS", "/get", NULL, NULL, &preflight[1], 1), 401);
  COR_CHECK_INT(askWith("GET", "/get", NULL, NULL, preflight, 2), 401);
  refuseAdmission = false;

  preRefuse = true;
  COR_CHECK_INT(ask("GET", "/get", NULL, NULL), 200);
  COR_CHECK_INT(calls, 0);
  preRefuse = false;

  corRestSetPreDispatchHook(NULL);
  corRestSetAdmitHook(NULL);
  corRestSetPrePayloadParseHook(NULL);
  corRestSetPayloadParseHook(NULL);
  corRestSetPreServiceHook(NULL);
  corRestSetPayloadRenderHook(NULL);
  corRestSetPostResponseHook(NULL);
  COR_CHECK_INT(ask("POST", "/op", JSON, "{\"a\":1}"), 200);
  COR_CHECK_STR(seen, "check;");
  end();
}



//
// A body that comes as a tree (cor://): the hooks, as for one that is parsed
//
static int  keysLeft;
static bool keyF(CorJson* cjP, CorNode* containerP, CorNode* nodeP, int depth)
{
  char what[50];

  snprintf(what, sizeof(what), "%s%d", nodeP->name, depth);
  see(what);
  return (keysLeft-- > 0);
}
static void preParseKeys(void) { corRest.corJsonP->keyF = keyF; }

COR_TEST(treeBody)
{
  start();
  corRestSetPrePayloadParseHook(preParseKeys);
  corRestSetPayloadParseHook(parse);

  for (int ix = 0; ix < 6; ix++)
  {
    CorRestState state;

    corRestP = &state;
    corRestStateInit(NULL, (ix == 4)? "/get/1" : "/op", (ix == 4)? "DELETE" : "POST");

    CorNode* treeP = corTreeObject(corRest.kallocP, NULL);
    CorNode* arrP  = corTreeArray(corRest.kallocP, "b");
    CorNode* inP   = corTreeObject(corRest.kallocP, NULL);

    corTreeChildAdd(treeP, corTreeInteger(corRest.kallocP, "a", 1));
    corTreeChildAdd(treeP, arrP);
    corTreeChildAdd(arrP, corTreeInteger(corRest.kallocP, NULL, 1));
    corTreeChildAdd(arrP, inP);
    corTreeChildAdd(inP, corTreeInteger(corRest.kallocP, "c", 1));

    corRest.in.requestTree = (ix == 3)? corTreeString(corRest.kallocP, NULL, "s") : treeP;
    corRest.out.noRender   = (ix != 5);
    if (ix == 2)
      corRestHttpHeaderAdd("Content-Type", "text/plain");
    keysLeft = (ix == 1)? 2 : 100;
    seen[0]  = 0;
    corRestProcessRequest();
    if (ix == 0)
    {
      COR_CHECK_STR(seen, "a1;b1;c3;parse;check;");
      COR_CHECK_INT(corRest.out.httpStatusCode, 200);
      COR_CHECK(corRest.out.payload == NULL);
      COR_CHECK(corRest.out.responseTree == treeP);
    }
    else if (ix == 1)
    {
      COR_CHECK_STR(seen, "a1;b1;c3;");
      COR_CHECK_INT(corRest.out.httpStatusCode, 400);
    }
    else if (ix == 2)
      COR_CHECK_INT(corRest.out.httpStatusCode, 415);
    else if (ix == 5)
      COR_CHECK_STR(corRest.out.payload, "{\"a\":1,\"b\":[1,{\"c\":1}]}");
    corRestStateRelease();
  }
  corRestP = NULL;
  corRestSetPrePayloadParseHook(NULL);
  corRestSetPayloadParseHook(NULL);
  end();
}



COR_TEST(problems)
{
  start();
  COR_CHECK_INT(ask("GET", "/problem", NULL, NULL), 403);
  COR_CHECK_STR(body, "{\"type\":\"urn:t\",\"title\":\"T\",\"status\":403,\"detail\":\"detail 7\",\"registrationId\":\"urn:r\",\"n\":2}");
  COR_CHECK_STR(headers, "Content-Type: application/json\nX-Kept: 1\n");
  COR_CHECK_INT(ask("GET", "/problem/own", NULL, NULL), 403);
  COR_CHECK_STR(body, "{\"error\":\"T\"}");
  COR_CHECK_INT(ask("GET", "/problem/own?limit=1", NULL, NULL), 400);             // before the routine: its format too
  COR_CHECK_STR(body, "{\"error\":\"Invalid Request\"}");
  COR_CHECK_INT(ask("GET", "/problem/nostatus", NULL, NULL), 500);
  COR_CHECK_INT(ask("GET", "/late", NULL, NULL), 503);
  COR_CHECK_STR(body, "{\"type\":\"urn:late\",\"title\":\"Late\",\"status\":503,\"detail\":\"first\"}");
  COR_CHECK_STR(headers, "Content-Type: application/json\n");                     // no Location
  end();
}



COR_TEST(responseHeaders)
{
  CorRestKeyValue   prefer[] = { { "Prefer", "return=minimal" }, { "prefer", "ngsi-ld=1.8" } };
  CorRestCorsConfig cors     = { "*", NULL, NULL, 0 };

  start();
  COR_CHECK_INT(ask("GET", "/created", NULL, NULL), 201);
  COR_CHECK_STR(headers, "Content-Type: application/json\n");
  askWith("GET", "/get", NULL, NULL, prefer, 2);
  COR_CHECK_STR(headers, "Content-Type: application/json\nPreference-Applied: ngsi-ld=1.9\n");
  askWith("GET", "/get", NULL, NULL, prefer, 1);
  COR_CHECK_STR(headers, "Content-Type: application/json\n");

  corRestCorsConfig(&cors);
  ask("GET", "/get", NULL, NULL);
  COR_CHECK_STR(headers, "Content-Type: application/json\nAccess-Control-Allow-Origin: *\n");
  ask("OPTIONS", "/get", NULL, NULL);
  COR_CHECK_STR(headers, "Allow: GET, HEAD, OPTIONS\nAccess-Control-Allow-Origin: *\nAccess-Control-Allow-Methods: GET, HEAD, OPTIONS\n"
                         "Access-Control-Allow-Headers: Content-Type, Accept, Link\n");
  cors.allowHeaders  = "X-A";
  cors.exposeHeaders = "X-B";
  cors.maxAge        = 60;
  corRestCorsConfig(&cors);
  ask("OPTIONS", "/get", NULL, NULL);
  COR_CHECK_STR(headers, "Allow: GET, HEAD, OPTIONS\nAccess-Control-Allow-Origin: *\nAccess-Control-Allow-Methods: GET, HEAD, OPTIONS\n"
                         "Access-Control-Allow-Headers: X-A\nAccess-Control-Max-Age: 60\nAccess-Control-Expose-Headers: X-B\n");
  corRestCorsConfig(NULL);
  ask("GET", "/get", NULL, NULL);
  COR_CHECK_STR(headers, "Content-Type: application/json\n");

  //
  // Never more than there is room for
  //
  CorRestState    state;
  CorRestKeyValue hv[3];

  corRestP = &state;
  corRestStateInit(NULL, "/", "GET");
  COR_CHECK(corRestOutHeaderAdd("X-No", NULL) == false);
  COR_CHECK(corRestOutHeaderAdd(NULL, "x") == false);
  COR_CHECK_INT(corRest.out.headerCount, 0);
  tenHeaders();
  COR_CHECK_INT(corRestResponseHeaderVBuild(hv, 3), 3);
  corRestStateRelease();
  corRestP = NULL;
  end();
}



//
// corRestBodyPolicyCheck is given what an HTTP client sent as Content-Length
//
COR_TEST(contentLength)
{
  static const struct { const char* verb; const char* url; const char* length; int status; } v[] =
  {
    { "POST", "/ngsi-ld/v1/x", "10", 200 }, { "POST", "/ngsi-ld/v1/x", "11", 413 }, { "PUT", "/ngsi-ld/v1/x", NULL, 411 }, { "PATCH", "/ngsi-ld/v1/x", NULL, 411 },
    { "GET", "/ngsi-ld/v1/x", NULL, 200 }, { "POST", "/admin", NULL, 200 }, { "POST", NULL, NULL, 200 }, { "POST", "/ngsi-ld/v1/x", "99999999999999999999999999", 413 }
  };

  corRestSetMaxRequestSize(10);
  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    CorRestState state;

    corRestP = &state;
    corRestStateInit(NULL, "/", v[ix].verb);
    corRestBodyPolicyCheck(v[ix].url, v[ix].length);
    COR_CHECK_INT(corRest.out.httpStatusCode, v[ix].status);
    COR_CHECK_INT(corRest.in.contentLengthMissing, v[ix].status == 411);
    corRestStateRelease();
  }
  corRestP = NULL;
}



// ----------------------------------------------------------------------------------------------------------------------------
//
// In process
//
static CorAlloc         ka;
static char             kaBuf[1000];
static char*            rBody;
static int              rLen;
static CorRestKeyValue* rHeaderV;
static int              rHeaders;

static int inProcess(CorRestVerb verb, const char* path, const char* b)
{
  CorRestKeyValue hV[] = { { "Content-Type", JSON } };

  return corRestProcessInProcess(verb, path, hV, 1, b, (b != NULL)? strlen(b) : 0, &ka, &rBody, &rLen, &rHeaderV, &rHeaders);
}

static int  deepest;
static bool againS(void)
{
  int s = inProcess(CorVerbGet, "/again", NULL);

  if (s == -1)
    deepest = corRest.selfForwardDepth;
  corRest.out.httpStatusCode = 204;
  return true;
}

static bool outerS(void)
{
  uint64_t t = corRest.requestStartTime;

  COR_CHECK_INT(inProcess(CorVerbPost, "/admin/echo?limit=1", "{\"a\":[1]}"), 200);
  COR_CHECK_STR(rBody, "{\"a\":[1]}");
  COR_CHECK_INT(rLen, 9);
  COR_CHECK_INT(rHeaders, 0);
  COR_CHECK(corRest.requestStartTime == t);
  COR_CHECK_STR(corRest.in.urlPath, "/outer");
  return getS();
}

COR_TEST(selfForward)
{
  static CorRestServiceSimplified more[] =
  {
    S(CorVerbGet,  "/again",      againS, ALL, 0, NULL, { 0 }, NULL, NULL, 0),
    S(CorVerbGet,  "/outer",      outerS, ALL, 0, NULL, { 0 }, NULL, NULL, 0),
    S(CorVerbGet,  "/problem",    problemS, ALL, 0, NULL, { 0 }, NULL, NULL, 0),
    S(CorVerbPost, "/admin/echo", echoS,  ALL, 0, NULL, { 0 }, NULL, NULL, 0)
  };

  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 4096, NULL, "test");
  COR_CHECK_INT(corRestPrepare(more, 4, 1), 0);
  corRestSetUserDataHooks(dataAlloc, dataFree);
  corRestSetPostResponseHook(after);
  COR_CHECK_INT(ask("GET", "/outer", NULL, NULL), 200);
  COR_CHECK_STR(seen, "after;after;");
  COR_CHECK_INT(ask("GET", "/again", NULL, NULL), 204);
  COR_CHECK_INT(deepest, 8);

  //
  // Not inside a request: one all the same
  //
  corRestP = NULL;
  COR_CHECK_INT(inProcess(CorVerbGet, "/problem", NULL), 403);
  COR_CHECK_INT(rHeaders, 1);
  COR_CHECK_STR(rHeaderV[0].key, "X-Kept");
  COR_CHECK(corRestP == NULL);
  COR_CHECK_INT(inProcess(CorVerbGet, "/again", "x"), 204);
  COR_CHECK(rBody == NULL);
  COR_CHECK_INT(corRestProcessInProcess(CorVerbGet, "/problem", NULL, 0, NULL, 0, &ka, NULL, NULL, NULL, NULL), 403);
  COR_CHECK_INT(datas, 0);
  corRestSetPostResponseHook(NULL);
  corAllocBufferReset(&ka, false);
  end();
}



#if defined(__linux__)    // mocks
//
// Out of memory: the request is refused - it is not run without its body, or without a parameter
//
static __thread int  allowed   = -1;               // -1: all
static __thread int  refused;
static bool  may(void)                                                                      { if (allowed == -1) return true; if (allowed > 0) { --allowed; return true; } ++refused; return false; }
static void* mallocSome(size_t size)                                                        { return may()? __real_malloc(size) : NULL; }
static char* strdupSome(const char* s)                                                      { return may()? __real_strdup(s) : NULL; }
static void* callocSome(size_t n, size_t size)                                              { return may()? __real_calloc(n, size) : NULL; }
static char* corAllocSome(CorAlloc* kaP, unsigned long long size)                           { return may()? __real_corAlloc(kaP, size) : NULL; }
static char* corAllocNoZeroSome(CorAlloc* kaP, unsigned long long size)                     { return may()? __real_corAllocNoZero(kaP, size) : NULL; }

static void allocsFail(bool on)
{
  mallocMock         = on? mallocSome : NULL;
  callocMock         = on? callocSome : NULL;
  strdupMock         = on? strdupSome : NULL;
  corAllocMock       = on? corAllocSome : NULL;
  corAllocNoZeroMock = on? corAllocNoZeroSome : NULL;
}

static bool wholeS(void)                                                                    // it has all that was sent, or it is not called
{
  ++calls;
  COR_CHECK(corRest.in.requestTree != NULL);
  COR_CHECK_INT(corRest.in.uriParamCount, 14);
  COR_CHECK_INT(corRest.in.httpHeaderCount, 13);
  corRest.out.payload     = "ok";
  corRest.out.payloadSize = 2;
  return true;
}

COR_TEST(outOfMemory)
{
  static CorRestServiceSimplified whole[] = { S(CorVerbPost, "/whole", wholeS, ALL, 1, NULL, { 0 }, NULL, NULL, 0) };
  static const char*              paths[] = { "/whole?a=1&b&c&d&e&f&g&h&i&j&k&l&m&n", "/nothing", "/who" };
  CorRestKeyValue                 hV[12];

  for (int ix = 0; ix < 12; ix++)
    hV[ix] = (CorRestKeyValue) { "X-In", "z" };
  COR_CHECK_INT(corRestPrepare(whole, 1, 1), 0);

  for (int px = 0; px < 2; px++)
  {
    int n;

    for (n = 0; n < 200; n++)
    {
      refused = 0;
      allowed = n;
      allocsFail(true);

      CorRestKeyValue v[13];

      memcpy(&v[1], hV, sizeof(hV));
      v[0]    = (CorRestKeyValue) { "Content-Type", JSON };
      calls   = 0;
      answers = 0;
      corRestRunJson((px == 0)? "POST" : "GET", paths[px], v, 13, (px == 0)? "{\"a\":1}" : NULL, (px == 0)? 7 : 0, respond, NULL);
      allowed = -1;
      allocsFail(false);
      COR_CHECK_INT(answers, 1);
      if (refused == 0)
        break;
      if (px == 0)
        COR_CHECK((status >= 500) || (status == 400) || (calls == 1));
      COR_CHECK((status != 200) || (calls == 1));
    }
    COR_CHECK((n > 4) && (n < 200));
    COR_CHECK_INT(status, (px == 0)? 200 : 404);
  }

  //
  // In process
  //
  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 4096, NULL, "test");
  for (int n = 0; n < 200; n++)
  {
    refused = 0;
    calls   = 0;
    allowed = n;
    allocsFail(true);

    CorRestKeyValue v[13];

    memcpy(&v[1], hV, sizeof(hV));
    v[0] = (CorRestKeyValue) { "Content-Type", JSON };

    int r = corRestProcessInProcess(CorVerbPost, paths[0], v, 13, "{\"a\":1}", 7, &ka, &rBody, &rLen, &rHeaderV, &rHeaders);

    allowed = -1;
    allocsFail(false);
    if (refused == 0)
      break;
    COR_CHECK((r == -1) || (r >= 400) || (calls == 1));
  }
  corAllocBufferReset(&ka, false);
  end();
}
#endif  // mocks



// ----------------------------------------------------------------------------------------------------------------------------
//
// The worker pool
//
static volatile int handled;
static void         resumed(CorRestState* stateP)  { __atomic_add_fetch(&handled, 1, __ATOMIC_RELAXED); }
static void         finished(CorRestState* stateP) { __atomic_add_fetch(&handled, 100, __ATOMIC_RELAXED); }
static bool         inlineYes(void)                { return corRest.routeP != NULL; }

COR_TEST(workers)
{
  CorRestState* stateV = (CorRestState*) calloc(20, sizeof(CorRestState));
  uint64_t      in;
  uint64_t      off;

  corRestP = &stateV[0];
  corRestStateInit(NULL, "/get", "GET");
  COR_CHECK(corRestAsyncPoolUp() == false);
  COR_CHECK(corRestAsyncDispatch() == false);                                     // no pool: here
  COR_CHECK(corRestAsyncFinish(&stateV[0]) == false);
  corRestDispatchCounts(&in, &off);
  COR_CHECK_INT(in + off, 0);
  corRestStateRelease();

  start();
  corRestWorkerPoolStop();
  corRestWorkerPoolStop();
  corRestWorkerShardsSet(0);
  corRestWorkerShardsSet(1000);
  COR_CHECK_INT(corRestWorkerPoolStart(3), 0);                                    // no more shards than workers

  for (int ix = 0; ix < 20; ix++)
  {
    corRestP = &stateV[ix];
    corRestStateInit(NULL, (ix % 2 == 0)? "/get" : "/nothing", "GET");
    corRestSetInlineHook((ix < 10)? NULL : inlineYes);
    COR_CHECK_INT(corRestAsyncDispatch(), (ix < 10) || (ix % 2 == 1));
    stateV[ix].shard   = ix - 2;
    stateV[ix].resumeF = resumed;
    stateV[ix].finishF = finished;
    corRestP = NULL;
    corRestAsyncEnqueue(&stateV[ix]);
  }
  corRestWorkerPoolStop();                                                        // they are run first
  COR_CHECK_INT(handled, 20);
  corRestDispatchCounts(&in, &off);
  COR_CHECK_INT(in, 5);
  COR_CHECK_INT(off, 15);

  COR_CHECK_INT(corRestWorkerPoolStart(0), 0);
  handled = 0;
  for (int ix = 0; ix < 20; ix++)
  {
    COR_CHECK(stateV[ix].asyncProcessed);
    COR_CHECK_INT(stateV[ix].out.httpStatusCode, (ix % 2 == 0)? 200 : 404);       // the route found once, for the hook
    COR_CHECK(corRestAsyncFinish(&stateV[ix]));
  }
  corRestWorkerPoolStop();
  COR_CHECK_INT(handled, 2000);
  for (int ix = 0; ix < 20; ix++)
  {
    corRestP = &stateV[ix];
    corRestStateRelease();
  }
  corRestP = NULL;
  corRestSetInlineHook(NULL);
  free(stateV);
  end();
}



#if defined(__linux__)    // mocks
static int threadsLeft;
static int threadSome(pthread_t* t, const pthread_attr_t* aP, void* (*fn)(void*), void* arg) { return (threadsLeft-- > 0)? __real_pthread_create(t, aP, fn, arg) : EAGAIN; }

COR_TEST(startFails)
{
  for (int n = 0; n < 50; n++)
  {
    allowed = n;
    refused = 0;
    allocsFail(true);
    int r = corRestPrepare(serviceV, sizeof(serviceV) / sizeof(serviceV[0]), 2);
    allowed = -1;
    allocsFail(false);
    if (refused == 0)
    {
      COR_CHECK_INT(r, 0);
      break;
    }
    COR_CHECK_INT(r, -1);
    COR_CHECK(corRestAsyncPoolUp() == false);
  }

  corRestStop();
  for (int ix = 0; ix < 2; ix++)                                                  // the first worker's, the second's
  {
    threadsLeft        = ix;
    pthread_createMock = threadSome;
    COR_CHECK_INT(corRestPrepare(serviceV, sizeof(serviceV) / sizeof(serviceV[0]), 2), -1);
    pthread_createMock = NULL;
    COR_CHECK(corRestAsyncPoolUp() == false);
  }

  corRestStop();
  allowed = 0;
  allocsFail(true);
  COR_CHECK_INT(corRestInit(serviceV, 2, 0, 1), -1);
  COR_CHECK_INT(corRestListen("127.0.0.1", 0, serviceV, 2), -1);
  allowed = -1;
  allocsFail(false);

  start();                                                                        // all of it again
  COR_CHECK_INT(ask("GET", "/get", NULL, NULL), 200);
  end();
}
#endif  // mocks



static void serviceInit(CorRestService* serviceP) { ++calls; }

COR_TEST(serviceInitHook)
{
  corRestSetServiceInitHook(serviceInit);
  COR_CHECK_INT(corRestPrepare(serviceV, 2, 1), 0);
  COR_CHECK_INT(calls, 6);                                                        // GET, HEAD and OPTIONS of two
  corRestSetServiceInitHook(NULL);
  end();
}



//
// A response over time is for an HTTP connection only (corRestStream.h)
//
static void streamOpen(CorRestStream* streamP, void* ctx) { }
static bool streamS(void)
{
  COR_CHECK(corRestStreamPossible() == false);
  COR_CHECK(corRestStreamResponse(streamOpen, NULL) == false);
  return getS();
}

COR_TEST(noStream)
{
  static CorRestServiceSimplified stream[] = { S(CorVerbGet, "/stream", streamS, ALL, 0, NULL, { 0 }, NULL, NULL, 0) };

  COR_CHECK_INT(corRestPrepare(stream, 1, 1), 0);
  COR_CHECK_INT(ask("GET", "/stream", NULL, NULL), 200);
  end();
}
