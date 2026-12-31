//
// FILE            corRestStateInitTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// The state of a request: its set-up and release, its headers in and out, a problem set in it, the hooks' setters
//
#include <stdio.h>                                // snprintf
#include <string.h>                               // memset, strlen

#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*
#include "corRest/corRest.h"                      // corRest, corRestP
#include "corRest/corRestBackend.h"               // corRestHttpHeaderAdd
#include "corRest/corRestHooks.h"
#include "corRest/corRestInHeader.h"
#include "corRest/corRestOutHeader.h"
#include "corRest/corRestProblem.h"
#include "corRest/corRestStateInit.h"

#include "mocks.h"                                // corAllocMock, strdupMock



COR_TEST(fallback)
{
  COR_CHECK(corRestP == NULL);
  corRest.shard = 7;
  COR_CHECK(corRestP == &corRestFallback);
  COR_CHECK_INT(corRestFallback.shard, 7);
}



COR_TEST(stateInit)
{
  int connection;

  corRestStateInit(&connection, "/a/b/?x=1&y=2", "PATCH");

  COR_CHECK(corRest.connection == &connection);
  COR_CHECK(corRest.kallocP == &corRest.kalloc);
  COR_CHECK(corRest.corJsonP == &corRest.corJson);
  COR_CHECK_INT(corRest.in.verb, CorVerbPatch);
  COR_CHECK_STR(corRest.in.verbString, "PATCH");
  COR_CHECK_STR(corRest.in.urlPath, "/a/b");
  COR_CHECK_INT(corRest.in.urlPathLen, 4);
  COR_CHECK_STR(corRest.in.urlParams, "x=1&y=2");
  COR_CHECK_INT(corRest.out.httpStatusCode, 200);
  COR_CHECK_STR(corRest.out.contentType, "application/json");
  COR_CHECK_INT(corRest.in.uriParamCount, 0);
  COR_CHECK_INT(corRest.in.httpHeaderCount, 0);
  COR_CHECK_INT(corRest.out.headerCount, 0);

  corRestStateRelease();
  COR_CHECK(corRest.in.urlPath == NULL);
  corRestStateRelease();                                                          // nothing left to release
}



COR_TEST(pathNormalized)
{
  static const char* v[][2] = { { "/", "/" }, { "", "" }, { "/a", "/a" }, { "/a/", "/a" }, { "/a//", "/a/" }, { "a", "a" } };

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    corRestStateInit(NULL, v[ix][0], "GET");
    COR_CHECK_STR(corRest.in.urlPath, v[ix][1]);
    COR_CHECK_INT(corRest.in.urlPathLen, strlen(v[ix][1]));
    COR_CHECK(corRest.in.urlParams == NULL);
    corRestStateRelease();
  }

  corRestUrlPathNormalize();                                                      // no path
  COR_CHECK(corRest.in.urlPath == NULL);
}



#if defined(__linux__)    // mocks
static char* noStrdup(const char* s) { return NULL; }

COR_TEST(stateInitOutOfMemory)
{
  strdupMock = noStrdup;
  corRestStateInit(NULL, "/a/b?x=1", "GET");
  strdupMock = NULL;

  COR_CHECK(corRest.in.urlPath   == NULL);
  COR_CHECK(corRest.in.urlParams == NULL);
  COR_CHECK_INT(corRest.out.httpStatusCode, 200);
  corRestStateRelease();
}
#endif  // mocks


//
// More headers than the inline vector has: in order, and all of them
//
COR_TEST(headersOut)
{
  static char nameV[100][8];

  corRestStateInit(NULL, "/", "GET");

  for (int ix = 0; ix < 100; ix++)
  {
    snprintf(nameV[ix], sizeof(nameV[ix]), "h%d", ix);
    COR_CHECK(corRestOutHeaderAdd(nameV[ix], &nameV[ix][1]));
  }

  COR_CHECK_INT(corRest.out.headerCount, 100);
  for (int ix = 0; ix < 100; ix++)
  {
    COR_CHECK_STR(corRest.out.headerV[ix].key,   nameV[ix]);
    COR_CHECK_STR(corRest.out.headerV[ix].value, &nameV[ix][1]);
  }

  corRestStateRelease();
}



COR_TEST(headersIn)
{
  static char nameV[100][8];

  corRestStateInit(NULL, "/", "GET");
  COR_CHECK(corRestInHeader("Accept") == NULL);

  for (int ix = 0; ix < 100; ix++)
  {
    snprintf(nameV[ix], sizeof(nameV[ix]), "h%d", ix);
    corRestHttpHeaderAdd(nameV[ix], &nameV[ix][1]);
  }
  corRestHttpHeaderAdd("content-type", "application/ld+json");
  corRestHttpHeaderAdd("ACCEPT", "text/plain");

  COR_CHECK_INT(corRest.in.httpHeaderCount, 102);
  COR_CHECK_STR(corRestInHeader("H0"), "0");
  COR_CHECK_STR(corRestInHeader("h99"), "99");
  COR_CHECK(corRestInHeader("h100") == NULL);
  COR_CHECK_STR(corRest.in.contentType, "application/ld+json");
  COR_CHECK_INT(corRest.in.contentMime, CorMimeLdJson);
  COR_CHECK_STR(corRest.in.accept, "text/plain");

  corRestStateRelease();
}



#if defined(__linux__)    // mocks
static char* noAlloc(CorAlloc* kaP, unsigned long long size) { return NULL; }

COR_TEST(headersOutOfMemory)
{
  corRestStateInit(NULL, "/", "GET");
  corAllocMock = noAlloc;

  for (int ix = 0; ix < COR_REST_INITIAL_KV_SLOTS; ix++)
  {
    COR_CHECK(corRestOutHeaderAdd("k", "v"));
    corRestHttpHeaderAdd("k", "v");
    corRestUriParamAdd("k", "v");
  }

  COR_CHECK(corRestOutHeaderAdd("k", "v") == false);
  corRestHttpHeaderAdd("k", "v");
  corRestUriParamAdd("k", "v");

  COR_CHECK_INT(corRest.out.headerCount,    COR_REST_INITIAL_KV_SLOTS);
  COR_CHECK_INT(corRest.in.httpHeaderCount, COR_REST_INITIAL_KV_SLOTS);
  COR_CHECK_INT(corRest.in.uriParamCount,   COR_REST_INITIAL_KV_SLOTS);
  corRestStateRelease();
}
#endif  // mocks


COR_TEST(problem)
{
  char longText[2000];

  memset(longText, 'x', sizeof(longText));
  longText[sizeof(longText) - 1] = 0;

  corRestStateInit(NULL, "/", "GET");
  corRestProblem(404, COR_REST_ERROR_NOT_FOUND, "No such room", "room %d of %s", 12, "building 7");
  COR_CHECK_INT(corRest.out.httpStatusCode, 404);
  COR_CHECK_STR(corRest.out.problemType,  COR_REST_ERROR_NOT_FOUND);
  COR_CHECK_STR(corRest.out.problemTitle, "No such room");
  COR_CHECK_STR(corRest.out.problemDetail, "room 12 of building 7");

  corRestProblem(400, COR_REST_ERROR_BAD_REQUEST, "Too long", "%s", longText);
  COR_CHECK_INT(strlen(corRest.out.problemDetail), sizeof(corRest.out.problemDetail) - 1);
  corRestStateRelease();
}



//
// The first late problem is the one answered
//
COR_TEST(problemLate)
{
  corRestStateInit(NULL, "/", "GET");
  corRestProblemLate(404, COR_REST_ERROR_NOT_FOUND, "First", "the %s", "first");
  corRestProblemLate(500, COR_REST_ERROR_INTERNAL, "Second", "the %s", "second");

  COR_CHECK_INT(corRest.out.httpStatusCode, 200);                                 // not touched before the routine has answered
  COR_CHECK_INT(corRest.out.lateStatus, 404);
  COR_CHECK_STR(corRest.out.lateType,   COR_REST_ERROR_NOT_FOUND);
  COR_CHECK_STR(corRest.out.lateTitle,  "First");
  COR_CHECK_STR(corRest.out.lateDetail, "the first");
  corRestStateRelease();
}



static int  hookCalls;
static void hook(void)     { ++hookCalls; }
static bool hookYes(void)  { ++hookCalls; return true; }

COR_TEST(hooks)
{
  corRestPreDispatchHookGet()();                                                  // none set: does nothing, never NULL
  corRestPayloadRenderHookGet()();
  corRestSetPreDispatchHook(hook);
  corRestSetPayloadRenderHook(hook);
  COR_CHECK(corRestPreDispatchHookGet() == hook);
  COR_CHECK(corRestPayloadRenderHookGet() == hook);
  corRestSetPreDispatchHook(NULL);
  corRestSetPayloadRenderHook(NULL);
  corRestPreDispatchHookGet()();
  corRestPayloadRenderHookGet()();
  COR_CHECK_INT(hookCalls, 0);

  COR_CHECK(corRestCoroutineAllowed() == false);
  COR_CHECK(corRestFinishCoroutineAllowed() == false);
  corRestSetCoroutineHook(hookYes);
  corRestSetFinishCoroutineHook(hookYes);
  COR_CHECK(corRestCoroutineAllowed());
  COR_CHECK(corRestFinishCoroutineAllowed());
  COR_CHECK_INT(hookCalls, 2);
}
