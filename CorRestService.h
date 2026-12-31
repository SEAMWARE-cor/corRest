//
// FILE            CorRestService.h
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#ifndef CORREST_SERVICE_H_
#define CORREST_SERVICE_H_

#include <stdbool.h>
#include <stdint.h>

#include "corRest/CorRestVerb.h"



// -----------------------------------------------------------------------------
//
// CorRestServiceRoutine - function pointer for service routines
//
// No parameter - the service routine reads/writes the __thread CorRestState corRest.
//
typedef bool (*CorRestServiceRoutine)(void);



// -----------------------------------------------------------------------------
//
// CorRestParam - URL parameter definition for hash-table registration
//
// Each entry maps a parameter name to a bit in a uint64_t bitmask - NGSI-LD's (corRestParamAdd) or the extension
// field's (corRestParamExtAdd), two different 64.
// The registry array is terminated by { NULL, 0 }.
//
typedef struct CorRestParam
{
  const char*  name;
  uint64_t     bit;
} CorRestParam;



// -----------------------------------------------------------------------------
//
// CorRestServiceOptions - per-service option bits, in two named groups.
//
//   wildcards - URL wildcard-slot validation, COMPUTED at init time from the
//               URL pattern by the service-init hook (ldUrlWildcardOptionsInit).
//               Not set by the service author.
//   features  - service features DECLARED by the service author in the service
//               table (CorRestServiceSimplified.options). Copied verbatim into
//               the runtime service at init; the wildcard bits are added on top.
//
// A bit-struct (rather than a raw mask + #defines) so each flag reads by name.
//
typedef struct CorRestServiceOptions
{
  struct
  {
    uint8_t  uriAt0   : 1;   // wildcard[0] must be a valid URI (entity/sub/reg/map id)
    uint8_t  nameAt1  : 1;   // wildcard[1] must be a valid attribute name (§ 5.2.2.3)
    uint8_t  uriAt2   : 1;   // wildcard[2] must be a valid instance URI
  } wildcards;

  struct
  {
    uint8_t  entityArrayBody : 1;  // body is an array of Entity objects → § 6.2.4
                                   // @context-member rule is checked per element
    uint8_t  plainJsonBody   : 1;  // the body is JSON of the application's own, no JSON-LD document: the
                                   // payload hooks leave it as it is (no @context rules, no expansion)
    uint8_t  ownAccept       : 1;  // the routine negotiates the response media type itself (e.g. text/plain):
                                   // the broker's Accept precondition is not applied to this service
    uint8_t  noLdContext     : 1;  // the response is no JSON-LD document (an API plugin's own API - NGSIv2): no
                                   // @context is advertised with it, neither a Link header nor an inline @context
    uint8_t  onIoThread      : 1;  // the routine waits for nothing of its own: it may run on the I/O thread that read
                                   // the request, no worker - if the application's CorRestInlineHook agrees (it reads
                                   // the bit from corRest.routeP)
    uint8_t  textBody        : 1;  // the body may also be text/plain (an API plugin's own API - NGSIv2's attribute value):
                                   // kept as it came, in corRest.in.payload, no tree - the routine reads it
  } features;
} CorRestServiceOptions;



// -----------------------------------------------------------------------------
//
// CorRestServiceSimplified -
//
// This is what the caller provides: a flat array of services, each with its verb.
// The init function splits them by verb and expands into full CorRestService structs.
//
// GET services automatically get HEAD support (same handler, body suppressed).
// OPTIONS is auto-generated for all registered URL paths.
//
typedef struct CorRestServiceSimplified
{
  CorRestVerb               verb;
  const char*              url;
  CorRestServiceRoutine     serviceRoutine;
  uint64_t                 supportedParams;
  uint64_t                 ldOp;            // LdOp bit for the service's atomic op — 0 for non-NGSI-LD routes
  CorRestServiceRoutine     payloadCheck;    // optional body validator, run before serviceRoutine — NULL for none
  CorRestServiceOptions     options;         // author-declared service features (wildcard bits added at init)
  void                    (*problemRender)(void);  // builds the error body from corRest.out.problem* - NULL: RFC 9457 ProblemDetails
  void                    (*paramHook)(const char* name, const char* value);  // the service's own URL-parameter hook - NULL: the global one (corRestParamHookF)
  uint64_t                 supportedExtParams;  // the accepted URL parameters of the extension field (corRestParamExtAdd) - not NGSI-LD's
} CorRestServiceSimplified;



// -----------------------------------------------------------------------------
//
// CorRestService -
//
// Expanded service descriptor, prepared at init time for fast lookup.
// URL pattern matching uses character-sum hashing to avoid strcmp in most cases.
//
typedef struct CorRestService
{
  char*                  url;                          // URL Path (points into CorRestServiceSimplified)
  CorRestServiceRoutine   serviceRoutine;               // Function pointer
  CorRestServiceRoutine   payloadCheck;                 // optional body validator, run before serviceRoutine (NULL = none)
  uint64_t               supportedParams;              // bitmask of accepted URL parameters
  uint64_t               ldOp;                         // LdOp bit (copied from CorRestServiceSimplified at init)
  CorRestServiceOptions   options;                      // author features + init-hook wildcard bits (see CorRestServiceOptions)
  void                  (*problemRender)(void);        // the service's own error body (copied from CorRestServiceSimplified), NULL = ProblemDetails
  void                  (*paramHook)(const char* name, const char* value);  // the service's own URL-parameter hook (copied), NULL = the global one
  uint64_t               supportedExtParams;           // bitmask of accepted URL parameters of the extension field (copied)
  int                    wildcards;                    // 0, 1, or 2+
  bool                   greedy;                       // true if last wildcard is ** (matches multiple components)
  int                    charsBeforeFirstWildcard;     // length of fixed prefix before first '*'
  int                    charsBeforeFirstWildcardSum;  // sum of chars in that prefix (for fast reject)
  int                    charsBeforeSecondWildcard;    // length of text between first and second '*'
  int                    charsBeforeSecondWildcardSum; // sum of those chars
  const char*            matchForSecondWildcard;       // pattern between first and second '*' - in url, as the two below: not zero-terminated
  int                    matchForSecondWildcardLen;    // length of that pattern
  const char*            matchForThirdWildcard;        // pattern between second and third '*'
  int                    matchForThirdWildcardLen;     // length of that pattern (0 if no third wildcard)
  const char*            matchAfterLastWildcard;       // literal suffix after the LAST '*' (e.g. "/value"), the end of url: zero-terminated; "" if none
  int                    matchAfterLastWildcardLen;    // length of that suffix (0 if the last wildcard runs to end)
} CorRestService;



// -----------------------------------------------------------------------------
//
// CorRestServiceVector - expanded, one per HTTP method
//
typedef struct CorRestServiceVector
{
  CorRestService*  serviceV;
  int             services;
} CorRestServiceVector;

#endif  // CORREST_SERVICE_H_
