#include "version.h"

/* The bootstrap Makefile defines BHOPC_VERSION for this file alone, so a
 * new commit recompiles this file and relinks, and nothing else. */
#ifndef BHOPC_VERSION
#define BHOPC_VERSION "unknown"
#endif

const char bhopc_version[] = BHOPC_VERSION;
