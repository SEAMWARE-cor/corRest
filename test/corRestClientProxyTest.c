//
// FILE            corRestClientProxyTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// The client's proxy: its URL, the hosts that are not reached through it, and the tunnel
//
#if COR_WITH_CLIENT_PROXY

#include <errno.h>                                // errno, EINTR
#include <stdio.h>                                // snprintf
#include <stdlib.h>                               // setenv, unsetenv
#include <string.h>                               // memset, strstr
#include <sys/socket.h>                           // shutdown
#include <unistd.h>                               // close

#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*
#include "corRest/corRestClient.h"
#include "corRest/corRestClientProxy.h"

#include "mocks.h"                                // sendMock
#include "peer.h"                                 // peerStart, ...

static CorRestClientProxyRoute route;
static char                    err[300];



static bool set(const char* httpUrl)
{
  err[0] = 0;
  return corRestClientProxySet(httpUrl, NULL, NULL, err, sizeof(err));
}

static bool has(const char* text, const char* what)
{
  bool there = (strstr(text, what) != NULL);

  if (there == false)
    printf("  no '%s' in: %s\n", what, text);
  return there;
}



COR_TEST(urls)
{
  static const struct { const char* url; const char* host; int port; const char* auth; } v[] =
  {
    { "http://p",                              "p",          1080, ""                       },
    { "p:3128",                                "p",          3128, ""                       },
    { "HTTP://p.example.org:3128/",            "p.example.org", 3128, ""                    },
    { "http://[::1]:3128",                     "::1",        3128, ""                       },
    { "[::1]",                                 "::1",        1080, ""                       },
    { "http://u:p@h:1",                        "h",          1,    "Basic dTpw"             },
    { "http://us:pw@h/",                       "h",          1080, "Basic dXM6cHc="         },
    { "u:pwd@h",                               "h",          1080, "Basic dTpwd2Q="         },
    { "http://u%40x:p%3Aw%2f@h:1",             "h",          1,    "Basic dUB4OnA6dy8="     },    // u@x : p:w/
    { "http://u:p@w@h:1",                      "h",          1,    "Basic dTpwQHc="         },    // u : p@w
    { "http://h:1/a@b",                        "h",          1,    ""                       }
  };

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    memset(&route, 0, sizeof(route));
    if (set(v[ix].url) == false)
      printf("  %s: %s\n", v[ix].url, err);
    COR_CHECK(corRestClientProxyFor(false, "a", &route));
    COR_CHECK_STR(route.host, v[ix].host);
    COR_CHECK_INT(route.port, v[ix].port);
    COR_CHECK_STR(route.auth, v[ix].auth);
    COR_CHECK(corRestClientProxyFor(true, "a", &route) == false);                 // the other one is not set
  }

  COR_CHECK(set(""));
  COR_CHECK(corRestClientProxyFor(false, "a", &route) == false);
}



COR_TEST(urlsMalformed)
{
  static const char* v[] =
  {
    "https://p", "socks5://p:1", "http://", "http://:80", "http://p:", "http://p:0", "http://p:65536", "http://p:8x", "http://[::1", "http://[::1]x", "http://[::1]:x",
    "http://p:-1", "http://p: 1", "http://[]"
  };
  char longOne[700];

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    if (set(v[ix]))
      printf("  taken: %s\n", v[ix]);
    COR_CHECK(set(v[ix]) == false);
    COR_CHECK(err[0] != 0);
  }

  snprintf(longOne, sizeof(longOne), "http://u:%0400d@h", 1);
  COR_CHECK(set(longOne) == false);
  snprintf(longOne, sizeof(longOne), "http://%0300d", 1);
  COR_CHECK(set(longOne) == false);
  snprintf(longOne, sizeof(longOne), "http://[%0300d]", 1);
  COR_CHECK(set(longOne) == false);

  COR_CHECK(set("https://u:secret@h") == false);
  COR_CHECK(strstr(err, "secret") == NULL);

  COR_CHECK(corRestClientProxySet("http://p", "ftp://q", NULL, err, sizeof(err)) == false);
  COR_CHECK(corRestClientProxyFor(false, "a", &route) == false);                  // neither
}



COR_TEST(noProxy)
{
  static const struct { const char* list; const char* host; bool direct; } v[] =
  {
    { "",                    "a",               false },
    { "*",                   "a",               true  },
    { "a",                   "a",               true  },
    { "A",                   "a",               true  },
    { "b, a",                "a",               true  },
    { "b a ",                "a",               true  },
    { "example.org",         "x.example.org",   true  },
    { ".example.org",        "x.example.org",   true  },
    { ".example.org",        "example.org",     true  },
    { "example.org",         "anexample.org",   false },
    { "example.org",         "org",             false },
    { "a:8080",              "a",               true  },
    { "10.0.0.1",            "10.0.0.1",        true  },
    { "::1",                 "::1",             true  },
    { "[::1]",               "::1",             true  },
    { "[::1]:80",            "::1",             true  },
    { "::2,,",               "::1",             false },
    { ".",                   "a",               false }
  };

  for (unsigned int ix = 0; ix < sizeof(v) / sizeof(v[0]); ix++)
  {
    COR_CHECK(corRestClientProxySet("http://p", "http://q", v[ix].list, err, sizeof(err)));
    if (corRestClientProxyFor(true, v[ix].host, &route) == v[ix].direct)
      printf("  '%s' for %s\n", v[ix].list, v[ix].host);
    COR_CHECK_INT(corRestClientProxyFor(true,  v[ix].host, &route), !v[ix].direct);
    COR_CHECK_INT(corRestClientProxyFor(false, v[ix].host, &route), !v[ix].direct);
  }
  corRestClientProxySet(NULL, NULL, NULL, err, sizeof(err));
}



COR_TEST(fromEnv)
{
  static const char* v[] = { "http_proxy", "HTTP_PROXY", "https_proxy", "HTTPS_PROXY", "no_proxy", "NO_PROXY" };

  for (int ix = 0; ix < 6; ix++)
    unsetenv(v[ix]);

  COR_CHECK(corRestClientProxyFromEnv(err, sizeof(err)));
  COR_CHECK(corRestClientProxyFor(false, "a", &route) == false);

  setenv("http_proxy",  "", 1);
  setenv("HTTP_PROXY",  "http://one:1", 1);
  setenv("https_proxy", "http://two:2", 1);
  setenv("HTTPS_PROXY", "http://three:3", 1);
  setenv("NO_PROXY",    "b", 1);
  COR_CHECK(corRestClientProxyFromEnv(err, sizeof(err)));
  COR_CHECK(corRestClientProxyFor(false, "a", &route));
  COR_CHECK_STR(route.host, "one");
  COR_CHECK(corRestClientProxyFor(true, "a", &route));
  COR_CHECK_STR(route.host, "two");
  COR_CHECK(corRestClientProxyFor(true, "b", &route) == false);

  setenv("https_proxy", "ftp://x", 1);
  COR_CHECK(corRestClientProxyFromEnv(err, sizeof(err)) == false);
  corRestClientProxySet(NULL, NULL, NULL, err, sizeof(err));
}



static void routeSet(unsigned short port, const char* auth)
{
  memset(&route, 0, sizeof(route));
  strcpy(route.host, "127.0.0.1");
  strcpy(route.auth, auth);
  route.port = port;
  err[0]     = 0;
}

static int tunnel(unsigned short port, const char* host, int timeoutMs)
{
  int fd = peerConnect(port);
  int r;

  routeSet(port, "Basic x");
  r = corRestClientProxyTunnel(fd, host, 443, &route, timeoutMs, err, sizeof(err));

  if (r == 0)                                                                     // what follows the answer is still there
  {
    char buf[4] = "";

    COR_CHECK_INT(peerRead(fd, buf, 3, 1000), 3);
    COR_CHECK_STR(buf, "TLS");
  }

  close(fd);
  return r;
}

COR_TEST(tunnels)
{
  static char             longAnswer[6000];
  static const PeerAnswer answers[] =
  {
    { "HTTP/1.1 200 Connection established\r\nVia: x\r\n\r\nTLS", PeerNext, NULL, 0, 1 },
    { "HTTP/1.0 204 x\r\n\r\nTLS" },
    { "HTTP/1.1 407 Proxy Authentication Required\r\n\r\n" },
    { "HTTP/1.1\r\n\r\n" },
    { "SSH-2.0 200\r\n\r\n" },
    { "HTTP/1.1 200 half", PeerClose },
    { longAnswer },
    { "HTTP/1.1 200 half", PeerMute }
  };
  char                    longHost[1200];

  memset(longAnswer, 'x', sizeof(longAnswer) - 1);

  unsigned short port = peerStart(answers, 8);

  COR_CHECK_INT(tunnel(port, "a.b", 2000), 0);
  COR_CHECK_STR(peerRequest(0), "CONNECT a.b:443 HTTP/1.1\r\nHost: a.b:443\r\nProxy-Authorization: Basic x\r\n\r\n");
  COR_CHECK_INT(tunnel(port, "::1", 2000), 0);
  COR_CHECK_STR(peerRequest(1), "CONNECT [::1]:443 HTTP/1.1\r\nHost: [::1]:443\r\nProxy-Authorization: Basic x\r\n\r\n");
  COR_CHECK_INT(tunnel(port, "a", 2000), -1);
  COR_CHECK(has(err, "CONNECT a:443 refused - HTTP/1.1 407 Proxy Authentication Required"));
  COR_CHECK_INT(tunnel(port, "a", 2000), -1);
  COR_CHECK_INT(tunnel(port, "a", 2000), -1);
  COR_CHECK_INT(tunnel(port, "a", 2000), -1);
  COR_CHECK(has(err, "closed while answering CONNECT"));
  COR_CHECK_INT(tunnel(port, "a", 2000), -1);
  COR_CHECK(has(err, "too long"));

  long long start = peerNowMs();
  COR_CHECK_INT(tunnel(port, "a", 200), -1);
  COR_CHECK(has(err, "no answer to CONNECT (timeout)"));
  COR_CHECK(peerNowMs() - start < 1500);

  memset(longHost, 'h', sizeof(longHost));
  longHost[sizeof(longHost) - 1] = 0;
  COR_CHECK_INT(tunnel(port, longHost, 200), -1);
  COR_CHECK(has(err, "does not fit"));
  peerStop();
}



//
// Through the proxy with both engines: http with the absolute URI, https in a tunnel
//
COR_TEST(engines)
{
  static const PeerAnswer answers[] = { { "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nab", PeerNext }, { "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\ncd", PeerNext },
                                        { "HTTP/1.1 502 Bad Gateway\r\n\r\n", PeerClose }, { "HTTP/1.1 502 Bad Gateway\r\n\r\n", PeerClose },
                                        { "HTTP/1.1 200 Here you are\r\n\r\n", PeerClose }, { "HTTP/1.1 200 Here you are\r\n\r\n", PeerClose } };
  CorRestClientRequest    req;
  CorRestClientResponse   resp;
  unsigned short          port = peerStart(answers, 6);
  char                    proxy[100];
  static const char*      urlV[] = { "http://a.example.org/x?y=z", "https://a.example.org/", "https://a.example.org/" };

  snprintf(proxy, sizeof(proxy), "http://u:p@127.0.0.1:%d", port);
  COR_CHECK(corRestClientProxySet(proxy, proxy, NULL, err, sizeof(err)));

  for (int ix = 0; ix < 3; ix++)
  {
    corRestClientRequestInit(&req, CorVerbGet, urlV[ix], NULL);
    corRestClientRequestTimeout(&req, 10000, 10000);
    COR_CHECK_INT(corRestClientSend(&req, &resp), (ix == 0)? 0 : CORR_ERR_CONNECT);
    if (ix == 0)
      COR_CHECK_STR(resp.body, "ab");
    else
      COR_CHECK(has(resp.errorDetail, (ix == 1)? "refused - HTTP/1.1 502 Bad Gateway" : "TLS with a.example.org failed"));
    corRestClientResponseCleanup(&resp);

    CorRestClientMulti* multiP = corRestClientMultiCreate(1);

    corRestClientMultiAdd(multiP, CorVerbGet, urlV[ix], NULL, 0, NULL, 0, NULL, NULL);
    corRestClientMultiPerform(multiP, 10000);

    CorRestClientResponse* respP = corRestClientMultiResponse(multiP, 0);

    COR_CHECK_INT(respP->error, (ix == 0)? 0 : CORR_ERR_CONNECT);
    if (ix == 0)
      COR_CHECK_STR((respP->body != NULL)? respP->body : "", "cd");
    else
      COR_CHECK(has(respP->errorDetail, (ix == 1)? "refused - HTTP/1.1 502 Bad Gateway" : "TLS with a.example.org failed"));
    corRestClientMultiDestroy(multiP);
  }

  COR_CHECK_STR(peerRequest(0), "GET http://a.example.org/x?y=z HTTP/1.1\r\nProxy-Authorization: Basic dTpw\r\nHost: a.example.org\r\nUser-Agent: Cor/1.0\r\n\r\n");
  peerStop();

  //
  // The proxy is not there
  //
  for (int ix = 0; ix < 2; ix++)
  {
    corRestClientRequestInit(&req, CorVerbGet, urlV[ix], NULL);
    COR_CHECK_INT(corRestClientSend(&req, &resp), CORR_ERR_CONNECT);
    COR_CHECK(has(resp.errorDetail, "Connection to the proxy 127.0.0.1:"));

    CorRestClientMulti* multiP = corRestClientMultiCreate(1);

    corRestClientMultiAdd(multiP, CorVerbGet, urlV[ix], NULL, 0, NULL, 0, NULL, NULL);
    corRestClientMultiPerform(multiP, 10000);
    COR_CHECK_INT(corRestClientMultiResponse(multiP, 0)->error, CORR_ERR_CONNECT);
    COR_CHECK(has(corRestClientMultiResponse(multiP, 0)->errorDetail, "Connection to the proxy 127.0.0.1:"));
    corRestClientMultiDestroy(multiP);
  }
  corRestClientProxySet(NULL, NULL, NULL, err, sizeof(err));
}



#if defined(__linux__)    // mocks
static int     sendCalls;
static ssize_t sendOdd(int fd, const void* buf, size_t len, int flags)            // interrupted, then a byte a time
{
  if (++sendCalls == 1)
  {
    errno = EINTR;
    return -1;
  }
  return __real_send(fd, buf, 1, flags);
}
static ssize_t sendFails(int fd, const void* buf, size_t len, int flags)          { errno = EPIPE; return -1; }

COR_TEST(tunnelSend)
{
  static const PeerAnswer answers[] = { { "HTTP/1.1 200 OK\r\n\r\nTLS" } };
  unsigned short          port      = peerStart(answers, 1);

  sendMock = sendOdd;
  COR_CHECK_INT(tunnel(port, "a", 2000), 0);
  sendMock = sendFails;
  COR_CHECK_INT(tunnel(port, "a", 2000), -1);
  COR_CHECK(has(err, "CONNECT not sent (Broken pipe)"));
  sendMock = NULL;
  peerStop();

  //
  // No room, and nobody who makes any
  //
  int         fdV[2];
  static char full[100000];

  socketpair(AF_UNIX, SOCK_STREAM, 0, fdV);
  while (send(fdV[0], full, sizeof(full), MSG_DONTWAIT) > 0)
    ;
  while (send(fdV[0], full, 1, MSG_DONTWAIT) > 0)
    ;
  routeSet(1, "");
  COR_CHECK_INT(corRestClientProxyTunnel(fdV[0], "a", 443, &route, 50, err, sizeof(err)), -1);
  COR_CHECK(has(err, "CONNECT not sent (timeout)"));
  close(fdV[0]);
  close(fdV[1]);
}
#endif  // mocks


#endif  // COR_WITH_CLIENT_PROXY
