/*
 * Scope entries completed from the device.
 *
 * The configured scope list (the "scopes" array of onvif.json) is what
 * GetScopes returns and WS-Discovery advertises. A device shall have at
 * least one fixed hardware and one fixed name entry (ONVIF Core 7.3.2.2),
 * and clients read the value after the category: Home Assistant's discovery
 * takes the last path segment of the name and hardware scopes as the
 * device's name and hardware. A config cannot know either value, so an entry
 * that stops at its category ("onvif://www.onvif.org/name") is completed
 * here:
 *
 *   onvif://www.onvif.org/name      -> name/<the host name>
 *   onvif://www.onvif.org/hardware  -> hardware/<IMAGE_ID of os-release>
 *
 * Both values read the same in every process, so the device service and
 * the discovery daemon advertise the same list. Characters outside RFC 3986's
 * unreserved set become '_', which keeps the scope a valid URI and needs no
 * XML escaping. An entry with a value, any other category, or a value the
 * device does not have is left as it is.
 */

#include "scopes.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define SCOPE_PREFIX "onvif://www.onvif.org/"
#define VALUE_LEN 128

// The value of KEY in an os-release file, quotes removed; 0 when found.
static int os_release_value(const char *path, const char *key, char *out, size_t outlen)
{
    FILE *f = fopen(path, "r");
    char line[256];
    size_t klen = strlen(key);
    int ret = -1;

    if (f == NULL)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        char *v;
        size_t len;

        if (strncmp(line, key, klen) != 0 || line[klen] != '=')
            continue;
        v = line + klen + 1;
        len = strcspn(v, "\r\n");
        if (len >= 2 && (v[0] == '"' || v[0] == '\'') && v[len - 1] == v[0]) {
            v++;
            len -= 2;
        }
        if (len > 0 && len < outlen) {
            memcpy(out, v, len);
            out[len] = '\0';
            ret = 0;
        }
        break;
    }
    fclose(f);
    return ret;
}

static int unreserved(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~';
}

/*
 * Complete SCOPE when it stops at the name or hardware category. Returns 1
 * with the completed scope in OUT, or 0 when SCOPE is to be used as it is.
 */
int scope_fill_bare(const char *scope, const char *os_release, char *out, size_t outlen)
{
    const size_t plen = strlen(SCOPE_PREFIX);
    const char *category;
    char value[VALUE_LEN];
    size_t len, i;
    int n;

    if (scope == NULL || strncmp(scope, SCOPE_PREFIX, plen) != 0)
        return 0;
    category = scope + plen;
    len = strlen(category);
    if (len > 0 && category[len - 1] == '/')
        len--;

    if (len == 4 && strncmp(category, "name", 4) == 0) {
        if (gethostname(value, sizeof(value)) != 0)
            return 0;
        value[sizeof(value) - 1] = '\0';
    } else if (len == 8 && strncmp(category, "hardware", 8) == 0) {
        if (os_release_value(os_release, "IMAGE_ID", value, sizeof(value)) != 0)
            return 0;
    } else {
        return 0;
    }
    if (value[0] == '\0')
        return 0;
    for (i = 0; value[i]; i++) {
        if (!unreserved((unsigned char) value[i]))
            value[i] = '_';
    }

    n = snprintf(out, outlen, SCOPE_PREFIX "%.*s/%s", (int) len, category, value);
    return n > 0 && (size_t) n < outlen;
}
