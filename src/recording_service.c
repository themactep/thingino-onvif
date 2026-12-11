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
 * Recording Control (ONVIF Recording Control Service, ver10/recording)
 * over the recorder raptor's rmr is: the recordings are Recording Search's
 * (recordings.c), the streams the recorder is set to record and the tags on
 * the card, and an empty one for each media profile's stream not recorded,
 * on which a job can be created;
 * each recorded stream has one job, whose source is the media profile of
 * its stream (main the first profile, sub the second). The recorder's
 * configuration and state come from a shell command, recording.state in
 * onvif.json, which prints key=value lines: enabled, audio, stream,
 * streams (its configuration) and running, armed (the running recorder).
 *
 * A job's Mode is Active when recording is enabled in the configuration,
 * else Idle; its State is Active while the recorder runs armed, Error when
 * it is enabled but not running or not armed, Idle otherwise. With
 * recording.control, a shell command, jobs are switched (SetRecordingJobMode:
 * "mode Active|Idle"), created on an empty recording and deleted
 * (CreateRecordingJob, DeleteRecordingJob: "streams <list>", the recorder's
 * [recording] streams); the first stream's job, rmr's untagged one, is not
 * deleted. Recordings and tracks cannot be created, changed or deleted
 * (DynamicRecordings and DynamicTracks are false), nor job configurations
 * changed; those operations fault ter:ActionNotSupported.
 */

#define _DEFAULT_SOURCE

#include "recording_service.h"

#include "fault.h"
#include "log.h"
#include "mxml_wrapper.h"
#include "onvif_simple_server.h"
#include "recordings.h"
#include "utils.h"

#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/file.h>
#include <sys/wait.h>

extern service_context_t service_ctx;

#define RECORDING_FILES "recording_service_files/"
#define PROFILE_SOURCE "http://www.onvif.org/ver10/schema/Profile"
#define JOB_PREFIX "RecordingJob"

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
 * written when it changed: the notify server sends what changes, and a job
 * that does not exist has no file. With WITH_LIST, also the list of jobs
 * the notify server makes events for, those that may be created included. */
/* A job's state into its event file, when it differs. CREATE makes the
 * file; without it only a file that exists is written, so that a reader
 * with an older view of the jobs never brings back a deleted job's file. */
static void write_job_file(int ri, int create)
{
    char token[REC_TOKEN_LEN + 16], path[256], old[EVENT_VALUE_LEN];
    const char *error, *state = job_state(&error);
    FILE *f;

    job_token(ri, token, sizeof(token));
    snprintf(path, sizeof(path), RECORDING_JOB_FILE "%s", token);
    if (read_event_value(path, old, sizeof(old)) == 0 && strcmp(old, state) == 0)
        return;
    if (!(f = fopen(path, create ? "w" : "r+")))
        return;
    fprintf(f, "%s\n", state);
    fflush(f);
    if (ftruncate(fileno(f), ftell(f)) != 0)
        log_error("Unable to truncate %s", path);
    fclose(f);
}

/* Each job's state into its event file (tns1:RecordingConfig/JobState); the
 * notify server sends what changes. With WITH_LIST (-r, before the notify
 * server starts), also the list of jobs it makes events for: the recorded
 * streams' and one per media profile's stream, recorded or not, under the
 * tag rmr would give it, as a job may be created there later; and every
 * file made anew, an absent job's removed. */
void recording_write_job_states(int with_list)
{
    char token[REC_TOKEN_LEN + 16], path[256], tag[TAG_LEN];
    FILE *list = NULL;

    if (with_list) /* the jobs are the configured streams: no files needed */
        rec_skip_listing();
    rec_load();
    if (!with_list) {
        for (int ri = 0; ri < rec_count; ri++)
            if (rec_list[ri].configured)
                write_job_file(ri, 0);
        return;
    }
    if (!(list = fopen(RECORDING_JOBS_FILE ".new", "w")))
        log_error("Unable to write %s", RECORDING_JOBS_FILE);
    for (int ri = 0; ri < rec_count; ri++) {
        job_token(ri, token, sizeof(token));
        if (rec_list[ri].configured) {
            if (list)
                fprintf(list, "%s\n", token);
            write_job_file(ri, 1);
        } else {
            snprintf(path, sizeof(path), RECORDING_JOB_FILE "%s", token);
            unlink(path);
        }
    }
    for (int i = 0; list && i < 2; i++) {
        const char *ring = i ? "sub" : "main";
        if (!rec_profile_of_ring(ring))
            continue;
        rec_default_tag(ring, tag, sizeof(tag));
        snprintf(token, sizeof(token), JOB_PREFIX "_%s", tag);
        int listed = 0;
        for (int ri = 0; ri < rec_count && !listed; ri++)
            listed = rec_list[ri].configured && strcmp(rec_list[ri].tag, tag) == 0;
        if (!listed)
            fprintf(list, "%s\n", token);
    }
    if (list) {
        fclose(list);
        rename(RECORDING_JOBS_FILE ".new", RECORDING_JOBS_FILE);
    }
}

/* Whether the notify server has job TOKEN's events: in the list -r wrote,
 * or, without a list, the events are not in use */
static int job_listed(const char *token)
{
    char line[REC_TOKEN_LEN + 16];
    FILE *f = fopen(RECORDING_JOBS_FILE, "r");
    int found = 0;

    if (!f)
        return 1;
    while (!found && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        found = strcmp(line, token) == 0;
    }
    fclose(f);
    return found;
}

/* Create and Delete one at a time, against the readers' file writes too */
static int lock_jobs(void)
{
    int fd = open(RECORDING_EVENT_DIR "/recording_jobs.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0600);

    if (fd >= 0 && flock(fd, LOCK_EX) != 0) {
        close(fd);
        fd = -1;
    }
    return fd;
}

static void unlock_jobs(int fd)
{
    if (fd >= 0)
        close(fd);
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

/* recording.control VERB ARG (ARG of letters, digits, "_", "-", ":" and
 * ","); 0 when it ran and exited 0 */
static int run_control(const char *verb, const char *arg)
{
    char cmd[1024];
    int rc;

    if (snprintf(cmd, sizeof(cmd), "%s %s %s >/dev/null 2>&1", service_ctx.recording.control, verb, arg) >= (int) sizeof(cmd)) {
        log_error("recording.control is too long");
        return -1;
    }
    rc = system(cmd);
    if (rc == -1 || !WIFEXITED(rc) || WEXITSTATUS(rc) != 0) {
        log_error("recording.control %s %s failed: %d", verb, arg, rc);
        return -1;
    }
    return 0;
}

static int have_control(void)
{
    return service_ctx.recording.control && service_ctx.recording.control[0];
}

static int fault_action_failed(const char *reason)
{
    send_fault("recording_service", "Receiver", "ter:Action", "ter:ActionFailed", "Action failed", (char *) reason);
    return -1;
}

static int fault_bad_configuration(const char *reason)
{
    send_fault("recording_service", "Sender", "ter:InvalidArgVal", "ter:BadConfiguration", "Bad configuration", (char *) reason);
    return -1;
}

/* The media profile a job on recording RI can record (into SOURCES) and
 * whether one can be created there: its own stream's profile for a recorded
 * one; for the empty recording of a profile's stream not recorded, that
 * profile, and a spare job while the recorder has room for a stream and the
 * notify server has the job's JobState events (-r's list). A recording of
 * the card's that is not recorded gets no job. */
static int job_options(int ri, char *sources, size_t size)
{
    char token[REC_TOKEN_LEN + 16];
    const char *p = rec_profile_of_ring(rec_list[ri].ring);

    sources[0] = '\0';
    if (!rec_list[ri].configured && !rec_list[ri].offered)
        return 0;
    if (p)
        snprintf(sources, size, "%s", p);
    if (rec_list[ri].configured || !p || rec_ring_recorded(rec_list[ri].ring))
        return 0;
    job_token(ri, token, sizeof(token));
    return have_control() && rec_nstreams > 0 && rec_nstreams < MAX_STREAMS && job_listed(token);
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
    char sources[128];
    int spare = job_options(ri, sources, sizeof(sources));

    add(&b, "<trc:Options><trc:Job Spare=\"%d\" CompatibleSources=\"%s\"/>", spare, sources);
    add(&b, "<trc:Track SpareTotal=\"0\" SpareVideo=\"0\" SpareAudio=\"0\" SpareMetadata=\"0\"/></trc:Options>");
    return respond("GetRecordingOptions", &b);
}

/* The recorder has one switch for every stream it records: a job's mode is
 * the mode of all of them. recording.control does the switching (on the
 * firmware: [recording] enabled, saved, and the recorder started, armed or
 * stopped to match); without it the mode cannot be changed. */
int recording_set_recording_job_mode()
{
    char mode[16];
    int ri = arg_job();

    if (ri < 0)
        return fault_no_job();
    rec_node_text(rec_child(rec_op_node(), "Mode"), mode, sizeof(mode));
    if (strcmp(mode, "Active") != 0 && strcmp(mode, "Idle") != 0) {
        send_fault("recording_service", "Sender", "ter:InvalidArgVal", "ter:BadMode", "Bad mode", "The mode is not Active or Idle");
        return -1;
    }
    if (!have_control()) {
        send_action_not_supported_fault("recording_service");
        return -1;
    }
    /* Already so: nothing to do, unless an active job is not recording
     * (the recorder down, say), which the control may put right */
    const char *error;
    if (strcmp(mode, job_mode()) != 0 || strcmp(mode, job_state(&error)) != 0) {
        if (run_control("mode", mode) != 0)
            return fault_action_failed("The recorder could not be switched");
        rec_refresh_state();
        recording_write_job_states(0);
    }
    buf_t b = {0};
    return respond("SetRecordingJobMode", &b);
}

/* A job on a profile's empty recording, from that profile: its stream added
 * to the recorder's (as ring:tag, the recording's tag), and recording
 * switched on for an Active job. The recorder has one switch, so the job's
 * Mode is the recorder's after it. Run under the jobs' lock. */
static int create_job(void)
{
    char token[REC_TOKEN_LEN + 16], mode[16], profile[64], spec[256], old[256];
    mxml_node_t *conf = rec_child(rec_op_node(), "JobConfiguration");
    mxml_node_t *source = conf ? rec_child(conf, "Source") : NULL;
    mxml_node_t *st = source ? rec_child(source, "SourceToken") : NULL;
    const char *type = st ? get_attribute(st, "Type") : NULL, *ring;
    int ri;

    rec_load();
    ri = rec_by_token(conf ? rec_node_text(rec_child(conf, "RecordingToken"), token, sizeof(token)) : NULL);
    if (ri < 0)
        return rec_fault_no_recording("recording_service");
    if (!have_control()) {
        send_action_not_supported_fault("recording_service");
        return -1;
    }
    rec_node_text(rec_child(conf, "Mode"), mode, sizeof(mode));
    if (strcmp(mode, "Active") != 0 && strcmp(mode, "Idle") != 0)
        return fault_bad_configuration("The mode is not Active or Idle");
    rec_node_text(st ? rec_child(st, "Token") : NULL, profile, sizeof(profile));
    if (!type || strcmp(type, PROFILE_SOURCE) != 0 || !(ring = rec_ring_of_profile(profile)))
        return fault_bad_configuration("The source is not one of the device's media profiles");
    job_token(ri, token, sizeof(token));
    if (!rec_list[ri].offered || rec_nstreams >= MAX_STREAMS || !job_listed(token)) {
        send_fault("recording_service", "Receiver", "ter:Action", "ter:MaxRecordingJobs", "No spare job", "The recording has no spare job");
        return -1;
    }
    if (strcmp(ring, rec_list[ri].ring) != 0)
        return fault_bad_configuration("The media profile is not the recording's");
    if (rec_streams_spec(old, sizeof(old), NULL, NULL, NULL) != 0 || rec_streams_spec(spec, sizeof(spec), ring, rec_list[ri].tag, NULL) != 0)
        return fault_bad_configuration("The recorder's streams would be too long");
    if (run_control("streams", spec) != 0)
        return fault_action_failed("The recorder's streams could not be changed");
    if (strcmp(mode, "Active") == 0 && !rec_state.enabled && run_control("mode", "Active") != 0) {
        /* not created after all: the streams put back */
        if (run_control("streams", old) != 0)
            log_error("recording: the recorder's streams could not be put back to %s", old);
        return fault_action_failed("The recorder could not be switched");
    }

    snprintf(rec_streams[rec_nstreams].ring, TAG_LEN, "%s", ring);
    snprintf(rec_streams[rec_nstreams].tag, TAG_LEN, "%s", rec_list[ri].tag);
    rec_nstreams++;
    rec_list[ri].configured = 1;
    rec_list[ri].offered = 0;
    rec_refresh_state();
    write_job_file(ri, 1);

    buf_t b = {0};
    add(&b, "<trc:JobToken>%s</trc:JobToken><trc:JobConfiguration>", token);
    job_configuration(&b, ri);
    add(&b, "</trc:JobConfiguration>");
    return respond("CreateRecordingJob", &b);
}

int recording_create_recording_job()
{
    int lock = lock_jobs(), rc = create_job();

    unlock_jobs(lock);
    return rc;
}

/* A job removed: its stream taken out of the recorder's, its event file
 * removed. Not the first stream's, which rmr records untagged: the next
 * would take its place and its recording's name; that job can be set Idle
 * instead. Run under the jobs' lock. */
static int delete_job(void)
{
    char token[REC_TOKEN_LEN + 16], spec[256], path[256];
    int ri = arg_job();

    if (ri < 0)
        return fault_no_job();
    if (!have_control()) {
        send_action_not_supported_fault("recording_service");
        return -1;
    }
    if (!rec_list[ri].tag[0]) {
        send_fault("recording_service",
                   "Receiver",
                   "ter:Action",
                   "ter:CannotDelete",
                   "Cannot delete",
                   "The recorder's first stream cannot be removed; SetRecordingJobMode Idle stops it");
        return -1;
    }
    if (rec_streams_spec(spec, sizeof(spec), NULL, NULL, rec_list[ri].tag) != 0 || run_control("streams", spec) != 0)
        return fault_action_failed("The recorder's streams could not be changed");

    job_token(ri, token, sizeof(token));
    snprintf(path, sizeof(path), RECORDING_JOB_FILE "%s", token);
    unlink(path);
    for (int i = 0; i < rec_nstreams; i++)
        if (strcmp(rec_streams[i].tag, rec_list[ri].tag) == 0) {
            memmove(&rec_streams[i], &rec_streams[i + 1], sizeof(rec_stream_t) * (size_t) (rec_nstreams - i - 1));
            rec_nstreams--;
            break;
        }
    rec_list[ri].configured = 0;

    buf_t b = {0};
    return respond("DeleteRecordingJob", &b);
}

int recording_delete_recording_job()
{
    int lock = lock_jobs(), rc = delete_job();

    unlock_jobs(lock);
    return rc;
}

/* Creating, changing and deleting recordings and tracks, changing a job's
 * configuration, exports: not offered */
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
