#ifndef HTTP_DIGEST_H
#define HTTP_DIGEST_H

#include <stddef.h>

/* the realm of every challenge; RFC 7616 3.3 lets the server pick it */
#define HTTP_DIGEST_REALM "ONVIF"

/* a fresh nonce for a WWW-Authenticate challenge; 0 on success */
int http_digest_nonce(char *out, size_t size);

/*
 * Check an HTTP Authorization header (Digest, RFC 2617 or 7616, MD5 or
 * SHA-256, with or without qop=auth) against the configured user and the
 * request's method and URI (REQUEST_URI, query included).
 * 0 when it is valid; -1 otherwise, with *stale set when only the nonce
 * had expired (the client should retry with the new nonce).
 */
int http_digest_check(const char *authorization, const char *request_method, const char *request_uri, int *stale);

#endif
