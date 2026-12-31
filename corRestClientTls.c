//
// FILE            corRestClientTls.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// TLS support for the HTTP client.
//

#include <arpa/inet.h>                           // inet_pton
#include <ctype.h>                               // isxdigit
#include <errno.h>                               // errno, EAGAIN, EPIPE, EPROTO, ...
#include <poll.h>                                // POLLIN, POLLOUT
#include <pthread.h>                             // pthread_mutex_t
#include <stdbool.h>                             // bool
#include <stdio.h>                               // sscanf
#include <string.h>                              // memcmp, memcpy, strlen
#include <time.h>                                // clock_gettime

#include <openssl/ssl.h>                         // SSL_*, SSL_CTX_*
#include <openssl/err.h>                         // ERR_*
#include <openssl/evp.h>                         // EVP_sha256, EVP_MAX_MD_SIZE
#include <openssl/x509.h>                        // X509_digest

#include "corRest/corRestWait.h"                // corRestWaitFd
#include "corRest/corRestClient.h"                 // CorRestClientConn



// -----------------------------------------------------------------------------
//
// Global SSL context (one per process)
//
static SSL_CTX*         sslCtx      = NULL;
static pthread_mutex_t  sslCtxMutex = PTHREAD_MUTEX_INITIALIZER;



// -----------------------------------------------------------------------------
//
// corRestClientTlsInsecure - skip peer/host verification on outbound TLS
//
// Off by default (certificates are verified against the system CA store). When
// the broker is started with --insecureNotif this is turned on, so notifications
// and forwards to TLS endpoints accept self-signed certificates — the common
// case for an endpoint inside a trusted/firewalled network.
//
static bool insecure = false;

void corRestClientTlsInsecureSet(bool onoff)
{
  insecure = onoff;
}



// -----------------------------------------------------------------------------
//
// corRestClientTlsPinSet - trust ONE certificate, by its SHA-256 (64 hex digits; NULL or "": none)
//
// For a client that talks to one server whose certificate is its own - self-signed, no CA vouches for it, its
// name not the one the client uses (a home hub's broker reached at localhost). With a pin, every outbound TLS
// connection of the process is checked against it INSTEAD of the CA store and the host name: the leaf
// certificate's SHA-256 must be the pinned one, or the handshake fails. Process-wide, as insecure. false: not
// 64 hex digits (the pin unchanged).
//
static unsigned char pin[32];
static bool          pinned = false;

bool corRestClientTlsPinSet(const char* sha256hex)
{
  if ((sha256hex == NULL) || (sha256hex[0] == 0))
  {
    pinned = false;
    return true;
  }

  unsigned char bytes[32];

  if (strlen(sha256hex) != 64)
    return false;

  for (int ix = 0; ix < 32; ix++)
  {
    unsigned int b;
    char         hex[3] = { sha256hex[ix * 2], sha256hex[ix * 2 + 1], 0 };

    if ((isxdigit((unsigned char) hex[0]) == 0) || (isxdigit((unsigned char) hex[1]) == 0) || (sscanf(hex, "%2x", &b) != 1))
      return false;
    bytes[ix] = (unsigned char) b;
  }

  memcpy(pin, bytes, sizeof(pin));
  pinned = true;
  return true;
}



// -----------------------------------------------------------------------------
//
// pinMatches - the peer's leaf certificate is the pinned one
//
static bool pinMatches(SSL* ssl)
{
  X509* certP = SSL_get1_peer_certificate(ssl);

  if (certP == NULL)
    return false;

  unsigned char md[EVP_MAX_MD_SIZE];
  unsigned int  mdLen = 0;
  bool          same  = (X509_digest(certP, EVP_sha256(), md, &mdLen) == 1) && (mdLen == sizeof(pin)) && (memcmp(md, pin, sizeof(pin)) == 0);

  X509_free(certP);
  return same;
}



// -----------------------------------------------------------------------------
//
// corRestClientTlsInit - Create global SSL_CTX, load system CA certs
//
// The first TLS connection does it, if nobody has. The context is seen by other threads when it is complete.
//
int corRestClientTlsInit(void)
{
  int r = 0;

  pthread_mutex_lock(&sslCtxMutex);

  if (sslCtx == NULL)
  {
    SSL_CTX* ctxP = SSL_CTX_new(TLS_client_method());

    if (ctxP != NULL)
    {
      SSL_CTX_set_default_verify_paths(ctxP);    // without them, only a pinned or an unverified certificate is trusted
      SSL_CTX_set_min_proto_version(ctxP, TLS1_2_VERSION);
      SSL_CTX_set_options(ctxP, SSL_OP_NO_RENEGOTIATION);
      SSL_CTX_set_mode(ctxP, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
      sslCtx = ctxP;
    }
    else
      r = -1;
  }

  pthread_mutex_unlock(&sslCtxMutex);

  return r;
}



// -----------------------------------------------------------------------------
//
// tlsWant - what a call of OpenSSL that did not succeed waits for: POLLIN or POLLOUT; 0: the peer has ended the stream;
//           -1: it failed, errno says why
//
static int tlsWant(SSL* ssl, int r)
{
  int savedErrno = errno;
  int err        = SSL_get_error(ssl, r);

  if (err == SSL_ERROR_WANT_READ)
    return POLLIN;
  if (err == SSL_ERROR_WANT_WRITE)
    return POLLOUT;
  if (err == SSL_ERROR_ZERO_RETURN)
    return 0;

  //
  // Never EAGAIN: the caller would wait for a socket that has nothing to say
  //
  errno = ((err == SSL_ERROR_SYSCALL) && (savedErrno != 0) && (savedErrno != EAGAIN) && (savedErrno != EWOULDBLOCK))? savedErrno : EPROTO;
  return -1;
}



// -----------------------------------------------------------------------------
//
// corRestClientTlsStart - a TLS client on an existing connection, its handshake not begun
//
// The name of the server goes with the handshake (SNI) unless it is an address: RFC 6066 § 3 has no addresses there,
// and there are servers that refuse them.
//
int corRestClientTlsStart(CorRestClientConn* conn)
{
  unsigned char address[16];

  if (corRestClientTlsInit() != 0)
    return -1;

  SSL* ssl = SSL_new(sslCtx);
  if (ssl == NULL)
    return -1;

  if ((inet_pton(AF_INET, conn->host, address) != 1) && (inet_pton(AF_INET6, conn->host, address) != 1))
    SSL_set_tlsext_host_name(ssl, conn->host);

  if (pinned || insecure)
    SSL_set_verify(ssl, SSL_VERIFY_NONE, NULL);   // pinned: the pin decides, after the handshake - not the CA store, not the name
  else
  {
    SSL_set_verify(ssl, SSL_VERIFY_PEER, NULL);
    SSL_set1_host(ssl, conn->host);
  }

  if (SSL_set_fd(ssl, conn->fd) != 1)
  {
    SSL_free(ssl);
    return -1;
  }

  conn->ssl = ssl;
  return 0;
}



// -----------------------------------------------------------------------------
//
// corRestClientTlsHandshake - the handshake, as far as it goes without a wait
//
int corRestClientTlsHandshake(CorRestClientConn* conn)
{
  SSL* ssl = (SSL*) conn->ssl;

  ERR_clear_error();                              // SSL_get_error looks at the thread's queue: only this call's errors there
  errno = 0;

  int r = SSL_connect(ssl);

  if (r == 1)
  {
    if ((pinned == false) || pinMatches(ssl))
      return 0;
    errno = EPROTO;
    return -1;
  }

  int want = tlsWant(ssl, r);

  if (want == 0)
    errno = ECONNRESET;
  return (want == 0)? -1 : want;
}



// -----------------------------------------------------------------------------
//
// corRestClientTlsConnect - Perform TLS handshake on an existing connection
//
// The socket is non-blocking: the handshake waits for it through corRestWaitFd - a poll() on a
// thread, a yield inside a coroutine - as long as OpenSSL asks for more, and connectTimeoutMs in all.
//
int corRestClientTlsConnect(CorRestClientConn* conn)
{
  if (corRestClientTlsStart(conn) != 0)
    return -1;

  struct timespec start;
  struct timespec now;
  int             timeoutMs = (conn->connectTimeoutMs > 0)? conn->connectTimeoutMs : 10000;
  int             want;

  clock_gettime(CLOCK_MONOTONIC, &start);

  while ((want = corRestClientTlsHandshake(conn)) > 0)
  {
    clock_gettime(CLOCK_MONOTONIC, &now);

    long long left = timeoutMs - ((now.tv_sec - start.tv_sec) * 1000LL + (now.tv_nsec - start.tv_nsec) / 1000000);

    if ((left <= 0) || (corRestWaitFd(conn->fd, want, (int) left, NULL) <= 0))
    {
      errno = ETIMEDOUT;
      want  = -1;
      break;
    }
  }

  if (want == 0)
    return 0;

  SSL_free((SSL*) conn->ssl);
  conn->ssl = NULL;
  return -1;
}



// -----------------------------------------------------------------------------
//
// corRestClientTlsRead - Read from TLS connection: the bytes read, 0 at the end of the stream, -1 as read() (errno)
//
// 0 only when the peer has said that the stream ends. EAGAIN: nothing yet - wait for the socket to be readable.
//
int corRestClientTlsRead(CorRestClientConn* conn, char* buf, int len)
{
  SSL* ssl = (SSL*)conn->ssl;
  if (ssl == NULL)
  {
    errno = ENOTCONN;
    return -1;
  }

  ERR_clear_error();
  errno = 0;

  int r = SSL_read(ssl, buf, len);

  if (r > 0)
    return r;

  int want = tlsWant(ssl, r);

  if (want > 0)
    errno = EAGAIN;

  return (want == 0)? 0 : -1;
}



// -----------------------------------------------------------------------------
//
// corRestClientTlsWrite - Write to TLS connection: the bytes written, or -1 as send() (errno)
//
// EAGAIN: no room - wait for the socket to be writable. The next call may come with the same bytes in another buffer.
//
int corRestClientTlsWrite(CorRestClientConn* conn, const char* buf, int len)
{
  SSL* ssl = (SSL*)conn->ssl;
  if (ssl == NULL)
  {
    errno = ENOTCONN;
    return -1;
  }

  ERR_clear_error();
  errno = 0;

  int r = SSL_write(ssl, buf, len);

  if (r > 0)
    return r;

  int want = tlsWant(ssl, r);

  if (want > 0)
    errno = EAGAIN;
  else if (want == 0)
    errno = EPIPE;

  return -1;
}



// -----------------------------------------------------------------------------
//
// corRestClientTlsPending - bytes OpenSSL holds already decrypted: a read needs no wait for the socket
//
int corRestClientTlsPending(CorRestClientConn* conn)
{
  return (conn->ssl != NULL) ? SSL_pending((SSL*) conn->ssl) : 0;
}



// -----------------------------------------------------------------------------
//
// corRestClientTlsClose - Shut down TLS and free SSL handle
//
void corRestClientTlsClose(CorRestClientConn* conn)
{
  SSL* ssl = (SSL*)conn->ssl;
  if (ssl == NULL)
    return;

  ERR_clear_error();
  SSL_shutdown(ssl);
  ERR_clear_error();            // what a dead peer left there is nobody else's
  SSL_free(ssl);
  conn->ssl = NULL;
}
