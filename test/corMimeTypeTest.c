//
// FILE            corMimeTypeTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include "corBase/corUnitTest.h"        // COR_TEST, COR_CHECK*
#include "corRest/CorRestIn.h"          // corMimeTypeParse, corAcceptParse, corMimeString
#include "corRest/CorRestVerb.h"        // corRestVerbFromString, corRestVerbToString



COR_TEST(contentType)
{
  COR_CHECK_INT(corMimeTypeParse(NULL),                                     CorMimeNone);
  COR_CHECK_INT(corMimeTypeParse(""),                                       CorMimeNone);
  COR_CHECK_INT(corMimeTypeParse("application/json"),                       CorMimeJson);
  COR_CHECK_INT(corMimeTypeParse("APPLICATION/JSON"),                       CorMimeJson);
  COR_CHECK_INT(corMimeTypeParse("application/json; charset=utf-8"),        CorMimeJson);
  COR_CHECK_INT(corMimeTypeParse("application/json ;charset=utf-8"),        CorMimeJson);
  COR_CHECK_INT(corMimeTypeParse("application/json\t; charset=utf-8"),      CorMimeJson);
  COR_CHECK_INT(corMimeTypeParse("application/ld+json"),                    CorMimeLdJson);
  COR_CHECK_INT(corMimeTypeParse("application/ld+json\t;profile=x"),        CorMimeLdJson);
  COR_CHECK_INT(corMimeTypeParse("application/geo+json;x=y"),               CorMimeGeoJson);
  COR_CHECK_INT(corMimeTypeParse("application/merge-patch+json"),           CorMimeMergePatchJson);
  COR_CHECK_INT(corMimeTypeParse("application/jsonx"),                      CorMimeNone);
  COR_CHECK_INT(corMimeTypeParse("application/ld+jsonx"),                   CorMimeNone);
  COR_CHECK_INT(corMimeTypeParse("application/jso"),                        CorMimeNone);
  COR_CHECK_INT(corMimeTypeParse("text/plain"),                             CorMimeNone);
}



COR_TEST(mimeStrings)
{
  COR_CHECK_STR(corMimeString(CorMimeJson),           "application/json");
  COR_CHECK_STR(corMimeString(CorMimeLdJson),         "application/ld+json");
  COR_CHECK_STR(corMimeString(CorMimeGeoJson),        "application/geo+json");
  COR_CHECK_STR(corMimeString(CorMimeMergePatchJson), "application/merge-patch+json");
  COR_CHECK_STR(corMimeString(CorMimeNone),           "application/json");
}



COR_TEST(acceptDefaults)
{
  COR_CHECK_INT(corAcceptParse(NULL),                CorMimeJson);
  COR_CHECK_INT(corAcceptParse(""),                  CorMimeJson);
  COR_CHECK_INT(corAcceptParse("*/*"),               CorMimeJson);
  COR_CHECK_INT(corAcceptParse("application/*"),     CorMimeJson);
  COR_CHECK_INT(corAcceptParse("text/html"),         CorMimeNone);
  COR_CHECK_INT(corAcceptParse("application/js"),    CorMimeNone);
  COR_CHECK_INT(corAcceptParse(" , ,"),              CorMimeNone);
  COR_CHECK_INT(corAcceptParse("   "),               CorMimeNone);
}



COR_TEST(acceptOne)
{
  COR_CHECK_INT(corAcceptParse("application/json"),                    CorMimeJson);
  COR_CHECK_INT(corAcceptParse("application/LD+json"),                 CorMimeLdJson);
  COR_CHECK_INT(corAcceptParse("\tapplication/geo+json"),              CorMimeGeoJson);
  COR_CHECK_INT(corAcceptParse("text/html, application/ld+json"),      CorMimeLdJson);
  COR_CHECK_INT(corAcceptParse("application/json;q=0"),                CorMimeNone);
  COR_CHECK_INT(corAcceptParse("application/ld+json;q=0"),             CorMimeNone);
  COR_CHECK_INT(corAcceptParse("application/geo+json;q=0.000"),        CorMimeNone);
}



COR_TEST(acceptWeights)
{
  COR_CHECK_INT(corAcceptParse("application/json;q=0.5, application/ld+json;q=0.9"),                     CorMimeLdJson);
  COR_CHECK_INT(corAcceptParse("application/json;q=0.9, application/ld+json;q=0.5"),                     CorMimeJson);
  COR_CHECK_INT(corAcceptParse("application/json;q=0.1, application/geo+json;q=0.5"),                    CorMimeGeoJson);
  COR_CHECK_INT(corAcceptParse("application/ld+json;q=0.4,application/geo+json ; charset=x ; Q=0.5"),    CorMimeGeoJson);
  COR_CHECK_INT(corAcceptParse("application/json;q=0.5, application/ld+json;v=1"),                       CorMimeLdJson);
  COR_CHECK_INT(corAcceptParse("application/json;q=0.5, application/ld+json;q=7"),                       CorMimeLdJson);      // over 1: 1
  COR_CHECK_INT(corAcceptParse("application/json;q=0.5, application/ld+json;q=-7"),                      CorMimeJson);        // under 0: 0
  COR_CHECK_INT(corAcceptParse("application/json;q=0.5, application/ld+json;q=0.50000000000000000000"),  CorMimeJson);        // longer than any weight
  COR_CHECK_INT(corAcceptParse("application/json;q=0.2, application/json;q=0.8, application/ld+json;q=0.5"), CorMimeJson);
  COR_CHECK_INT(corAcceptParse("application/json;q"),                                                    CorMimeJson);
  COR_CHECK_INT(corAcceptParse("application/json;"),                                                     CorMimeJson);
}



//
// The same weight
//
COR_TEST(acceptTies)
{
  COR_CHECK_INT(corAcceptParse("application/json, application/ld+json"),     CorMimeJson);
  COR_CHECK_INT(corAcceptParse("application/json, text/plain, */*"),         CorMimeJson);
  COR_CHECK_INT(corAcceptParse("application/ld+json, application/geo+json"), CorMimeLdJson);
}



//
// RFC 9110 § 12.5.1: "Media ranges can be overridden by more specific media ranges or specific media types. If more than
// one media range applies to a given type, the most specific reference has precedence."
//
COR_TEST(acceptMostSpecific)
{
  COR_CHECK_INT(corAcceptParse("application/json;q=0, */*"),                              CorMimeLdJson);
  COR_CHECK_INT(corAcceptParse("*/*, application/json;q=0"),                              CorMimeLdJson);
  COR_CHECK_INT(corAcceptParse("application/json;q=0.2, */*;q=0.9, application/ld+json;q=0.5"), CorMimeGeoJson);
  COR_CHECK_INT(corAcceptParse("application/json;q=0, application/ld+json;q=0, */*"),     CorMimeGeoJson);
  COR_CHECK_INT(corAcceptParse("application/json;q=0, application/ld+json;q=0, application/geo+json;q=0, */*"), CorMimeNone);
  COR_CHECK_INT(corAcceptParse("application/*;q=0, */*"),                                 CorMimeNone);
  COR_CHECK_INT(corAcceptParse("application/ld+json;q=0.5, */*;q=0.8"),                   CorMimeJson);
  COR_CHECK_INT(corAcceptParse("application/ld+json;q=0.5, */*;q=0.1"),                   CorMimeLdJson);
}



COR_TEST(verbs)
{
  static const char* nameV[] = { "GET", "PUT", "POST", "DELETE", "PATCH", "HEAD", "OPTIONS" };

  for (int verb = 0; verb < CorVerbs; verb++)
  {
    COR_CHECK_INT(corRestVerbFromString(nameV[verb]), verb);
    COR_CHECK_STR(corRestVerbToString((CorRestVerb) verb), nameV[verb]);
  }

  COR_CHECK_INT(corRestVerbFromString("get"),   CorVerbs);                        // RFC 9110 § 9.1: the method is case-sensitive
  COR_CHECK_INT(corRestVerbFromString(""),      CorVerbs);
  COR_CHECK_INT(corRestVerbFromString("TRACE"), CorVerbs);
  COR_CHECK_STR(corRestVerbToString(CorVerbs),  "UNKNOWN");
}
