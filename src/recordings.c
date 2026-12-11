/*
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, version 3.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

/*
 * The recordings a recorder leaves on the camera's storage, in raptor's rmr
 * layout, as the Recording Search and Recording Control services see them:
 * the listing (search.list), the recordings and their files, the files'
 * times, and their MP4 headers. Moved from search_service.c, which
 * describes the layout and the times.
 */

#define _DEFAULT_SOURCE

#include "recordings.h"

#include "fault.h"
#include "log.h"
#include "mxml_wrapper.h"
#include "onvif_simple_server.h"
#include "utils.h"

#include <ctype.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern service_context_t service_ctx;

#define MP4_BOX_MAX (1024 * 1024)

seg_t *rec_segs;
int rec_nsegs;
rec_t rec_list[MAX_RECS];
int rec_count;
time_t rec_now;
rec_state_t rec_state;
rec_stream_t rec_streams[MAX_STREAMS];
int rec_nstreams;
static int loaded, no_listing;

/* ---------- small helpers ---------- */

void rec_fmt_time(time_t t, char *buf, size_t n)
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(buf, n, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static int all_digits(const char *s, int n)
{
    for (int i = 0; i < n; i++)
        if (!isdigit((unsigned char) s[i]))
            return 0;
    return 1;
}

/* xs:dateTime: YYYY-MM-DDThh:mm:ss[.s+][Z|(+|-)hh:mm]; no zone means UTC */
int rec_parse_datetime(const char *s, time_t *out)
{
    struct tm tm;
    int n = 0;

    if (!s)
        return -1;
    while (isspace((unsigned char) *s))
        s++;
    memset(&tm, 0, sizeof(tm));
    if (sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d%n", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec, &n) != 6)
        return -1;
    s += n;
    if (*s == '.')
        for (s++; isdigit((unsigned char) *s); s++)
            ;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    time_t t = timegm(&tm);
    if (*s == '+' || *s == '-') {
        int hh = 0, mm = 0;
        if (sscanf(s + 1, "%2d:%2d", &hh, &mm) < 1)
            return -1;
        t += (*s == '+' ? -1 : 1) * (hh * 3600 + mm * 60);
    } else if (*s != 'Z' && *s != '\0' && !isspace((unsigned char) *s)) {
        return -1;
    }
    *out = t;
    return 0;
}

/* xs:duration, as a whole number of seconds: P[nY][nM][nD][T[nH][nM][n[.n]S]] */
long rec_parse_duration(const char *s, long dflt)
{
    long total = 0;
    int in_time = 0, any = 0;

    if (!s)
        return dflt;
    while (isspace((unsigned char) *s))
        s++;
    if (*s == '-' || *s != 'P')
        return dflt;
    for (s++; *s && !isspace((unsigned char) *s);) {
        if (*s == 'T') {
            in_time = 1;
            s++;
            continue;
        }
        char *e;
        double v = strtod(s, &e);
        if (e == s || !(v >= 0 && v <= 1e7)) /* NaN, infinities, negatives, absurd sizes */
            return dflt;
        switch (*e) {
        case 'Y':
            total += (long) (v * 365 * 86400);
            break;
        case 'M':
            total += (long) (in_time ? v * 60 : v * 30 * 86400);
            break;
        case 'D':
            total += (long) (v * 86400);
            break;
        case 'H':
            total += (long) (v * 3600);
            break;
        case 'S':
            total += (long) v;
            break;
        default:
            return dflt;
        }
        any = 1;
        s = e + 1;
    }
    return any ? total : dflt;
}

static const char *local_name(const char *n)
{
    const char *c = strchr(n, ':');
    return c ? c + 1 : n;
}

int rec_is_element(mxml_node_t *n, const char *name)
{
    const char *e;

    if (!n || mxmlGetType(n) != MXML_TYPE_ELEMENT || !(e = mxmlGetElement(n)))
        return 0;
    return strcmp(local_name(e), name) == 0;
}

/* The operation element: the first element in the SOAP Body */
mxml_node_t *rec_op_node(void)
{
    mxml_node_t *body = get_element_ptr(NULL, "Body", NULL);

    if (!body)
        return NULL;
    for (mxml_node_t *n = mxmlGetFirstChild(body); n; n = mxmlGetNextSibling(n))
        if (mxmlGetType(n) == MXML_TYPE_ELEMENT)
            return n;
    return NULL;
}

mxml_node_t *rec_child(mxml_node_t *parent, const char *name)
{
    if (!parent)
        return NULL;
    for (mxml_node_t *n = mxmlGetFirstChild(parent); n; n = mxmlGetNextSibling(n))
        if (rec_is_element(n, name))
            return n;
    return NULL;
}

/* The element's whole text: mxml keeps each whitespace-separated word as
 * its own text node. */
const char *rec_node_text(mxml_node_t *node, char *buf, size_t size)
{
    size_t o = 0;

    buf[0] = '\0';
    if (!node)
        return NULL;
    for (mxml_node_t *c = mxmlGetFirstChild(node); c; c = mxmlGetNextSibling(c)) {
        const char *t = NULL;
        bool ws = false;
        if (mxmlGetType(c) == MXML_TYPE_TEXT)
            t = mxmlGetText(c, &ws);
        else if (mxmlGetType(c) == MXML_TYPE_OPAQUE)
            t = mxmlGetOpaque(c);
        if (!t)
            continue;
        if (ws && o && o + 1 < size)
            buf[o++] = ' ';
        size_t l = strlen(t);
        if (o + l >= size)
            l = size - o - 1;
        memcpy(buf + o, t, l);
        o += l;
        buf[o] = '\0';
    }
    /* trim */
    char *s = buf;
    while (isspace((unsigned char) *s))
        s++;
    if (s != buf)
        memmove(buf, s, strlen(s) + 1);
    o = strlen(buf);
    while (o && isspace((unsigned char) buf[o - 1]))
        buf[--o] = '\0';
    return buf;
}

const char *rec_video_source_token(void)
{
    if (service_ctx.imaging_num > 0 && service_ctx.imaging[0].video_source_token)
        return service_ctx.imaging[0].video_source_token;
    return "VideoSourceToken";
}

void rec_device_address(char *buf, size_t size)
{
    char address[16] = "", netmask[16];
    char port[8] = "";

    if (get_ip_address(address, netmask, service_ctx.ifs) < 0)
        strcpy(address, "0.0.0.0");
    if (service_ctx.port != 80)
        snprintf(port, sizeof(port), ":%d", service_ctx.port);
    snprintf(buf, size, "http://%s%s/onvif/device_service", address, port);
}

/* A recording's source name (the camera's host name, escaped for XML, so
 * NSIZE has room for six characters in place of each) and content, the
 * same in Recording Search and Recording Control */
void rec_source(int ri, char *name, size_t nsize, char *content, size_t csize)
{
    size_t max = nsize / 6 > HOST_NAME_MAX ? HOST_NAME_MAX : nsize / 6;

    if (gethostname(name, max) != 0 || !name[0])
        snprintf(name, nsize, "camera");
    name[max] = '\0';
    html_escape(name, (int) nsize);
    snprintf(content, csize, "%s stream", rec_list[ri].tag[0] ? rec_list[ri].tag : "main");
}

int rec_fault_no_recording(const char *service)
{
    send_fault((char *) service,
               "Sender",
               "ter:InvalidArgVal",
               "ter:NoRecording",
               "No recording",
               "The RecordingToken does not reference an existing recording");
    return -1;
}

int rec_fault_invalid_arg(const char *service, const char *detail)
{
    send_fault((char *) service, "Sender", "ter:InvalidArgVal", "ter:InvalidArgVal", "Invalid argument", (char *) detail);
    return -1;
}

/* ---------- the listing ---------- */

/* <root>/[clips/|locked/]YYYY-MM-DD/[HH/]HH-MM-SS[_tag][.N].mp4 */
static int parse_path(const char *path, struct tm *name, char *tag, int *kind)
{
    char buf[512];
    char *comp[4];
    int nc = 0;
    size_t n = strlen(path);

    if (n == 0 || n >= sizeof(buf))
        return -1;
    memcpy(buf, path, n + 1);
    char *end = buf + n;
    while (nc < 4) {
        char *s = end;
        while (s > buf && s[-1] != '/')
            s--;
        comp[nc++] = s;
        if (s == buf)
            break;
        s[-1] = '\0';
        end = s - 1;
    }

    char *f = comp[0];
    size_t fl = strlen(f);
    if (fl < 12 || strcmp(f + fl - 4, ".mp4") != 0)
        return -1;
    f[fl -= 4] = '\0';
    if (!(all_digits(f, 2) && f[2] == '-' && all_digits(f + 3, 2) && f[5] == '-' && all_digits(f + 6, 2)))
        return -1;
    if (fl >= 10 && f[fl - 2] == '.' && isdigit((unsigned char) f[fl - 1]))
        f[fl -= 2] = '\0';
    const char *rest = f + 8;
    tag[0] = '\0';
    if (*rest == '_') {
        size_t tl = strlen(++rest);
        if (tl == 0 || tl >= TAG_LEN)
            return -1;
        for (size_t i = 0; i < tl; i++)
            if (!isalnum((unsigned char) rest[i]) && rest[i] != '_' && rest[i] != '-')
                return -1;
        memcpy(tag, rest, tl + 1);
    } else if (*rest) {
        return -1;
    }

    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_hour = atoi(f);
    tm.tm_min = atoi(f + 3);
    tm.tm_sec = atoi(f + 6);
    int di = 1;
    if (nc > 2 && strlen(comp[1]) == 2 && all_digits(comp[1], 2)) {
        if (atoi(comp[1]) != tm.tm_hour)
            return -1;
        di = 2;
    }
    if (nc <= di)
        return -1;
    const char *d = comp[di];
    if (strlen(d) != 10 || !(all_digits(d, 4) && d[4] == '-' && all_digits(d + 5, 2) && d[7] == '-' && all_digits(d + 8, 2)))
        return -1;
    tm.tm_year = atoi(d) - 1900;
    tm.tm_mon = atoi(d + 5) - 1;
    tm.tm_mday = atoi(d + 8);
    tm.tm_isdst = -1;

    *kind = SEG_MAIN;
    if (nc > di + 1) {
        const char *p = comp[di + 1];
        if (strcmp(p, "clips") == 0)
            *kind = SEG_CLIP;
        else if (strcmp(p, "locked") == 0)
            *kind = SEG_LOCKED;
        else if (strcmp(p, "timelapse") == 0)
            return -1; /* compressed time, not a recording of the scene */
    }
    *name = tm;
    return 0;
}

static int same_wall_clock(const struct tm *a, const struct tm *b)
{
    return a->tm_year == b->tm_year && a->tm_mon == b->tm_mon && a->tm_mday == b->tm_mday && a->tm_hour == b->tm_hour && a->tm_min == b->tm_min
           && a->tm_sec == b->tm_sec;
}

/* The time a local name means. In the hour a DST change repeats, the name
 * has two meanings an hour apart (the recorder adds .1 to a name already
 * taken, which that hour can make): take the one that puts the file's last
 * write (mtime) at or after its start, and closest to it. */
static time_t local_start(const struct tm *name, time_t mtime)
{
    struct tm t = *name, chk;
    time_t s = mktime(&t);

    if (s == (time_t) -1)
        return s;
    for (int d = -1; d <= 1; d += 2) {
        time_t alt = s + d * 3600;
        if (localtime_r(&alt, &chk) && same_wall_clock(&chk, name)) {
            long ds = (long) (mtime - s), da = (long) (mtime - alt);
            if (da >= 0 && (ds < 0 || da < ds))
                return alt;
            return s;
        }
    }
    return s;
}

/* The names are in local time: take the zone from /etc/TZ when the CGI's
 * environment has none, as uClibc does for the recorder itself. */
static void rec_tz(void)
{
    if (!getenv("TZ")) {
        FILE *f = fopen("/etc/TZ", "r");
        if (f) {
            char z[128];
            if (fgets(z, sizeof(z), f)) {
                z[strcspn(z, "\r\n")] = '\0';
                if (z[0])
                    setenv("TZ", z, 1);
            }
            fclose(f);
        }
    }
    tzset();
}

static int rec_by_tag(const char *tag)
{
    for (int i = 0; i < rec_count; i++)
        if (strcmp(rec_list[i].tag, tag) == 0)
            return i;
    if (rec_count >= MAX_RECS)
        return -1;
    rec_t *r = &rec_list[rec_count];
    memset(r, 0, sizeof(*r));
    strcpy(r->tag, tag);
    if (tag[0])
        snprintf(r->token, sizeof(r->token), "Recording_%s", tag);
    else
        strcpy(r->token, "Recording");
    return rec_count++;
}

int rec_by_token(const char *token)
{
    if (!token)
        return -1;
    for (int i = 0; i < rec_count; i++)
        if (strcmp(rec_list[i].token, token) == 0)
            return i;
    return -1;
}

static int seg_cmp(const void *a, const void *b)
{
    const seg_t *x = a, *y = b;

    if (x->rec != y->rec)
        return x->rec - y->rec;
    if (x->start != y->start)
        return x->start < y->start ? -1 : 1;
    return x->kind - y->kind;
}

static int rec_cmp(const void *a, const void *b)
{
    return strcmp(((const rec_t *) a)->tag, ((const rec_t *) b)->tag);
}

/* ---------- the recorder's configuration and state ---------- */

/* rmr's ring names, by its legacy [recording] stream index */
static const char *const ring_names[] = {"main", "sub", "s1_main", "s1_sub", "s2_main", "s2_sub", "jpeg0", "s1_jpeg0", "s2_jpeg0"};

/* The media profile a ring's stream is: main the first, sub the second */
const char *rec_profile_of_ring(const char *ring)
{
    int i = strcmp(ring, "main") == 0 ? 0 : strcmp(ring, "sub") == 0 ? 1 : -1;

    if (i < 0 || i >= service_ctx.profiles_num || !service_ctx.profiles[i].name)
        return NULL;
    return service_ctx.profiles[i].name;
}

/* The ring a media profile is the stream of: the reverse of rec_profile_of_ring */
const char *rec_ring_of_profile(const char *profile)
{
    for (int i = 0; i < 2; i++) {
        const char *p = rec_profile_of_ring(ring_names[i]);
        if (p && profile && strcmp(p, profile) == 0)
            return ring_names[i];
    }
    return NULL;
}

int rec_ring_recorded(const char *ring)
{
    for (int i = 0; i < rec_nstreams; i++)
        if (strcmp(rec_streams[i].ring, ring) == 0)
            return 1;
    return 0;
}

/* The tag rmr gives a stream that is not the first and has none: its ring's
 * name up to the first "_" (main, sub) */
void rec_default_tag(const char *ring, char *tag, size_t size)
{
    snprintf(tag, size, "%.*s", (int) strcspn(ring, "_"), ring);
}

/* [recording] streams as rmr reads it, the recorded streams in their order,
 * without the one tagged DROP_TAG and with ADD_RING:ADD_TAG at the end; 0,
 * or -1 when it does not fit */
int rec_streams_spec(char *buf, size_t size, const char *add_ring, const char *add_tag, const char *drop_tag)
{
    size_t n = 0;
    int w;

    buf[0] = '\0';
    for (int i = 0; i < rec_nstreams; i++) {
        if (drop_tag && strcmp(rec_streams[i].tag, drop_tag) == 0)
            continue;
        w = snprintf(buf + n, size - n, "%s%s%s%s", n ? "," : "", rec_streams[i].ring, rec_streams[i].tag[0] ? ":" : "", rec_streams[i].tag);
        if (w < 0 || (size_t) w >= size - n)
            return -1;
        n += (size_t) w;
    }
    if (add_ring) {
        w = snprintf(buf + n, size - n, "%s%s:%s", n ? "," : "", add_ring, add_tag);
        if (w < 0 || (size_t) w >= size - n)
            return -1;
    }
    return 0;
}

static int is_true(const char *v)
{
    return strcmp(v, "true") == 0 || strcmp(v, "1") == 0 || strcmp(v, "yes") == 0 || strcmp(v, "on") == 0;
}

static int ring_ok(const char *s)
{
    size_t n = strlen(s);

    if (n == 0 || n >= TAG_LEN)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char) s[i]) && s[i] != '_' && s[i] != '-')
            return 0;
    return 1;
}

static int tag_taken(char tags[][TAG_LEN], int n, const char *tag)
{
    for (int i = 0; i < n; i++)
        if (strcmp(tags[i], tag) == 0)
            return 1;
    return 0;
}

/* The recorded streams, as rmr reads [recording] streams ("ring[:tag]", a
 * comma list, at most three) or, without it, stream (an index): the first
 * is untagged; another without a tag takes its ring's name up to the
 * first "_", or the whole name when that is taken. */
static void configure_streams(const char *streams, int legacy)
{
    char rings[3][TAG_LEN], tags[3][TAG_LEN], buf[256];
    int n = 0;

    snprintf(buf, sizeof(buf), "%s", streams ? streams : "");
    for (char *save = NULL, *item = strtok_r(buf, ",", &save); item && n < 3; item = strtok_r(NULL, ",", &save)) {
        char *tag = strchr(item, ':');
        if (tag)
            *tag++ = '\0';
        item = trim(item);
        tag = tag ? trim(tag) : NULL;
        if (!ring_ok(item))
            continue;
        int dup = 0;
        for (int i = 0; i < n; i++)
            dup |= strcmp(rings[i], item) == 0;
        if (dup)
            continue;
        char want[TAG_LEN] = "";
        if (n > 0) {
            if (tag && *tag) {
                if (!ring_ok(tag))
                    continue;
                snprintf(want, sizeof(want), "%s", tag);
            } else {
                size_t len = strcspn(item, "_");
                snprintf(want, sizeof(want), "%.*s", (int) len, item);
                if (tag_taken(tags, n, want))
                    snprintf(want, sizeof(want), "%s", item);
            }
            if (tag_taken(tags, n, want))
                continue;
        }
        snprintf(rings[n], TAG_LEN, "%s", item);
        snprintf(tags[n], TAG_LEN, "%s", want);
        n++;
    }
    if (n == 0) {
        if (legacy < 0 || legacy >= (int) (sizeof(ring_names) / sizeof(ring_names[0])))
            legacy = 0;
        snprintf(rings[0], TAG_LEN, "%s", ring_names[legacy]);
        tags[0][0] = '\0';
        n = 1;
    }
    rec_nstreams = 0;
    for (int i = 0; i < n; i++) {
        snprintf(rec_streams[rec_nstreams].ring, TAG_LEN, "%s", rings[i]);
        snprintf(rec_streams[rec_nstreams].tag, TAG_LEN, "%s", tags[i]);
        rec_nstreams++;
        int ri = rec_by_tag(tags[i]);
        if (ri < 0)
            continue;
        rec_list[ri].configured = 1;
        snprintf(rec_list[ri].ring, TAG_LEN, "%s", rings[i]);
    }
    /* A media profile's stream not recorded: an empty recording, tagged as
     * rmr tags an untagged stream, on which a job can be created */
    for (int p = 0; p < 2; p++) {
        const char *ring = ring_names[p];
        char want[TAG_LEN];

        if (!rec_profile_of_ring(ring) || rec_ring_recorded(ring))
            continue;
        rec_default_tag(ring, want, sizeof(want));
        if (tag_taken(tags, n, want))
            continue;
        int ri = rec_by_tag(want);
        if (ri < 0 || rec_list[ri].configured)
            continue;
        rec_list[ri].offered = 1;
        snprintf(rec_list[ri].ring, TAG_LEN, "%s", ring);
    }
}

/* The recorder's configuration and state, from recording.state while
 * recording is on. A command that prints no key=value line, or fails, gives
 * no state and no configured stream: the recordings are then the files' */
static void load_state(int with_streams)
{
    char line[512], streams[256] = "";
    int legacy = 0, lines = 0, rc;
    FILE *p;

    memset(&rec_state, 0, sizeof(rec_state));
    if (!service_ctx.recording.enable || !service_ctx.recording.state || !service_ctx.recording.state[0]
        || !(p = popen(service_ctx.recording.state, "r")))
        return;
    rec_state.audio = 1;
    while (fgets(line, sizeof(line), p)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *v = strchr(line, '=');
        if (!v)
            continue;
        *v++ = '\0';
        lines++;
        char *k = trim(line);
        v = trim(v);
        if (strcmp(k, "enabled") == 0)
            rec_state.enabled = is_true(v);
        else if (strcmp(k, "audio") == 0)
            rec_state.audio = v[0] ? is_true(v) : 1;
        else if (strcmp(k, "running") == 0)
            rec_state.running = is_true(v);
        else if (strcmp(k, "armed") == 0)
            rec_state.armed = is_true(v);
        else if (strcmp(k, "stream") == 0)
            legacy = atoi(v);
        else if (strcmp(k, "streams") == 0)
            snprintf(streams, sizeof(streams), "%s", v);
    }
    rc = pclose(p);
    if (!lines || rc == -1 || !WIFEXITED(rc) || WEXITSTATUS(rc) != 0) {
        log_error("recording: the state command gave no state");
        memset(&rec_state, 0, sizeof(rec_state));
        return;
    }
    if (with_streams)
        configure_streams(streams, legacy);
}

/* The recorder's state again, after it was switched; the recordings and
 * jobs stay those rec_load found */
void rec_refresh_state(void)
{
    load_state(0);
}

/* The jobs alone (the job list at start): no listing of the files */
void rec_skip_listing(void)
{
    no_listing = 1;
}

int rec_load(void)
{
    char line[640];
    int cap = 0;

    if (loaded)
        return 0;
    loaded = 1;
    rec_now = time(NULL);
    rec_tz();

    FILE *p = NULL;
    if (!no_listing && service_ctx.search.list && service_ctx.search.list[0] && !(p = popen(service_ctx.search.list, "r")))
        log_error("search: cannot run the listing command");
    while (p && fgets(line, sizeof(line), p)) {
        long long mt, sz;
        int off = 0, kind;
        char tag[TAG_LEN];
        struct tm name;
        time_t st;

        line[strcspn(line, "\r\n")] = '\0';
        if (sscanf(line, "%lld %lld %n", &mt, &sz, &off) < 2 || off == 0)
            continue;
        if (parse_path(line + off, &name, tag, &kind) != 0 || (st = local_start(&name, (time_t) mt)) == (time_t) -1)
            continue;
        int ri = rec_by_tag(tag);
        if (ri < 0)
            continue;
        if (rec_nsegs == cap) {
            int ncap = cap ? cap * 2 : 256;
            seg_t *ns = realloc(rec_segs, ncap * sizeof(*rec_segs));
            if (!ns)
                break;
            rec_segs = ns;
            cap = ncap;
        }
        seg_t *s = &rec_segs[rec_nsegs];
        s->path = strdup(line + off);
        if (!s->path)
            break;
        s->start = st;
        s->end = (time_t) mt;
        s->rec = ri;
        s->kind = kind;
        /* An mtime before the name, or further from it than any segment
         * lasts, means the clock moved while the file was open: its length
         * is unknown, so it counts as a moment. */
        if (s->end < s->start || s->end - s->start > service_ctx.search.max_segment)
            s->end = s->start;
        rec_nsegs++;
    }
    if (p)
        pclose(p);
    load_state(1);

    /* recordings in token order, the untagged one first */
    int map[MAX_RECS];
    rec_t sorted[MAX_RECS];
    memcpy(sorted, rec_list, sizeof(rec_t) * rec_count);
    qsort(sorted, rec_count, sizeof(rec_t), rec_cmp);
    for (int i = 0; i < rec_count; i++)
        for (int j = 0; j < rec_count; j++)
            if (strcmp(rec_list[i].tag, sorted[j].tag) == 0)
                map[i] = j;
    memcpy(rec_list, sorted, sizeof(rec_t) * rec_count);
    for (int i = 0; i < rec_nsegs; i++)
        rec_segs[i].rec = map[rec_segs[i].rec];

    if (rec_nsegs > 1) /* none at all when there is no listing: no array */
        qsort(rec_segs, rec_nsegs, sizeof(seg_t), seg_cmp);
    for (int i = 0; i < rec_count; i++)
        rec_list[i].first = -1;
    for (int i = 0; i < rec_nsegs; i++) {
        rec_t *r = &rec_list[rec_segs[i].rec];
        if (r->first < 0) {
            r->first = i;
            r->earliest = rec_segs[i].start;
            r->latest = rec_segs[i].end;
        }
        r->last = i;
        if (rec_segs[i].end > r->latest)
            r->latest = rec_segs[i].end;
    }
    for (int i = 0; i < rec_count; i++)
        rec_list[i].recording = rec_list[i].latest + service_ctx.search.gap >= rec_now;
    return 0;
}

/* ---------- MP4 (ISO BMFF) headers ---------- */

typedef struct {
    const uint8_t *p, *end;
} mp4_it_t;

static uint32_t be16(const uint8_t *p)
{
    return ((uint32_t) p[0] << 8) | p[1];
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
}

static uint64_t be64(const uint8_t *p)
{
    return ((uint64_t) be32(p) << 32) | be32(p + 4);
}

static int mp4_next(mp4_it_t *it, char type[5], const uint8_t **body, size_t *blen)
{
    size_t left = (size_t) (it->end - it->p);
    uint64_t sz;
    size_t hl = 8;

    if (left < 8)
        return 0;
    sz = be32(it->p);
    memcpy(type, it->p + 4, 4);
    type[4] = '\0';
    if (sz == 1) {
        if (left < 16)
            return 0;
        sz = be64(it->p + 8);
        hl = 16;
    } else if (sz == 0) {
        sz = left;
    }
    if (sz < hl || sz > left)
        return 0;
    *body = it->p + hl;
    *blen = (size_t) sz - hl;
    it->p += sz;
    return 1;
}

static const uint8_t *mp4_find(const uint8_t *p, size_t len, const char *type, size_t *blen)
{
    mp4_it_t it;
    char t[5];
    const uint8_t *b;
    size_t bl;

    if (!p)
        return NULL;
    it.p = p;
    it.end = p + len;
    while (mp4_next(&it, t, &b, &bl))
        if (memcmp(t, type, 4) == 0) {
            *blen = bl;
            return b;
        }
    return NULL;
}

typedef struct {
    uint32_t id, timescale, def_dur;
    int kind; /* TRK_VIDEO, TRK_AUDIO */
    uint64_t dur_sum;
    uint32_t samples;
} mp4_track_t;

static void mp4_codec(const char *fourcc, char *out, size_t n)
{
    static const char *map[][2] = {{"avc1", "H264"},
                                   {"avc3", "H264"},
                                   {"hvc1", "H265"},
                                   {"hev1", "H265"},
                                   {"mp4v", "MPEG4"},
                                   {"jpeg", "JPEG"},
                                   {"mjpg", "JPEG"},
                                   {"mp4a", "AAC"},
                                   {"ulaw", "G711"},
                                   {"alaw", "G711"},
                                   {"Opus", "opus"},
                                   {"samr", "AMR"}};

    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (strcmp(fourcc, map[i][0]) == 0) {
            snprintf(out, n, "%s", map[i][1]);
            return;
        }
    /* another codec: its fourcc, when it is one */
    for (int i = 0; i < 4; i++)
        if (!isalnum((unsigned char) fourcc[i])) {
            snprintf(out, n, "unknown");
            return;
        }
    snprintf(out, n, "%s", fourcc);
}

static void mp4_trak(const uint8_t *b, size_t bl, mp4_track_t *tk, mp4_info_t *mi)
{
    size_t l = 0, ml = 0, sl = 0;
    const uint8_t *tkhd = mp4_find(b, bl, "tkhd", &l);
    const uint8_t *mdia = mp4_find(b, bl, "mdia", &ml);
    const uint8_t *m, *hd, *stbl, *stsd;
    char handler[5] = "", fourcc[5] = "";

    memset(tk, 0, sizeof(*tk));
    if (tkhd && l >= 24)
        tk->id = tkhd[0] == 1 ? be32(tkhd + 20) : be32(tkhd + 12);
    if (!mdia)
        return;
    if ((m = mp4_find(mdia, ml, "mdhd", &l)) && l >= 24)
        tk->timescale = m[0] == 1 ? (l >= 32 ? be32(m + 20) : 0) : be32(m + 12);
    if ((hd = mp4_find(mdia, ml, "hdlr", &l)) && l >= 12)
        memcpy(handler, hd + 8, 4);
    m = mp4_find(mdia, ml, "minf", &l);
    stbl = mp4_find(m, l, "stbl", &sl);
    stsd = mp4_find(stbl, sl, "stsd", &l);
    if (!stsd || l < 16 || be32(stsd + 4) < 1)
        return;
    const uint8_t *e = stsd + 8;
    size_t el = be32(e);
    if (el > l - 8)
        return;
    memcpy(fourcc, e + 4, 4);
    if (strcmp(handler, "vide") == 0 && !mi->has_video) {
        tk->kind = TRK_VIDEO;
        mi->has_video = 1;
        mp4_codec(fourcc, mi->venc, sizeof(mi->venc));
        if (el >= 8 + 28) {
            mi->width = (int) be16(e + 8 + 24);
            mi->height = (int) be16(e + 8 + 26);
        }
        if ((!mi->width || !mi->height) && tkhd) {
            size_t tl;
            const uint8_t *t = mp4_find(b, bl, "tkhd", &tl);
            if (t && tl >= 84) {
                mi->width = (int) (be32(t + tl - 8) >> 16);
                mi->height = (int) (be32(t + tl - 4) >> 16);
            }
        }
    } else if (strcmp(handler, "soun") == 0 && !mi->has_audio) {
        tk->kind = TRK_AUDIO;
        mi->has_audio = 1;
        mp4_codec(fourcc, mi->aenc, sizeof(mi->aenc));
        if (el >= 8 + 28)
            mi->samplerate = (int) (be32(e + 8 + 24) >> 16);
        if (!mi->samplerate)
            mi->samplerate = (int) tk->timescale;
    }
}

/* Sample durations of the first fragment's tracks */
static void mp4_moof(const uint8_t *moof, size_t len, mp4_track_t *tk, int ntk)
{
    mp4_it_t it = {moof, moof + len};
    char t[5];
    const uint8_t *b;
    size_t bl;

    while (mp4_next(&it, t, &b, &bl)) {
        if (strcmp(t, "traf") != 0)
            continue;
        mp4_it_t ti = {b, b + bl};
        const uint8_t *x;
        size_t xl;
        mp4_track_t *k = NULL;
        uint32_t def = 0;
        while (mp4_next(&ti, t, &x, &xl)) {
            if (strcmp(t, "tfhd") == 0 && xl >= 8) {
                uint32_t fl = be32(x) & 0xffffff;
                size_t o = 8;
                uint32_t id = be32(x + 4);
                for (int i = 0; i < ntk; i++)
                    if (tk[i].id == id)
                        k = &tk[i];
                if (fl & 0x1)
                    o += 8;
                if (fl & 0x2)
                    o += 4;
                def = k ? k->def_dur : 0;
                if ((fl & 0x8) && xl >= o + 4)
                    def = be32(x + o);
            } else if (strcmp(t, "trun") == 0 && k && xl >= 8) {
                uint32_t fl = be32(x) & 0xffffff;
                uint32_t count = be32(x + 4);
                size_t o = 8;
                size_t stride = 4 * (((fl >> 8) & 1) + ((fl >> 9) & 1) + ((fl >> 10) & 1) + ((fl >> 11) & 1));
                if (fl & 0x1)
                    o += 4;
                if (fl & 0x4)
                    o += 4;
                if (o > xl || (stride && count > (xl - o) / stride))
                    continue;
                if (fl & 0x100) /* count is bounded by the box's size here */
                    for (uint32_t i = 0; i < count; i++)
                        k->dur_sum += be32(x + o + i * stride);
                else
                    k->dur_sum += (uint64_t) count * def;
                k->samples += count;
            }
        }
    }
}

int rec_mp4_probe(const char *path, mp4_info_t *mi)
{
    uint8_t *moov = NULL, *moof = NULL;
    size_t moov_len = 0, moof_len = 0;
    long pos = 0;
    FILE *f;

    memset(mi, 0, sizeof(*mi));
    if (!(f = fopen(path, "rb")))
        return -1;
    for (int i = 0; i < 64 && !moof; i++) {
        uint8_t h[16];
        uint64_t sz;
        size_t hl = 8;

        if (fseek(f, pos, SEEK_SET) != 0 || fread(h, 1, 8, f) != 8)
            break;
        sz = be32(h);
        if (sz == 1) {
            if (fread(h + 8, 1, 8, f) != 8)
                break;
            sz = be64(h + 8);
            hl = 16;
        }
        if (sz < hl) /* 0: the box runs to the end of a file still open */
            break;
        uint8_t **dst = NULL;
        size_t *dl = NULL;
        if (memcmp(h + 4, "moov", 4) == 0 && !moov) {
            dst = &moov;
            dl = &moov_len;
        } else if (memcmp(h + 4, "moof", 4) == 0 && moov) {
            dst = &moof;
            dl = &moof_len;
        }
        if (dst) {
            size_t bl = (size_t) (sz - hl);
            uint8_t *buf;
            if (sz - hl > MP4_BOX_MAX || !(buf = malloc(bl)))
                break;
            if (fread(buf, 1, bl, f) != bl) {
                free(buf);
                break;
            }
            *dst = buf;
            *dl = bl;
        }
        if (sz > (uint64_t) (0x7fffffffL - pos))
            break;
        pos += (long) sz;
    }
    fclose(f);
    if (!moov) {
        free(moof);
        return -1;
    }

    mp4_track_t tk[4];
    int ntk = 0;
    mp4_it_t it = {moov, moov + moov_len};
    char t[5];
    const uint8_t *b;
    size_t bl;
    while (mp4_next(&it, t, &b, &bl)) {
        if (strcmp(t, "trak") == 0 && ntk < 4) {
            mp4_trak(b, bl, &tk[ntk], mi);
            if (tk[ntk].kind)
                ntk++;
        } else if (strcmp(t, "mvex") == 0) {
            mp4_it_t mv = {b, b + bl};
            const uint8_t *x;
            size_t xl;
            while (mp4_next(&mv, t, &x, &xl))
                if (strcmp(t, "trex") == 0 && xl >= 16)
                    for (int i = 0; i < ntk; i++)
                        if (tk[i].id == be32(x + 4))
                            tk[i].def_dur = be32(x + 12);
        }
    }
    if (moof)
        mp4_moof(moof, moof_len, tk, ntk);
    for (int i = 0; i < ntk; i++)
        if (tk[i].kind == TRK_VIDEO && tk[i].timescale) {
            if (tk[i].samples && tk[i].dur_sum)
                mi->fps = (double) tk[i].timescale * tk[i].samples / (double) tk[i].dur_sum;
            else if (tk[i].def_dur)
                mi->fps = (double) tk[i].timescale / tk[i].def_dur;
        }
    free(moov);
    free(moof);
    return 0;
}

void rec_probe(int ri)
{
    rec_t *r = &rec_list[ri];
    mp4_info_t mi;

    if (r->probed)
        return;
    r->probed = 1;
    r->tracks = TRK_VIDEO; /* the recorder always records video */
    if (r->first < 0) {    /* nothing recorded yet: its configured tracks */
        if (rec_state.audio)
            r->tracks |= TRK_AUDIO;
        return;
    }
    /* the newest file may have just been opened: try the one before it too */
    for (int i = r->last, tries = 0; i >= r->first && i >= 0 && tries < 3; i--, tries++)
        if (rec_mp4_probe(rec_segs[i].path, &mi) == 0 && (mi.has_video || mi.has_audio)) {
            r->tracks = (mi.has_video ? TRK_VIDEO : 0) | (mi.has_audio ? TRK_AUDIO : 0);
            return;
        }
}
