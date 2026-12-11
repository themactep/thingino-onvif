/*
 * HTTP Digest authentication (RFC 2617, RFC 7616) for the ONVIF services.
 *
 * ONVIF Core (5.9.1) names HTTP digest the baseline authentication and
 * WS-UsernameToken the legacy one; Profile T and Profile G require digest.
 * The server is a CGI, one process per request, so the nonce is stateless:
 * a timestamp and a keyed hash of it, checked for integrity and age on the
 * next request. The key is the configured password and the kernel boot id,
 * so a nonce dies with a reboot or a password change. An answer is bound
 * to its request URI (RFC 2617 3.2.2.5), but the body is not covered
 * (qop=auth) and the nonce count is not tracked, as a stateless CGI cannot:
 * a captured Authorization header works for any operation on the same
 * service URI until its nonce expires (NONCE_LIFETIME). WS-UsernameToken
 * has no replay check at all.
 */

#include "http_digest.h"

#include "onvif_simple_server.h"
#include "utils.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define NONCE_LIFETIME 300
#define FIELD_LEN 256

static void to_hex(const unsigned char *in, int len, char *out)
{
    static const char hex[] = "0123456789abcdef";
    int i;

    for (i = 0; i < len; i++) {
        out[2 * i] = hex[in[i] >> 4];
        out[2 * i + 1] = hex[in[i] & 0x0f];
    }
    out[2 * len] = '\0';
}

/* hex digest of a string with the named algorithm; 0 on success */
static int hash_hex(const char *algorithm, const char *input, char *out_hex)
{
    unsigned char digest[32];

    if ((algorithm == NULL) || (algorithm[0] == '\0') || (strcasecmp(algorithm, "MD5") == 0)) {
        if (hashMD5((char *) input, strlen(input), (char *) digest, sizeof(digest)) < 0)
            return -1;
        to_hex(digest, 16, out_hex);
        return 0;
    }
    if (strcasecmp(algorithm, "SHA-256") == 0) {
        if (hashSHA256((char *) input, strlen(input), (char *) digest, sizeof(digest)) < 0)
            return -1;
        to_hex(digest, 32, out_hex);
        return 0;
    }
    return -1;
}

/* the kernel's boot id; -1 when it cannot be read, so that no nonce is
 * made from the password alone (it would hand every caller a hash of it) */
static int boot_id(char *out, size_t size)
{
    FILE *f = fopen("/proc/sys/kernel/random/boot_id", "r");

    out[0] = '\0';
    if (f) {
        if (fgets(out, (int) size, f) == NULL)
            out[0] = '\0';
        fclose(f);
    }
    out[strcspn(out, "\r\n")] = '\0';
    return (strlen(out) >= 16) ? 0 : -1;
}

/* equal strings, in a time that does not depend on where they differ;
 * case-insensitive for hex digests */
static int same(const char *a, const char *b, int nocase)
{
    size_t la = strlen(a), lb = strlen(b), i;
    unsigned char d = (unsigned char) (la != lb);

    for (i = 0; i < la && i < lb; i++) {
        unsigned char x = (unsigned char) a[i], y = (unsigned char) b[i];

        if (nocase) {
            x = (unsigned char) tolower(x);
            y = (unsigned char) tolower(y);
        }
        d |= (unsigned char) (x ^ y);
    }
    return d == 0;
}

/* the uri parameter names the request's own URI (RFC 2617 3.2.2.5): the
 * same path and query, or an absolute URI that ends in them */
static int uri_matches(const char *uri, const char *request_uri)
{
    const char *p;

    if ((request_uri == NULL) || (request_uri[0] == '\0'))
        return 0;
    if (strcmp(uri, request_uri) == 0)
        return 1;
    if ((strncasecmp(uri, "http://", 7) == 0) || (strncasecmp(uri, "https://", 8) == 0)) {
        p = strchr(uri + 8, '/');
        return (p != NULL) && (strcmp(p, request_uri) == 0);
    }
    return 0;
}

/* the keyed part of a nonce: the first 32 hex digits of SHA-256(stamp:boot:password) */
static int nonce_mac(const char *stamp, char *mac)
{
    char boot[64];
    char input[FIELD_LEN * 2];
    char full[65];

    if (boot_id(boot, sizeof(boot)) < 0)
        return -1;
    snprintf(input, sizeof(input), "%s:%s:%s", stamp, boot, service_ctx.password ? service_ctx.password : "");
    if (hash_hex("SHA-256", input, full) < 0)
        return -1;
    memcpy(mac, full, 32);
    mac[32] = '\0';
    return 0;
}

int http_digest_nonce(char *out, size_t size)
{
    char stamp[17];
    char mac[33];

    snprintf(stamp, sizeof(stamp), "%08lx", (unsigned long) time(NULL));
    if (nonce_mac(stamp, mac) < 0)
        return -1;
    snprintf(out, size, "%s%s", stamp, mac);
    return 0;
}

/* 0 fresh, 1 well formed but expired (stale), -1 forged or malformed */
static int nonce_check(const char *nonce)
{
    char stamp[9];
    char mac[33];
    unsigned long t;
    long age;

    if ((nonce == NULL) || (strlen(nonce) != 40))
        return -1;
    memcpy(stamp, nonce, 8);
    stamp[8] = '\0';
    if (nonce_mac(stamp, mac) < 0)
        return -1;
    if (!same(mac, nonce + 8, 0))
        return -1;
    t = strtoul(stamp, NULL, 16);
    age = (long) (time(NULL) - (time_t) t);
    if ((age < -5) || (age > NONCE_LIFETIME))
        return 1;
    return 0;
}

/* copy the value of name="value" or name=value out of a Digest header */
static int get_param(const char *header, const char *name, char *out, size_t size)
{
    const char *p = header;
    size_t n = strlen(name);

    while ((p = strstr(p, name)) != NULL) {
        if (((p == header) || (p[-1] == ' ') || (p[-1] == ',') || (p[-1] == '\t')) && (p[n] == '=')) {
            const char *v = p + n + 1;
            size_t i = 0;

            if (*v == '"') {
                v++;
                while (*v && (*v != '"') && (i + 1 < size)) {
                    if ((*v == '\\') && v[1])
                        v++;
                    out[i++] = *v++;
                }
            } else {
                while (*v && (*v != ',') && !isspace((unsigned char) *v) && (i + 1 < size))
                    out[i++] = *v++;
            }
            out[i] = '\0';
            return 0;
        }
        p += n;
    }
    out[0] = '\0';
    return -1;
}

int http_digest_check(const char *authorization, const char *request_method, const char *request_uri, int *stale)
{
    char username[FIELD_LEN], realm[FIELD_LEN], nonce[FIELD_LEN], uri[FIELD_LEN], response[FIELD_LEN];
    char qop[FIELD_LEN], nc[FIELD_LEN], cnonce[FIELD_LEN], algorithm[FIELD_LEN];
    char a1[FIELD_LEN * 3], a2[FIELD_LEN * 2], kd[FIELD_LEN * 6];
    char ha1[65], ha2[65], expect[65];
    int n;

    *stale = 0;
    if ((authorization == NULL) || (strncasecmp(authorization, "Digest ", 7) != 0))
        return -1;
    if ((service_ctx.username == NULL) || (service_ctx.password == NULL))
        return -1;
    authorization += 7;

    if (get_param(authorization, "username", username, sizeof(username)) || get_param(authorization, "realm", realm, sizeof(realm))
        || get_param(authorization, "nonce", nonce, sizeof(nonce)) || get_param(authorization, "uri", uri, sizeof(uri))
        || get_param(authorization, "response", response, sizeof(response)))
        return -1;
    get_param(authorization, "qop", qop, sizeof(qop));
    get_param(authorization, "nc", nc, sizeof(nc));
    get_param(authorization, "cnonce", cnonce, sizeof(cnonce));
    get_param(authorization, "algorithm", algorithm, sizeof(algorithm));

    if ((strcmp(username, service_ctx.username) != 0) || (strcmp(realm, HTTP_DIGEST_REALM) != 0))
        return -1;
    if (!uri_matches(uri, request_uri))
        return -1;
    if ((algorithm[0] != '\0') && (strcasecmp(algorithm, "MD5") != 0) && (strcasecmp(algorithm, "SHA-256") != 0))
        return -1;
    if ((qop[0] != '\0') && ((strcmp(qop, "auth") != 0) || (nc[0] == '\0') || (cnonce[0] == '\0')))
        return -1;

    n = nonce_check(nonce);
    if (n < 0)
        return -1;

    snprintf(a1, sizeof(a1), "%s:%s:%s", username, realm, service_ctx.password);
    snprintf(a2, sizeof(a2), "%s:%s", request_method ? request_method : "POST", uri);
    if (hash_hex(algorithm, a1, ha1) || hash_hex(algorithm, a2, ha2))
        return -1;
    if (qop[0] != '\0')
        snprintf(kd, sizeof(kd), "%s:%s:%s:%s:%s:%s", ha1, nonce, nc, cnonce, qop, ha2);
    else
        snprintf(kd, sizeof(kd), "%s:%s:%s", ha1, nonce, ha2);
    if (hash_hex(algorithm, kd, expect))
        return -1;
    if (!same(expect, response, 1))
        return -1;
    if (n == 1) {
        /* right password, old nonce: RFC 7616 3.3, answer with stale=true */
        *stale = 1;
        return -1;
    }
    return 0;
}
