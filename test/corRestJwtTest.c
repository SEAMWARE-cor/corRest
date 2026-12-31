//
// FILE            corRestJwtTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// Tokens (corRestJwt.c), the keys they are checked with (corRestJwk.c), and the cache of checked ones (corRestJwtCache.c)
//
#if COR_WITH_JWT

#include <pthread.h>                              // pthread_create
#include <stdio.h>                                // snprintf
#include <stdlib.h>                               // malloc, free
#include <string.h>                               // memcpy, strcmp, strlen

#include <openssl/core_names.h>                   // OSSL_PKEY_PARAM_*
#include <openssl/ecdsa.h>                        // d2i_ECDSA_SIG
#include <openssl/err.h>                          // ERR_peek_error
#include <openssl/evp.h>                          // EVP_*
#include <openssl/hmac.h>                         // HMAC
#include <openssl/rsa.h>                          // EVP_PKEY_CTX_set_rsa_keygen_bits

#include "corAlloc/corAllocBufferInit.h"          // corAllocBufferInit
#include "corAlloc/corAllocBufferReset.h"         // corAllocBufferReset
#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*
#include "corRest/corRestJwk.h"
#include "corRest/corRestJwt.h"
#include "corRest/corRestJwtCache.h"
#include "corTree/corTreeLookup.h"                // corTreeLookup

#include "mocks.h"                                // mallocMock, ...



static char* b64(const unsigned char* in, int len)
{
  static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  char*             out        = (char*) malloc(len * 4 / 3 + 4);
  int               o          = 0;

  for (int ix = 0; ix < len; ix += 3)
  {
    unsigned int v = (in[ix] << 16) | ((ix + 1 < len)? in[ix + 1] << 8 : 0) | ((ix + 2 < len)? in[ix + 2] : 0);

    out[o++] = alphabet[(v >> 18) & 63];
    out[o++] = alphabet[(v >> 12) & 63];
    if (ix + 1 < len) out[o++] = alphabet[(v >> 6) & 63];
    if (ix + 2 < len) out[o++] = alphabet[v & 63];
  }

  out[o] = 0;
  return out;
}



static char* bnB64(EVP_PKEY* keyP, const char* name, int size)
{
  BIGNUM*       bnP = NULL;
  unsigned char buf[600];

  EVP_PKEY_get_bn_param(keyP, name, &bnP);

  int   len = (size != 0)? BN_bn2binpad(bnP, buf, size) : BN_bn2bin(bnP, buf);
  char* s   = b64(buf, len);

  BN_free(bnP);
  return s;
}



static char* rsaJwk(EVP_PKEY* keyP, const char* extra)
{
  char* n   = bnB64(keyP, OSSL_PKEY_PARAM_RSA_N, 0);
  char* e   = bnB64(keyP, OSSL_PKEY_PARAM_RSA_E, 0);
  char* jwk = (char*) malloc(2000);

  snprintf(jwk, 2000, "{\"kty\":\"RSA\",\"n\":\"%s\",\"e\":\"%s\"%s}", n, e, extra);
  free(n);
  free(e);
  return jwk;
}

static char* ecJwk(EVP_PKEY* keyP, const char* extra)
{
  char* x   = bnB64(keyP, OSSL_PKEY_PARAM_EC_PUB_X, 32);
  char* y   = bnB64(keyP, OSSL_PKEY_PARAM_EC_PUB_Y, 32);
  char* jwk = (char*) malloc(1000);

  snprintf(jwk, 1000, "{\"kty\":\"EC\",\"crv\":\"P-256\",\"x\":\"%s\",\"y\":\"%s\"%s}", x, y, extra);
  free(x);
  free(y);
  return jwk;
}



static EVP_PKEY* rsaP;
static EVP_PKEY* ecP;
static int       changes;
static void      changed(void) { ++changes; }
static char      err[200];

static bool load(const char* text)                                                // corRestJwkLoad works in place
{
  char* copy = strdup(text);
  bool  ok   = corRestJwkLoad(copy, changed, err, sizeof(err));

  free(copy);
  return ok;
}

//
// rsaMake - an RSA key: of three primes, found several times faster than two longer ones
//
static EVP_PKEY* rsaMake(int bits)
{
  EVP_PKEY_CTX* ctxP = EVP_PKEY_CTX_new_from_name(NULL, "RSA", NULL);
  EVP_PKEY*     keyP = NULL;

  EVP_PKEY_keygen_init(ctxP);
  EVP_PKEY_CTX_set_rsa_keygen_bits(ctxP, bits);
  EVP_PKEY_CTX_set_rsa_keygen_primes(ctxP, 3);
  EVP_PKEY_generate(ctxP, &keyP);
  EVP_PKEY_CTX_free(ctxP);
  return keyP;
}

static void keysLoad(const char* rsaExtra, const char* ecExtra)
{
  char* text = (char*) malloc(4000);

  if (rsaP == NULL)
    rsaP = rsaMake(2048);
  if (ecP == NULL)
    ecP = EVP_EC_gen("P-256");

  char* r = rsaJwk(rsaP, rsaExtra);
  char* e = ecJwk(ecP, ecExtra);

  snprintf(text, 4000, "{\"keys\":[%s,%s]}", r, e);
  COR_CHECK(load(text));
  COR_CHECK_INT(corRestJwkCount(), 2);
  free(r);
  free(e);
  free(text);
}

static void end(void)
{
  corRestJwkRelease(changed);
  corRestJwkRelease(NULL);
  EVP_PKEY_free(rsaP);
  EVP_PKEY_free(ecP);
  rsaP = ecP = NULL;
}



//
// tokenMake - a compact JWS, signed with the key
//
static char* tokenMake(EVP_PKEY* keyP, const char* header, const char* claims)
{
  char*         h     = b64((const unsigned char*) header, strlen(header));
  char*         c     = b64((const unsigned char*) claims, strlen(claims));
  char*         token = (char*) malloc(strlen(h) + strlen(c) + 1000);
  unsigned char sig[600];
  size_t        sigLen = sizeof(sig);
  EVP_MD_CTX*   mdP    = EVP_MD_CTX_new();
  int           len    = sprintf(token, "%s.%s", h, c);

  EVP_DigestSignInit(mdP, NULL, EVP_sha256(), NULL, keyP);
  EVP_DigestSign(mdP, sig, &sigLen, (unsigned char*) token, len);
  EVP_MD_CTX_free(mdP);

  if (EVP_PKEY_get_base_id(keyP) == EVP_PKEY_EC)
  {
    const unsigned char* p   = sig;
    ECDSA_SIG*           esP = d2i_ECDSA_SIG(NULL, &p, sigLen);
    unsigned char        raw[64];

    BN_bn2binpad(ECDSA_SIG_get0_r(esP), raw, 32);
    BN_bn2binpad(ECDSA_SIG_get0_s(esP), &raw[32], 32);
    ECDSA_SIG_free(esP);
    memcpy(sig, raw, 64);
    sigLen = 64;
  }

  char* s = b64(sig, sigLen);

  sprintf(&token[len], ".%s", s);
  free(h);
  free(c);
  free(s);
  return token;
}



static CorRestJwtExpect expect;
static CorRestJwtCheck  verify(const char* token)
{
  static CorAlloc ka;
  static char     buf[4096];
  CorNode*        claimsP = NULL;

  corAllocBufferInit(&ka, buf, sizeof(buf), 4096, NULL, "test");

  CorRestJwtCheck r = corRestJwtVerify(token, &expect, &ka, &claimsP);

  COR_CHECK_INT(claimsP != NULL, r == CorRestJwtOk);
  corAllocBufferReset(&ka, false);
  return r;
}

static CorRestJwtCheck check(EVP_PKEY* keyP, const char* header, const char* claims)
{
  char*           token = tokenMake(keyP, header, claims);
  CorRestJwtCheck r     = verify(token);

  free(token);
  return r;
}

#define RS  "{\"alg\":\"RS256\",\"kid\":\"r\"}"
#define ES  "{\"alg\":\"ES256\",\"kid\":\"e\"}"



COR_TEST(signatures)
{
  keysLoad(",\"kid\":\"r\"", ",\"kid\":\"e\",\"use\":\"sig\"");

  COR_CHECK_INT(check(rsaP, RS, "{\"a\":1}"), CorRestJwtOk);
  COR_CHECK_INT(check(ecP,  ES, "{\"a\":1}"), CorRestJwtOk);
  COR_CHECK_INT(check(rsaP, "{\"alg\":\"RS256\"}", "{}"), CorRestJwtOk);          // no kid: the keys of its kind are tried
  COR_CHECK_INT(check(ecP,  "{\"alg\":\"ES256\"}", "{}"), CorRestJwtOk);
  COR_CHECK_INT(check(rsaP, "{\"alg\":\"RS256\",\"kid\":\"x\"}", "{}"), CorRestJwtUnknownKey);
  COR_CHECK_INT(check(rsaP, "{\"alg\":\"RS256\",\"kid\":\"e\"}", "{}"), CorRestJwtBadAlg);

  EVP_PKEY* otherP = rsaMake(2048);
  EVP_PKEY* otherE = EVP_EC_gen("P-256");

  COR_CHECK_INT(check(otherP, RS, "{}"), CorRestJwtBadSignature);
  COR_CHECK_INT(check(otherE, ES, "{}"), CorRestJwtBadSignature);
  COR_CHECK_INT(check(otherP, "{\"alg\":\"RS256\"}", "{}"), CorRestJwtBadSignature);
  COR_CHECK_INT(check(rsaP, ES, "{}"), CorRestJwtBadSignature);                   // not 64 bytes
  COR_CHECK_INT(ERR_peek_error(), 0);                                             // nothing left for the next user of OpenSSL
  EVP_PKEY_free(otherP);
  EVP_PKEY_free(otherE);

  corRestJwkRelease(changed);
  COR_CHECK_INT(corRestJwkCount(), 0);
  COR_CHECK_INT(check(rsaP, RS, "{}"), CorRestJwtUnknownKey);
  end();
}



//
// "none", and an HMAC whose key is the RSA public key: algorithms a token may not choose
//
COR_TEST(algorithms)
{
  static const char* v[] = { "none", "None", "HS256", "RS384", "RS512", "PS256", "ES384", "rs256", "" };
  char               header[100];

  keysLoad(",\"kid\":\"r\"", ",\"kid\":\"e\"");

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    snprintf(header, sizeof(header), "{\"alg\":\"%s\",\"kid\":\"r\"}", v[ix]);
    COR_CHECK_INT(check(rsaP, header, "{}"), CorRestJwtBadAlg);
  }

  COR_CHECK_INT(check(rsaP, "{\"alg\":1,\"kid\":\"r\"}", "{}"), CorRestJwtMalformed);
  COR_CHECK_INT(check(rsaP, "{\"kid\":\"r\"}", "{}"), CorRestJwtMalformed);

  //
  // RFC 7515 § 4.1.11: "If any of the listed extension Header Parameters are not understood and supported by the
  // recipient, then the JWS is invalid." None is.
  //
  COR_CHECK_INT(check(rsaP, "{\"alg\":\"RS256\",\"kid\":\"r\",\"crit\":[\"exp\"],\"exp\":1}", "{}"), CorRestJwtMalformed);
  end();
}



COR_TEST(malformed)
{
  keysLoad(",\"kid\":\"r\"", ",\"kid\":\"e\"");

  char* good  = tokenMake(rsaP, RS, "{\"a\":1}");
  char* token = (char*) malloc(strlen(good) + 10);
  int   len   = strlen(good);

  static const char* v[] = { "", ".", "..", "...", "a", "a.b", "a.b.c", "e30.e30.", "e30.e30.!!", "!!.e30.aa", "e30.!!.aa", "W10.e30.aa", "e30.W10.aa", "e30.e30.aa.aa" };

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
    COR_CHECK_INT(verify(v[ix]), CorRestJwtMalformed);

  for (int ix = 0; ix < len; ix++)                                                // cut anywhere, changed anywhere
  {
    memcpy(token, good, ix);
    token[ix] = 0;
    COR_CHECK(verify(token) != CorRestJwtOk);
  }
  for (int ix = 0; ix < len - 1; ix += 3)
  {
    strcpy(token, good);
    token[ix] = (token[ix] == 'A')? 'B' : 'A';
    COR_CHECK(verify(token) != CorRestJwtOk);
  }

  free(good);
  free(token);
  end();
}



COR_TEST(times)
{
  static const struct { const char* claims; int leeway; CorRestJwtCheck r; } v[] =
  {
    { "{\"exp\":1001}",                       0,  CorRestJwtOk        },
    { "{\"exp\":1000}",                       0,  CorRestJwtExpired   },          // RFC 7519 § 4.1.4: "MUST be before the expiration"
    { "{\"exp\":999}",                        0,  CorRestJwtExpired   },
    { "{\"exp\":999}",                        5,  CorRestJwtOk        },
    { "{\"exp\":995}",                        5,  CorRestJwtExpired   },
    { "{}",                                   5,  CorRestJwtExpired   },
    { "{\"exp\":\"2000\"}",                   5,  CorRestJwtExpired   },
    { "{\"exp\":1001.5}",                     0,  CorRestJwtOk        },
    { "{\"exp\":1e300}",                      5,  CorRestJwtOk        },
    { "{\"exp\":-1e300}",                     5,  CorRestJwtExpired   },
    { "{\"exp\":9223372036854775807}",        5,  CorRestJwtOk        },
    { "{\"exp\":2000,\"nbf\":1000}",          0,  CorRestJwtOk        },
    { "{\"exp\":2000,\"nbf\":1001}",          0,  CorRestJwtExpired   },
    { "{\"exp\":2000,\"nbf\":1005}",          5,  CorRestJwtOk        },
    { "{\"exp\":2000,\"nbf\":1006}",          5,  CorRestJwtExpired   }
  };

  keysLoad(",\"kid\":\"r\"", ",\"kid\":\"e\"");
  COR_CHECK_INT(check(ecP, ES, "{\"exp\":1}"), CorRestJwtOk);                     // now 0: the times are not checked
  expect.now = 1000;

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    expect.leeway = v[ix].leeway;

    CorRestJwtCheck r = check(ecP, ES, v[ix].claims);

    if (r != v[ix].r)
      printf("  %s, leeway %d\n", v[ix].claims, v[ix].leeway);
    COR_CHECK_INT(r, v[ix].r);
  }
  end();
}



COR_TEST(issuerAndAudience)
{
  keysLoad(",\"kid\":\"r\"", ",\"kid\":\"e\"");
  expect.issuer = "https://i.example.org";
  COR_CHECK_INT(check(ecP, ES, "{\"iss\":\"https://i.example.org\"}"), CorRestJwtOk);
  COR_CHECK_INT(check(ecP, ES, "{\"iss\":\"https://i.example.org/\"}"), CorRestJwtWrongIssuer);
  COR_CHECK_INT(check(ecP, ES, "{\"iss\":[\"https://i.example.org\"]}"), CorRestJwtWrongIssuer);
  COR_CHECK_INT(check(ecP, ES, "{}"), CorRestJwtWrongIssuer);
  expect.issuer = NULL;

  expect.audience = "building-7";
  COR_CHECK_INT(check(ecP, ES, "{\"aud\":\"building-7\"}"), CorRestJwtOk);
  COR_CHECK_INT(check(ecP, ES, "{\"aud\":[1,\"building-8\",\"building-7\"]}"), CorRestJwtOk);
  COR_CHECK_INT(check(ecP, ES, "{\"aud\":[\"building-8\"]}"), CorRestJwtWrongAudience);
  COR_CHECK_INT(check(ecP, ES, "{\"aud\":\"building\"}"), CorRestJwtWrongAudience);
  COR_CHECK_INT(check(ecP, ES, "{\"aud\":7}"), CorRestJwtWrongAudience);
  COR_CHECK_INT(check(ecP, ES, "{}"), CorRestJwtWrongAudience);
  end();
}



COR_TEST(checkStrings)
{
  for (int ix = 0; ix <= CorRestJwtBadAlg; ix++)
    COR_CHECK(strcmp(corRestJwtCheckString((CorRestJwtCheck) ix), "invalid") != 0);
  COR_CHECK_STR(corRestJwtCheckString((CorRestJwtCheck) 99), "invalid");
}



// ----------------------------------------------------------------------------------------------------------------------------
//
// JWK Sets
//
COR_TEST(jwkSets)
{
  static const char* badV[]  = { "", "x", "[]", "{}", "{\"keys\":{}}", "{\"keys\":\"x\"}" };
  static const char* noneV[] =
  {
    "{\"keys\":[]}", "{\"keys\":[1,\"x\",{},[]]}", "{\"keys\":[{\"kty\":\"oct\",\"k\":\"AAAA\"},{\"kty\":7}]}",
    "{\"keys\":[{\"kty\":\"RSA\"},{\"kty\":\"RSA\",\"n\":\"AQAB\"},{\"kty\":\"RSA\",\"n\":\"!!\",\"e\":\"AQAB\"},{\"kty\":\"RSA\",\"n\":\"\",\"e\":\"AQAB\"},{\"kty\":\"RSA\",\"n\":7,\"e\":\"AQAB\"}]}",
    "{\"keys\":[{\"kty\":\"EC\"},{\"kty\":\"EC\",\"crv\":\"P-384\",\"x\":\"AA\",\"y\":\"AA\"},{\"kty\":\"EC\",\"crv\":\"P-256\",\"x\":\"AA\",\"y\":\"AA\"},{\"kty\":\"EC\",\"crv\":\"P-256\",\"x\":\"AA\"}]}",
    "{\"keys\":[{\"kty\":\"EC\",\"crv\":\"P-256\",\"x\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\",\"y\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\"}]}"      // not on the curve
  };

  for (int ix = 0; ix < 6; ix++)
  {
    err[0] = 0;
    COR_CHECK(load(badV[ix]) == false);
    COR_CHECK(err[0] != 0);
  }
  COR_CHECK_INT(changes, 0);

  for (int ix = 0; ix < 6; ix++)
  {
    COR_CHECK(load(noneV[ix]));
    COR_CHECK_INT(corRestJwkCount(), 0);
  }
  COR_CHECK_INT(changes, 6);
  COR_CHECK_INT(ERR_peek_error(), 0);

  COR_CHECK(load(noneV[5]));                                                      // the same again: no change
  COR_CHECK_INT(changes, 6);

  //
  // Not for signatures, and an RSA key that is too short
  //
  EVP_PKEY* shortP = rsaMake(1024);
  char*     j1     = rsaJwk(shortP, "");
  char*     j2     = rsaJwk(shortP, ",\"kid\":\"s\"");

  ecP = EVP_EC_gen("P-256");

  char* j3   = ecJwk(ecP, ",\"use\":\"enc\"");
  char* text = (char*) malloc(8000);

  snprintf(text, 8000, "{\"keys\":[%s,%s,%s]}", j1, j2, j3);
  COR_CHECK(load(text));
  COR_CHECK_INT(corRestJwkCount(), 0);
  free(j1);
  free(j2);
  free(j3);
  free(text);
  EVP_PKEY_free(shortP);
  end();
}



//
// A kid is any string (RFC 7517 § 4.5) - of any length, and all of it counts
//
COR_TEST(longKid)
{
  char kid[301];
  char extra[400];
  char header[400];

  memset(kid, 'k', 300);
  kid[300] = 0;
  snprintf(extra, sizeof(extra), ",\"kid\":\"%s\"", kid);
  keysLoad(",\"kid\":\"r\"", extra);
  snprintf(header, sizeof(header), "{\"alg\":\"ES256\",\"kid\":\"%s\"}", kid);
  COR_CHECK_INT(check(ecP, header, "{}"), CorRestJwtOk);
  header[strlen(header) - 3] = 'x';
  COR_CHECK_INT(check(ecP, header, "{}"), CorRestJwtUnknownKey);
  end();
}



#if defined(__linux__)    // mocks
static int   allocations;
static void* mallocSome(size_t size)                            { return (allocations-- > 0)? __real_malloc(size) : NULL; }
static void* callocSome(size_t n, size_t size)                  { return (allocations-- > 0)? __real_calloc(n, size) : NULL; }
static char* strdupSome(const char* s)                          { return (allocations-- > 0)? __real_strdup(s) : NULL; }
static char* corAllocSome(CorAlloc* kaP, unsigned long long size) { return (allocations-- > 0)? __real_corAlloc(kaP, size) : NULL; }
static ECDSA_SIG* noSig(void)                                   { return NULL; }
static int   noDer(const ECDSA_SIG* sigP, unsigned char** outPP) { return 0; }

COR_TEST(outOfMemory)
{
  keysLoad(",\"kid\":\"r\"", ",\"kid\":\"e\"");

  char*         token  = tokenMake(ecP, ES, "{}");
  int           before = changes;
  char          text[4000];
  char*         r      = rsaJwk(rsaP, ",\"kid\":\"r2\"");
  char*         e      = ecJwk(ecP, ",\"kid\":\"e2\"");
  int           refused = 0;
  int           allowed;

  snprintf(text, sizeof(text), "{\"keys\":[%s,%s]}", r, e);
  for (allowed = 0; allowed < 30; allowed++)
  {
    char* copy = strdup(text);

    allocations = allowed;
    mallocMock  = mallocSome;
    callocMock  = callocSome;
    strdupMock  = strdupSome;
    bool ok = corRestJwkLoad(copy, changed, err, sizeof(err));
    mallocMock  = NULL;
    callocMock  = NULL;
    strdupMock  = NULL;
    free(copy);

    if (ok && (corRestJwkCount() == 2))
      break;
    if (ok == false)
    {
      ++refused;
      COR_CHECK_INT(changes, before);                                             // the old set still in use
      COR_CHECK_INT(verify(token), CorRestJwtOk);
    }
    else
      before = changes;
    corRestJwkRelease(NULL);
    keysLoad(",\"kid\":\"r\"", ",\"kid\":\"e\"");
    before = changes;
  }
  COR_CHECK(refused >= 2);
  COR_CHECK(allowed < 30);
  free(r);
  free(e);

  corRestJwkRelease(NULL);
  keysLoad(",\"kid\":\"r\"", ",\"kid\":\"e\"");
  corAllocMock = corAllocSome;
  for (allowed = 0; allowed < 3; allowed++)
  {
    allocations = allowed;
    COR_CHECK_INT(verify(token), CorRestJwtMalformed);
  }
  corAllocMock = NULL;

  ECDSA_SIG_newMock = noSig;
  COR_CHECK_INT(verify(token), CorRestJwtBadSignature);
  ECDSA_SIG_newMock = NULL;
  i2d_ECDSA_SIGMock = noDer;
  COR_CHECK_INT(verify(token), CorRestJwtBadSignature);
  i2d_ECDSA_SIGMock = NULL;
  COR_CHECK_INT(verify(token), CorRestJwtOk);
  free(token);
  end();
}
#endif  // mocks


// ----------------------------------------------------------------------------------------------------------------------------
//
// The cache
//
static int  refs;
static void ref(void* idP)    { __atomic_add_fetch(&refs, 1, __ATOMIC_RELAXED); }
static void unref(void* idP)  { __atomic_sub_fetch(&refs, 1, __ATOMIC_RELAXED); }

#if defined(__linux__)    // mocks
COR_TEST(cache)
{
  static char  tokens[3000][60];
  static int   idV[3000];
  static char  big[16 * 1024 + 1];
  unsigned int generation;

  corRestJwtCacheInit(ref, unref);
  generation = corRestJwtCacheGeneration();

  COR_CHECK(corRestJwtCacheGet("abc", 3) == NULL);
  corRestJwtCacheAdd("abc", 3, &idV[0], generation);
  COR_CHECK_INT(refs, 1);
  COR_CHECK(corRestJwtCacheGet("abc", 3) == &idV[0]);
  COR_CHECK_INT(refs, 2);
  COR_CHECK(corRestJwtCacheGet("abd", 3) == NULL);
  COR_CHECK(corRestJwtCacheGet("ab", 2) == NULL);

  corRestJwtCacheAdd("abc", 3, NULL, generation);                                 // nothing to keep
  memset(big, 'b', sizeof(big));
  corRestJwtCacheAdd(big, sizeof(big), &idV[1], generation);                      // too big to keep
  COR_CHECK(corRestJwtCacheGet(big, sizeof(big)) == NULL);
  COR_CHECK_INT(refs, 2);

  //
  // More than it has room for: each found, or not - never another one's identity
  //
  int found = 0;

  for (int ix = 0; ix < 3000; ix++)
  {
    snprintf(tokens[ix], sizeof(tokens[ix]), "header.claims.%040d", ix * 7919);
    corRestJwtCacheAdd(tokens[ix], strlen(tokens[ix]), &idV[ix], generation);
    COR_CHECK(corRestJwtCacheGet(tokens[ix], strlen(tokens[ix])) == &idV[ix]);
  }
  for (int ix = 0; ix < 3000; ix++)
  {
    void* idP = corRestJwtCacheGet(tokens[ix], strlen(tokens[ix]));

    COR_CHECK((idP == NULL) || (idP == &idV[ix]));
    found += (idP != NULL)? 1 : 0;
  }
  COR_CHECK((found > 500) && (found <= 1024));

  //
  // Emptied: nothing found, and what was checked before that is not taken
  //
  refs -= 3000 + found + 1;                                                       // those Get gave
  corRestJwtCacheClear();
  COR_CHECK_INT(refs, 0);
  COR_CHECK(corRestJwtCacheGet(tokens[2999], strlen(tokens[2999])) == NULL);
  corRestJwtCacheAdd("abc", 3, &idV[0], generation);
  COR_CHECK(corRestJwtCacheGet("abc", 3) == NULL);
  COR_CHECK_INT(corRestJwtCacheGeneration(), generation + 1);

  mallocMock  = mallocSome;
  allocations = 0;
  corRestJwtCacheAdd("abc", 3, &idV[0], generation + 1);
  mallocMock  = NULL;
  COR_CHECK(corRestJwtCacheGet("abc", 3) == NULL);
  COR_CHECK_INT(refs, 0);
}
#endif  // mocks


static void* cacheThread(void* arg)
{
  for (int ix = 0; ix < 20000; ix++)
  {
    char         token[30];
    int          len        = snprintf(token, sizeof(token), "t%d", ix % 50);
    unsigned int generation = corRestJwtCacheGeneration();
    void*        idP        = corRestJwtCacheGet(token, len);

    if (idP != NULL)
      unref(idP);
    else
      corRestJwtCacheAdd(token, len, &refs, generation);
    if (ix % 1000 == 0)
      corRestJwtCacheClear();
  }
  return NULL;
}

COR_TEST(cacheThreads)
{
  pthread_t tidV[4];

  corRestJwtCacheInit(ref, unref);
  for (int ix = 0; ix < 4; ix++)
    pthread_create(&tidV[ix], NULL, cacheThread, NULL);
  for (int ix = 0; ix < 4; ix++)
    pthread_join(tidV[ix], NULL);
  corRestJwtCacheClear();
  COR_CHECK_INT(refs, 0);
}

#endif  // COR_WITH_JWT
