//
// FILE            corRestUrlValueEncodeTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include <stdio.h>                                // snprintf
#include <stdlib.h>                               // malloc, free
#include <string.h>                               // strcmp, strdup

#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*
#include "corAlloc/CorAlloc.h"                    // CorAlloc
#include "corAlloc/corAllocBufferInit.h"          // corAllocBufferInit
#include "corAlloc/corAllocBufferReset.h"         // corAllocBufferReset
#include "corRest/corRestUrlValueEncode.h"

#include "mocks.h"                                // corAllocMock



static CorAlloc ka;
static char     kaBuf[2048];

static void allocStart(void)
{
  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 16 * 1024, NULL, "test");
}



COR_TEST(encode)
{
  allocStart();

  const char* plain = "q=temp>20;name==\"x\"|(a,b)/~*'$@!";

  COR_CHECK_STR(corRestUrlValueEncode(NULL, &ka), "");
  COR_CHECK_STR(corRestUrlValueEncode("", &ka), "");
  COR_CHECK(corRestUrlValueEncode(plain, &ka) == plain);                          // nothing to encode: no copy
  COR_CHECK_STR(corRestUrlValueEncode("a b%c&d#e+f?g", &ka), "a%20b%25c%26d%23e%2Bf%3Fg");
  COR_CHECK_STR(corRestUrlValueEncode("\x01\x1f\x7f\xc3\xb1", &ka), "%01%1F%7F%C3%B1");
}



//
// Every byte: out and back, and nothing on the wire that is not allowed there
//
COR_TEST(roundTrip)
{
  allocStart();

  for (int c = 1; c < 256; c++)
  {
    char        in[4] = { 'x', (char) c, 'y', 0 };
    const char* enc   = corRestUrlValueEncode(in, &ka);

    for (const char* p = enc; *p != 0; p++)
      COR_CHECK((*p > 0x20) && (*p < 0x7f) && (strchr("&#+?", *p) == NULL));

    char* back = strdup(enc);

    corRestUrlValueDecode(back);
    COR_CHECK_STR(back, in);
    free(back);
  }

  corAllocBufferReset(&ka, false);
}



COR_TEST(decode)
{
  static const char* v[][2] =
  {
    { "",              ""          },
    { "abc",           "abc"       },
    { "%41%6a%6A",     "Ajj"       },
    { "%",             "%"         },
    { "%4",            "%4"        },
    { "%4g",           "%4g"       },
    { "%g4",           "%g4"       },
    { "%%41",          "%A"        },
    { "%2541",         "%41"       },                                             // once, not twice
    { "a+b",           "a+b"       },
    { "%00abc",        ""          },                                             // a NUL ends the string
    { "x%",            "x%"        },
    { "%2F%2f",        "//"        }
  };

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    char* s = strdup(v[ix][0]);                                                   // the exact size: a read past the end is seen

    corRestUrlValueDecode(s);
    COR_CHECK_STR(s, v[ix][1]);
    free(s);
  }

  corRestUrlValueDecode(NULL);
}



#if defined(__linux__)    // mocks
static char* noAlloc(CorAlloc* kaP, unsigned long long size) { return NULL; }

COR_TEST(encodeOutOfMemory)
{
  allocStart();
  corAllocMock = noAlloc;
  COR_CHECK_STR(corRestUrlValueEncode("a b", &ka), "a b");
}
#endif  // mocks
