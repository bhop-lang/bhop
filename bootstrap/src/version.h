#ifndef BHOPC_VERSION_H
#define BHOPC_VERSION_H

/* What `bhopc --version` prints after `bhopc `: the commit the compiler was
 * built from, as `git describe` names it, or `unknown` outside a Git
 * checkout. Set by the bootstrap Makefile. */
extern const char bhopc_version[];

#endif
