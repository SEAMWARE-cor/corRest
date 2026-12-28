//
// FILE            corRestOutHeader.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include <stdbool.h>                                     // bool
#include <string.h>                                      // memcpy

#include "corAlloc/corAlloc.h"                           // corAlloc

#include "corRest/CorRestState.h"                          // corRest
#include "corRest/corRestOutHeader.h"                      // Own interface



// -----------------------------------------------------------------------------
//
// corRestOutHeaderAdd -
//
bool corRestOutHeaderAdd(const char* key, const char* value)
{
  if ((key == NULL) || (value == NULL))           // a value the caller had no memory for
    return false;

  // Grow the array if the inline (or last-grown) capacity is exhausted: to
  // twice its size, as corRestUriParamAdd and corRestHttpHeaderAdd do.
  if (corRest.out.headerCount >= corRest.out.headerSize)
  {
    int             newSize = corRest.out.headerSize * 2;
    CorRestKeyValue* newV    = (CorRestKeyValue*) corAlloc(&corRest.kalloc, newSize * sizeof(CorRestKeyValue));

    if (newV == NULL)
      return false;

    memcpy(newV, corRest.out.headerV, corRest.out.headerCount * sizeof(CorRestKeyValue));
    corRest.out.headerV    = newV;
    corRest.out.headerSize = newSize;
  }

  corRest.out.headerV[corRest.out.headerCount].key   = (char*) key;
  corRest.out.headerV[corRest.out.headerCount].value = (char*) value;
  corRest.out.headerCount++;
  return true;
}
