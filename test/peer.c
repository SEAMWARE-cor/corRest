//
// FILE            peer.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include <arpa/inet.h>                  // htonl, htons
#include <fcntl.h>                      // fcntl
#include <netinet/in.h>                 // sockaddr_in
#include <poll.h>                       // poll
#include <pthread.h>                    // pthread_create, pthread_mutex_t
#include <signal.h>                     // signal
#include <stdio.h>                      // snprintf
#include <stdlib.h>                     // atoi, malloc
#include <string.h>                     // memset, memcpy, strstr
#include <strings.h>                    // strcasecmp
#include <sys/socket.h>                 // socket, bind, listen
#include <time.h>                       // clock_gettime, nanosleep
#include <unistd.h>                     // read, write, close
#ifdef __APPLE__
#include <libproc.h>                    // proc_pidfdinfo
#endif

#include <openssl/evp.h>                // EVP_EC_gen
#include <openssl/pem.h>                // PEM_write_bio_*
#include <openssl/ssl.h>                // SSL_*
#include <openssl/x509v3.h>             // X509V3_EXT_conf_nid

#include "peer.h"                       // Own interface



#define CONNS     64
#define REQUESTS  128

static const PeerAnswer* answerV;
static int               answers;
static int               answerNext;
static SSL_CTX*          tlsP;
static int               listenFd = -1;
static pthread_t         listenTid;
static pthread_t         connTidV[CONNS];
static int               connFdV[CONNS];
static int               conns;
static char*             requestV[REQUESTS];
static int               requests;
static char              serverName[256];
static bool              stopping;
static pthread_mutex_t   lock = PTHREAD_MUTEX_INITIALIZER;



long long peerNowMs(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}



void peerSleepMs(int ms)
{
  struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

  nanosleep(&ts, NULL);
}



static int listenOn(in_addr_t address, unsigned short* portP)
{
  int                fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in addr;
  socklen_t          len = sizeof(addr);

  memset(&addr, 0, sizeof(addr));
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(address);

  if ((bind(fd, (struct sockaddr*) &addr, sizeof(addr)) != 0) || (listen(fd, 64) != 0) || (getsockname(fd, (struct sockaddr*) &addr, &len) != 0))
  {
    perror("peerListen");
    exit(1);
  }

  *portP = ntohs(addr.sin_port);
  return fd;
}



int peerListen(unsigned short* portP)    { return listenOn(INADDR_LOOPBACK, portP); }
int peerListenAny(unsigned short* portP) { return listenOn(INADDR_ANY, portP);      }



unsigned short peerFull(void)
{
  struct sockaddr_in addr;
  unsigned short     port;
  int                fd = peerListen(&port);

  listen(fd, 0);
  memset(&addr, 0, sizeof(addr));
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port        = htons(port);

  for (int ix = 0; ix < 4; ix++)
  {
    int c = socket(AF_INET, SOCK_STREAM, 0);

    fcntl(c, F_SETFL, O_NONBLOCK);
    if (connect(c, (struct sockaddr*) &addr, sizeof(addr)) != 0)
      peerSleepMs(5);
  }

  return port;
}



int peerConnect(unsigned short port)
{
  int                fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in addr;
  struct timeval     tv = { 5, 0 };

  memset(&addr, 0, sizeof(addr));
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port        = htons(port);

  if (connect(fd, (struct sockaddr*) &addr, sizeof(addr)) != 0)
  {
    perror("peerConnect");
    exit(1);
  }

  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  signal(SIGPIPE, SIG_IGN);
  return fd;
}



int peerRead(int fd, char* buf, int maxLen, int timeoutMs)
{
  int len = 0;

  while (len < maxLen)
  {
    struct pollfd pfd = { fd, POLLIN, 0 };

    if (poll(&pfd, 1, timeoutMs) <= 0)
      break;

    int n = (int) read(fd, &buf[len], maxLen - len);

    if (n <= 0)
      break;
    len += n;
  }

  return len;
}



//
// isListening - macOS has SO_ACCEPTCONN, but not for getsockopt (ENOPROTOOPT)
//
static bool isListening(int fd)
{
#ifdef __APPLE__
  struct socket_fdinfo info;

  if (proc_pidfdinfo(getpid(), fd, PROC_PIDFDSOCKETINFO, &info, sizeof(info)) != (int) sizeof(info))
    return false;
  return (info.psi.soi_kind == SOCKINFO_TCP) && (info.psi.soi_proto.pri_tcp.tcpsi_state == TSI_S_LISTEN);
#else
  int       listening = 0;
  socklen_t len       = sizeof(listening);

  return (getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &len) == 0) && (listening != 0);
#endif
}



unsigned short peerPort(const unsigned short* notV, int nots)
{
  for (int fd = 3; fd < 256; fd++)
  {
    struct sockaddr_storage addr;
    socklen_t               addrLen = sizeof(addr);

    if (isListening(fd) == false)
      continue;
    if (getsockname(fd, (struct sockaddr*) &addr, &addrLen) != 0)
      continue;

    unsigned short port = ntohs((addr.ss_family == AF_INET6)? ((struct sockaddr_in6*) &addr)->sin6_port : ((struct sockaddr_in*) &addr)->sin_port);
    bool           skip = false;

    for (int ix = 0; ix < nots; ix++)
      skip = skip || (notV[ix] == port);
    if (skip == false)
      return port;
  }

  return 0;
}



static char* bioString(BIO* bioP)
{
  char* data;
  long  len = BIO_get_mem_data(bioP, &data);
  char* s   = (char*) malloc(len + 1);

  memcpy(s, data, len);
  s[len] = 0;
  BIO_free(bioP);
  return s;
}



static X509*     certP;
static EVP_PKEY* keyP;

static void certificateCreate(void)
{
  if (certP != NULL)
    return;

  keyP  = EVP_EC_gen("P-256");
  certP = X509_new();

  X509_set_version(certP, 2);
  ASN1_INTEGER_set(X509_get_serialNumber(certP), 1);
  X509_gmtime_adj(X509_getm_notBefore(certP), -3600);
  X509_gmtime_adj(X509_getm_notAfter(certP), 3600);
  X509_set_pubkey(certP, keyP);
  X509_NAME_add_entry_by_txt(X509_get_subject_name(certP), "CN", MBSTRING_ASC, (const unsigned char*) "localhost", -1, -1, 0);
  X509_set_issuer_name(certP, X509_get_subject_name(certP));

  X509_EXTENSION* extP = X509V3_EXT_conf_nid(NULL, NULL, NID_subject_alt_name, "DNS:localhost,IP:127.0.0.1");

  X509_add_ext(certP, extP, -1);
  X509_EXTENSION_free(extP);
  X509_sign(certP, keyP, EVP_sha256());
}



void peerCertificate(char** certPemP, char** keyPemP, char* sha256)
{
  certificateCreate();

  if (certPemP != NULL)
  {
    BIO* bioP = BIO_new(BIO_s_mem());
    PEM_write_bio_X509(bioP, certP);
    *certPemP = bioString(bioP);
  }

  if (keyPemP != NULL)
  {
    BIO* bioP = BIO_new(BIO_s_mem());
    PEM_write_bio_PrivateKey(bioP, keyP, NULL, NULL, 0, NULL, NULL);
    *keyPemP = bioString(bioP);
  }

  if (sha256 != NULL)
  {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int  mdLen;

    X509_digest(certP, EVP_sha256(), md, &mdLen);
    for (unsigned int ix = 0; ix < mdLen; ix++)
      snprintf(&sha256[ix * 2], 3, "%02x", md[ix]);
  }
}



static int connRead(int fd, SSL* sslP, char* buf, int len)
{
  return (sslP != NULL)? SSL_read(sslP, buf, len) : (int) read(fd, buf, len);
}

static bool connWrite(int fd, SSL* sslP, const char* buf, int len)
{
  while (len > 0)
  {
    int n = (sslP != NULL)? SSL_write(sslP, buf, len) : (int) write(fd, buf, len);

    if (n <= 0)
      return false;
    buf += n;
    len -= n;
  }

  return true;
}



//
// requestRead - one request: its header, and the Content-Length bytes after it. NULL: the client closed
//
static char* requestRead(int fd, SSL* sslP)
{
  int   size = 64 * 1024;
  int   len  = 0;
  char* buf  = (char*) malloc(size + 1);

  while (true)
  {
    int n = connRead(fd, sslP, &buf[len], (len < size)? size - len : 0);

    if (n <= 0)
    {
      free(buf);
      return NULL;
    }

    len += n;
    buf[len] = 0;

    char* endP = strstr(buf, "\r\n\r\n");
    char* clP  = strstr(buf, "Content-Length: ");
    int   body = ((clP != NULL) && (endP != NULL) && (clP < endP))? atoi(&clP[16]) : 0;

    if ((endP != NULL) && (len >= (int) (endP + 4 - buf) + body))
      return buf;

    if (len + 1 >= size)
    {
      size *= 2;
      buf   = (char*) realloc(buf, size + 1);
    }
  }
}



static const PeerAnswer* answerFor(const char* request)
{
  for (int ix = 0; ix < answers; ix++)
  {
    const char* path = answerV[ix].path;

    if ((path != NULL) && (request != NULL))
    {
      const char* p = strchr(request, ' ');

      if ((p != NULL) && (strncmp(&p[1], path, strlen(path)) == 0) && (p[1 + strlen(path)] == ' '))
        return &answerV[ix];
    }
  }

  while (answerNext < answers)
  {
    if (answerV[answerNext].path == NULL)
      return &answerV[answerNext++];
    ++answerNext;
  }

  return NULL;
}



static void* connServe(void* arg)
{
  int  ix   = (int) (long) arg;
  int  fd   = connFdV[ix];
  SSL* sslP = NULL;
  bool mute = false;

  if (tlsP != NULL)
  {
    sslP = SSL_new(tlsP);
    SSL_set_fd(sslP, fd);
    if (SSL_accept(sslP) != 1)
    {
      SSL_free(sslP);
      sslP = NULL;
      goto done;
    }

    const char* name = SSL_get_servername(sslP, TLSEXT_NAMETYPE_host_name);

    pthread_mutex_lock(&lock);
    snprintf(serverName, sizeof(serverName), "%s", (name != NULL)? name : "");
    pthread_mutex_unlock(&lock);
  }

  while (true)
  {
    pthread_mutex_lock(&lock);
    if ((answerNext < answers) && (answerV[answerNext].then == PeerRefuse))
    {
      ++answerNext;
      pthread_mutex_unlock(&lock);
      break;
    }
    pthread_mutex_unlock(&lock);

    char* request = requestRead(fd, sslP);

    if (request == NULL)
      break;

    pthread_mutex_lock(&lock);
    if (requests < REQUESTS)
      requestV[requests++] = request;
    else
      free(request);

    const PeerAnswer* aP = mute? NULL : answerFor(request);
    pthread_mutex_unlock(&lock);

    if (aP == NULL)
      continue;

    if (aP->delayMs != 0)
      peerSleepMs(aP->delayMs);

    int len   = (aP->len != 0)? aP->len : (aP->bytes != NULL)? (int) strlen(aP->bytes) : 0;
    int piece = (aP->pieceSize != 0)? aP->pieceSize : len;

    for (int pos = 0; (pos < len) && (stopping == false); pos += piece)
    {
      if (connWrite(fd, sslP, &aP->bytes[pos], (len - pos < piece)? len - pos : piece) == false)
        break;
      if (aP->pieceSize != 0)
        peerSleepMs(2);
    }

    if (aP->then == PeerMute)
      mute = true;
    if (aP->then == PeerReset)
    {
      struct linger l = { 1, 0 };
      setsockopt(fd, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
    }
    if ((aP->then == PeerClose) || (aP->then == PeerReset))
      break;
  }

  if (sslP != NULL)
    SSL_shutdown(sslP);

 done:
  if (sslP != NULL)
    SSL_free(sslP);

  pthread_mutex_lock(&lock);
  connFdV[ix] = -1;
  close(fd);
  pthread_mutex_unlock(&lock);
  return NULL;
}



static void* listenServe(void* arg)
{
  while (true)
  {
    struct pollfd pfd = { listenFd, POLLIN, 0 };

    if (poll(&pfd, 1, 20) <= 0)
    {
      if (stopping)
        return NULL;
      continue;
    }

    int fd = accept(listenFd, NULL, NULL);

    if (fd < 0)
      continue;

    pthread_mutex_lock(&lock);
    if ((conns == CONNS) || stopping)
      close(fd);
    else
    {
      int one = 1;

      setsockopt(fd, 6, 1, &one, sizeof(one));      // TCP_NODELAY
      connFdV[conns] = fd;
      pthread_create(&connTidV[conns], NULL, connServe, (void*) (long) conns);
      ++conns;
    }
    pthread_mutex_unlock(&lock);
  }
}



unsigned short peerStart(const PeerAnswer* _answerV, int _answers)
{
  unsigned short port;

  peerStop();
  signal(SIGPIPE, SIG_IGN);

  answerV    = _answerV;
  answers    = _answers;
  answerNext = 0;
  conns      = 0;
  stopping   = false;
  listenFd   = peerListen(&port);

  pthread_create(&listenTid, NULL, listenServe, NULL);
  return port;
}



unsigned short peerTlsStart(const PeerAnswer* _answerV, int _answers)
{
  peerStop();
  certificateCreate();
  tlsP = SSL_CTX_new(TLS_server_method());
  SSL_CTX_use_certificate(tlsP, certP);
  SSL_CTX_use_PrivateKey(tlsP, keyP);

  SSL_CTX* ctxP = tlsP;

  tlsP = NULL;
  peerStop();
  tlsP = ctxP;

  return peerStart(_answerV, _answers);
}



void peerStop(void)
{
  if (listenFd == -1)
    return;

  stopping = true;
  pthread_join(listenTid, NULL);
  close(listenFd);
  listenFd = -1;

  pthread_mutex_lock(&lock);
  for (int ix = 0; ix < conns; ix++)
  {
    if (connFdV[ix] != -1)
      shutdown(connFdV[ix], SHUT_RDWR);
  }
  pthread_mutex_unlock(&lock);

  for (int ix = 0; ix < conns; ix++)
    pthread_join(connTidV[ix], NULL);

  for (int ix = 0; ix < requests; ix++)
    free(requestV[ix]);
  requests = 0;

  if (tlsP != NULL)
    SSL_CTX_free(tlsP);
  tlsP = NULL;
}



const char* peerRequest(int ix)
{
  pthread_mutex_lock(&lock);
  const char* request = (ix < requests)? requestV[ix] : "";
  pthread_mutex_unlock(&lock);

  return request;
}



int peerRequests(void)
{
  pthread_mutex_lock(&lock);
  int n = requests;
  pthread_mutex_unlock(&lock);

  return n;
}



int peerConnections(void)
{
  pthread_mutex_lock(&lock);
  int n = conns;
  pthread_mutex_unlock(&lock);

  return n;
}



const char* peerServerName(void)
{
  return serverName;
}
