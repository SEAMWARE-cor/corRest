//
// FILE            corRestClientTlsTest.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// TLS of the client: the certificate, the pin, a peer that fails at every step
//
#include <errno.h>                                // errno, EAGAIN
#include <fcntl.h>                                // fcntl
#include <pthread.h>                              // pthread_create
#include <stdio.h>                                // fopen, snprintf
#include <stdlib.h>                               // calloc, free, setenv, mkdtemp
#include <string.h>                               // memset, strstr
#include <unistd.h>                               // close, unlink, rmdir

#include <openssl/err.h>                          // ERR_raise
#include <openssl/ssl.h>                          // SSL_get_shutdown

#include "corBase/corUnitTest.h"                  // COR_TEST, COR_CHECK*
#include "corRest/corRestClient.h"

#include "mocks.h"                                // SSL_newMock, ...
#include "peer.h"                                 // peerTlsStart, ...

#define OK(body)  "HTTP/1.1 200 OK\r\nContent-Length: " body

static const PeerAnswer      okV[] = { { OK("2\r\n\r\nab"), PeerNext, "/" } };
static CorRestClientRequest  req;
static CorRestClientResponse resp;
static unsigned short        port;



static int sendTo(const char* host)
{
  char url[100];

  snprintf(url, sizeof(url), "https://%s:%d/", host, port);
  corRestClientInit(4, 30, NULL);                                                 // no connection of the one before
  corRestClientRequestInit(&req, CorVerbGet, url, NULL);
  corRestClientRequestTimeout(&req, 10000, 10000);

  int r = corRestClientSend(&req, &resp);

  corRestClientResponseCleanup(&resp);
  req.url = NULL;
  return r;
}

static void end(void)
{
  corRestClientInit(1, 1, NULL);
  peerStop();
}



//
// The certificate against the CA store, and the name in it
//
COR_TEST(certificate)
{
  char  dir[] = "/tmp/corRestXXXXXX";
  char  file[64];
  char* certPem;

  peerCertificate(&certPem, NULL, NULL);
  COR_CHECK(mkdtemp(dir) != NULL);
  snprintf(file, sizeof(file), "%s/ca.pem", dir);
  FILE* fP = fopen(file, "w");
  fputs(certPem, fP);
  fclose(fP);
  free(certPem);
  setenv("SSL_CERT_FILE", file, 1);

  port = peerTlsStart(okV, 1);
  COR_CHECK_INT(sendTo("localhost"), 0);
  COR_CHECK_STR(peerServerName(), "localhost");
  COR_CHECK_INT(sendTo("127.0.0.1"), 0);
  COR_CHECK_STR(peerServerName(), "");                                            // RFC 6066 § 3: no addresses there
  COR_CHECK_INT(sendTo("127.0.0.2"), CORR_ERR_CONNECT);                           // refused, or not the name of the certificate
  unlink(file);
  rmdir(dir);
  end();
}



//
// Not one of a CA - the switch works for the next connection, whatever came before it
//
COR_TEST(insecure)
{
  port = peerTlsStart(okV, 1);
  COR_CHECK_INT(sendTo("127.0.0.1"), CORR_ERR_CONNECT);
  COR_CHECK_STR(resp.errorDetail, "TLS with 127.0.0.1 failed");
  corRestClientTlsInsecureSet(true);
  COR_CHECK_INT(sendTo("127.0.0.1"), 0);
  corRestClientTlsInsecureSet(false);
  COR_CHECK_INT(sendTo("127.0.0.1"), CORR_ERR_CONNECT);
  end();
}



COR_TEST(pin)
{
  char sha256[100];

  peerCertificate(NULL, NULL, sha256);
  port = peerTlsStart(okV, 1);

  COR_CHECK(corRestClientTlsPinSet(sha256));
  COR_CHECK_INT(sendTo("127.0.0.1"), 0);

  COR_CHECK(corRestClientTlsPinSet("0123") == false);
  sha256[7] = 'g';
  COR_CHECK(corRestClientTlsPinSet(sha256) == false);
  COR_CHECK_INT(sendTo("127.0.0.1"), 0);                                          // the pin unchanged

  sha256[7] = '0';
  sha256[8] = (sha256[8] == '0')? '1' : '0';
  COR_CHECK(corRestClientTlsPinSet(sha256));
  COR_CHECK_INT(sendTo("127.0.0.1"), CORR_ERR_CONNECT);

  COR_CHECK(corRestClientTlsPinSet(""));
  COR_CHECK_INT(sendTo("127.0.0.1"), CORR_ERR_CONNECT);                           // the CA store again
  corRestClientTlsInsecureSet(true);
  COR_CHECK(corRestClientTlsPinSet(NULL));
  COR_CHECK_INT(sendTo("127.0.0.1"), 0);
  end();
}



//
// An error that something else left in the thread's OpenSSL queue is not the connection's
//
COR_TEST(oldErrorInQueue)
{
  port = peerTlsStart(okV, 1);
  corRestClientTlsInsecureSet(true);
  ERR_raise(ERR_LIB_RSA, 104);
  COR_CHECK_INT(sendTo("127.0.0.1"), 0);

  CorRestClientConn* conn;

  corRestClientInit(4, 30, NULL);
  corRestClientRequestInit(&req, CorVerbGet, "x", NULL);
  char url[100];
  snprintf(url, sizeof(url), "https://127.0.0.1:%d/", port);
  req.url = url;
  COR_CHECK_INT(corRestClientSend(&req, &resp), 0);
  corRestClientResponseCleanup(&resp);

  conn = corRestClientPoolGet("127.0.0.1", port, true);
  COR_CHECK(conn != NULL);
  if (conn != NULL)
  {
    char buf[10];

    ERR_raise(ERR_LIB_RSA, 104);
    COR_CHECK_INT(corRestClientTlsRead(conn, buf, sizeof(buf)), -1);              // nothing there: not a failure
    COR_CHECK_INT(errno, EAGAIN);
    ERR_raise(ERR_LIB_RSA, 104);
    COR_CHECK_INT(corRestClientTlsWrite(conn, "GET", 3), 3);
    COR_CHECK_INT(corRestClientTlsPending(conn), 0);
    corRestClientPoolPut(conn);
  }
  end();
}



//
// A peer that accepts the connection and does not answer the handshake: the connect timeout, in all
//
COR_TEST(handshakeTimeout)
{
  int       fd    = peerListen(&port);
  long long start = peerNowMs();

  corRestClientTlsInsecureSet(true);
  corRestClientRequestInit(&req, CorVerbGet, "x", NULL);
  char url[100];
  snprintf(url, sizeof(url), "https://127.0.0.1:%d/", port);
  req.url = url;
  corRestClientRequestTimeout(&req, 200, 200);
  COR_CHECK_INT(corRestClientSend(&req, &resp), CORR_ERR_CONNECT);
  COR_CHECK(peerNowMs() - start < 9000);
  close(fd);
}



COR_TEST(notTls)
{
  static const PeerAnswer refuseV[] = { { NULL, PeerRefuse }, { NULL, PeerRefuse } };

  port = peerStart(refuseV, 2);
  corRestClientTlsInsecureSet(true);
  COR_CHECK_INT(sendTo("127.0.0.1"), CORR_ERR_CONNECT);                           // closed without an answer
  end();
}



//
// The end of the stream: said by the peer (0), or not (an error)
//
COR_TEST(endOfStream)
{
  static const PeerAnswer answers[] = { { "HTTP/1.0 200 OK\r\n\r\nto the end", PeerClose, "/" }, };
  CorRestClientConn       conn;
  char                    buf[10];

  port = peerTlsStart(answers, 1);
  corRestClientTlsInsecureSet(true);
  COR_CHECK_INT(sendTo("127.0.0.1"), 0);

  memset(&conn, 0, sizeof(conn));                                                 // no TLS on it
  COR_CHECK_INT(corRestClientTlsRead(&conn, buf, 1), -1);
  COR_CHECK_INT(errno, ENOTCONN);
  COR_CHECK_INT(corRestClientTlsWrite(&conn, buf, 1), -1);
  COR_CHECK_INT(errno, ENOTCONN);
  COR_CHECK_INT(corRestClientTlsPending(&conn), 0);
  corRestClientTlsClose(&conn);

  memset(&conn, 0, sizeof(conn));
  conn.fd = peerConnect(port);
  strcpy(conn.host, "127.0.0.1");
  COR_CHECK_INT(corRestClientTlsConnect(&conn), 0);
  SSL_shutdown((SSL*) conn.ssl);
  COR_CHECK_INT(corRestClientTlsWrite(&conn, "x", 1), -1);                        // after its own end
  COR_CHECK(errno != EAGAIN);
  shutdown(conn.fd, SHUT_RDWR);
  while (corRestClientTlsRead(&conn, buf, sizeof(buf)) > 0)
    ;
  corRestClientTlsClose(&conn);
  close(conn.fd);
  end();
}



static void* initThread(void* arg)
{
  return (void*) (long) corRestClientTlsInit();
}

COR_TEST(initFromThreads)
{
  pthread_t tidV[8];
  void*     r;

  for (int ix = 0; ix < 8; ix++)
    pthread_create(&tidV[ix], NULL, initThread, NULL);
  for (int ix = 0; ix < 8; ix++)
  {
    pthread_join(tidV[ix], &r);
    COR_CHECK(r == NULL);
  }
}



#if defined(__linux__)    // mocks
static SSL_CTX* noCtx(const SSL_METHOD* methodP)   { return NULL; }
static SSL*     noSsl(SSL_CTX* ctxP)               { return NULL; }
static int      noFd(SSL* sslP, int fd)            { return 0; }

COR_TEST(opensslRefuses)
{
  CorRestClientConn conn;

  memset(&conn, 0, sizeof(conn));
  strcpy(conn.host, "a");
  SSL_CTX_newMock = noCtx;
  COR_CHECK_INT(corRestClientTlsConnect(&conn), -1);
  SSL_CTX_newMock = NULL;
  SSL_newMock = noSsl;
  COR_CHECK_INT(corRestClientTlsConnect(&conn), -1);
  SSL_newMock = NULL;
  SSL_set_fdMock = noFd;
  COR_CHECK_INT(corRestClientTlsConnect(&conn), -1);
  SSL_set_fdMock = NULL;
  COR_CHECK(conn.ssl == NULL);
}
#endif  // mocks
