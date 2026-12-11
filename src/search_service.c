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
 * Recording Search (ONVIF Recording Search Service, ver10/search) over the
 * files a recorder leaves on the camera's card, in the layout raptor's rmr
 * writes:
 *
 *   <root>/YYYY-MM-DD/[HH/]HH-MM-SS[_<tag>][.N].mp4      continuous segments
 *   <root>/clips/YYYY-MM-DD/[HH/]HH-MM-SS[_<tag>].mp4    motion clips
 *   <root>/locked/YYYY-MM-DD/[HH/]HH-MM-SS[_<tag>].mp4   locked recordings
 *
 * Names are in the camera's local time; each file is a self-contained
 * fragmented MP4. One ONVIF recording per recorded stream: the untagged
 * files are "Recording", the files tagged <tag> are "Recording_<tag>".
 * A file starts at its name and ends at its modification time; files of a
 * recording closer than search.gap_seconds form one recorded run, and the
 * runs' edges are the RecordingHistory state changes FindEvents reports.
 * A motion clip's start is a tns1:VideoSource/MotionAlarm event.
 *
 * The listing comes from a shell command (search.list in onvif.json), as
 * PTZ's backends do: one "<mtime> <size> <path>" line per file, the output
 * of `find <root> -name '*.mp4' -type f -exec stat -c '%Y %s %n' {} +`.
 *
 * Searches are stateless: the SearchToken encodes the query, and every
 * Get*SearchResults call recomputes the results from a fresh listing. The
 * only thing kept is a few bytes per live search under /tmp/onvif_search:
 * the last result handed out (a cursor, for MaxResults paging, which holds
 * its place when the listing changes between calls), whose mtime is the
 * keep-alive and whose removal is EndSearch.
 */

#define _DEFAULT_SOURCE

#include "search_service.h"

#include "fault.h"
#include "log.h"
#include "mxml_wrapper.h"
#include "onvif_simple_server.h"
#include "utils.h"

#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#include <sys/stat.h>
#include <sys/types.h>

extern service_context_t service_ctx;

#define SEARCH_FILES "search_service_files/"
#define SEARCH_DIR_DEFAULT "/tmp/onvif_search"
#define SEARCH_MAX_LIVE 32
#define MAX_RECS 8
#define TAG_LEN 32
#define REC_TOKEN_LEN (TAG_LEN + 16)
#define MP4_BOX_MAX (1024 * 1024)

#define TRK_VIDEO 1
#define TRK_AUDIO 2
#define TRK_METADATA 4
#define TRK_EXTENDED 8

#define VIDEO_TRACK "VIDEO001"
#define AUDIO_TRACK "AUDIO001"
#define TOPIC_DIALECT "http://www.onvif.org/ver10/tev/topicExpression/ConcreteSet"

enum { SEG_MAIN, SEG_CLIP, SEG_LOCKED };

typedef struct {
    time_t start, end;
    int rec;
    int kind;
    char *path;
} seg_t;

typedef struct {
    char tag[TAG_LEN];
    char token[REC_TOKEN_LEN];
    time_t earliest, latest;
    int first, last; /* its files in segs[], sorted by start */
    int tracks;      /* TRK_*, from its newest file */
    int probed;
    int recording; /* the newest file was written to within gap_seconds */
} rec_t;

static seg_t *segs;
static int nsegs;
static rec_t recs[MAX_RECS];
static int nrecs;
static int loaded;
static time_t now_t;

/* ---------- small helpers ---------- */

static void fmt_time(time_t t, char *buf, size_t n)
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
static int parse_datetime(const char *s, time_t *out)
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
static long parse_duration(const char *s, long dflt)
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

static int is_element(mxml_node_t *n, const char *name)
{
    const char *e;

    if (!n || mxmlGetType(n) != MXML_TYPE_ELEMENT || !(e = mxmlGetElement(n)))
        return 0;
    return strcmp(local_name(e), name) == 0;
}

/* The operation element: the first element in the SOAP Body */
static mxml_node_t *op_node(void)
{
    mxml_node_t *body = get_element_ptr(NULL, "Body", NULL);

    if (!body)
        return NULL;
    for (mxml_node_t *n = mxmlGetFirstChild(body); n; n = mxmlGetNextSibling(n))
        if (mxmlGetType(n) == MXML_TYPE_ELEMENT)
            return n;
    return NULL;
}

static mxml_node_t *child(mxml_node_t *parent, const char *name)
{
    if (!parent)
        return NULL;
    for (mxml_node_t *n = mxmlGetFirstChild(parent); n; n = mxmlGetNextSibling(n))
        if (is_element(n, name))
            return n;
    return NULL;
}

/* The element's whole text: mxml keeps each whitespace-separated word as
 * its own text node. */
static const char *node_text(mxml_node_t *node, char *buf, size_t size)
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

static const char *video_source_token(void)
{
    if (service_ctx.imaging_num > 0 && service_ctx.imaging[0].video_source_token)
        return service_ctx.imaging[0].video_source_token;
    return "VideoSourceToken";
}

static void service_address(char *buf, size_t size)
{
    char address[16] = "", netmask[16];
    char port[8] = "";

    if (get_ip_address(address, netmask, service_ctx.ifs) < 0)
        strcpy(address, "0.0.0.0");
    if (service_ctx.port != 80)
        snprintf(port, sizeof(port), ":%d", service_ctx.port);
    snprintf(buf, size, "http://%s%s/onvif/device_service", address, port);
}

static int fault_no_recording(void)
{
    send_fault("search_service",
               "Sender",
               "ter:InvalidArgVal",
               "ter:NoRecording",
               "No recording",
               "The RecordingToken does not reference an existing recording");
    return -1;
}

static int fault_invalid_token(void)
{
    send_fault("search_service",
               "Sender",
               "ter:InvalidArgVal",
               "ter:InvalidToken",
               "Invalid token",
               "The SearchToken does not reference an ongoing search");
    return -1;
}

static int fault_invalid_arg(const char *detail)
{
    send_fault("search_service", "Sender", "ter:InvalidArgVal", "ter:InvalidArgVal", "Invalid argument", (char *) detail);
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
static void search_tz(void)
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
    for (int i = 0; i < nrecs; i++)
        if (strcmp(recs[i].tag, tag) == 0)
            return i;
    if (nrecs >= MAX_RECS)
        return -1;
    rec_t *r = &recs[nrecs];
    memset(r, 0, sizeof(*r));
    strcpy(r->tag, tag);
    if (tag[0])
        snprintf(r->token, sizeof(r->token), "Recording_%s", tag);
    else
        strcpy(r->token, "Recording");
    return nrecs++;
}

static int rec_by_token(const char *token)
{
    if (!token)
        return -1;
    for (int i = 0; i < nrecs; i++)
        if (strcmp(recs[i].token, token) == 0)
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

static int load_recordings(void)
{
    char line[640];
    int cap = 0;

    if (loaded)
        return 0;
    loaded = 1;
    now_t = time(NULL);
    search_tz();
    if (!service_ctx.search.list || !service_ctx.search.list[0])
        return -1;

    FILE *p = popen(service_ctx.search.list, "r");
    if (!p) {
        log_error("search: cannot run the listing command");
        return -1;
    }
    while (fgets(line, sizeof(line), p)) {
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
        if (nsegs == cap) {
            int ncap = cap ? cap * 2 : 256;
            seg_t *ns = realloc(segs, ncap * sizeof(*segs));
            if (!ns)
                break;
            segs = ns;
            cap = ncap;
        }
        seg_t *s = &segs[nsegs];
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
        nsegs++;
    }
    pclose(p);

    /* recordings in token order, the untagged one first */
    int map[MAX_RECS];
    rec_t sorted[MAX_RECS];
    memcpy(sorted, recs, sizeof(rec_t) * nrecs);
    qsort(sorted, nrecs, sizeof(rec_t), rec_cmp);
    for (int i = 0; i < nrecs; i++)
        for (int j = 0; j < nrecs; j++)
            if (strcmp(recs[i].tag, sorted[j].tag) == 0)
                map[i] = j;
    memcpy(recs, sorted, sizeof(rec_t) * nrecs);
    for (int i = 0; i < nsegs; i++)
        segs[i].rec = map[segs[i].rec];

    qsort(segs, nsegs, sizeof(seg_t), seg_cmp);
    for (int i = 0; i < nrecs; i++)
        recs[i].first = -1;
    for (int i = 0; i < nsegs; i++) {
        rec_t *r = &recs[segs[i].rec];
        if (r->first < 0) {
            r->first = i;
            r->earliest = segs[i].start;
            r->latest = segs[i].end;
        }
        r->last = i;
        if (segs[i].end > r->latest)
            r->latest = segs[i].end;
    }
    for (int i = 0; i < nrecs; i++)
        recs[i].recording = recs[i].latest + service_ctx.search.gap >= now_t;
    return 0;
}

/* ---------- MP4 (ISO BMFF) headers ---------- */

typedef struct {
    int has_video, has_audio;
    char venc[16], aenc[16];
    int width, height, samplerate;
    double fps;
} mp4_info_t;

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

static int mp4_probe(const char *path, mp4_info_t *mi)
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

static void probe_rec(int ri)
{
    rec_t *r = &recs[ri];
    mp4_info_t mi;

    if (r->probed)
        return;
    r->probed = 1;
    r->tracks = TRK_VIDEO; /* the recorder always records video */
    /* the newest file may have just been opened: try the one before it too */
    for (int i = r->last, tries = 0; i >= r->first && i >= 0 && tries < 3; i--, tries++)
        if (mp4_probe(segs[i].path, &mi) == 0 && (mi.has_video || mi.has_audio)) {
            r->tracks = (mi.has_video ? TRK_VIDEO : 0) | (mi.has_audio ? TRK_AUDIO : 0);
            return;
        }
}

/* ---------- the search token ---------- */

typedef struct {
    char kind; /* 'r' FindRecordings, 'e' FindEvents */
    uint32_t created;
    uint32_t nonce;
    uint32_t keepalive;   /* seconds */
    uint32_t max_matches; /* 0: no limit */
    uint32_t recmask;     /* the recordings in scope, by index */
    uint32_t start, end;  /* 'e': the searched span; end Q_NO_END: none */
    uint32_t flags;       /* 'e': Q_* */
} search_q_t;

#define Q_START_STATE 0x01
#define Q_TOPIC_REC 0x02
#define Q_TOPIC_TRACK 0x04
#define Q_TOPIC_MOTION 0x08
#define Q_TOPICS (Q_TOPIC_REC | Q_TOPIC_TRACK | Q_TOPIC_MOTION)
#define Q_NO_END 0xffffffffu
/* kind, created 8, nonce 4, keep-alive 4, max matches 6, mask 2, start 8,
 * end 8, flags 2, check 4 */
#define Q_LEN 47

static uint32_t fnv16(const char *s)
{
    uint32_t h = 2166136261u;

    while (*s) {
        h ^= (uint8_t) *s++;
        h *= 16777619u;
    }
    return ((h >> 16) ^ h) & 0xffff;
}

static void q_encode(const search_q_t *q, char *tok, size_t size)
{
    int n = snprintf(tok,
                     size,
                     "%c%08x%04x%04x%06x%02x%08x%08x%02x",
                     q->kind,
                     q->created,
                     q->nonce & 0xffff,
                     q->keepalive & 0xffff,
                     q->max_matches & 0xffffff,
                     q->recmask & 0xff,
                     q->start,
                     q->end,
                     q->flags & 0xff);
    snprintf(tok + n, size - n, "%04x", fnv16(tok));
}

static uint32_t hexn(const char *s, int n)
{
    char b[9];

    memcpy(b, s, n);
    b[n] = '\0';
    return (uint32_t) strtoul(b, NULL, 16);
}

static int q_decode(const char *tok, search_q_t *q)
{
    char body[Q_LEN + 1];

    if (!tok || strlen(tok) != Q_LEN || (tok[0] != 'r' && tok[0] != 'e'))
        return -1;
    for (int i = 1; i < Q_LEN; i++)
        if (!isdigit((unsigned char) tok[i]) && (tok[i] < 'a' || tok[i] > 'f'))
            return -1;
    memcpy(body, tok, Q_LEN - 4);
    body[Q_LEN - 4] = '\0';
    if (hexn(tok + Q_LEN - 4, 4) != fnv16(body))
        return -1;
    q->kind = tok[0];
    q->created = hexn(tok + 1, 8);
    q->nonce = hexn(tok + 9, 4);
    q->keepalive = hexn(tok + 13, 4);
    q->max_matches = hexn(tok + 17, 6);
    q->recmask = hexn(tok + 23, 2);
    q->start = hexn(tok + 25, 8);
    q->end = hexn(tok + 33, 8);
    q->flags = hexn(tok + 41, 2);
    return 0;
}

/* ---------- live searches ---------- */

/* A live search is a file named by its token, holding the last result
 * handed out (the cursor: "-" before the first); its mtime is the
 * keep-alive. ONVIF_SEARCH_DIR overrides the folder (the tests use it). */
#define CURSOR_LEN 128

static const char *search_dir(void)
{
    const char *d = getenv("ONVIF_SEARCH_DIR");

    return (d && d[0]) ? d : SEARCH_DIR_DEFAULT;
}

static void state_path(const char *tok, char *p, size_t n)
{
    snprintf(p, n, "%s/%.*s", search_dir(), Q_LEN, tok);
}

static void state_write(const char *tok, const char *cursor)
{
    char p[PATH_MAX];
    FILE *f;

    state_path(tok, p, sizeof(p));
    if ((f = fopen(p, "w"))) {
        fprintf(f, "%s\n", cursor);
        fclose(f);
    }
}

/* 0 and the cursor of a live search, its keep-alive renewed; -1 for one
 * ended, expired or never started */
static int state_read(const char *tok, const search_q_t *q, char *cursor, size_t size)
{
    char p[PATH_MAX];
    struct stat st;
    FILE *f;

    snprintf(cursor, size, "-");
    state_path(tok, p, sizeof(p));
    if (stat(p, &st) != 0)
        return -1;
    if (st.st_mtime + (time_t) q->keepalive < now_t) {
        unlink(p);
        return -1;
    }
    if ((f = fopen(p, "r"))) {
        if (fgets(cursor, (int) size, f))
            cursor[strcspn(cursor, "\r\n")] = '\0';
        fclose(f);
    }
    if (!cursor[0])
        snprintf(cursor, size, "-");
    utime(p, NULL); /* every request on a search renews its keep-alive */
    return 0;
}

/* Drop expired searches, and the oldest ones beyond SEARCH_MAX_LIVE */
static void state_sweep(void)
{
    DIR *d;
    struct dirent *e;
    char oldest[Q_LEN + 1] = "";
    time_t oldest_t = 0;
    int live = 0;

    mkdir(search_dir(), 0700);
    if (!(d = opendir(search_dir())))
        return;
    while ((e = readdir(d))) {
        search_q_t q;
        struct stat st;
        char p[PATH_MAX];
        if (q_decode(e->d_name, &q) != 0)
            continue;
        state_path(e->d_name, p, sizeof(p));
        if (stat(p, &st) != 0)
            continue;
        if (st.st_mtime + (time_t) q.keepalive < now_t) {
            unlink(p);
            continue;
        }
        live++;
        if (!oldest[0] || st.st_mtime < oldest_t) {
            strcpy(oldest, e->d_name);
            oldest_t = st.st_mtime;
        }
    }
    closedir(d);
    if (live >= SEARCH_MAX_LIVE && oldest[0]) {
        char p[PATH_MAX];
        state_path(oldest, p, sizeof(p));
        unlink(p);
    }
}

/* ---------- scope and filters ---------- */

/* RecordingInformationFilter in the forms the Recording Search test
 * specification sends: boolean(//Track[TrackType = "Video"]) terms joined
 * by and / or, optionally in not(...). */
typedef struct {
    const char *s;
    int tracks;
    int err;
} xp_t;

static int xp_or(xp_t *x);

static int xp_lit(xp_t *x, const char *lit)
{
    size_t n = strlen(lit);

    if (strncmp(x->s, lit, n) == 0) {
        x->s += n;
        return 1;
    }
    return 0;
}

static int xp_path(xp_t *x)
{
    static const struct {
        const char *name;
        int bit;
    } types[] = {{"Video", TRK_VIDEO}, {"Audio", TRK_AUDIO}, {"Metadata", TRK_METADATA}, {"Extended", TRK_EXTENDED}};

    if (!xp_lit(x, "//Track[TrackType=")) {
        x->err = 1;
        return 0;
    }
    char q = *x->s;
    if (q != '"' && q != '\'') {
        x->err = 1;
        return 0;
    }
    x->s++;
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        size_t n = strlen(types[i].name);
        if (strncmp(x->s, types[i].name, n) == 0 && x->s[n] == q && x->s[n + 1] == ']') {
            x->s += n + 2;
            return (x->tracks & types[i].bit) != 0;
        }
    }
    x->err = 1;
    return 0;
}

static int xp_unary(xp_t *x)
{
    int v;

    if (xp_lit(x, "not(")) {
        v = !xp_or(x);
    } else if (xp_lit(x, "boolean(")) {
        v = xp_path(x);
    } else if (xp_lit(x, "(")) {
        v = xp_or(x);
    } else {
        return xp_path(x);
    }
    if (!xp_lit(x, ")"))
        x->err = 1;
    return v;
}

static int xp_and(xp_t *x)
{
    int v = xp_unary(x);

    while (!x->err && xp_lit(x, "and"))
        v = xp_unary(x) && v;
    return v;
}

static int xp_or(xp_t *x)
{
    int v = xp_and(x);

    while (!x->err && xp_lit(x, "or"))
        v = xp_and(x) || v;
    return v;
}

/* 1 or 0 for a recording with these tracks; -1: not an expression we read */
static int xpath_match(const char *expr, int tracks)
{
    char norm[512];
    size_t o = 0;

    /* drop whitespace and the tt: prefix */
    for (const char *s = expr; *s && o + 1 < sizeof(norm); s++) {
        if (isspace((unsigned char) *s))
            continue;
        if (strncmp(s, "tt:", 3) == 0) {
            s += 2;
            continue;
        }
        norm[o++] = *s;
    }
    norm[o] = '\0';
    xp_t x = {norm, tracks, 0};
    int v = xp_or(&x);
    if (x.err || *x.s)
        return -1;
    return v;
}

static int source_matches(const char *token)
{
    if (!token)
        return 0;
    if (strcmp(token, video_source_token()) == 0)
        return 1;
    for (int i = 0; i < service_ctx.profiles_num; i++)
        if (service_ctx.profiles[i].name && strcmp(token, service_ctx.profiles[i].name) == 0)
            return 1;
    return 0;
}

/* The recordings a SearchScope selects, as a mask over recs[]; -1 after a
 * fault was sent. */
static int scope_mask(mxml_node_t *op, uint32_t *mask)
{
    mxml_node_t *scope = child(op, "Scope");
    uint32_t all = (nrecs >= 32) ? 0xffffffffu : ((1u << nrecs) - 1);
    uint32_t m = all, sources = 0, recordings = 0;
    int any_source = 0, any_recording = 0;
    char buf[512];

    if (scope) {
        for (mxml_node_t *n = mxmlGetFirstChild(scope); n; n = mxmlGetNextSibling(n)) {
            if (is_element(n, "IncludedSources")) {
                any_source = 1;
                if (source_matches(node_text(child(n, "Token"), buf, sizeof(buf))))
                    sources = all;
            } else if (is_element(n, "IncludedRecordings")) {
                any_recording = 1;
                int ri = rec_by_token(node_text(n, buf, sizeof(buf)));
                if (ri >= 0)
                    recordings |= 1u << ri;
            } else if (is_element(n, "RecordingInformationFilter")) {
                node_text(n, buf, sizeof(buf));
                if (!buf[0])
                    continue;
                uint32_t pass = 0;
                for (int ri = 0; ri < nrecs; ri++) {
                    probe_rec(ri);
                    int v = xpath_match(buf, recs[ri].tracks);
                    if (v < 0)
                        return fault_invalid_arg(
                            "RecordingInformationFilter: only boolean(//Track[TrackType = \"...\"]) terms with and, or and not() are supported");
                    if (v)
                        pass |= 1u << ri;
                }
                m &= pass;
            }
        }
    }
    if (any_source)
        m &= sources;
    if (any_recording)
        m &= recordings;
    *mask = m & 0xff;
    return 0;
}

static const struct {
    const char *path;
    uint32_t flag;
} topics[] = {
    {"RecordingHistory/Recording/State", Q_TOPIC_REC},
    {"RecordingHistory/Track/State", Q_TOPIC_TRACK},
    {"VideoSource/MotionAlarm", Q_TOPIC_MOTION},
};

/* The topics a SearchFilter's TopicExpression selects (Concrete, ConcreteSet
 * and Simple dialects: paths, // wildcards at the end, | alternatives) */
static uint32_t topic_flags(mxml_node_t *op)
{
    mxml_node_t *f = child(op, "SearchFilter");
    mxml_node_t *te = NULL;
    char buf[512];
    uint32_t flags = 0;

    if (f)
        for (mxml_node_t *n = mxmlWalkNext(f, f, MXML_DESCEND_ALL); n; n = mxmlWalkNext(n, f, MXML_DESCEND_ALL))
            if (is_element(n, "TopicExpression")) {
                te = n;
                break;
            }
    if (!te || !node_text(te, buf, sizeof(buf))[0])
        return Q_TOPICS;

    for (char *alt = strtok(buf, "|"); alt; alt = strtok(NULL, "|")) {
        char path[256];
        size_t o = 0;
        while (isspace((unsigned char) *alt))
            alt++;
        /* drop each step's namespace prefix */
        for (const char *s = alt; *s && o + 1 < sizeof(path); s++) {
            if (isspace((unsigned char) *s))
                continue;
            const char *colon = strchr(s, ':');
            const char *slash = strchr(s, '/');
            if (colon && (!slash || colon < slash) && (s == alt || s[-1] == '/')) {
                s = colon;
                continue;
            }
            path[o++] = *s;
        }
        path[o] = '\0';
        /* a trailing "//.", "//" + "*" or "/" + "*" takes the whole subtree */
        size_t pl = strlen(path);
        while (pl && (path[pl - 1] == '.' || path[pl - 1] == '*' || path[pl - 1] == '/'))
            path[--pl] = '\0';
        for (size_t i = 0; i < sizeof(topics) / sizeof(topics[0]); i++) {
            size_t tl = strlen(topics[i].path);
            if (pl == 0 || (pl <= tl && strncmp(topics[i].path, path, pl) == 0 && (topics[i].path[pl] == '\0' || topics[i].path[pl] == '/')))
                flags |= topics[i].flag;
        }
    }
    return flags;
}

/* ---------- results ---------- */

static void tracks_xml(int ri, char *buf, size_t size)
{
    char from[32], to[32];
    size_t o = 0;

    probe_rec(ri);
    fmt_time(recs[ri].earliest, from, sizeof(from));
    fmt_time(recs[ri].latest, to, sizeof(to));
    buf[0] = '\0';
    if (recs[ri].tracks & TRK_VIDEO)
        o += snprintf(buf + o,
                      size - o,
                      "<tt:Track><tt:TrackToken>" VIDEO_TRACK "</tt:TrackToken><tt:TrackType>Video</tt:TrackType>"
                      "<tt:Description>Video</tt:Description><tt:DataFrom>%s</tt:DataFrom><tt:DataTo>%s</tt:DataTo></tt:Track>",
                      from,
                      to);
    if ((recs[ri].tracks & TRK_AUDIO) && o < size)
        snprintf(buf + o,
                 size - o,
                 "<tt:Track><tt:TrackToken>" AUDIO_TRACK "</tt:TrackToken><tt:TrackType>Audio</tt:TrackType>"
                 "<tt:Description>Audio</tt:Description><tt:DataFrom>%s</tt:DataFrom><tt:DataTo>%s</tt:DataTo></tt:Track>",
                 from,
                 to);
}

static long emit_recording(char *dest, int ri, const char *element)
{
    /* the host name escaped for XML: room for &quot; in place of each character */
    char tracks[1024], from[32], to[32], name[(HOST_NAME_MAX + 1) * 6] = "", address[MAX_LEN], content[96];

    tracks_xml(ri, tracks, sizeof(tracks));
    fmt_time(recs[ri].earliest, from, sizeof(from));
    fmt_time(recs[ri].latest, to, sizeof(to));
    if (gethostname(name, HOST_NAME_MAX) != 0 || !name[0])
        strcpy(name, "camera");
    name[HOST_NAME_MAX] = '\0';
    html_escape(name, sizeof(name));
    service_address(address, sizeof(address));
    snprintf(content, sizeof(content), "%s stream", recs[ri].tag[0] ? recs[ri].tag : "main");
    return cat(dest,
               SEARCH_FILES "RecordingInformation.xml",
               26,
               "%ELEMENT%",
               element,
               "%RECORDING_TOKEN%",
               recs[ri].token,
               "%SOURCE_ID%",
               video_source_token(),
               "%SOURCE_NAME%",
               name,
               "%SOURCE_ADDRESS%",
               address,
               "%VIDEO_SOURCE_TOKEN%",
               video_source_token(),
               "%EARLIEST%",
               from,
               "%LATEST%",
               to,
               "%CONTENT%",
               content,
               "%TRACKS%",
               tracks,
               "%STATUS%",
               recs[ri].recording ? "Recording" : "Stopped",
               "%SOURCE_LOCATION%",
               "",
               "%SOURCE_DESCRIPTION%",
               "Recorded on the camera's storage");
}

/* ---------- events ---------- */

enum { EV_REC, EV_TRACK, EV_MOTION };

/* pos orders the virtual events: the states at StartPoint first, then the
 * changes in search order, then (backward searches) the states at EndPoint */
enum { POS_START, POS_REAL, POS_END };

typedef struct {
    time_t t;
    int rec, type, track, value, pos;
} ev_t;

typedef struct {
    ev_t *v;
    int n, cap;
    const search_q_t *q;
    time_t lo, hi;
    int fwd;
} evlist_t;

static void ev_add(evlist_t *l, time_t t, int rec, int type, int track, int value, int pos)
{
    if (pos == POS_REAL && (t < l->lo || t > l->hi))
        return;
    if (l->n == l->cap) {
        int ncap = l->cap ? l->cap * 2 : 64;
        ev_t *nv = realloc(l->v, ncap * sizeof(ev_t));
        if (!nv)
            return;
        l->v = nv;
        l->cap = ncap;
    }
    l->v[l->n++] = (ev_t) {t, rec, type, track, value, pos};
}

/* An event's place in the results, as text-comparable fields, so that the
 * cursor of a live search names a place that survives a changed listing:
 * the recorder deleting old files, a run closing, a new recording */
typedef struct {
    int pos;
    long long t;
    char tag[TAG_LEN];
    int type, track, value;
} ev_key_t;

static int ev_order; /* 1 forward, -1 backward */

static void ev_key(const ev_t *e, ev_key_t *k)
{
    k->pos = e->pos;
    k->t = (long long) e->t;
    snprintf(k->tag, sizeof(k->tag), "%s", recs[e->rec].tag);
    k->type = e->type;
    k->track = e->track;
    k->value = e->value;
}

static int key_cmp(const ev_key_t *a, const ev_key_t *b)
{
    int c;

    if (a->pos != b->pos)
        return a->pos - b->pos;
    if (a->t != b->t)
        return (a->t < b->t ? -1 : 1) * ev_order;
    if ((c = strcmp(a->tag, b->tag)) != 0)
        return c;
    if (a->type != b->type)
        return a->type - b->type;
    if (a->track != b->track)
        return a->track - b->track;
    /* a run of no length opens before it closes, in search order */
    return (b->value - a->value) * ev_order;
}

static int ev_cmp(const void *a, const void *b)
{
    ev_key_t x, y;

    ev_key(a, &x);
    ev_key(b, &y);
    return key_cmp(&x, &y);
}

/* "E <pos> <t> <tag|*> <type> <track> <value>"; 0 when it is not one */
static int key_parse(const char *s, ev_key_t *k)
{
    char tag[TAG_LEN];

    if (sscanf(s, "E %d %lld %31s %d %d %d", &k->pos, &k->t, tag, &k->type, &k->track, &k->value) != 6)
        return 0;
    snprintf(k->tag, sizeof(k->tag), "%s", strcmp(tag, "*") == 0 ? "" : tag);
    return 1;
}

static void key_format(const ev_key_t *k, char *buf, size_t size)
{
    snprintf(buf, size, "E %d %lld %s %d %d %d", k->pos, k->t, k->tag[0] ? k->tag : "*", k->type, k->track, k->value);
}

static int state_at(const time_t *rs, const time_t *re, int nruns, int open, time_t t)
{
    for (int i = 0; i < nruns; i++)
        if (rs[i] <= t && (t <= re[i] || (open && i == nruns - 1)))
            return 1;
    return 0;
}

static int build_events(const search_q_t *q, ev_t **out)
{
    evlist_t l = {NULL, 0, 0, q, 0, 0, 1};

    l.fwd = q->end == Q_NO_END || q->end >= q->start;
    l.lo = l.fwd ? (time_t) q->start : (time_t) q->end;
    l.hi = !l.fwd ? (time_t) q->start : (q->end == Q_NO_END ? (time_t) 0x7fffffff : (time_t) q->end);

    for (int ri = 0; ri < nrecs; ri++) {
        if (!(q->recmask & (1u << ri)) || recs[ri].first < 0)
            continue;
        probe_rec(ri);
        int ntracks = ((recs[ri].tracks & TRK_VIDEO) ? 1 : 0) + ((recs[ri].tracks & TRK_AUDIO) ? 1 : 0);
        int base = l.n, nruns = 0, have = 0, mhave = 0;
        int open = recs[ri].recording;
        time_t *rs = malloc(sizeof(time_t) * (recs[ri].last - recs[ri].first + 1));
        time_t *re = malloc(sizeof(time_t) * (recs[ri].last - recs[ri].first + 1));
        time_t ms = 0, me = 0;
        if (!rs || !re) {
            free(rs);
            free(re);
            continue;
        }

        /* the recorded runs, and the motion runs of the clips */
        for (int i = recs[ri].first; i <= recs[ri].last; i++) {
            seg_t *s = &segs[i];
            if (have && s->start <= re[nruns - 1] + service_ctx.search.gap) {
                if (s->end > re[nruns - 1])
                    re[nruns - 1] = s->end;
            } else {
                rs[nruns] = s->start;
                re[nruns] = s->end;
                nruns++;
                have = 1;
            }
            if (s->kind == SEG_CLIP && (q->flags & Q_TOPIC_MOTION)) {
                if (mhave && s->start <= me + 2) {
                    if (s->end > me)
                        me = s->end;
                } else {
                    if (mhave) {
                        ev_add(&l, ms, ri, EV_MOTION, 0, 1, POS_REAL);
                        ev_add(&l, me, ri, EV_MOTION, 0, 0, POS_REAL);
                    }
                    ms = s->start;
                    me = s->end;
                    mhave = 1;
                }
            }
        }
        if (mhave) {
            ev_add(&l, ms, ri, EV_MOTION, 0, 1, POS_REAL);
            if (!(open && me + service_ctx.search.gap >= now_t))
                ev_add(&l, me, ri, EV_MOTION, 0, 0, POS_REAL);
        }
        for (int i = 0; i < nruns; i++)
            for (int v = 1; v >= 0; v--) {
                if (!v && open && i == nruns - 1)
                    break; /* still recording */
                time_t t = v ? rs[i] : re[i];
                if (q->flags & Q_TOPIC_REC)
                    ev_add(&l, t, ri, EV_REC, 0, v, POS_REAL);
                if (q->flags & Q_TOPIC_TRACK)
                    for (int k = 0; k < ntracks; k++)
                        ev_add(&l, t, ri, EV_TRACK, k, v, POS_REAL);
            }

        /* the states at StartPoint, and at EndPoint of a backward search
         * (Recording Search test specification, SEARCH-3-1-11); a change at
         * the same instant to the same value is the state, and goes */
        if (q->flags & Q_START_STATE) {
            int npts = (!l.fwd && q->end != Q_NO_END) ? 2 : 1;
            for (int pt = 0; pt < npts; pt++) {
                time_t t = pt ? (time_t) q->end : (time_t) q->start;
                int st = state_at(rs, re, nruns, open, t), pos = pt ? POS_END : POS_START;
                for (int i = base; i < l.n; i++)
                    if (l.v[i].pos == POS_REAL && l.v[i].type != EV_MOTION && l.v[i].t == t && l.v[i].value == st)
                        l.v[i--] = l.v[--l.n];
                if (q->flags & Q_TOPIC_REC)
                    ev_add(&l, t, ri, EV_REC, 0, st, pos);
                if (q->flags & Q_TOPIC_TRACK)
                    for (int k = 0; k < ntracks; k++)
                        ev_add(&l, t, ri, EV_TRACK, k, st, pos);
            }
        }
        free(rs);
        free(re);
    }
    ev_order = l.fwd ? 1 : -1;
    if (l.n > 1)
        qsort(l.v, l.n, sizeof(ev_t), ev_cmp);
    if (q->max_matches && (uint32_t) l.n > q->max_matches)
        l.n = (int) q->max_matches;
    *out = l.v;
    return l.n;
}

static const char *ev_track_token(int ri, int k)
{
    if (k == 0 && (recs[ri].tracks & TRK_VIDEO))
        return VIDEO_TRACK;
    return AUDIO_TRACK;
}

static long emit_event(char *dest, const ev_t *e)
{
    char t[32], source[256];
    const char *topic, *dname, *track = ev_track_token(e->rec, e->track);

    fmt_time(e->t, t, sizeof(t));
    switch (e->type) {
    case EV_REC:
        topic = "tns1:RecordingHistory/Recording/State";
        dname = "IsRecording";
        track = ev_track_token(e->rec, 0);
        snprintf(source, sizeof(source), "<tt:SimpleItem Name=\"RecordingToken\" Value=\"%s\"/>", recs[e->rec].token);
        break;
    case EV_TRACK:
        topic = "tns1:RecordingHistory/Track/State";
        dname = "IsDataPresent";
        snprintf(source,
                 sizeof(source),
                 "<tt:SimpleItem Name=\"RecordingToken\" Value=\"%s\"/><tt:SimpleItem Name=\"Track\" Value=\"%s\"/>",
                 recs[e->rec].token,
                 track);
        break;
    default:
        topic = "tns1:VideoSource/MotionAlarm";
        dname = "State";
        track = ev_track_token(e->rec, 0);
        snprintf(source, sizeof(source), "<tt:SimpleItem Name=\"Source\" Value=\"%s\"/>", video_source_token());
        break;
    }
    return cat(dest,
               SEARCH_FILES "GetEventSearchResults_item.xml",
               22,
               "%RECORDING_TOKEN%",
               recs[e->rec].token,
               "%TRACK_TOKEN%",
               track,
               "%TIME%",
               t,
               "%DIALECT%",
               TOPIC_DIALECT,
               "%TOPIC%",
               topic,
               "%UTC_TIME%",
               t,
               "%OPERATION%",
               e->pos != POS_REAL ? "Initialized" : "Changed",
               "%SOURCE_ITEMS%",
               source,
               "%DATA_NAME%",
               dname,
               "%DATA_VALUE%",
               e->value ? "true" : "false",
               "%START_STATE%",
               e->pos != POS_REAL ? "true" : "false");
}

/* ---------- operations ---------- */

int search_get_service_capabilities()
{
    long size = cat(NULL, SEARCH_FILES "GetServiceCapabilities.xml", 0);

    output_http_headers(size);
    return cat("stdout", SEARCH_FILES "GetServiceCapabilities.xml", 0);
}

int search_get_recording_summary()
{
    char from[32], until[32], num[16];
    time_t a = 0, b = 0;

    load_recordings();
    for (int i = 0; i < nrecs; i++) {
        if (recs[i].first < 0)
            continue;
        if (!a || recs[i].earliest < a)
            a = recs[i].earliest;
        if (recs[i].latest > b)
            b = recs[i].latest;
    }
    if (!a)
        a = b = now_t;
    fmt_time(a, from, sizeof(from));
    fmt_time(b, until, sizeof(until));
    snprintf(num, sizeof(num), "%d", nrecs);

    long size = cat(NULL, SEARCH_FILES "GetRecordingSummary.xml", 6, "%DATA_FROM%", from, "%DATA_UNTIL%", until, "%NUMBER_RECORDINGS%", num);
    output_http_headers(size);
    return cat("stdout", SEARCH_FILES "GetRecordingSummary.xml", 6, "%DATA_FROM%", from, "%DATA_UNTIL%", until, "%NUMBER_RECORDINGS%", num);
}

int search_get_recording_information()
{
    char buf[128];
    int ri;
    long size = 0;

    load_recordings();
    ri = rec_by_token(node_text(child(op_node(), "RecordingToken"), buf, sizeof(buf)));
    if (ri < 0)
        return fault_no_recording();
    for (int c = 0; c < 2; c++) {
        char *dest = c ? "stdout" : NULL;
        if (c)
            output_http_headers(size);
        size = cat(dest, SEARCH_FILES "GetRecordingInformation_header.xml", 0);
        size += emit_recording(dest, ri, "tse:RecordingInformation");
        size += cat(dest, SEARCH_FILES "GetRecordingInformation_footer.xml", 0);
    }
    return 0;
}

static long emit_media_attributes(char *dest, int ri, const seg_t *s, const mp4_info_t *mi)
{
    char from[32], until[32], tracks[1536], fps[16];
    size_t o = 0;

    fmt_time(s->start, from, sizeof(from));
    fmt_time(s->end, until, sizeof(until));
    tracks[0] = '\0';
    if (mi->has_video) {
        double f = mi->fps;
        if (f <= 0 && service_ctx.profiles_num > 0)
            f = service_ctx.profiles[0].framerate;
        snprintf(fps, sizeof(fps), "%.3g", f > 0 ? f : 0.0);
        o += snprintf(tracks + o,
                      sizeof(tracks) - o,
                      "<tt:TrackAttributes><tt:TrackInformation><tt:TrackToken>" VIDEO_TRACK "</tt:TrackToken><tt:TrackType>Video</tt:TrackType>"
                      "<tt:Description>Video</tt:Description><tt:DataFrom>%s</tt:DataFrom><tt:DataTo>%s</tt:DataTo></tt:TrackInformation>"
                      "<tt:VideoAttributes><tt:Width>%d</tt:Width><tt:Height>%d</tt:Height><tt:Encoding>%s</tt:Encoding>"
                      "<tt:Framerate>%s</tt:Framerate></tt:VideoAttributes></tt:TrackAttributes>",
                      from,
                      until,
                      mi->width,
                      mi->height,
                      mi->venc,
                      fps);
    }
    if (mi->has_audio && o < sizeof(tracks))
        snprintf(tracks + o,
                 sizeof(tracks) - o,
                 "<tt:TrackAttributes><tt:TrackInformation><tt:TrackToken>" AUDIO_TRACK "</tt:TrackToken><tt:TrackType>Audio</tt:TrackType>"
                 "<tt:Description>Audio</tt:Description><tt:DataFrom>%s</tt:DataFrom><tt:DataTo>%s</tt:DataTo></tt:TrackInformation>"
                 "<tt:AudioAttributes><tt:Encoding>%s</tt:Encoding><tt:Samplerate>%d</tt:Samplerate></tt:AudioAttributes></tt:TrackAttributes>",
                 from,
                 until,
                 mi->aenc,
                 (mi->samplerate + 500) / 1000);
    return cat(dest,
               SEARCH_FILES "GetMediaAttributes_item.xml",
               8,
               "%RECORDING_TOKEN%",
               recs[ri].token,
               "%TRACK_ATTRIBUTES%",
               tracks,
               "%FROM%",
               from,
               "%UNTIL%",
               until);
}

int search_get_media_attributes()
{
    mxml_node_t *op;
    char buf[128];
    time_t at;
    int want[MAX_RECS], nwant = 0, any = 0;
    int seg_of[MAX_RECS];
    mp4_info_t mi[MAX_RECS];
    long size = 0;

    load_recordings();
    op = op_node();
    if (parse_datetime(node_text(child(op, "Time"), buf, sizeof(buf)), &at) != 0)
        return fault_invalid_arg("Time is missing or not an xs:dateTime");
    for (mxml_node_t *n = op ? mxmlGetFirstChild(op) : NULL; n; n = mxmlGetNextSibling(n)) {
        if (!is_element(n, "RecordingTokens"))
            continue;
        any = 1;
        int ri = rec_by_token(node_text(n, buf, sizeof(buf)));
        if (ri < 0)
            return fault_no_recording();
        if (nwant < MAX_RECS)
            want[nwant++] = ri;
    }
    if (!any)
        for (int ri = 0; ri < nrecs; ri++)
            want[nwant++] = ri;

    /* the file of each recording that holds the time asked for */
    for (int w = 0; w < nwant; w++) {
        rec_t *r = &recs[want[w]];
        seg_of[w] = -1;
        for (int i = r->first; i <= r->last && i >= 0; i++)
            if (segs[i].start <= at && at <= segs[i].end && (seg_of[w] < 0 || segs[i].kind == SEG_MAIN))
                seg_of[w] = i;
        /* a file whose header cannot be read (one just opened, or damaged):
         * the attributes of the nearest readable file of the recording */
        int ok = 0;
        for (int k = 0; seg_of[w] >= 0 && k <= 6 && !ok; k++) {
            int i = seg_of[w] + ((k & 1) ? (k + 1) / 2 : -(k / 2));
            if (i >= r->first && i <= r->last)
                ok = mp4_probe(segs[i].path, &mi[w]) == 0 && (mi[w].has_video || mi[w].has_audio);
        }
        if (!ok)
            seg_of[w] = -1;
    }
    for (int c = 0; c < 2; c++) {
        char *dest = c ? "stdout" : NULL;
        if (c)
            output_http_headers(size);
        size = cat(dest, SEARCH_FILES "GetMediaAttributes_header.xml", 0);
        for (int w = 0; w < nwant; w++)
            if (seg_of[w] >= 0)
                size += emit_media_attributes(dest, want[w], &segs[seg_of[w]], &mi[w]);
        size += cat(dest, SEARCH_FILES "GetMediaAttributes_footer.xml", 0);
    }
    return 0;
}

static int start_search(search_q_t *q, mxml_node_t *op)
{
    char buf[64], tok[Q_LEN + 1];
    const char *op_name = q->kind == 'r' ? "FindRecordings" : "FindEvents";
    long size;
    unsigned int seed = (unsigned int) now_t ^ ((unsigned int) getpid() << 16);

    q->created = (uint32_t) now_t;
    q->nonce = (uint32_t) rand_r(&seed) & 0xffff;
    long ka = parse_duration(node_text(child(op, "KeepAliveTime"), buf, sizeof(buf)), 60);
    q->keepalive = (uint32_t) (ka < 1 ? 1 : ka > 0xffff ? 0xffff : ka);
    long mm = atol(node_text(child(op, "MaxMatches"), buf, sizeof(buf)) ? buf : "0");
    q->max_matches = (uint32_t) (mm < 0 ? 0 : mm > 0xffffff ? 0xffffff : mm);
    q_encode(q, tok, sizeof(tok));

    state_sweep();
    state_write(tok, "-");

    size = cat(NULL, SEARCH_FILES "FindResponse.xml", 4, "%OPERATION%", op_name, "%SEARCH_TOKEN%", tok);
    output_http_headers(size);
    return cat("stdout", SEARCH_FILES "FindResponse.xml", 4, "%OPERATION%", op_name, "%SEARCH_TOKEN%", tok);
}

int search_find_recordings()
{
    mxml_node_t *op;
    search_q_t q;

    load_recordings();
    op = op_node();
    memset(&q, 0, sizeof(q));
    q.kind = 'r';
    q.end = Q_NO_END;
    if (scope_mask(op, &q.recmask) != 0)
        return -1;
    return start_search(&q, op);
}

int search_find_events()
{
    mxml_node_t *op;
    search_q_t q;
    char buf[64];
    time_t t;

    load_recordings();
    op = op_node();
    memset(&q, 0, sizeof(q));
    q.kind = 'e';
    if (parse_datetime(node_text(child(op, "StartPoint"), buf, sizeof(buf)), &t) != 0 || t < 0)
        return fault_invalid_arg("StartPoint is missing or not an xs:dateTime");
    q.start = (uint32_t) t;
    q.end = Q_NO_END;
    if (child(op, "EndPoint")) {
        if (parse_datetime(node_text(child(op, "EndPoint"), buf, sizeof(buf)), &t) != 0 || t < 0)
            return fault_invalid_arg("EndPoint is not an xs:dateTime");
        q.end = (uint32_t) t;
    }
    if (scope_mask(op, &q.recmask) != 0)
        return -1;
    q.flags = topic_flags(op);
    node_text(child(op, "IncludeStartState"), buf, sizeof(buf));
    if (strcmp(buf, "true") == 0 || strcmp(buf, "1") == 0)
        q.flags |= Q_START_STATE;
    return start_search(&q, op);
}

/* The live search a SearchToken names, for an operation that needs one */
static int open_search(char kind, search_q_t *q, char *tok, size_t toksize, char *cursor, size_t csize)
{
    node_text(child(op_node(), "SearchToken"), tok, toksize);
    if (q_decode(tok, q) != 0 || (kind && q->kind != kind) || state_read(tok, q, cursor, csize) != 0)
        return fault_invalid_token();
    return 0;
}

/* how many results go into one answer: MaxResults, else all that are left */
static int page_size(int left)
{
    char buf[32];
    long m = atol(node_text(child(op_node(), "MaxResults"), buf, sizeof(buf)) ? buf : "0");

    return (m > 0 && m < left) ? (int) m : left;
}

/* The recordings in scope, in token order, and where the cursor leaves off */
static int recording_results(const search_q_t *q, const char *cursor, int *list, int *from)
{
    int n = 0;
    const char *after = NULL;

    if (cursor[0] == 'R' && cursor[1] == ' ')
        after = strcmp(cursor + 2, "*") == 0 ? "" : cursor + 2;
    *from = 0;
    for (int ri = 0; ri < nrecs; ri++)
        if ((q->recmask & (1u << ri)) && recs[ri].first >= 0 && (!q->max_matches || (uint32_t) n < q->max_matches)) {
            if (after && strcmp(recs[ri].tag, after) <= 0)
                (*from)++;
            list[n++] = ri;
        }
    return n;
}

/* The events, and where the cursor leaves off */
static int event_results(const search_q_t *q, const char *cursor, ev_t **ev, int *from)
{
    ev_key_t c, k;
    int n = build_events(q, ev);

    *from = 0;
    if (key_parse(cursor, &c))
        while (*from < n) {
            ev_key(&(*ev)[*from], &k);
            if (key_cmp(&k, &c) > 0)
                break;
            (*from)++;
        }
    return n;
}

int search_get_recording_search_results()
{
    search_q_t q;
    char tok[Q_LEN + 8], cursor[CURSOR_LEN];
    long size = 0;
    int list[MAX_RECS], from;

    load_recordings();
    if (open_search('r', &q, tok, sizeof(tok), cursor, sizeof(cursor)) != 0)
        return -1;
    int n = recording_results(&q, cursor, list, &from);
    int to = from + page_size(n - from);
    const char *state = to >= n ? "Completed" : "Searching";

    for (int c = 0; c < 2; c++) {
        char *dest = c ? "stdout" : NULL;
        if (c)
            output_http_headers(size);
        size = cat(dest, SEARCH_FILES "GetRecordingSearchResults_header.xml", 2, "%SEARCH_STATE%", state);
        for (int i = from; i < to; i++)
            size += emit_recording(dest, list[i], "tt:RecordingInformation");
        size += cat(dest, SEARCH_FILES "GetRecordingSearchResults_footer.xml", 0);
    }
    if (to > from) {
        snprintf(cursor, sizeof(cursor), "R %s", recs[list[to - 1]].tag[0] ? recs[list[to - 1]].tag : "*");
        state_write(tok, cursor);
    }
    return 0;
}

int search_get_event_search_results()
{
    search_q_t q;
    char tok[Q_LEN + 8], cursor[CURSOR_LEN];
    long size = 0;
    ev_t *ev = NULL;
    int from;

    load_recordings();
    if (open_search('e', &q, tok, sizeof(tok), cursor, sizeof(cursor)) != 0)
        return -1;
    int n = event_results(&q, cursor, &ev, &from);
    int to = from + page_size(n - from);
    const char *state = to >= n ? "Completed" : "Searching";

    for (int c = 0; c < 2; c++) {
        char *dest = c ? "stdout" : NULL;
        if (c)
            output_http_headers(size);
        size = cat(dest, SEARCH_FILES "GetEventSearchResults_header.xml", 2, "%SEARCH_STATE%", state);
        for (int i = from; i < to; i++)
            size += emit_event(dest, &ev[i]);
        size += cat(dest, SEARCH_FILES "GetEventSearchResults_footer.xml", 0);
    }
    if (to > from) {
        ev_key_t k;
        ev_key(&ev[to - 1], &k);
        key_format(&k, cursor, sizeof(cursor));
        state_write(tok, cursor);
    }
    free(ev);
    return 0;
}

int search_get_search_state()
{
    search_q_t q;
    char tok[Q_LEN + 8], cursor[CURSOR_LEN];
    int n, from;

    load_recordings();
    if (open_search(0, &q, tok, sizeof(tok), cursor, sizeof(cursor)) != 0)
        return -1;
    if (q.kind == 'e') {
        ev_t *ev = NULL;
        n = event_results(&q, cursor, &ev, &from);
        free(ev);
    } else {
        int list[MAX_RECS];
        n = recording_results(&q, cursor, list, &from);
    }
    const char *state = from >= n ? "Completed" : "Searching";
    long size = cat(NULL, SEARCH_FILES "GetSearchState.xml", 2, "%SEARCH_STATE%", state);
    output_http_headers(size);
    return cat("stdout", SEARCH_FILES "GetSearchState.xml", 2, "%SEARCH_STATE%", state);
}

int search_end_search()
{
    search_q_t q;
    char tok[Q_LEN + 8], p[PATH_MAX], endpoint[32], cursor[CURSOR_LEN];

    now_t = time(NULL);
    if (open_search(0, &q, tok, sizeof(tok), cursor, sizeof(cursor)) != 0)
        return -1;
    state_path(tok, p, sizeof(p));
    unlink(p);
    /* the point the search reached: its EndPoint, or now for an open end */
    fmt_time((q.kind == 'e' && q.end != Q_NO_END) ? (time_t) q.end : now_t, endpoint, sizeof(endpoint));
    long size = cat(NULL, SEARCH_FILES "EndSearch.xml", 2, "%ENDPOINT%", endpoint);
    output_http_headers(size);
    return cat("stdout", SEARCH_FILES "EndSearch.xml", 2, "%ENDPOINT%", endpoint);
}

/* A new service has no clients that rely on an empty answer, and the
 * generic empty answer does not declare tse: always the fault. */
int search_unsupported(const char *method)
{
    (void) method;
    send_action_not_supported_fault("search_service");
    return -1;
}

/* ---------- advertisement ---------- */

#define SEARCH_CAPABILITIES_ATTRS "MetadataSearch=\"false\" GeneralStartEvents=\"false\""

void search_service_block(char *buf, size_t size, const char *address, const char *port, int include_capability)
{
    if (!service_ctx.search.enable) {
        buf[0] = '\0';
        return;
    }
    snprintf(buf,
             size,
             "<tds:Service><tds:Namespace>http://www.onvif.org/ver10/search/wsdl</tds:Namespace>"
             "<tds:XAddr>http://%s%s/onvif/search_service</tds:XAddr>%s"
             "<tds:Version><tt:Major>26</tt:Major><tt:Minor>6</tt:Minor></tds:Version></tds:Service>",
             address,
             port,
             include_capability
                 ? "<tds:Capabilities><tse:Capabilities xmlns:tse=\"http://www.onvif.org/ver10/search/wsdl\" " SEARCH_CAPABILITIES_ATTRS
                   "/></tds:Capabilities>"
                 : "");
}

void search_capabilities_block(char *buf, size_t size, const char *address, const char *port)
{
    if (!service_ctx.search.enable) {
        buf[0] = '\0';
        return;
    }
    snprintf(buf,
             size,
             "<tt:Search><tt:XAddr>http://%s%s/onvif/search_service</tt:XAddr><tt:MetadataSearch>false</tt:MetadataSearch></tt:Search>",
             address,
             port);
}
