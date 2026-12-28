#ifndef CORREST_TEST_MOCKS_H_
#define CORREST_TEST_MOCKS_H_

//
// FILE            mocks.h
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// The functions that a test can replace - see COR_MOCK in corBase/corUnitTest.h. One line each: the makefile reads them.
//
#include <netdb.h>                      // struct addrinfo
#include <poll.h>                       // struct pollfd
#include <pthread.h>                    // pthread_t
#include <stddef.h>                     // size_t
#include <sys/socket.h>                 // struct sockaddr
#include <sys/types.h>                  // ssize_t

#if COR_HTTP_SERVER_MHD
#include <microhttpd.h>                 // struct MHD_Response
#endif
#include <openssl/ssl.h>                // SSL, SSL_CTX, SSL_METHOD, ECDSA_SIG

#include "corAlloc/CorAlloc.h"          // CorAlloc
#include "corBase/corCo.h"              // CorCo
#include "corBase/corLinux.h"           // struct epoll_event
#include "corBase/corUnitTest.h"        // COR_MOCK
#include "corHttp/CorHttp.h"            // CorHttpServer, CorHttpStatus
#include "corJson/CorJson.h"            // CorJson
#include "corTree/CorNode.h"            // CorNode

COR_MOCK(void*, malloc, (size_t size), (size))
COR_MOCK(void*, calloc, (size_t n, size_t size), (n, size))
COR_MOCK(void*, realloc, (void* p, size_t size), (p, size))
COR_MOCK(char*, strdup, (const char* s), (s))
COR_MOCK(char*, corAlloc, (CorAlloc* kaP, unsigned long long size), (kaP, size))
COR_MOCK(char*, corAllocNoZero, (CorAlloc* kaP, unsigned long long size), (kaP, size))
COR_MOCK(int, corJsonRenderSize, (CorJson* cjP, CorNode* nodeP), (cjP, nodeP))
COR_MOCK(int, corJsonFastRenderSize, (CorNode* nodeP), (nodeP))
COR_MOCK(int, pthread_create, (pthread_t* tidP, const pthread_attr_t* attrP, void* (*fn)(void*), void* arg), (tidP, attrP, fn, arg))
COR_MOCK(int, pthread_mutex_init, (pthread_mutex_t* mP, const pthread_mutexattr_t* attrP), (mP, attrP))
COR_MOCK(int, socket, (int family, int type, int protocol), (family, type, protocol))
COR_MOCK(int, connect, (int fd, const struct sockaddr* addrP, socklen_t len), (fd, addrP, len))
COR_MOCK(int, accept, (int fd, struct sockaddr* addrP, socklen_t* lenP), (fd, addrP, lenP))
COR_MOCK(ssize_t, send, (int fd, const void* buf, size_t len, int flags), (fd, buf, len, flags))
COR_MOCK(int, poll, (struct pollfd* fdV, nfds_t n, int timeoutMs), (fdV, n, timeoutMs))
COR_MOCK(int, getaddrinfo, (const char* host, const char* port, const struct addrinfo* hintsP, struct addrinfo** resPP), (host, port, hintsP, resPP))
COR_MOCK(int, epoll_create1, (int flags), (flags))
COR_MOCK(int, epoll_ctl, (int epollFd, int op, int fd, struct epoll_event* evP), (epollFd, op, fd, evP))
COR_MOCK(int, epoll_wait, (int epollFd, struct epoll_event* evV, int n, int timeoutMs), (epollFd, evV, n, timeoutMs))
COR_MOCK(int, eventfd, (unsigned int count, int flags), (count, flags))
COR_MOCK(CorCo*, corCoCreate, (void (*fn)(void*), void* arg), (fn, arg))
COR_MOCK(SSL_CTX*, SSL_CTX_new, (const SSL_METHOD* methodP), (methodP))
COR_MOCK(SSL*, SSL_new, (SSL_CTX* ctxP), (ctxP))
COR_MOCK(int, SSL_set_fd, (SSL* sslP, int fd), (sslP, fd))
COR_MOCK(ECDSA_SIG*, ECDSA_SIG_new, (void), ())
COR_MOCK(int, i2d_ECDSA_SIG, (const ECDSA_SIG* sigP, unsigned char** outPP), (sigP, outPP))
COR_MOCK(ssize_t, read, (int fd, void* buf, size_t n), (fd, buf, n))
#if COR_HTTP_SERVER_MHD
COR_MOCK(struct MHD_Response*, MHD_create_response_from_callback, (uint64_t size, size_t blockSize, MHD_ContentReaderCallback readF, void* cls, MHD_ContentReaderFreeCallback freeF), (size, blockSize, readF, cls, freeF))
COR_MOCK(struct MHD_Response*, MHD_create_response_for_upgrade, (MHD_UpgradeHandler handler, void* cls), (handler, cls))
#endif
#if COR_HTTP_SERVER_BUILTIN
COR_MOCK(CorHttpStatus, corHttpAcceptShare, (CorHttpServer* serverV, int n), (serverV, n))
#endif

#endif  // CORREST_TEST_MOCKS_H_
