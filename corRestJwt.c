//
// FILE            corRestJwt.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include <stdbool.h>                                 // bool
#include <string.h>                                  // strchr, strcmp, strlen

#include "corAlloc/corAlloc.h"                       // corAlloc
#include "corJson/CorJson.h"                         // CorJson
#include "corJson/corJsonCreate.h"                   // corJsonCreate
#include "corJson/corJsonParse.h"                    // corJsonParse
#include "corTree/CorNode.h"                         // CorNode
#include "corTree/corTreeLookup.h"                   // corTreeLookup

#include "corBase/corBase64UrlDecode.h"              // corBase64UrlDecode
#include "corRest/corRestJwk.h"                                // corRestJwkVerify
#include "corRest/corRestJwt.h"                                 // Own interface



// -----------------------------------------------------------------------------
//
// partJson - a base64url part decoded and parsed as a JSON object, in kaP; NULL: not one
//
static CorNode* partJson(const char* part, int len, CorAlloc* kaP)
{
  char* text = (char*) corAlloc(kaP, len * 3 / 4 + 4);

  if (text == NULL)
    return NULL;

  int n = corBase64UrlDecode(part, len, (unsigned char*) text);

  if (n <= 0)
    return NULL;

  text[n] = 0;

  CorJson cj;
  corJsonCreate(&cj, kaP);

  CorNode* nodeP = corJsonParse(&cj, text);

  return ((nodeP != NULL) && (nodeP->type == CorObject)) ? nodeP : NULL;
}



// -----------------------------------------------------------------------------
//
// numericDate - a NumericDate claim (RFC 7519 § 2), false: absent or not a number
//
// Bounded to 2^53 seconds, either way: a leeway added to it is still a number.
//
static bool numericDate(CorNode* claimsP, const char* name, long long* valueP)
{
  CorNode* nodeP = corTreeLookup(claimsP, name);

  if (nodeP == NULL)
    return false;

  const long long max = 1LL << 53;
  double          f;

  if (nodeP->type == CorInt)
    f = (double) nodeP->value.i;
  else if (nodeP->type == CorFloat)
    f = nodeP->value.f;
  else
    return false;

  *valueP = (f > max) ? max : (f < -max) ? -max : (long long) f;

  return true;
}



// -----------------------------------------------------------------------------
//
// audienceHas - aud is the audience, or an array holding it (RFC 7519 § 4.1.3)
//
static bool audienceHas(CorNode* claimsP, const char* audience)
{
  CorNode* audP = corTreeLookup(claimsP, "aud");

  if (audP == NULL)
    return false;

  if (audP->type == CorString)
    return strcmp(audP->value.s, audience) == 0;

  if (audP->type == CorArray)
  {
    for (CorNode* aP = audP->value.head; aP != NULL; aP = aP->next)
    {
      if ((aP->type == CorString) && (strcmp(aP->value.s, audience) == 0))
        return true;
    }
  }

  return false;
}



// -----------------------------------------------------------------------------
//
// corRestJwtVerify -
//
CorRestJwtCheck corRestJwtVerify(const char* token, const CorRestJwtExpect* expectP, CorAlloc* kaP, CorNode** claimsPP)
{
  const char* dot1 = strchr(token, '.');
  const char* dot2 = (dot1 != NULL) ? strchr(dot1 + 1, '.') : NULL;

  if ((dot1 == NULL) || (dot2 == NULL) || (strchr(dot2 + 1, '.') != NULL))
    return CorRestJwtMalformed;

  CorNode* headerP = partJson(token, dot1 - token, kaP);
  CorNode* claimsP = partJson(dot1 + 1, dot2 - dot1 - 1, kaP);

  if ((headerP == NULL) || (claimsP == NULL))
    return CorRestJwtMalformed;

  CorNode*    algP = corTreeLookup(headerP, "alg");
  CorNode*    kidP = corTreeLookup(headerP, "kid");
  const char* alg  = ((algP != NULL) && (algP->type == CorString)) ? algP->value.s : NULL;
  const char* kid  = ((kidP != NULL) && (kidP->type == CorString)) ? kidP->value.s : NULL;

  if (alg == NULL)
    return CorRestJwtMalformed;

  //
  // RFC 7515 § 4.1.11: a token with extensions its receiver does not know is invalid - and none is known here
  //
  if (corTreeLookup(headerP, "crit") != NULL)
    return CorRestJwtMalformed;

  //
  // The signature (a token checked before is not seen here when the application finds its identity in a cache of its own)
  //
  const char*    sigText = dot2 + 1;
  int            sigLen  = strlen(sigText);
  unsigned char* sig     = (unsigned char*) corAlloc(kaP, sigLen * 3 / 4 + 4);

  if (sig == NULL)
    return CorRestJwtMalformed;

  int n = corBase64UrlDecode(sigText, sigLen, sig);

  if (n <= 0)
    return CorRestJwtMalformed;

  CorRestJwkCheck keyCheck = corRestJwkVerify(kid, alg, token, dot2 - token, sig, n);

  if (keyCheck == CorRestJwkUnknown)
    return CorRestJwtUnknownKey;
  if (keyCheck == CorRestJwkBadAlg)
    return CorRestJwtBadAlg;
  if (keyCheck != CorRestJwkOk)
    return CorRestJwtBadSignature;

  //
  // The claims - only once the signature holds: what an unsigned token says is nothing
  //
  long long exp = 0;
  long long nbf = 0;

  if (expectP->now != 0)
  {
    if ((numericDate(claimsP, "exp", &exp) == false) || (expectP->now >= exp + expectP->leeway))   // "before" it: RFC 7519 § 4.1.4
      return CorRestJwtExpired;

    if ((numericDate(claimsP, "nbf", &nbf) == true) && (expectP->now + expectP->leeway < nbf))
      return CorRestJwtExpired;
  }

  if (expectP->issuer != NULL)
  {
    CorNode* issP = corTreeLookup(claimsP, "iss");

    if ((issP == NULL) || (issP->type != CorString) || (strcmp(issP->value.s, expectP->issuer) != 0))
      return CorRestJwtWrongIssuer;
  }

  if ((expectP->audience != NULL) && (audienceHas(claimsP, expectP->audience) == false))
    return CorRestJwtWrongAudience;

  *claimsPP = claimsP;
  return CorRestJwtOk;
}



// -----------------------------------------------------------------------------
//
// corRestJwtCheckString -
//
const char* corRestJwtCheckString(CorRestJwtCheck check)
{
  switch (check)
  {
  case CorRestJwtOk:            return "ok";
  case CorRestJwtMalformed:     return "not a JWT";
  case CorRestJwtUnknownKey:    return "signed by an unknown key";
  case CorRestJwtBadSignature:  return "invalid signature";
  case CorRestJwtBadAlg:        return "algorithm not accepted";
  case CorRestJwtExpired:       return "expired, or not yet valid";
  case CorRestJwtWrongIssuer:   return "wrong issuer";
  case CorRestJwtWrongAudience: return "wrong audience";
  }

  return "invalid";
}
