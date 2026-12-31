//
// FILE            corRestParamRegistryTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include <stdio.h>                                // snprintf

#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*
#include "corRest/CorRestService.h"               // CorRestParam
#include "corRest/corRestParamRegistry.h"

#include "mocks.h"                                // callocMock



static const CorRestParam ngsildV[] = { { "type", 1 }, { "limit", 2 }, { "count", 2 }, { "last", 1ULL << 63 }, { NULL, 0 } };
static const CorRestParam otherV[]  = { { "loglevel", 1 }, { NULL, 0 } };

static uint64_t bitOf(const char* name, bool ext)
{
  bool     isExt = !ext;
  uint64_t bit   = corRestParamLookup(name, &isExt);

  COR_CHECK_INT(isExt, ext);
  return bit;
}



COR_TEST(empty)
{
  COR_CHECK_INT(bitOf("type", false), 0);
  COR_CHECK(corRestParamInit(NULL));
  COR_CHECK_INT(bitOf("type", false), 0);
}



COR_TEST(twoFields)
{
  COR_CHECK(corRestParamInit(ngsildV));
  COR_CHECK(corRestParamExtAdd(otherV));

  COR_CHECK_INT(bitOf("type", false),    1);
  COR_CHECK_INT(bitOf("limit", false),   2);
  COR_CHECK_INT(bitOf("count", false),   2);                                      // one table's own: shared on purpose
  COR_CHECK(bitOf("last", false) == 1ULL << 63);
  COR_CHECK_INT(bitOf("loglevel", true), 1);                                      // bit 1 of the other field
  COR_CHECK_INT(bitOf("Type", false),    0);
  COR_CHECK_INT(bitOf("", false),        0);

  COR_CHECK(corRestParamAdd(ngsildV));                                            // the same again
  COR_CHECK_INT(bitOf("type", false), 1);
}



COR_TEST(collisions)
{
  static const CorRestParam sameBitV[]   = { { "offset", 2 }, { NULL, 0 } };
  static const CorRestParam sameNameV[]  = { { "type", 4 }, { NULL, 0 } };
  static const CorRestParam otherField[] = { { "type", 8 }, { NULL, 0 } };
  static const CorRestParam otherBitV[]  = { { "quiet", 1 }, { NULL, 0 } };

  COR_CHECK(corRestParamAdd(ngsildV));
  COR_CHECK(corRestParamAdd(sameBitV) == false);
  COR_CHECK(corRestParamAdd(sameNameV) == false);
  COR_CHECK(corRestParamExtAdd(otherField) == false);
  COR_CHECK_INT(bitOf("offset", false), 0);
  COR_CHECK_INT(bitOf("type", false), 1);

  COR_CHECK(corRestParamExtAdd(otherV));
  COR_CHECK(corRestParamExtAdd(otherBitV) == false);
  COR_CHECK(corRestParamAdd(otherV) == false);
}



//
// More parameters than the hash table has slots
//
COR_TEST(many)
{
  static char         nameV[200][8];
  static CorRestParam paramV[201];

  for (int ix = 0; ix < 200; ix++)
  {
    snprintf(nameV[ix], sizeof(nameV[ix]), "p%d", ix);
    paramV[ix].name = nameV[ix];
    paramV[ix].bit  = 1ULL << (ix % 64);
  }

  COR_CHECK(corRestParamAdd(paramV));
  for (int ix = 0; ix < 200; ix++)
    COR_CHECK(bitOf(nameV[ix], false) == 1ULL << (ix % 64));
}



#if defined(__linux__)    // mocks
static void* noCalloc(size_t n, size_t size) { return NULL; }

COR_TEST(outOfMemory)
{
  callocMock = noCalloc;
  COR_CHECK(corRestParamAdd(ngsildV) == false);
  callocMock = NULL;
  COR_CHECK_INT(bitOf("type", false), 0);
  COR_CHECK(corRestParamAdd(ngsildV));
  COR_CHECK_INT(bitOf("type", false), 1);
}
#endif  // mocks
