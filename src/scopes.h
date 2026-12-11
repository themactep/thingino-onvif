#ifndef SCOPES_H
#define SCOPES_H

#include <stddef.h>

#define OS_RELEASE_FILE "/etc/os-release"

int scope_fill_bare(const char *scope, const char *os_release, char *out, size_t outlen);

#endif // SCOPES_H
