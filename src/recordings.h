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

#ifndef RECORDINGS_H
#define RECORDINGS_H

#include <mxml.h>
#include <stddef.h>
#include <time.h>

#define MAX_RECS 8
#define TAG_LEN 32
#define REC_TOKEN_LEN (TAG_LEN + 16)

#define TRK_VIDEO 1
#define TRK_AUDIO 2
#define TRK_METADATA 4
#define TRK_EXTENDED 8

#define VIDEO_TRACK "VIDEO001"
#define AUDIO_TRACK "AUDIO001"

enum { SEG_MAIN, SEG_CLIP, SEG_LOCKED };

/* a recorded file: its span, its recording and kind */
typedef struct {
    time_t start, end;
    int rec;
    int kind;
    char *path;
} seg_t;

/* a recording: one per recorded stream */
typedef struct {
    char tag[TAG_LEN];
    char token[REC_TOKEN_LEN];
    time_t earliest, latest;
    int first, last; /* its files in rec_segs[], sorted by start; first -1: none */
    int tracks;      /* TRK_*, from its newest file */
    int probed;
    int recording;      /* the newest file was written to within gap_seconds */
    int configured;     /* one of the streams the recorder is set to record */
    int offered;        /* not recorded, offered for a job on a media profile's stream */
    char ring[TAG_LEN]; /* its stream (ring), when configured or offered */
} rec_t;

/* a stream the recorder records, in its [recording] streams order */
typedef struct {
    char ring[TAG_LEN];
    char tag[TAG_LEN]; /* empty for the first */
} rec_stream_t;

#define MAX_STREAMS 3 /* rmr records at most three streams */

/* The recorder's configuration and state, from recording.state */
typedef struct {
    int enabled, audio;
    int running, armed;
} rec_state_t;

typedef struct {
    int has_video, has_audio;
    char venc[16], aenc[16];
    int width, height, samplerate;
    double fps;
} mp4_info_t;

extern seg_t *rec_segs;
extern int rec_nsegs;
extern rec_t rec_list[MAX_RECS];
extern int rec_count;
extern time_t rec_now;
extern rec_state_t rec_state;
extern rec_stream_t rec_streams[MAX_STREAMS];
extern int rec_nstreams;

int rec_load(void);
void rec_refresh_state(void);
void rec_skip_listing(void);
int rec_by_token(const char *token);
const char *rec_profile_of_ring(const char *ring);
const char *rec_ring_of_profile(const char *profile);
int rec_ring_recorded(const char *ring);
void rec_default_tag(const char *ring, char *tag, size_t size);
int rec_streams_spec(char *buf, size_t size, const char *add_ring, const char *add_tag, const char *drop_tag);
void rec_probe(int ri);
int rec_mp4_probe(const char *path, mp4_info_t *mi);

void rec_fmt_time(time_t t, char *buf, size_t n);
int rec_parse_datetime(const char *s, time_t *out);
long rec_parse_duration(const char *s, long dflt);
int rec_is_element(mxml_node_t *n, const char *name);
mxml_node_t *rec_op_node(void);
mxml_node_t *rec_child(mxml_node_t *parent, const char *name);
const char *rec_node_text(mxml_node_t *node, char *buf, size_t size);
const char *rec_video_source_token(void);
void rec_device_address(char *buf, size_t size);
void rec_source(int ri, char *name, size_t nsize, char *content, size_t csize);
int rec_fault_no_recording(const char *service);
int rec_fault_invalid_arg(const char *service, const char *detail);

#endif //RECORDINGS_H
