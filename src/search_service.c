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
#include "recordings.h"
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
#define TOPIC_DIALECT "http://www.onvif.org/ver10/tev/topicExpression/ConcreteSet"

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
    if (st.st_mtime + (time_t) q->keepalive < rec_now) {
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
        if (st.st_mtime + (time_t) q.keepalive < rec_now) {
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
    if (strcmp(token, rec_video_source_token()) == 0)
        return 1;
    for (int i = 0; i < service_ctx.profiles_num; i++)
        if (service_ctx.profiles[i].name && strcmp(token, service_ctx.profiles[i].name) == 0)
            return 1;
    return 0;
}

/* The recordings a SearchScope selects, as a mask over rec_list[]; -1 after a
 * fault was sent. */
static int scope_mask(mxml_node_t *op, uint32_t *mask)
{
    mxml_node_t *scope = rec_child(op, "Scope");
    uint32_t all = (rec_count >= 32) ? 0xffffffffu : ((1u << rec_count) - 1);
    uint32_t m = all, sources = 0, recordings = 0;
    int any_source = 0, any_recording = 0;
    char buf[512];

    if (scope) {
        for (mxml_node_t *n = mxmlGetFirstChild(scope); n; n = mxmlGetNextSibling(n)) {
            if (rec_is_element(n, "IncludedSources")) {
                any_source = 1;
                if (source_matches(rec_node_text(rec_child(n, "Token"), buf, sizeof(buf))))
                    sources = all;
            } else if (rec_is_element(n, "IncludedRecordings")) {
                any_recording = 1;
                int ri = rec_by_token(rec_node_text(n, buf, sizeof(buf)));
                if (ri >= 0)
                    recordings |= 1u << ri;
            } else if (rec_is_element(n, "RecordingInformationFilter")) {
                rec_node_text(n, buf, sizeof(buf));
                if (!buf[0])
                    continue;
                uint32_t pass = 0;
                for (int ri = 0; ri < rec_count; ri++) {
                    rec_probe(ri);
                    int v = xpath_match(buf, rec_list[ri].tracks);
                    if (v < 0)
                        return rec_fault_invalid_arg(
                            "search_service",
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
    mxml_node_t *f = rec_child(op, "SearchFilter");
    mxml_node_t *te = NULL;
    char buf[512];
    uint32_t flags = 0;

    if (f)
        for (mxml_node_t *n = mxmlWalkNext(f, f, MXML_DESCEND_ALL); n; n = mxmlWalkNext(n, f, MXML_DESCEND_ALL))
            if (rec_is_element(n, "TopicExpression")) {
                te = n;
                break;
            }
    if (!te || !rec_node_text(te, buf, sizeof(buf))[0])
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

    rec_probe(ri);
    rec_fmt_time(rec_list[ri].earliest, from, sizeof(from));
    rec_fmt_time(rec_list[ri].latest, to, sizeof(to));
    buf[0] = '\0';
    if (rec_list[ri].tracks & TRK_VIDEO)
        o += snprintf(buf + o,
                      size - o,
                      "<tt:Track><tt:TrackToken>" VIDEO_TRACK "</tt:TrackToken><tt:TrackType>Video</tt:TrackType>"
                      "<tt:Description>Video</tt:Description><tt:DataFrom>%s</tt:DataFrom><tt:DataTo>%s</tt:DataTo></tt:Track>",
                      from,
                      to);
    if ((rec_list[ri].tracks & TRK_AUDIO) && o < size)
        snprintf(buf + o,
                 size - o,
                 "<tt:Track><tt:TrackToken>" AUDIO_TRACK "</tt:TrackToken><tt:TrackType>Audio</tt:TrackType>"
                 "<tt:Description>Audio</tt:Description><tt:DataFrom>%s</tt:DataFrom><tt:DataTo>%s</tt:DataTo></tt:Track>",
                 from,
                 to);
}

static long emit_recording(char *dest, int ri, const char *element)
{
    char tracks[1024], from[80], to[80], name[(HOST_NAME_MAX + 1) * 6] = "", address[MAX_LEN], content[96];

    from[0] = to[0] = tracks[0] = '\0';
    if (rec_list[ri].first >= 0) { /* a recording with no data yet has no span or track data */
        char a[32], b[32];
        tracks_xml(ri, tracks, sizeof(tracks));
        rec_fmt_time(rec_list[ri].earliest, a, sizeof(a));
        rec_fmt_time(rec_list[ri].latest, b, sizeof(b));
        snprintf(from, sizeof(from), "<tt:EarliestRecording>%s</tt:EarliestRecording>", a);
        snprintf(to, sizeof(to), "<tt:LatestRecording>%s</tt:LatestRecording>", b);
    }
    rec_source(ri, name, sizeof(name), content, sizeof(content));
    rec_device_address(address, sizeof(address));
    return cat(dest,
               SEARCH_FILES "RecordingInformation.xml",
               26,
               "%ELEMENT%",
               element,
               "%RECORDING_TOKEN%",
               rec_list[ri].token,
               "%SOURCE_ID%",
               rec_video_source_token(),
               "%SOURCE_NAME%",
               name,
               "%SOURCE_ADDRESS%",
               address,
               "%VIDEO_SOURCE_TOKEN%",
               rec_video_source_token(),
               "%EARLIEST%",
               from,
               "%LATEST%",
               to,
               "%CONTENT%",
               content,
               "%TRACKS%",
               tracks,
               "%STATUS%",
               rec_list[ri].first < 0   ? "Initiated"
               : rec_list[ri].recording ? "Recording"
                                        : "Stopped",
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
    snprintf(k->tag, sizeof(k->tag), "%s", rec_list[e->rec].tag);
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

    for (int ri = 0; ri < rec_count; ri++) {
        if (!(q->recmask & (1u << ri)) || rec_list[ri].first < 0)
            continue;
        rec_probe(ri);
        int ntracks = ((rec_list[ri].tracks & TRK_VIDEO) ? 1 : 0) + ((rec_list[ri].tracks & TRK_AUDIO) ? 1 : 0);
        int base = l.n, nruns = 0, have = 0, mhave = 0;
        int open = rec_list[ri].recording;
        time_t *rs = malloc(sizeof(time_t) * (rec_list[ri].last - rec_list[ri].first + 1));
        time_t *re = malloc(sizeof(time_t) * (rec_list[ri].last - rec_list[ri].first + 1));
        time_t ms = 0, me = 0;
        if (!rs || !re) {
            free(rs);
            free(re);
            continue;
        }

        /* the recorded runs, and the motion runs of the clips */
        for (int i = rec_list[ri].first; i <= rec_list[ri].last; i++) {
            seg_t *s = &rec_segs[i];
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
            if (!(open && me + service_ctx.search.gap >= rec_now))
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
    if (k == 0 && (rec_list[ri].tracks & TRK_VIDEO))
        return VIDEO_TRACK;
    return AUDIO_TRACK;
}

static long emit_event(char *dest, const ev_t *e)
{
    char t[32], source[256];
    const char *topic, *dname, *track = ev_track_token(e->rec, e->track);

    rec_fmt_time(e->t, t, sizeof(t));
    switch (e->type) {
    case EV_REC:
        topic = "tns1:RecordingHistory/Recording/State";
        dname = "IsRecording";
        track = ev_track_token(e->rec, 0);
        snprintf(source, sizeof(source), "<tt:SimpleItem Name=\"RecordingToken\" Value=\"%s\"/>", rec_list[e->rec].token);
        break;
    case EV_TRACK:
        topic = "tns1:RecordingHistory/Track/State";
        dname = "IsDataPresent";
        snprintf(source,
                 sizeof(source),
                 "<tt:SimpleItem Name=\"RecordingToken\" Value=\"%s\"/><tt:SimpleItem Name=\"Track\" Value=\"%s\"/>",
                 rec_list[e->rec].token,
                 track);
        break;
    default:
        topic = "tns1:VideoSource/MotionAlarm";
        dname = "State";
        track = ev_track_token(e->rec, 0);
        snprintf(source, sizeof(source), "<tt:SimpleItem Name=\"Source\" Value=\"%s\"/>", rec_video_source_token());
        break;
    }
    return cat(dest,
               SEARCH_FILES "GetEventSearchResults_item.xml",
               22,
               "%RECORDING_TOKEN%",
               rec_list[e->rec].token,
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

    rec_load();
    for (int i = 0; i < rec_count; i++) {
        if (rec_list[i].first < 0)
            continue;
        if (!a || rec_list[i].earliest < a)
            a = rec_list[i].earliest;
        if (rec_list[i].latest > b)
            b = rec_list[i].latest;
    }
    if (!a)
        a = b = rec_now;
    rec_fmt_time(a, from, sizeof(from));
    rec_fmt_time(b, until, sizeof(until));
    snprintf(num, sizeof(num), "%d", rec_count);

    long size = cat(NULL, SEARCH_FILES "GetRecordingSummary.xml", 6, "%DATA_FROM%", from, "%DATA_UNTIL%", until, "%NUMBER_RECORDINGS%", num);
    output_http_headers(size);
    return cat("stdout", SEARCH_FILES "GetRecordingSummary.xml", 6, "%DATA_FROM%", from, "%DATA_UNTIL%", until, "%NUMBER_RECORDINGS%", num);
}

int search_get_recording_information()
{
    char buf[128];
    int ri;
    long size = 0;

    rec_load();
    ri = rec_by_token(rec_node_text(rec_child(rec_op_node(), "RecordingToken"), buf, sizeof(buf)));
    if (ri < 0)
        return rec_fault_no_recording("search_service");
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

    rec_fmt_time(s->start, from, sizeof(from));
    rec_fmt_time(s->end, until, sizeof(until));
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
               rec_list[ri].token,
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

    rec_load();
    op = rec_op_node();
    if (rec_parse_datetime(rec_node_text(rec_child(op, "Time"), buf, sizeof(buf)), &at) != 0)
        return rec_fault_invalid_arg("search_service", "Time is missing or not an xs:dateTime");
    for (mxml_node_t *n = op ? mxmlGetFirstChild(op) : NULL; n; n = mxmlGetNextSibling(n)) {
        if (!rec_is_element(n, "RecordingTokens"))
            continue;
        any = 1;
        int ri = rec_by_token(rec_node_text(n, buf, sizeof(buf)));
        if (ri < 0)
            return rec_fault_no_recording("search_service");
        if (nwant < MAX_RECS)
            want[nwant++] = ri;
    }
    if (!any)
        for (int ri = 0; ri < rec_count; ri++)
            want[nwant++] = ri;

    /* the file of each recording that holds the time asked for */
    for (int w = 0; w < nwant; w++) {
        rec_t *r = &rec_list[want[w]];
        seg_of[w] = -1;
        for (int i = r->first; i <= r->last && i >= 0; i++)
            if (rec_segs[i].start <= at && at <= rec_segs[i].end && (seg_of[w] < 0 || rec_segs[i].kind == SEG_MAIN))
                seg_of[w] = i;
        /* a file whose header cannot be read (one just opened, or damaged):
         * the attributes of the nearest readable file of the recording */
        int ok = 0;
        for (int k = 0; seg_of[w] >= 0 && k <= 6 && !ok; k++) {
            int i = seg_of[w] + ((k & 1) ? (k + 1) / 2 : -(k / 2));
            if (i >= r->first && i <= r->last)
                ok = rec_mp4_probe(rec_segs[i].path, &mi[w]) == 0 && (mi[w].has_video || mi[w].has_audio);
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
                size += emit_media_attributes(dest, want[w], &rec_segs[seg_of[w]], &mi[w]);
        size += cat(dest, SEARCH_FILES "GetMediaAttributes_footer.xml", 0);
    }
    return 0;
}

static int start_search(search_q_t *q, mxml_node_t *op)
{
    char buf[64], tok[Q_LEN + 1];
    const char *op_name = q->kind == 'r' ? "FindRecordings" : "FindEvents";
    long size;
    unsigned int seed = (unsigned int) rec_now ^ ((unsigned int) getpid() << 16);

    q->created = (uint32_t) rec_now;
    q->nonce = (uint32_t) rand_r(&seed) & 0xffff;
    long ka = rec_parse_duration(rec_node_text(rec_child(op, "KeepAliveTime"), buf, sizeof(buf)), 60);
    q->keepalive = (uint32_t) (ka < 1 ? 1 : ka > 0xffff ? 0xffff : ka);
    long mm = atol(rec_node_text(rec_child(op, "MaxMatches"), buf, sizeof(buf)) ? buf : "0");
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

    rec_load();
    op = rec_op_node();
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

    rec_load();
    op = rec_op_node();
    memset(&q, 0, sizeof(q));
    q.kind = 'e';
    if (rec_parse_datetime(rec_node_text(rec_child(op, "StartPoint"), buf, sizeof(buf)), &t) != 0 || t < 0)
        return rec_fault_invalid_arg("search_service", "StartPoint is missing or not an xs:dateTime");
    q.start = (uint32_t) t;
    q.end = Q_NO_END;
    if (rec_child(op, "EndPoint")) {
        if (rec_parse_datetime(rec_node_text(rec_child(op, "EndPoint"), buf, sizeof(buf)), &t) != 0 || t < 0)
            return rec_fault_invalid_arg("search_service", "EndPoint is not an xs:dateTime");
        q.end = (uint32_t) t;
    }
    if (scope_mask(op, &q.recmask) != 0)
        return -1;
    q.flags = topic_flags(op);
    rec_node_text(rec_child(op, "IncludeStartState"), buf, sizeof(buf));
    if (strcmp(buf, "true") == 0 || strcmp(buf, "1") == 0)
        q.flags |= Q_START_STATE;
    return start_search(&q, op);
}

/* The live search a SearchToken names, for an operation that needs one */
static int open_search(char kind, search_q_t *q, char *tok, size_t toksize, char *cursor, size_t csize)
{
    rec_node_text(rec_child(rec_op_node(), "SearchToken"), tok, toksize);
    if (q_decode(tok, q) != 0 || (kind && q->kind != kind) || state_read(tok, q, cursor, csize) != 0)
        return fault_invalid_token();
    return 0;
}

/* how many results go into one answer: MaxResults, else all that are left */
static int page_size(int left)
{
    char buf[32];
    long m = atol(rec_node_text(rec_child(rec_op_node(), "MaxResults"), buf, sizeof(buf)) ? buf : "0");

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
    for (int ri = 0; ri < rec_count; ri++)
        if ((q->recmask & (1u << ri)) && (!q->max_matches || (uint32_t) n < q->max_matches)) {
            if (after && strcmp(rec_list[ri].tag, after) <= 0)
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

    rec_load();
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
        snprintf(cursor, sizeof(cursor), "R %s", rec_list[list[to - 1]].tag[0] ? rec_list[list[to - 1]].tag : "*");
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

    rec_load();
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

    rec_load();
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

    rec_now = time(NULL);
    if (open_search(0, &q, tok, sizeof(tok), cursor, sizeof(cursor)) != 0)
        return -1;
    state_path(tok, p, sizeof(p));
    unlink(p);
    /* the point the search reached: its EndPoint, or now for an open end */
    rec_fmt_time((q.kind == 'e' && q.end != Q_NO_END) ? (time_t) q.end : rec_now, endpoint, sizeof(endpoint));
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
