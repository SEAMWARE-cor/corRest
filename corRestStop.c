//
// FILE            corRestStop.c
//
// AUTHOR          Ken Zangelin
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
#include "corRest/CorRestService.h"       // CorRestServiceVector
#include "corRest/corRestBackend.h"       // corRestBackendStop, corRestRoutesRelease, corRestWorkerPoolStop
#include "corRest/corRestCor.h"           // corRestCorStop



// -----------------------------------------------------------------------------
//
// Globals (defined in corRestInit.c)
//
extern CorRestServiceVector   corRestServiceV[];
extern CorRestServiceVector   corRestListenerServiceV[];



// -----------------------------------------------------------------------------
//
// corRestStop -
//
void corRestStop(void)
{
#if COR_WITH_COR_PROTOCOL
  // cor:// before the workers: the post-response phase of one of its requests may run on them
  corRestCorStop();
#endif

  // Drain + join the async worker pool BEFORE stopping the server: this clears
  // any suspended connections (resuming across MHD_stop_daemon is an API
  // violation, and the built-in server would be tearing down a connection a
  // worker still holds) and stops new suspensions.
  corRestWorkerPoolStop();

  corRestBackendStop();

  corRestRoutesRelease(corRestServiceV);
  corRestRoutesRelease(corRestListenerServiceV);
}
