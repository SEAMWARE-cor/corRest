//
// FILE            corRestClientTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// The synchronous client, against a scripted peer: URL, request on the wire, responses, redirects, the pool
//
#include <errno.h>                                // errno, EMFILE
#include <fcntl.h>                                // fcntl, O_NONBLOCK
#include <stdio.h>                                // snprintf
#include <stdlib.h>                               // malloc, free
#include <string.h>                               // memset, strstr
#include <unistd.h>                               // close

#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*
#include "corAlloc/CorAlloc.h"                    // CorAlloc
#include "corAlloc/corAlloc.h"                    // corAlloc
#include "corAlloc/corAllocBufferInit.h"          // corAllocBufferInit
#include "corAlloc/corAllocBufferReset.h"         // corAllocBufferReset
#include "corTree/CorNode.h"                      // CorNode
#include "corTree/corTreeBuilder.h"               // corTreeObject, corTreeString, corTreeChildAdd
#include "corRest/corRestClient.h"

#include "mocks.h"                                // mallocMock, ...
#include "peer.h"                                 // peerStart, ...

#define OK(body)  "HTTP/1.1 200 OK\r\nContent-Length: " body

static CorRestClientRequest  req;
static CorRestClientResponse resp;
static char                  urlBuf[1024];
static unsigned short        port;



static const char* urlOf(const char* path)
{
  snprintf(urlBuf, sizeof(urlBuf), "http://127.0.0.1:%d%s", port, path);
  return urlBuf;
}

static int sendTo(CorRestVerb verb, const char* path)
{
  corRestClientRequestInit(&req, verb, urlOf(path), NULL);
  corRestClientRequestTimeout(&req, 10000, 10000);
  corRestClientResponseCleanup(&resp);
  return corRestClientSend(&req, &resp);
}

static bool has(const char* text, const char* what)
{
  bool there = (strstr(text, what) != NULL);

  if (there == false)
    printf("  no '%s' in: %s\n", what, text);
  return there;
}

static void end(void)
{
  corRestClientResponseCleanup(&resp);
  corRestClientRequestCleanup(&req);
  corRestClientRequestCleanup(NULL);
  corRestClientInit(1, 1, NULL);
  peerStop();
}



static int parse(const char* s)
{
  corRestClientRequestInit(&req, CorVerbGet, s, NULL);
  return corRestClientUrlParse(&req);
}

COR_TEST(url)
{
  static const struct { const char* url; const char* scheme; const char* host; int port; const char* path; } v[] =
  {
    { "http://a",                   "http",  "a",             80,    "/"      },
    { "https://a.example.org",      "https", "a.example.org", 443,   "/"      },
    { "http://a:1026/b/c?d=e:f/g",  "http",  "a",             1026,  "/b/c?d=e:f/g" },
    { "http://a/b:9/",              "http",  "a",             80,    "/b:9/"  },
    { "http://a:65535",             "http",  "a",             65535, "/"      },
    { "HTTP://A/b",                 "http",  "A",             80,    "/b"     },
    { "Https://a:1/",               "https", "a",             1,     "/"      },
    { "http://[::1]/x",             "http",  "::1",           80,    "/x"     },
    { "https://[fe80::1]:8443",     "https", "fe80::1",       8443,  "/"      }
  };

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    int r = parse(v[ix].url);

    if (r != 0)
      printf("  %s\n", v[ix].url);
    COR_CHECK_INT(r, 0);
    if (r != 0)
      continue;
    COR_CHECK_STR(req.scheme, v[ix].scheme);
    COR_CHECK_STR(req.host,   v[ix].host);
    COR_CHECK_INT(req.port,   v[ix].port);
    COR_CHECK_STR(req.path,   v[ix].path);
  }
}



COR_TEST(urlMalformed)
{
  static const char* v[] =
  {
    NULL, "", "a", "ftp://a/", "http:/a", "http://", "http:///x", "http://:80/", "http://a:/", "http://a:0/", "http://a:9026x/", "http://a:65536/", "http://a:-1/",
    "http://a:99999999999999999999/", "http://[::1", "http://[]/", "http://[::1]x/", "http://[::1]:/", "http://a/b\r\nX: y", "http://a/\x01", "http://a\n/", "http://a/\x7f"
  };

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    if (parse(v[ix]) == 0)
      printf("  taken: %s\n", v[ix]);
    COR_CHECK_INT(parse(v[ix]), CORR_ERR_URL);
  }

  char longHost[400];

  snprintf(longHost, sizeof(longHost), "http://%0300d/", 1);
  COR_CHECK_INT(parse(longHost), CORR_ERR_URL);
  snprintf(longHost, sizeof(longHost), "http://%0300d:80/", 1);
  COR_CHECK_INT(parse(longHost), CORR_ERR_URL);
  snprintf(longHost, sizeof(longHost), "http://[%0300d]/", 1);
  COR_CHECK_INT(parse(longHost), CORR_ERR_URL);

  corRestClientRequestInit(&req, CorVerbGet, "ftp://a/", NULL);
  COR_CHECK_INT(corRestClientSend(&req, &resp), CORR_ERR_URL);
  COR_CHECK_INT(resp.error, CORR_ERR_URL);
  COR_CHECK_STR(resp.errorDetail, "Malformed URL");
}



COR_TEST(request)
{
  static const PeerAnswer answers[] = { { OK("2\r\n\r\nab") }, { OK("0\r\n\r\n") }, { OK("0\r\n\r\n") } };
  char                    expected[600];

  corRestClientInit(0, 0, "UnitTest/1");
  port = peerStart(answers, 3);

  corRestClientRequestInit(&req, CorVerbPost, urlOf("/a?b=c#frag"), NULL);
  corRestClientRequestHeader(&req, "X-One", "1");
  corRestClientRequestHeader(&req, "X-Null", NULL);
  corRestClientRequestBody(&req, "hello!", 5);
  corRestClientRequestTimeout(&req, 0, 0);
  COR_CHECK_INT(req.connectTimeoutMs, 5000);
  COR_CHECK_INT(req.requestTimeoutMs, 5000);
  corRestClientRequestTimeout(&req, 100, 200);
  COR_CHECK_INT(req.connectTimeoutMs, 100);
  COR_CHECK_INT(req.requestTimeoutMs, 200);

  COR_CHECK_INT(corRestClientSend(&req, &resp), 0);
  COR_CHECK_INT(resp.statusCode, 200);
  COR_CHECK_STR(resp.body, "ab");
  COR_CHECK_INT(resp.error, 0);

  snprintf(expected, sizeof(expected), "POST /a?b=c HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUser-Agent: UnitTest/1\r\nX-One: 1\r\nX-Null: \r\nContent-Length: 5\r\n\r\nhello", port);
  COR_CHECK_STR(peerRequest(0), expected);

  COR_CHECK_INT(sendTo(CorVerbGet, "?x=y"), 0);                                   // no path: "/"
  COR_CHECK(has(peerRequest(1), "GET /?x=y HTTP/1.1\r\n"));

  COR_CHECK_INT(sendTo(CorVerbGet, ""), 0);
  COR_CHECK(has(peerRequest(2), "GET / HTTP/1.1\r\n"));
  COR_CHECK_INT(peerConnections(), 1);                                            // all on the same connection
  end();
}



//
// More headers, and more bytes of them, than any fixed size
//
COR_TEST(headersMany)
{
  static const PeerAnswer answers[] = { { OK("0\r\n\r\n") }, { OK("0\r\n\r\n") } };
  static char             nameV[100][8];
  static char             value[301];
  static CorAlloc         ka;
  static char             kaBuf[256];

  memset(value, 'v', 300);
  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 4096, NULL, "test");
  port = peerStart(answers, 2);

  for (int turn = 0; turn < 2; turn++)
  {
    corRestClientRequestInit(&req, CorVerbGet, urlOf("/"), (turn == 0)? NULL : &ka);
    for (int ix = 0; ix < 100; ix++)
    {
      snprintf(nameV[ix], sizeof(nameV[ix]), "h%d", ix);
      corRestClientRequestHeader(&req, nameV[ix], value);
    }

    COR_CHECK_INT(req.headerCount, 100);
    COR_CHECK_INT(corRestClientSend(&req, &resp), 0);
    COR_CHECK_INT(resp.statusCode, 200);
    COR_CHECK(has(peerRequest(turn), "\r\nh0: vvv"));
    COR_CHECK(has(peerRequest(turn), "vvv\r\nh99: vvv"));
    corRestClientResponseCleanup(&resp);
    corRestClientRequestCleanup(&req);
    corRestClientRequestCleanup(&req);
  }

  corAllocBufferReset(&ka, false);
  end();
}



//
// A control character in the URL or a header (a line break would be another header - or another request): not sent
//
COR_TEST(controlCharacters)
{
  static const PeerAnswer answers[] = { { OK("0\r\n\r\n") } };
  char                    bad[4]    = "a?b";

  port = peerStart(answers, 1);
  for (int c = 1; c < 0x80; c = (c == 0x1f)? 0x7f : c + 1)
  {
    for (int where = 0; where < 3; where++)                                       // a header's value, its name, the URL
    {
      char url[20] = "/x";

      bad[1] = (char) c;
      if (where == 2)
        strcat(url, bad);
      corRestClientRequestInit(&req, CorVerbGet, urlOf(url), NULL);
      if (where < 2)
        corRestClientRequestHeader(&req, (where == 0)? "X-One" : bad, (where == 0)? bad : "v");

      int r = corRestClientSend(&req, &resp);

      if ((where == 0) && (c == '\t'))                                            // RFC 9110 § 5.5: a tab is of a value
        COR_CHECK_INT(r, 0);
      else
      {
        COR_CHECK_INT(r, (where == 2)? CORR_ERR_URL : CORR_ERR_HEADER);
        COR_CHECK_INT(resp.error, r);
        COR_CHECK_INT(resp.statusCode, 0);
        COR_CHECK(resp.errorDetail[0] != 0);
        for (const char* p = resp.errorDetail; *p != 0; p++)                      // nor in the log
          COR_CHECK((unsigned char) *p >= 0x20);
      }
      corRestClientResponseCleanup(&resp);
      corRestClientRequestCleanup(&req);
    }
  }

  const char* agent = corRestClientUserAgent;

  corRestClientUserAgent = "a\r\nX-Other: b";
  corRestClientRequestInit(&req, CorVerbGet, urlOf("/"), NULL);
  COR_CHECK_INT(corRestClientSend(&req, &resp), CORR_ERR_HEADER);
  COR_CHECK_STR(resp.errorDetail, "A control character in the header 'User-Agent'");
  corRestClientUserAgent = agent;

  COR_CHECK_INT(peerRequests(), 1);
  COR_CHECK(strstr(peerRequest(0), "X-One: a\tb\r\n") != NULL);
  end();
}



COR_TEST(bodyJson)
{
  static const PeerAnswer answers[] = { { OK("0\r\n\r\n") }, { OK("0\r\n\r\n") } };
  static CorAlloc         ka;
  static char             kaBuf[2048];

  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 4096, NULL, "test");

  CorNode* treeP = corTreeObject(&ka, NULL);
  corTreeChildAdd(treeP, corTreeString(&ka, "floor", "3"));

  port = peerStart(answers, 2);
  corRestClientRequestInit(&req, CorVerbPost, urlOf("/"), NULL);
  req.bodyJson = treeP;
  COR_CHECK_INT(corRestClientSend(&req, &resp), 0);
  COR_CHECK(has(peerRequest(0), "\r\nContent-Type: application/json\r\nContent-Length: 13\r\n\r\n{\"floor\":\"3\"}"));
  corRestClientResponseCleanup(&resp);

  corRestClientRequestInit(&req, CorVerbPost, urlOf("/"), NULL);
  corRestClientRequestHeader(&req, "content-type", "application/ld+json");
  req.bodyJson = treeP;
  COR_CHECK_INT(corRestClientSend(&req, &resp), 0);
  COR_CHECK(has(peerRequest(1), "\r\ncontent-type: application/ld+json\r\nContent-Length: 13\r\n\r\n{\"floor\":\"3\"}"));
  corAllocBufferReset(&ka, false);
  end();
}



//
// A HEAD's response has the length of the GET's, and no body - RFC 9110 § 9.3.2
//
COR_TEST(head)
{
  static const PeerAnswer answers[] = { { OK("500\r\nETag: x\r\n\r\n") }, { OK("2\r\n\r\nab") }, { "HTTP/1.1 304 Not Modified\r\nContent-Length: 500\r\n\r\n" } };

  corRestClientInit(4, 30, NULL);
  port = peerStart(answers, 3);
  long long start = peerNowMs();

  COR_CHECK_INT(sendTo(CorVerbHead, "/"), 0);
  COR_CHECK_INT(resp.statusCode, 200);
  COR_CHECK_INT(resp.bodyLen, 0);
  COR_CHECK_INT(sendTo(CorVerbGet, "/"), 0);                                      // the same connection: a body again
  COR_CHECK_STR(resp.body, "ab");
  COR_CHECK_INT(sendTo(CorVerbGet, "/"), 0);
  COR_CHECK_INT(resp.statusCode, 304);
  COR_CHECK(peerNowMs() - start < 5000);
  COR_CHECK_INT(peerConnections(), 1);
  end();
}



COR_TEST(responses)
{
  static const PeerAnswer answers[] =
  {
    { "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 201 Created\r\nLocation: /b\r\nContent-Length: 0\r\n\r\n", PeerNext,  "/interim"   },
    { "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nab\r\n3\r\ncde\r\n0\r\n\r\n",          PeerNext,  "/chunked",  0, 1 },
    { "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nslow",                                               PeerNext,  "/slow",     0, 1 },
    { "HTTP/1.0 200 OK\r\n\r\nuntil the end",                                                           PeerClose, "/close",    0, 5 },
    { "HTTP/1.1 204 No Content\r\n\r\n",                                                                PeerNext,  "/204"       },
  };

  corRestClientInit(4, 30, NULL);
  port = peerStart(answers, 5);
  COR_CHECK_INT(sendTo(CorVerbGet, "/interim"), 0);
  COR_CHECK_INT(resp.statusCode, 201);
  COR_CHECK_STR(corRestClientResponseHeader(&resp, "location"), "/b");
  COR_CHECK_INT(sendTo(CorVerbGet, "/chunked"), 0);
  COR_CHECK_STR(resp.body, "abcde");
  COR_CHECK_INT(sendTo(CorVerbGet, "/slow"), 0);
  COR_CHECK_STR(resp.body, "slow");
  COR_CHECK_INT(sendTo(CorVerbGet, "/204"), 0);
  COR_CHECK_INT(resp.statusCode, 204);
  COR_CHECK_INT(peerConnections(), 1);
  COR_CHECK_INT(sendTo(CorVerbGet, "/close"), 0);
  COR_CHECK_STR(resp.body, "until the end");
  COR_CHECK_INT(sendTo(CorVerbGet, "/204"), 0);
  COR_CHECK_INT(peerConnections(), 2);
  end();
}



COR_TEST(responsesBad)
{
  static const PeerAnswer answers[] =
  {
    { "SSH-2.0-x\r\n",                                                            PeerNext,  "/garbage"  },
    { "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nhalf",                        PeerClose, "/cut"      },
    { "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nhalf",                        PeerReset, "/reset"    },
    { "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nhalf",                        PeerMute,  "/mute"     },
    { "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nab",             PeerClose, "/cutChunk" },
    { "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nxyz\r\n",             PeerNext,  "/badChunk" },
    { NULL,                                                                       PeerClose, "/nothing"  },
    { "HTTP/1.1 200 OK",                                                          PeerClose, "/line"     }
  };
  static const struct { const char* path; int error; } v[] =
  {
    { "/garbage", CORR_ERR_PARSE }, { "/cut", CORR_ERR_CLOSED }, { "/mute", CORR_ERR_TIMEOUT }, { "/cutChunk", CORR_ERR_CLOSED },
    { "/badChunk", CORR_ERR_PARSE }, { "/nothing", CORR_ERR_CLOSED }, { "/line", CORR_ERR_CLOSED }
  };

  port = peerStart(answers, 8);
  for (int ix = 0; ix < 7; ix++)
  {
    corRestClientRequestInit(&req, CorVerbGet, urlOf(v[ix].path), NULL);
    corRestClientRequestTimeout(&req, 10000, 2000);
    int r = corRestClientSend(&req, &resp);

    if (r != v[ix].error)
      printf("  %s: %d %s\n", v[ix].path, r, resp.errorDetail);
    COR_CHECK_INT(r, v[ix].error);
    COR_CHECK_INT(resp.error, v[ix].error);
    COR_CHECK_INT(resp.statusCode, 0);
    COR_CHECK(resp.errorDetail[0] != 0);
    corRestClientResponseCleanup(&resp);
  }

  int r = sendTo(CorVerbGet, "/reset");                                           // the RST may be seen before the bytes
  COR_CHECK((r == CORR_ERR_RECV) || (r == CORR_ERR_CLOSED));
  end();
}



COR_TEST(connectFails)
{
  int fd = peerListen(&port);

  close(fd);                                                                      // a port that nobody listens on
  COR_CHECK_INT(sendTo(CorVerbGet, "/"), CORR_ERR_CONNECT);
  COR_CHECK_STR(resp.errorDetail, "Connection failed");
}



// ----------------------------------------------------------------------------------------------------------------------------
//
// Redirects
//
COR_TEST(redirectForms)
{
  static char             absolute[100];
  static char             noScheme[100];
  static const PeerAnswer answers[] =
  {
    { absolute,                                                                                         PeerNext,  "/a/abs"    },
    { noScheme,                                                                                         PeerNext,  "/a/noScheme" },
    { "HTTP/1.1 307 T\r\nLocation: /b/c?x=1\r\nContent-Length: 3\r\n\r\nxyz",                           PeerNext,  "/a/path"   },
    { "HTTP/1.1 308 P\r\nLocation: c\r\nContent-Length: 0\r\n\r\n",                                     PeerNext,  "/b/last?x=/y/" },
    { "HTTP/1.1 302 F\r\nLocation: ?x=1\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",             PeerClose, "/b/c"      },
    { "HTTP/1.1 302 F\r\nLocation: c?x=1\r\nContent-Length: 0\r\n\r\n",                                 PeerNext,  "/b/"       },
    { "HTTP/1.1 301 M\r\nLocation: b/c\r\nContent-Length: 0\r\n\r\n",                                   PeerNext,  "/"         },
    { OK("3\r\n\r\nend"),                                                                               PeerNext,  "/b/c?x=1"  }
  };
  static const char* v[] = { "/a/abs", "/a/noScheme", "/a/path", "/b/last?x=/y/", "/b/c", "/b/" , "" };

  corRestClientInit(4, 30, NULL);
  port = peerStart(answers, 8);
  snprintf(absolute, sizeof(absolute), "HTTP/1.1 301 M\r\nLocation: http://127.0.0.1:%d/b/c?x=1\r\nContent-Length: 0\r\n\r\n", port);
  snprintf(noScheme, sizeof(noScheme), "HTTP/1.1 301 M\r\nLocation: //127.0.0.1:%d/b/c?x=1\r\nContent-Length: 0\r\n\r\n", port);

  for (int ix = 0; ix < 7; ix++)
  {
    int r = sendTo(CorVerbGet, v[ix]);

    if (r != 0)
      printf("  %s: %s\n", v[ix], resp.errorDetail);
    COR_CHECK_INT(r, 0);
    COR_CHECK_INT(resp.statusCode, 200);
    COR_CHECK_STR((resp.body != NULL)? resp.body : "", "end");
    COR_CHECK(req.url == urlBuf);                                                    // the request's own again
    COR_CHECK_INT(req.port, port);
  }
  end();
}



//
// RFC 9110 § 15.4.2, 15.4.3: a POST may become a GET, nothing else changes; § 15.4.8, 15.4.9: 307 and 308 change nothing
//
COR_TEST(redirectVerbs)
{
  static const PeerAnswer answers[] =
  {
    { "HTTP/1.1 301 M\r\nLocation: /b\r\nContent-Length: 0\r\n\r\n", PeerNext, "/301" },
    { "HTTP/1.1 302 F\r\nLocation: /b\r\nContent-Length: 0\r\n\r\n", PeerNext, "/302" },
    { "HTTP/1.1 307 T\r\nLocation: /b\r\nContent-Length: 0\r\n\r\n", PeerNext, "/307" },
    { "HTTP/1.1 308 P\r\nLocation: /b\r\nContent-Length: 0\r\n\r\n", PeerNext, "/308" },
    { "HTTP/1.1 204 N\r\n\r\n",                                      PeerNext, "/b"   }
  };
  static const struct { const char* path; CorRestVerb verb; const char* second; bool body; } v[] =
  {
    { "/301", CorVerbPost,   "GET /b ",    false }, { "/302", CorVerbPost,   "GET /b ",    false },
    { "/301", CorVerbHead,   "HEAD /b ",   false }, { "/302", CorVerbDelete, "DELETE /b ", true  },
    { "/301", CorVerbPatch,  "PATCH /b ",  true  }, { "/302", CorVerbPut,    "PUT /b ",    true  },
    { "/307", CorVerbPost,   "POST /b ",   true  }, { "/308", CorVerbPatch,  "PATCH /b ",  true  }
  };

  corRestClientInit(4, 30, NULL);
  port = peerStart(answers, 5);
  for (int ix = 0; ix < 8; ix++)
  {
    corRestClientRequestInit(&req, v[ix].verb, urlOf(v[ix].path), NULL);
    if (v[ix].verb != CorVerbHead)
      corRestClientRequestBody(&req, "body", 4);
    COR_CHECK_INT(corRestClientSend(&req, &resp), 0);
    COR_CHECK_INT(resp.statusCode, 204);

    const char* second = peerRequest(ix * 2 + 1);

    COR_CHECK(has(second, v[ix].second));
    COR_CHECK_INT(strstr(second, "\r\n\r\nbody") != NULL, v[ix].body);
    COR_CHECK_INT(req.verb, v[ix].verb);                                          // the request is as the caller made it
    COR_CHECK_INT(req.bodyLen, (v[ix].verb == CorVerbHead)? 0 : 4);
    corRestClientResponseCleanup(&resp);
  }
  end();
}



COR_TEST(redirectBad)
{
  static const PeerAnswer answers[] =
  {
    { "HTTP/1.1 302 F\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n",       PeerNext, "/loop"  },
    { "HTTP/1.1 302 F\r\nContent-Length: 0\r\n\r\n",                          PeerNext, "/none"  },
    { "HTTP/1.1 302 F\r\nLocation: ftp://a/b\r\nContent-Length: 0\r\n\r\n",   PeerNext, "/ftp"   }
  };

  corRestClientInit(4, 30, NULL);
  port = peerStart(answers, 3);
  COR_CHECK_INT(sendTo(CorVerbGet, "/loop"), CORR_ERR_TOO_MANY_REDIR);
  COR_CHECK_INT(peerRequests(), 6);
  COR_CHECK_INT(sendTo(CorVerbGet, "/none"), CORR_ERR_PARSE);
  COR_CHECK_INT(sendTo(CorVerbGet, "/ftp"), CORR_ERR_URL);
  COR_CHECK_STR(resp.errorDetail, "Malformed redirect URL");
  COR_CHECK(req.url == urlBuf);
  end();
}



// ----------------------------------------------------------------------------------------------------------------------------
//
// Connections of the pool
//

//
// A connection the peer closed while it was idle, or closes when the next request comes: a new one, nothing seen of it
//
COR_TEST(poolStale)
{
  static const PeerAnswer answers[] =
  {
    { OK("1\r\n\r\n1") }, { NULL, PeerClose }, { OK("1\r\n\r\n2") }, { OK("1\r\n\r\n3"), PeerClose }, { OK("1\r\n\r\n4") }
  };

  corRestClientInit(4, 30, NULL);
  port = peerStart(answers, 5);
  COR_CHECK_INT(sendTo(CorVerbGet, "/"), 0);
  COR_CHECK_STR(resp.body, "1");
  COR_CHECK_INT(sendTo(CorVerbGet, "/"), 0);                                      // closed when it had read the request
  COR_CHECK_STR(resp.body, "2");
  COR_CHECK_INT(peerConnections(), 2);
  COR_CHECK_INT(sendTo(CorVerbGet, "/"), 0);
  COR_CHECK_STR(resp.body, "3");
  peerSleepMs(50);                                                                // closed, though the response did not say it would be
  COR_CHECK_INT(sendTo(CorVerbGet, "/"), 0);
  COR_CHECK_STR(resp.body, "4");
  COR_CHECK_INT(peerConnections(), 3);
  end();
}



//
// ... but not when a part of the response has come: the peer has the request, it is not sent twice
//
COR_TEST(poolCutResponse)
{
  static const PeerAnswer answers[] = { { OK("1\r\n\r\n1") }, { OK("10\r\n\r\nhalf"), PeerClose }, { OK("1\r\n\r\n2") } };

  corRestClientInit(4, 30, NULL);
  port = peerStart(answers, 3);
  COR_CHECK_INT(sendTo(CorVerbGet, "/"), 0);
  COR_CHECK_INT(sendTo(CorVerbPost, "/"), CORR_ERR_CLOSED);
  COR_CHECK_INT(peerRequests(), 2);
  end();
}



COR_TEST(poolStalePeerGone)
{
  static const PeerAnswer answers[] = { { OK("1\r\n\r\n1") }, { NULL, PeerClose }, { NULL, PeerClose } };

  corRestClientInit(4, 30, NULL);
  port = peerStart(answers, 3);
  COR_CHECK_INT(sendTo(CorVerbGet, "/"), 0);
  COR_CHECK_INT(sendTo(CorVerbGet, "/"), CORR_ERR_CLOSED);                        // the second connection too
  COR_CHECK_INT(peerRequests(), 3);
  end();
}



//
// A peer that reads nothing: the request does not wait longer than its own timeout
//
COR_TEST(sendTimeout)
{
  int       fd    = peerListen(&port);
  int       size  = 32 * 1024 * 1024;
  char*     body  = (char*) calloc(1, size);
  long long start = peerNowMs();

  corRestClientRequestInit(&req, CorVerbPost, urlOf("/"), NULL);
  corRestClientRequestTimeout(&req, 300, 300);
  corRestClientRequestBody(&req, body, size);
  COR_CHECK_INT(corRestClientSend(&req, &resp), CORR_ERR_TIMEOUT);
  COR_CHECK(peerNowMs() - start < 3000);
  close(fd);
  free(body);
}



COR_TEST(bigBothWays)
{
  int         size = 5 * 1024 * 1024;
  static char head[100];
  char*       bytes = (char*) malloc(size + 200);
  char*       body  = (char*) malloc(size);
  int         headLen = snprintf(head, sizeof(head), "HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n", size);

  for (int ix = 0; ix < size; ix++)
    body[ix] = 'a' + ix % 26;
  memcpy(bytes, head, headLen);
  memcpy(&bytes[headLen], body, size);

  PeerAnswer answers[] = { { bytes, PeerNext, NULL, headLen + size } };

  port = peerStart(answers, 1);
  corRestClientRequestInit(&req, CorVerbPost, urlOf("/"), NULL);
  corRestClientRequestBody(&req, body, size);
  COR_CHECK_INT(corRestClientSend(&req, &resp), 0);
  COR_CHECK_INT(resp.bodyLen, size);
  COR_CHECK(memcmp(resp.body, body, size) == 0);
  end();
  free(bytes);
  free(body);
}



#if defined(__linux__)    // mocks
// ----------------------------------------------------------------------------------------------------------------------------
//
// What the system refuses
//
static __thread bool mine;                                                        // the test's thread: the peer needs its own
static __thread int  left;

static void* mallocSome(size_t size)              { return ((mine == false) || (left-- > 0))? __real_malloc(size) : NULL; }
static void* callocSome(size_t n, size_t size)    { return ((mine == false) || (left-- > 0))? __real_calloc(n, size) : NULL; }
static void* reallocSome(void* p, size_t size)    { return ((mine == false) || (left-- > 0))? __real_realloc(p, size) : NULL; }
static char* strdupSome(const char* s)            { return ((mine == false) || (left-- > 0))? __real_strdup(s) : NULL; }

static void memory(int allocations)
{
  mine = (allocations >= 0);
  left = allocations;
  mallocMock  = mine? mallocSome  : NULL;
  callocMock  = mine? callocSome  : NULL;
  reallocMock = mine? reallocSome : NULL;
  strdupMock  = mine? strdupSome  : NULL;
}


COR_TEST(outOfMemory)
{
  static char             big[20000];
  static const PeerAnswer answers[] = { { big, PeerNext, "/big" }, { "HTTP/1.1 307 T\r\nLocation: /big\r\nContent-Length: 0\r\n\r\n", PeerNext, "/" } };
  static CorAlloc         ka;
  static char             kaBuf[2048];
  int                     r = -1;
  int                     allowed;

  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 4096, NULL, "test");
  CorNode* treeP = corTreeObject(&ka, NULL);

  int len = sprintf(big, "HTTP/1.1 200 OK\r\nContent-Length: 19000\r\n\r\n");
  memset(&big[len], 'x', 19000);

  corRestClientInit(4, 30, NULL);
  port = peerStart(answers, 2);
  for (allowed = 0; (r != 0) && (allowed < 50); allowed++)
  {
    corRestClientInit(4, 30, NULL);                                               // without the connections of the round before
    corRestClientRequestInit(&req, CorVerbPost, urlOf("/"), NULL);
    req.bodyJson = treeP;
    memory(allowed);
    r = corRestClientSend(&req, &resp);
    memory(-1);
    COR_CHECK((r == 0) || (r == CORR_ERR_ALLOC) || (r == CORR_ERR_CONNECT) || (r == CORR_ERR_RECV));
    COR_CHECK_INT(resp.error, r);
    corRestClientResponseCleanup(&resp);
  }
  COR_CHECK_INT(r, 0);
  COR_CHECK(allowed > 8);

  corRestClientRequestInit(&req, CorVerbPost, urlOf("/"), NULL);
  memory(0);
  for (int ix = 0; ix < 20; ix++)
    corRestClientRequestHeader(&req, "a", "b");
  memory(-1);
  COR_CHECK_INT(req.headerCount, COR_REST_INITIAL_KV_SLOTS);
  corAllocBufferReset(&ka, false);
  end();
}



static int noSocket(int family, int type, int protocol)                            { errno = EMFILE; return -1; }
static int connectNow(int fd, const struct sockaddr* addrP, socklen_t len)
{
  int flags = fcntl(fd, F_GETFL, 0);

  fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  int r = __real_connect(fd, addrP, len);
  fcntl(fd, F_SETFL, flags);
  return r;
}
static ssize_t sendNone(int fd, const void* buf, size_t len, int flags)            { return 0; }
static int noMutex(pthread_mutex_t* mP, const pthread_mutexattr_t* attrP)          { return EAGAIN; }

static int noName(const char* host, const char* portStr, const struct addrinfo* hintsP, struct addrinfo** resPP) { return EAI_NONAME; }

COR_TEST(systemRefuses)
{
  static const PeerAnswer answers[] = { { OK("0\r\n\r\n"), PeerNext, "/" } };

  port = peerStart(answers, 1);

  socketMock = noSocket;
  COR_CHECK_INT(sendTo(CorVerbGet, "/"), CORR_ERR_CONNECT);
  socketMock = NULL;

  connectMock = connectNow;                                                       // connected without a wait
  COR_CHECK_INT(sendTo(CorVerbGet, "/"), 0);
  connectMock = NULL;

  peerStop();
  corRestClientInit(1, 1, NULL);
  port = peerFull();                                                              // the connection neither made nor refused
  corRestClientResponseCleanup(&resp);
  corRestClientRequestInit(&req, CorVerbGet, urlOf("/"), NULL);
  corRestClientRequestTimeout(&req, 50, 50);
  COR_CHECK_INT(corRestClientSend(&req, &resp), CORR_ERR_CONNECT);

  port = peerStart(answers, 1);

  sendMock = sendNone;
  COR_CHECK_INT(sendTo(CorVerbGet, "/"), CORR_ERR_SEND);
  sendMock = NULL;

  getaddrinfoMock = noName;
  COR_CHECK_INT(sendTo(CorVerbGet, "/"), CORR_ERR_CONNECT);
  getaddrinfoMock = NULL;

  pthread_mutex_initMock = noMutex;
  COR_CHECK_INT(corRestClientInit(1, 1, NULL), -1);
  pthread_mutex_initMock = NULL;
  end();
}
#endif  // mocks
