#ifndef CORREST_TEST_PEER_H_
#define CORREST_TEST_PEER_H_

//
// FILE            peer.h
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// Peers for the unit tests: a scripted HTTP server for the client, and what a test needs around a real server
//
#include <stdbool.h>                    // bool



// -----------------------------------------------------------------------------
//
// PeerAnswer - what the peer writes when it has read a request, and what it does then
//
// Answers with a path go to the requests with that path, as often as they come; those without are given out in order,
// one a request, whatever the connection. A request that no answer is left for is not answered.
//
typedef enum PeerThen
{
  PeerNext = 0,    // the next request of the connection
  PeerClose,       // close the connection
  PeerReset,       // the same, with a RST
  PeerMute,        // read on, answer nothing more
  PeerRefuse       // no answer, no read: close at once, before the request (the first field that is looked at: no path)
} PeerThen;

typedef struct PeerAnswer
{
  const char*  bytes;       // NULL: nothing
  PeerThen     then;
  const char*  path;
  int          len;         // 0: strlen(bytes)
  int          pieceSize;   // 0: all at once; else in pieces of so many bytes, a pause between them
  int          delayMs;     // before the first byte
} PeerAnswer;



// -----------------------------------------------------------------------------
//
// peerStart - a peer on a port of its own; the port
// peerStop  - no more connections; its threads ended
//
extern unsigned short  peerStart(const PeerAnswer* answerV, int answers);
extern unsigned short  peerTlsStart(const PeerAnswer* answerV, int answers);
extern void            peerStop(void);



// -----------------------------------------------------------------------------
//
// peerRequest     - the ix'th request the peer has read, as it came ("" if there was none)
// peerRequests    - how many it has read
// peerConnections - how many connections it has accepted
// peerServerName  - the name the last TLS client asked for (SNI), "" if none
//
extern const char*  peerRequest(int ix);
extern int          peerRequests(void);
extern int          peerConnections(void);
extern const char*  peerServerName(void);



// -----------------------------------------------------------------------------
//
// peerListen  - a listening socket on 127.0.0.1, its port in *portP
// peerListenAny - ... on every address: on macOS, a port taken on 127.0.0.1 alone can still be had on every address
// peerFull    - a port whose queue of connections is full: one more is neither made nor refused (Linux)
// peerConnect - connected to 127.0.0.1:port, reads time out after 5 seconds
// peerRead    - what comes until the peer closes, or maxLen bytes, or timeoutMs without any; its length
// peerPort    - the port of the socket this process listens on, other than those in notV (0: none)
// peerCertificate - a self-signed certificate for localhost and 127.0.0.1, and its key: PEM; the SHA-256 of it in hex
//
extern int             peerListen(unsigned short* portP);
extern int             peerListenAny(unsigned short* portP);
extern unsigned short  peerFull(void);
extern int             peerConnect(unsigned short port);
extern int             peerRead(int fd, char* buf, int maxLen, int timeoutMs);
extern unsigned short  peerPort(const unsigned short* notV, int nots);
extern void            peerCertificate(char** certPemP, char** keyPemP, char* sha256);
extern long long       peerNowMs(void);
extern void            peerSleepMs(int ms);

#endif  // CORREST_TEST_PEER_H_
