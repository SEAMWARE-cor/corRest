//
// FILE            corRestParamRegistry.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include <stdbool.h>                         // bool
#include <stdio.h>                           // fprintf
#include <stdlib.h>                          // calloc
#include <string.h>                          // strcmp, memset

#include "corRest/corRestParamRegistry.h"      // Own interface



// -----------------------------------------------------------------------------
//
// Simple hash table for parameter name -> CorRestParam* lookup
//
// Two fields of 64 bits each: NGSI-LD's (corRestParamAdd), and the extension field (corRestParamExtAdd) for every
// parameter that is not NGSI-LD's - a broker's own, an API plugin's. A bit means one thing per field: each table
// added owns the bits it names there, and another table naming one of them under another name is refused, at
// start-up (two names of ONE table may share a bit - parameters always allowed together).
//
#define COR_REST_PARAM_HASH_SLOTS 64

typedef struct CorRestParamSlot
{
  const CorRestParam*       paramP;
  const CorRestParam*       tableP;   // the table it came in, for the collision check
  bool                      ext;      // in the extension field
  struct CorRestParamSlot*  next;
} CorRestParamSlot;

static CorRestParamSlot*  paramHashTable[COR_REST_PARAM_HASH_SLOTS];
static bool              paramHashReady = false;



// -----------------------------------------------------------------------------
//
// paramHash - djb2 hash
//
static unsigned int paramHash(const char* name)
{
  unsigned int hash = 5381;

  while (*name != '\0')
  {
    hash = ((hash << 5) + hash) + (unsigned char) *name;
    name++;
  }

  return hash % COR_REST_PARAM_HASH_SLOTS;
}



// -----------------------------------------------------------------------------
//
// paramCollision - another table's parameter on p's bit in p's field, or p's name registered differently
//
// The answer is printed (stderr: this runs before any log is set up) and the parameter refused.
//
static bool paramCollision(const CorRestParam* p, const CorRestParam* tableP, bool ext)
{
  for (int slot = 0; slot < COR_REST_PARAM_HASH_SLOTS; slot++)
  {
    for (CorRestParamSlot* s = paramHashTable[slot]; s != NULL; s = s->next)
    {
      bool sameName = (strcmp(s->paramP->name, p->name) == 0);

      if (sameName && (s->ext == ext) && (s->paramP->bit == p->bit))
        continue;   // the same parameter, again

      if (sameName)
      {
        fprintf(stderr, "URL parameter '%s' registered twice: bit %#llx%s and bit %#llx%s\n", p->name,
                (unsigned long long) s->paramP->bit, (s->ext == true)? " (extension field)" : "",
                (unsigned long long) p->bit,         (ext == true)?    " (extension field)" : "");
        return true;
      }

      if ((s->ext == ext) && ((s->paramP->bit & p->bit) != 0) && (s->tableP != tableP))
      {
        fprintf(stderr, "URL parameters '%s' and '%s' share bit %#llx%s\n", s->paramP->name, p->name,
                (unsigned long long) (s->paramP->bit & p->bit), (ext == true)? " of the extension field" : "");
        return true;
      }
    }
  }

  return false;
}



// -----------------------------------------------------------------------------
//
// paramAdd - add the table paramV to the registry, in NGSI-LD's field or the extension field
//
static bool paramAdd(const CorRestParam* paramV, bool ext)
{
  if (paramV == NULL)
    return true;

  if (!paramHashReady)
  {
    memset(paramHashTable, 0, sizeof(paramHashTable));
    paramHashReady = true;
  }

  for (const CorRestParam* p = paramV; p->name != NULL; p++)
  {
    if (paramCollision(p, paramV, ext) == true)
      return false;

    unsigned int slot = paramHash(p->name);

    CorRestParamSlot* entry = (CorRestParamSlot*) calloc(1, sizeof(CorRestParamSlot));
    if (entry == NULL)
      return false;

    entry->paramP = p;
    entry->tableP = paramV;
    entry->ext    = ext;
    entry->next   = paramHashTable[slot];
    paramHashTable[slot] = entry;
  }

  return true;
}



// -----------------------------------------------------------------------------
//
// corRestParamAdd - NGSI-LD's parameters
//
bool corRestParamAdd(const CorRestParam* paramV)
{
  return paramAdd(paramV, false);
}



// -----------------------------------------------------------------------------
//
// corRestParamExtAdd - parameters that are not NGSI-LD's: the extension field
//
bool corRestParamExtAdd(const CorRestParam* paramV)
{
  return paramAdd(paramV, true);
}



// -----------------------------------------------------------------------------
//
// corRestParamInit -
//
bool corRestParamInit(const CorRestParam* paramV)
{
  return corRestParamAdd(paramV);
}



// -----------------------------------------------------------------------------
//
// corRestParamLookup - the parameter's bit, 0 if unknown; *extP: whether it is a bit of the extension field
//
uint64_t corRestParamLookup(const char* name, bool* extP)
{
  *extP = false;

  if (!paramHashReady)
    return 0;

  unsigned int slot = paramHash(name);

  for (CorRestParamSlot* s = paramHashTable[slot]; s != NULL; s = s->next)
  {
    if (strcmp(name, s->paramP->name) == 0)
    {
      *extP = s->ext;
      return s->paramP->bit;
    }
  }

  return 0;
}
