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
 * Recording Control (ONVIF Recording Control Service, ver10/recording),
 * read operations, over the recorder raptor's rmr is: the recordings are
 * Recording Search's (recordings.c), the streams the recorder is set to
 * record and the tags on the card; each configured recording has one job,
 * whose source is the media profile of its stream (main the first profile,
 * sub the second). The recorder's configuration and state come from a
 * shell command, recording.state in onvif.json, which prints key=value
 * lines: enabled, mode, audio, stream, streams (its configuration) and
 * running, armed, writing (the running recorder).
 *
 * A job's Mode is Active when recording is enabled in the configuration,
 * else Idle; its State is Active while the recorder runs armed, Error when
 * it is enabled but not running or not armed, Idle when it is not enabled.
 * Recordings, tracks and jobs cannot be created, changed or deleted here
 * (DynamicRecordings and DynamicTracks are false); those operations fault
 * ter:ActionNotSupported.
 */

#define _DEFAULT_SOURCE

#include "recording_service.h"

#include "fault.h"
#include "log.h"
#include "mxml_wrapper.h"
#include "onvif_simple_server.h"
#include "recordings.h"
#include "utils.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/wait.h>

extern service_context_t service_ctx;

#define RECORDING_FILES "recording_service_files/"
#define PROFILE_SOURCE "http://www.onvif.org/ver10/schema/Profile"
#define JOB_PREFIX "RecordingJob"
/* rmr records at most three streams (RMR_MAX_TRACKS); the service lists at
 * most MAX_RECS recordings, those on the card included */
#define MAX_JOBS 3

#define RECORDING_CAPABILITIES_ATTRS \
    "DynamicRecordings=\"false\" DynamicTracks=\"false\" Encoding=\"H264 H265 AAC G711 opus\" MaxRecordings=\"8\" MaxRecordingJobs=\"3\" " \
    "Options=\"true\" MetadataRecording=\"false\""

/* ---------- a growing answer ---------- */

typedef struct {
    char *s;
    size_t n, cap;
} buf_t;

static void add(buf_t *b, const char *fmt, ...)
{
    va_list ap;
    int need;

    for (;;) {
        va_start(ap, fmt);
        need = vsnprintf(b->s ? b->s + b->n : NULL, b->s ? b->cap - b->n : 0, fmt, ap);
        va_end(ap);
        if (need < 0)
            return;
        if (b->s && (size_t) need < b->cap - b->n) {
            b->n += (size_t) need;
            return;
        }
        size_t ncap = (b->cap ? b->cap * 2 : 1024) + (size_t) need;
        char *ns = realloc(b->s, ncap);
        if (!ns)
            return;
        b->s = ns;
        b->cap = ncap;
    }
}

/* The answer to an operation: Response.xml around the body */
static int respond(const char *op, buf_t *b)
{
    const char *body = b->s ? b->s : "";
    long size = cat(NULL, RECORDING_FILES "Response.xml", 4, "%OPERATION%", op, "%BODY%", body);

    output_http_headers(size);
    cat("stdout", RECORDING_FILES "Response.xml", 4, "%OPERATION%", op, "%BODY%", body);
    free(b->s);
    return 0;
}

/* ---------- recordings, tracks and jobs ---------- */

static int track_kinds(int ri, int out[2])
{
    int n = 0;

    rec_probe(ri);
    if (rec_list[ri].tracks & TRK_VIDEO)
        out[n++] = TRK_VIDEO;
    if (rec_list[ri].tracks & TRK_AUDIO)
        out[n++] = TRK_AUDIO;
    return n;
}

static const char *track_token(int kind)
{
    return kind == TRK_AUDIO ? AUDIO_TRACK : VIDEO_TRACK;
}

static const char *track_type(int kind)
{
    return kind == TRK_AUDIO ? "Audio" : "Video";
}

static const char *source_tag(int kind)
{
    return kind == TRK_AUDIO ? "AUDIO" : "VIDEO";
}

static void recording_configuration(buf_t *b, int ri)
{
    char name[(HOST_NAME_MAX + 1) * 6], content[96], address[MAX_LEN];

    rec_source(ri, name, sizeof(name), content, sizeof(content));
    rec_device_address(address, sizeof(address));
    add(b,
        "<tt:Source><tt:SourceId>%s</tt:SourceId><tt:Name>%s</tt:Name><tt:Location></tt:Location>"
        "<tt:Description>Recorded on the camera's storage</tt:Description><tt:Address>%s</tt:Address>"
        "<tt:VideoSourceToken>%s</tt:VideoSourceToken></tt:Source><tt:Content>%s</tt:Content>"
        "<tt:MaximumRetentionTime>PT0S</tt:MaximumRetentionTime>",
        rec_video_source_token(),
        name,
        address,
        rec_video_source_token(),
        content);
}

static void track_configuration(buf_t *b, int kind)
{
    add(b, "<tt:TrackType>%s</tt:TrackType><tt:Description>%s</tt:Description>", track_type(kind), track_type(kind));
}

static void job_token(int ri, char *buf, size_t size)
{
    if (rec_list[ri].tag[0])
        snprintf(buf, size, JOB_PREFIX "_%.*s", TAG_LEN - 1, rec_list[ri].tag);
    else
        snprintf(buf, size, JOB_PREFIX);
}

/* the recording a job token names: its configured recording */
static int job_by_token(const char *token)
{
    char t[REC_TOKEN_LEN + 16];

    if (!token)
        return -1;
    for (int ri = 0; ri < rec_count; ri++) {
        if (!rec_list[ri].configured)
            continue;
        job_token(ri, t, sizeof(t));
        if (strcmp(t, token) == 0)
            return ri;
    }
    return -1;
}

static const char *job_mode(void)
{
    return rec_state.enabled ? "Active" : "Idle";
}

/* What the recorder does, whatever its configuration says: armed and running
 * is Active even with recording off in the configuration (switched on at
 * run time), and Error is recording on but not happening */
static const char *job_state(const char **error)
{
    *error = NULL;
    if (rec_state.running && rec_state.armed)
        return "Active";
    if (!rec_state.enabled)
        return "Idle";
    *error = rec_state.running ? "the recorder is not armed" : "the recorder is not running";
    return "Error";
}

static void job_configuration(buf_t *b, int ri)
{
    const char *profile = rec_profile_of_ring(rec_list[ri].ring);
    int kinds[2], n = track_kinds(ri, kinds);

    add(b, "<tt:RecordingToken>%s</tt:RecordingToken><tt:Mode>%s</tt:Mode><tt:Priority>1</tt:Priority>", rec_list[ri].token, job_mode());
    if (profile) {
        add(b, "<tt:Source><tt:SourceToken Type=\"" PROFILE_SOURCE "\"><tt:Token>%s</tt:Token></tt:SourceToken>", profile);
        for (int k = 0; k < n; k++)
            add(b,
                "<tt:Tracks><tt:SourceTag>%s</tt:SourceTag><tt:Destination>%s</tt:Destination></tt:Tracks>",
                source_tag(kinds[k]),
                track_token(kinds[k]));
        add(b, "</tt:Source>");
    }
}

static void job_state_information(buf_t *b, int ri)
{
    const char *profile = rec_profile_of_ring(rec_list[ri].ring), *error;
    const char *state = job_state(&error);
    int kinds[2], n = track_kinds(ri, kinds);

    add(b, "<tt:RecordingToken>%s</tt:RecordingToken><tt:State>%s</tt:State>", rec_list[ri].token, state);
    if (profile) {
        add(b,
            "<tt:Sources><tt:SourceToken Type=\"" PROFILE_SOURCE "\"><tt:Token>%s</tt:Token></tt:SourceToken><tt:State>%s</tt:State><tt:Tracks>",
            profile,
            state);
        for (int k = 0; k < n; k++) {
            add(b, "<tt:Track><tt:SourceTag>%s</tt:SourceTag><tt:Destination>%s</tt:Destination>", source_tag(kinds[k]), track_token(kinds[k]));
            if (error)
                add(b, "<tt:Error>%s</tt:Error>", error);
            add(b, "<tt:State>%s</tt:State></tt:Track>", state);
        }
        add(b, "</tt:Tracks></tt:Sources>");
    }
}

/* Each job's state into its event file (tns1:RecordingConfig/JobState),
 * written when it changed: the notify server sends what changes. With
 * WITH_LIST, also the list of jobs the notify server makes events for. */
void recording_write_job_states(int with_list)
{
    char token[REC_TOKEN_LEN + 16], path[256], old[EVENT_VALUE_LEN];
    const char *error;
    FILE *list = NULL, *f;

    if (with_list) /* the job list at start: the jobs are the configured streams, no files needed */
        rec_skip_listing();
    rec_load();
    if (with_list && !(list = fopen(RECORDING_JOBS_FILE ".new", "w")))
        log_error("Unable to write %s", RECORDING_JOBS_FILE);
    for (int ri = 0; ri < rec_count; ri++) {
        if (!rec_list[ri].configured)
            continue;
        job_token(ri, token, sizeof(token));
        if (list)
            fprintf(list, "%s\n", token);
        snprintf(path, sizeof(path), RECORDING_JOB_FILE "%s", token);
        const char *state = job_state(&error);
        if (read_event_value(path, old, sizeof(old)) == 0 && strcmp(old, state) == 0)
            continue;
        if ((f = fopen(path, "w"))) {
            fprintf(f, "%s\n", state);
            fclose(f);
        }
    }
    if (list) {
        fclose(list);
        rename(RECORDING_JOBS_FILE ".new", RECORDING_JOBS_FILE);
    }
}

static int fault_no_track(void)
{
    send_fault("recording_service", "Sender", "ter:InvalidArgVal", "ter:NoTrack", "No track", "The TrackToken does not reference an existing track");
    return -1;
}

static int fault_no_job(void)
{
    send_fault("recording_service",
               "Sender",
               "ter:InvalidArgVal",
               "ter:NoRecordingJob",
               "No recording job",
               "The JobToken does not reference an existing recording job");
    return -1;
}

static int arg_recording(void)
{
    char buf[128];

    rec_load();
    return rec_by_token(rec_node_text(rec_child(rec_op_node(), "RecordingToken"), buf, sizeof(buf)));
}

static int arg_job(void)
{
    char buf[128];

    rec_load();
    return job_by_token(rec_node_text(rec_child(rec_op_node(), "JobToken"), buf, sizeof(buf)));
}

/* ---------- operations ---------- */

int recording_get_service_capabilities()
{
    buf_t b = {0};

    add(&b, "<trc:Capabilities " RECORDING_CAPABILITIES_ATTRS "/>");
    return respond("GetServiceCapabilities", &b);
}

int recording_get_recordings()
{
    buf_t b = {0};

    rec_load();
    for (int ri = 0; ri < rec_count; ri++) {
        int kinds[2], n = track_kinds(ri, kinds);
        add(&b, "<trc:RecordingItem><tt:RecordingToken>%s</tt:RecordingToken><tt:Configuration>", rec_list[ri].token);
        recording_configuration(&b, ri);
        add(&b, "</tt:Configuration><tt:Tracks>");
        for (int k = 0; k < n; k++) {
            add(&b, "<tt:Track><tt:TrackToken>%s</tt:TrackToken><tt:Configuration>", track_token(kinds[k]));
            track_configuration(&b, kinds[k]);
            add(&b, "</tt:Configuration></tt:Track>");
        }
        add(&b, "</tt:Tracks></trc:RecordingItem>");
    }
    return respond("GetRecordings", &b);
}

int recording_get_recording_configuration()
{
    buf_t b = {0};
    int ri = arg_recording();

    if (ri < 0)
        return rec_fault_no_recording("recording_service");
    add(&b, "<trc:RecordingConfiguration>");
    recording_configuration(&b, ri);
    add(&b, "</trc:RecordingConfiguration>");
    return respond("GetRecordingConfiguration", &b);
}

int recording_get_track_configuration()
{
    buf_t b = {0};
    char buf[64];
    int ri = arg_recording(), kinds[2], n, kind = 0;

    if (ri < 0)
        return rec_fault_no_recording("recording_service");
    rec_node_text(rec_child(rec_op_node(), "TrackToken"), buf, sizeof(buf));
    n = track_kinds(ri, kinds);
    for (int k = 0; k < n; k++)
        if (strcmp(buf, track_token(kinds[k])) == 0)
            kind = kinds[k];
    if (!kind)
        return fault_no_track();
    add(&b, "<trc:TrackConfiguration>");
    track_configuration(&b, kind);
    add(&b, "</trc:TrackConfiguration>");
    return respond("GetTrackConfiguration", &b);
}

int recording_get_recording_jobs()
{
    buf_t b = {0};
    char token[REC_TOKEN_LEN + 16];

    rec_load();
    for (int ri = 0; ri < rec_count; ri++) {
        if (!rec_list[ri].configured)
            continue;
        job_token(ri, token, sizeof(token));
        add(&b, "<trc:JobItem><tt:JobToken>%s</tt:JobToken><tt:JobConfiguration>", token);
        job_configuration(&b, ri);
        add(&b, "</tt:JobConfiguration></trc:JobItem>");
    }
    recording_write_job_states(0);
    return respond("GetRecordingJobs", &b);
}

int recording_get_recording_job_configuration()
{
    buf_t b = {0};
    int ri = arg_job();

    if (ri < 0)
        return fault_no_job();
    add(&b, "<trc:JobConfiguration>");
    job_configuration(&b, ri);
    add(&b, "</trc:JobConfiguration>");
    return respond("GetRecordingJobConfiguration", &b);
}

int recording_get_recording_job_state()
{
    buf_t b = {0};
    int ri = arg_job();

    if (ri < 0)
        return fault_no_job();
    add(&b, "<trc:State>");
    job_state_information(&b, ri);
    add(&b, "</trc:State>");
    recording_write_job_states(0);
    return respond("GetRecordingJobState", &b);
}

int recording_get_recording_options()
{
    buf_t b = {0};
    int ri = arg_recording();

    if (ri < 0)
        return rec_fault_no_recording("recording_service");
    add(&b, "<trc:Options><trc:Job Spare=\"0\" CompatibleSources=\"");
    for (int i = 0, first = 1; i < service_ctx.profiles_num && i < 2; i++)
        if (service_ctx.profiles[i].name) {
            add(&b, "%s%s", first ? "" : " ", service_ctx.profiles[i].name);
            first = 0;
        }
    add(&b, "\"/><trc:Track SpareTotal=\"0\" SpareVideo=\"0\" SpareAudio=\"0\" SpareMetadata=\"0\"/></trc:Options>");
    return respond("GetRecordingOptions", &b);
}

/* The recorder has one switch for every stream it records: a job's mode is
 * the mode of all of them. recording.control does the switching (on the
 * firmware: [recording] enabled, saved, and the recorder started, armed or
 * stopped to match); without it the mode cannot be changed. */
int recording_set_recording_job_mode()
{
    char mode[16], cmd[1024];
    int ri = arg_job(), rc;

    if (ri < 0)
        return fault_no_job();
    rec_node_text(rec_child(rec_op_node(), "Mode"), mode, sizeof(mode));
    if (strcmp(mode, "Active") != 0 && strcmp(mode, "Idle") != 0) {
        send_fault("recording_service", "Sender", "ter:InvalidArgVal", "ter:BadMode", "Bad mode", "The mode is not Active or Idle");
        return -1;
    }
    if (!service_ctx.recording.control || !service_ctx.recording.control[0]) {
        send_action_not_supported_fault("recording_service");
        return -1;
    }
    /* Already so: nothing to do, unless an active job is not recording
     * (the recorder down, say), which the control may put right */
    const char *error;
    if (strcmp(mode, job_mode()) != 0 || strcmp(mode, job_state(&error)) != 0) {
        if (snprintf(cmd, sizeof(cmd), "%s mode %s >/dev/null 2>&1", service_ctx.recording.control, mode) >= (int) sizeof(cmd)) {
            send_fault("recording_service", "Receiver", "ter:Action", "ter:ActionFailed", "Recording not switched", "recording.control is too long");
            return -1;
        }
        rc = system(cmd);
        if (rc == -1 || !WIFEXITED(rc) || WEXITSTATUS(rc) != 0) {
            log_error("recording.control %s failed: %d", mode, rc);
            send_fault("recording_service", "Receiver", "ter:Action", "ter:ActionFailed", "Recording not switched", "The recorder could not be switched");
            return -1;
        }
        rec_refresh_state();
        recording_write_job_states(0);
    }
    buf_t b = {0};
    return respond("SetRecordingJobMode", &b);
}

/* Creating, changing and deleting recordings, tracks and jobs, exports:
 * not offered */
int recording_unsupported(const char *method)
{
    (void) method;
    send_action_not_supported_fault("recording_service");
    return -1;
}

/* ---------- advertisement ---------- */

void recording_service_block(char *buf, size_t size, const char *address, const char *port, int include_capability)
{
    if (!service_ctx.recording.enable) {
        buf[0] = '\0';
        return;
    }
    snprintf(buf,
             size,
             "<tds:Service><tds:Namespace>http://www.onvif.org/ver10/recording/wsdl</tds:Namespace>"
             "<tds:XAddr>http://%s%s/onvif/recording_service</tds:XAddr>%s"
             "<tds:Version><tt:Major>26</tt:Major><tt:Minor>6</tt:Minor></tds:Version></tds:Service>",
             address,
             port,
             include_capability
                 ? "<tds:Capabilities><trc:Capabilities xmlns:trc=\"http://www.onvif.org/ver10/recording/wsdl\" " RECORDING_CAPABILITIES_ATTRS
                   "/></tds:Capabilities>"
                 : "");
}

void recording_capabilities_block(char *buf, size_t size, const char *address, const char *port)
{
    if (!service_ctx.recording.enable) {
        buf[0] = '\0';
        return;
    }
    snprintf(buf,
             size,
             "<tt:Recording><tt:XAddr>http://%s%s/onvif/recording_service</tt:XAddr><tt:ReceiverSource>false</tt:ReceiverSource>"
             "<tt:MediaProfileSource>true</tt:MediaProfileSource><tt:DynamicRecordings>false</tt:DynamicRecordings>"
             "<tt:DynamicTracks>false</tt:DynamicTracks><tt:MaxStringLength>64</tt:MaxStringLength></tt:Recording>",
             address,
             port);
}
