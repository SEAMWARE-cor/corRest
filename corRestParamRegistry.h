//
// FILE            corRestParamRegistry.h
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#ifndef CORREST_PARAM_REGISTRY_H_
#define CORREST_PARAM_REGISTRY_H_

#include <stdbool.h>
#include <stdint.h>

#include "corRest/CorRestService.h"       // CorRestParam



// -----------------------------------------------------------------------------
//
// corRestParamInit - Register URL parameters for validation
//
// Builds a hash table mapping parameter names to bitmask values.
// Must be called before corRestInit.  The paramV array is not copied.
//
extern bool corRestParamInit(const CorRestParam* paramV);



// -----------------------------------------------------------------------------
//
// corRestParamAdd - Add NGSI-LD's parameters to the existing registry (creates on first call)
//
// false if one collides with a parameter already there (see corRestParamExtAdd)
//
extern bool corRestParamAdd(const CorRestParam* paramV);



// -----------------------------------------------------------------------------
//
// corRestParamExtAdd - Add parameters that are not NGSI-LD's (a broker's own, an API plugin's): the extension field
//
// Its bits are a second 64, apart from NGSI-LD's: a service accepts them in supportedExtParams, a request's are in
// corRest.in.uriExtParamMask. In either field a bit belongs to one table: another table's parameter on it is refused
// (false, and the two names on stderr).
//
extern bool corRestParamExtAdd(const CorRestParam* paramV);



// -----------------------------------------------------------------------------
//
// corRestParamLookup - Look up the bitmask for a URL parameter name
//
// Returns the parameter's bit value, or 0 if not found; *extP: true if the bit is one of the extension field.
//
extern uint64_t corRestParamLookup(const char* name, bool* extP);

#endif  // CORREST_PARAM_REGISTRY_H_
