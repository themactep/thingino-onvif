/*
 * Copyright (c) 2024 roleo.
 *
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

#include "conf.h"

#include "log.h"
#include "onvif_simple_server.h"
#include "scopes.h"
#include "utils.h"

#include <errno.h>
#include <fcntl.h>
#include <json_config.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>

extern service_context_t service_ctx;

static void get_string_from_json(char **var, JsonValue *j, const char *name);

static char *dup_cstring(const char *src)
{
    if (!src)
        return NULL;
    size_t len = strlen(src) + 1;
    char *copy = (char *) malloc(len);
    if (copy)
        memcpy(copy, src, len);
    return copy;
}

static int is_rtsp_profile_url(const char *url)
{
    if (!url)
        return 0;

    return (strncmp(url, "rtsp://", 7) == 0) || (strncmp(url, "rtsps://", 8) == 0);
}

static void free_stream_profile_strings(stream_profile_t *profile)
{
    if (!profile)
        return;

    if (profile->name) {
        free(profile->name);
        profile->name = NULL;
    }
    if (profile->url) {
        free(profile->url);
        profile->url = NULL;
    }
    if (profile->snapurl) {
        free(profile->snapurl);
        profile->snapurl = NULL;
    }
}

static void free_imaging_string_list(imaging_string_list_t *list)
{
    if (!list || list->count == 0 || list->items == NULL)
        return;
    for (int i = 0; i < list->count; i++) {
        free(list->items[i]);
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
}

static void parse_string_array(JsonValue *array, imaging_string_list_t *list)
{
    if (!array || !list || array->type != JSON_ARRAY)
        return;

    int array_len = get_array_size(array);
    if (array_len <= 0)
        return;

    char **items = (char **) calloc((size_t) array_len, sizeof(char *));
    if (!items)
        return;

    int copied = 0;
    for (int i = 0; i < array_len; i++) {
        JsonValue *node = get_array_item(array, i);
        if (!node || node->type != JSON_STRING || node->value.string == NULL)
            continue;
        char *dup = dup_cstring(node->value.string);
        if (!dup)
            continue;
        items[copied++] = dup;
    }

    if (copied == 0) {
        free(items);
        return;
    }

    list->items = items;
    list->count = copied;
}

static void parse_float_value(JsonValue *node, imaging_float_value_t *target)
{
    if (!node || !target)
        return;

    if (node->type == JSON_NUMBER) {
        target->present = 1;
        target->value = (float) node->value.number.real;
        target->has_value = 1;
        return;
    }

    if (node->type != JSON_OBJECT)
        return;

    target->present = 1;

    JsonValue *value = get_object_item(node, "value");
    if (value && value->type == JSON_NUMBER) {
        target->value = (float) value->value.number.real;
        target->has_value = 1;
    }

    JsonValue *min = get_object_item(node, "min");
    if (min && min->type == JSON_NUMBER) {
        target->min = (float) min->value.number.real;
        target->has_min = 1;
    }

    JsonValue *max = get_object_item(node, "max");
    if (max && max->type == JSON_NUMBER) {
        target->max = (float) max->value.number.real;
        target->has_max = 1;
    }

    if (!target->has_value && !target->has_min && !target->has_max)
        target->present = 0;
}

static void parse_mode_level(JsonValue *node, imaging_mode_level_t *target)
{
    if (!node || !target)
        return;

    if (node->type == JSON_STRING && node->value.string) {
        target->mode = dup_cstring(node->value.string);
        if (target->mode)
            target->present = 1;
        return;
    }

    if (node->type != JSON_OBJECT)
        return;

    target->present = 1;

    JsonValue *mode = get_object_item(node, "mode");
    if (mode && mode->type == JSON_STRING && mode->value.string)
        target->mode = dup_cstring(mode->value.string);

    parse_string_array(get_object_item(node, "modes"), &target->modes);
    parse_float_value(get_object_item(node, "level"), &target->level);
}

static void parse_focus_config(JsonValue *node, imaging_focus_config_t *target)
{
    if (!node || !target || node->type != JSON_OBJECT)
        return;

    target->present = 1;
    JsonValue *mode = get_object_item(node, "mode");
    if (mode && mode->type == JSON_STRING && mode->value.string)
        target->mode = dup_cstring(mode->value.string);

    parse_string_array(get_object_item(node, "modes"), &target->modes);
    parse_float_value(get_object_item(node, "default_speed"), &target->default_speed);
    parse_float_value(get_object_item(node, "near_limit"), &target->near_limit);
    parse_float_value(get_object_item(node, "far_limit"), &target->far_limit);
}

static void parse_focus_absolute(JsonValue *node, imaging_focus_absolute_move_t *target)
{
    if (!node || !target || node->type != JSON_OBJECT)
        return;

    get_string_from_json(&target->command, node, "command");
    parse_float_value(get_object_item(node, "position"), &target->position);
    parse_float_value(get_object_item(node, "speed"), &target->speed);
    if (target->command)
        target->supported = 1;
}

static void parse_focus_relative(JsonValue *node, imaging_focus_relative_move_t *target)
{
    if (!node || !target || node->type != JSON_OBJECT)
        return;

    get_string_from_json(&target->command, node, "command");
    parse_float_value(get_object_item(node, "distance"), &target->distance);
    parse_float_value(get_object_item(node, "speed"), &target->speed);
    if (target->command)
        target->supported = 1;
}

static void parse_focus_continuous(JsonValue *node, imaging_focus_continuous_move_t *target)
{
    if (!node || !target || node->type != JSON_OBJECT)
        return;

    get_string_from_json(&target->command, node, "command");
    parse_float_value(get_object_item(node, "speed"), &target->speed);
    if (target->command)
        target->supported = 1;
}

static void parse_focus_move(JsonValue *node, imaging_focus_move_config_t *target)
{
    if (!node || !target || node->type != JSON_OBJECT)
        return;

    parse_focus_absolute(get_object_item(node, "absolute"), &target->absolute);
    parse_focus_relative(get_object_item(node, "relative"), &target->relative);
    parse_focus_continuous(get_object_item(node, "continuous"), &target->continuous);
    get_string_from_json(&target->cmd_stop, node, "stop_command");
}

static void parse_white_balance(JsonValue *node, imaging_white_balance_config_t *target)
{
    if (!node || !target || node->type != JSON_OBJECT)
        return;

    target->present = 1;
    JsonValue *mode = get_object_item(node, "mode");
    if (mode && mode->type == JSON_STRING && mode->value.string)
        target->mode = dup_cstring(mode->value.string);

    parse_string_array(get_object_item(node, "modes"), &target->modes);
    parse_float_value(get_object_item(node, "cr_gain"), &target->cr_gain);
    parse_float_value(get_object_item(node, "cb_gain"), &target->cb_gain);
}

static void parse_exposure(JsonValue *node, imaging_exposure_config_t *target)
{
    if (!node || !target || node->type != JSON_OBJECT)
        return;

    target->present = 1;

    JsonValue *mode = get_object_item(node, "mode");
    if (mode && mode->type == JSON_STRING && mode->value.string)
        target->mode = dup_cstring(mode->value.string);

    parse_string_array(get_object_item(node, "modes"), &target->modes);

    JsonValue *priority = get_object_item(node, "priority");
    if (priority && priority->type == JSON_STRING && priority->value.string)
        target->priority = dup_cstring(priority->value.string);

    parse_string_array(get_object_item(node, "priority_modes"), &target->priorities);
    parse_float_value(get_object_item(node, "min_exposure_time"), &target->min_exposure_time);
    parse_float_value(get_object_item(node, "max_exposure_time"), &target->max_exposure_time);
    parse_float_value(get_object_item(node, "exposure_time"), &target->exposure_time);
    parse_float_value(get_object_item(node, "min_gain"), &target->min_gain);
    parse_float_value(get_object_item(node, "max_gain"), &target->max_gain);
    parse_float_value(get_object_item(node, "gain"), &target->gain);
    parse_float_value(get_object_item(node, "min_iris"), &target->min_iris);
    parse_float_value(get_object_item(node, "max_iris"), &target->max_iris);
    parse_float_value(get_object_item(node, "iris"), &target->iris);
}

static void parse_ircut_auto_adjust(JsonValue *node, imaging_ircut_auto_adjustment_t *target)
{
    if (!node || !target || node->type != JSON_OBJECT)
        return;

    target->present = 1;
    JsonValue *boundary_type = get_object_item(node, "boundary_type");
    if (boundary_type && boundary_type->type == JSON_STRING && boundary_type->value.string)
        target->boundary_type = dup_cstring(boundary_type->value.string);

    parse_string_array(get_object_item(node, "boundary_types"), &target->boundary_types);
    parse_float_value(get_object_item(node, "boundary_offset"), &target->boundary_offset);
    parse_float_value(get_object_item(node, "response_time"), &target->response_time);
}

static void free_mode_level(imaging_mode_level_t *target)
{
    if (!target)
        return;
    free(target->mode);
    target->mode = NULL;
    free_imaging_string_list(&target->modes);
}

static void free_focus_config(imaging_focus_config_t *target)
{
    if (!target)
        return;
    free(target->mode);
    target->mode = NULL;
    free_imaging_string_list(&target->modes);
}

static void free_white_balance_config(imaging_white_balance_config_t *target)
{
    if (!target)
        return;
    free(target->mode);
    target->mode = NULL;
    free_imaging_string_list(&target->modes);
}

static void free_exposure_config(imaging_exposure_config_t *target)
{
    if (!target)
        return;
    free(target->mode);
    target->mode = NULL;
    free(target->priority);
    target->priority = NULL;
    free_imaging_string_list(&target->modes);
    free_imaging_string_list(&target->priorities);
}

static void free_ircut_auto_adjust(imaging_ircut_auto_adjustment_t *target)
{
    if (!target)
        return;
    free(target->boundary_type);
    target->boundary_type = NULL;
    free_imaging_string_list(&target->boundary_types);
}

// Remember to free the string
static void get_string_from_json(char **var, JsonValue *j, const char *name)
{
    JsonValue *s = get_object_item(j, name);

    if (s && s->type == JSON_STRING) {
        const char *str_val = s->value.string;
        if (str_val != NULL) {
            *var = (char *) malloc((strlen(str_val) + 1) * sizeof(char));
            strcpy(*var, str_val);
        }
    }
}

void get_int_from_json(int *var, JsonValue *j, char *name)
{
    JsonValue *i = get_object_item(j, name);

    if (i && i->type == JSON_NUMBER) {
        *var = (int) i->value.number.integer;
    }
}

void get_double_from_json(double *var, JsonValue *j, char *name)
{
    JsonValue *d = get_object_item(j, name);

    if (d && d->type == JSON_NUMBER) {
        *var = d->value.number.real;
    }
}

static int apply_loglevel_from_json(int *var, JsonValue *j, const char *name)
{
    JsonValue *l = get_object_item(j, name);

    if (!l)
        return 0;

    if (l->type == JSON_NUMBER) {
        // Handle numeric log level (backward compatibility)
        int level = (int) l->value.number.integer;
        if (level >= LOG_LVL_FATAL && level <= LOG_LVL_TRACE) {
            *var = level;
        } else {
            log_warn("Invalid numeric log level %d in config key '%s', using default", level, name ? name : "log_level");
        }
    } else if (l->type == JSON_STRING) {
        // Handle textual log level
        const char *level_str = l->value.string;
        int level = log_level_from_string(level_str);
        if (level >= 0) {
            *var = level;
        } else {
            log_warn("Invalid textual log level '%s' in config key '%s', using default", level_str, name ? name : "log_level");
        }
    } else {
        log_warn("Invalid log level type for config key '%s', expected string or number", name ? name : "log_level");
    }

    return 1;
}

static int apply_bool_from_json(int *var, JsonValue *j, const char *name)
{
    JsonValue *b = get_object_item(j, name);

    if (!b)
        return 0;

    if (b->type == JSON_BOOL) {
        *var = b->value.boolean ? 1 : 0;
    } else {
        log_warn("Invalid boolean value for config key '%s', using default", name ? name : "unnamed");
    }

    return 1;
}

void get_bool_from_json(int *var, JsonValue *j, char *name)
{
    JsonValue *b = get_object_item(j, name);

    if (b && b->type == JSON_BOOL) {
        *var = b->value.boolean ? 1 : 0;
    } else {
        *var = 0;
    }
}

// Same as get_bool_from_json but leaves *var untouched when the key is
// absent, so callers can distinguish "not configured" from "false".
static void get_bool_from_json_if_present(int *var, JsonValue *j, const char *name)
{
    JsonValue *b = get_object_item(j, name);

    if (b && b->type == JSON_BOOL) {
        *var = b->value.boolean ? 1 : 0;
    }
}

static ircut_mode_t parse_ircut_mode_string(const char *value)
{
    if (!value)
        return IRCUT_MODE_UNSPECIFIED;

    if (strcasecmp(value, "ON") == 0 || strcasecmp(value, "On") == 0) {
        return IRCUT_MODE_ON;
    } else if (strcasecmp(value, "OFF") == 0 || strcasecmp(value, "Off") == 0) {
        return IRCUT_MODE_OFF;
    } else if (strcasecmp(value, "AUTO") == 0 || strcasecmp(value, "Auto") == 0) {
        return IRCUT_MODE_AUTO;
    }

    return IRCUT_MODE_UNSPECIFIED;
}

// Read a KEY=VALUE field from /etc/os-release (the system's single source of
// truth for camera identity) into buf. Returns 0 on success, -1 if the key is
// missing or the file is unreadable.
static int read_os_release(const char *key, char *buf, size_t buflen)
{
    FILE *file;
    char line[256];
    size_t keylen = strlen(key);
    int found = 0;

    file = fopen("/etc/os-release", "r");
    if (!file)
        return -1;

    while (fgets(line, sizeof(line), file)) {
        if (strncmp(line, key, keylen) != 0 || line[keylen] != '=')
            continue;

        char *val = line + keylen + 1;
        size_t vlen = strlen(val);
        while (vlen > 0 && (val[vlen - 1] == '\n' || val[vlen - 1] == '\r'))
            val[--vlen] = '\0';

        // os-release string values may be double-quoted
        vlen = strlen(val);
        if (vlen >= 2 && val[0] == '"' && val[vlen - 1] == '"') {
            val[vlen - 1] = '\0';
            val++;
        }

        snprintf(buf, buflen, "%s", val);
        found = 1;
        break;
    }
    fclose(file);

    return found ? 0 : -1;
}

// Run cmd and capture its first stdout line into buf (trimmed).
static void read_cmd_stdout(const char *cmd, char *buf, size_t buflen)
{
    FILE *p;
    size_t len;

    buf[0] = '\0';
    p = popen(cmd, "r");
    if (!p)
        return;

    if (fgets(buf, buflen, p) == NULL)
        buf[0] = '\0';

    pclose(p);

    len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' '))
        buf[--len] = '\0';
}

// Config-file fallback for a camera identity field (explicit user override).
static void get_camera_field(char **dst, JsonValue *camera_section, JsonValue *json_file, const char *name)
{
    if (camera_section && get_object_item(camera_section, name))
        get_string_from_json(dst, camera_section, name);
    else if (get_object_item(json_file, name))
        get_string_from_json(dst, json_file, name);
}

// Camera identity is read from the system itself, not from a copy cached in
// the config file that goes stale: NAME, IMAGE_ID and BUILD_ID come from
// /etc/os-release, hardware_id is "ingenic_<soc model>" from soc(1), and
// serial_num is the silicon serial number from `soc -s`. The config camera
// section is only an explicit user override for fields the system cannot
// provide (or on non-thingino systems that lack these sources).
static void load_camera_identity_from_system(JsonValue *camera_section, JsonValue *json_file)
{
    char buf[256];

    if (read_os_release("NAME", buf, sizeof(buf)) == 0)
        service_ctx.manufacturer = dup_cstring(buf);

    if (read_os_release("IMAGE_ID", buf, sizeof(buf)) == 0)
        service_ctx.model = dup_cstring(buf);
    if (read_os_release("BUILD_ID", buf, sizeof(buf)) == 0)
        service_ctx.firmware_ver = dup_cstring(buf);

    read_cmd_stdout("soc -m", buf, sizeof(buf));
    if (buf[0]) {
        char hwid[sizeof(buf) + 8];
        snprintf(hwid, sizeof(hwid), "ingenic_%s", buf);
        service_ctx.hardware_id = dup_cstring(hwid);
    }

    read_cmd_stdout("soc -s", buf, sizeof(buf));
    // all-zero means the silicon carries no serial (same rule as
    // lib-serial-mac), treat it as absent
    if (buf[0] && strspn(buf, "0") != strlen(buf))
        service_ctx.serial_num = dup_cstring(buf);

    if (service_ctx.manufacturer == NULL)
        get_camera_field(&service_ctx.manufacturer, camera_section, json_file, "manufacturer");
    if (service_ctx.model == NULL)
        get_camera_field(&service_ctx.model, camera_section, json_file, "model");
    if (service_ctx.firmware_ver == NULL)
        get_camera_field(&service_ctx.firmware_ver, camera_section, json_file, "firmware_ver");
    if (service_ctx.hardware_id == NULL)
        get_camera_field(&service_ctx.hardware_id, camera_section, json_file, "hardware_id");
    if (service_ctx.serial_num == NULL)
        get_camera_field(&service_ctx.serial_num, camera_section, json_file, "serial_num");
}

// Find the primary interface from the routing table (default route) - the
// same choice S96's iface_default() made at boot, but evaluated fresh on
// every config load instead of cached. IPv4 first, then IPv6.
static int get_default_iface(char *buf, size_t buflen)
{
    FILE *file;
    char line[256];

    file = fopen("/proc/net/route", "r");
    if (file) {
        fgets(line, sizeof(line), file); // header
        while (fgets(line, sizeof(line), file)) {
            char iface[32];
            unsigned int dest, flags, mask;
            if (sscanf(line, "%31s %x %*x %x %*d %*d %*d %x", iface, &dest, &flags, &mask) == 4 &&
                dest == 0 && mask == 0 && (flags & 1)) {
                snprintf(buf, buflen, "%s", iface);
                fclose(file);
                return 0;
            }
        }
        fclose(file);
    }

    file = fopen("/proc/net/ipv6_route", "r");
    if (file) {
        while (fgets(line, sizeof(line), file)) {
            char iface[32], dest[33];
            unsigned int plen;
            if (sscanf(line, "%32s %2x %*s %*x %*s %*x %*x %*x %*x %31s", dest, &plen, iface) == 3) {
                int allzero = 1;
                for (size_t i = 0; i < 32; i++)
                    if (dest[i] != '0') {
                        allzero = 0;
                        break;
                    }
                if (allzero && plen == 0) {
                    snprintf(buf, buflen, "%s", iface);
                    fclose(file);
                    return 0;
                }
            }
        }
        fclose(file);
    }

    return -1;
}

// Read a numeric key from /etc/thingino.json (e.g. motors.steps_pan).
// Returns 0 on success.
static int read_thingino_double(const char *key, double *out)
{
    JsonValue *config, *item;

    if (access("/etc/thingino.json", R_OK) != 0)
        return -1;

    config = load_config("/etc/thingino.json");
    if (!config)
        return -1;

    item = get_nested_item(config, key);
    if (!item || item->type != JSON_NUMBER) {
        free_json_value(config);
        return -1;
    }

    *out = item->value.number.real;
    free_json_value(config);
    return 0;
}

// Read "key = value" from a flat config (timps.conf style): strip trailing
// whitespace and inline comments ("#..." after whitespace), unquote.
static void read_key_value(const char *file, const char *key, char *buf, size_t buflen)
{
    FILE *f;
    char line[256];
    size_t keylen = strlen(key);

    buf[0] = '\0';
    f = fopen(file, "r");
    if (!f)
        return;

    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        if (strncmp(p, key, keylen) != 0)
            continue;

        char *eq = p + keylen;
        while (*eq == ' ' || *eq == '\t')
            eq++;
        if (*eq != '=')
            continue;

        char *val = eq + 1;
        while (*val == ' ' || *val == '\t')
            val++;
        size_t len = strlen(val);
        while (len > 0 && (val[len - 1] == '\n' || val[len - 1] == '\r' || val[len - 1] == ' ' || val[len - 1] == '\t'))
            val[--len] = '\0';
        for (char *c = val; *c; c++) {
            if (*c == '#' && c > val && (c[-1] == ' ' || c[-1] == '\t')) {
                *c = '\0';
                break;
            }
        }
        len = strlen(val);
        while (len > 0 && (val[len - 1] == ' ' || val[len - 1] == '\t'))
            val[--len] = '\0';
        if (len >= 2 && ((val[0] == '"' && val[len - 1] == '"') || (val[0] == '\'' && val[len - 1] == '\''))) {
            val[len - 1] = '\0';
            val++;
        }

        snprintf(buf, buflen, "%s", val);
        break;
    }
    fclose(f);
}

// First non-empty string among dotted keys in a JSON document.
static void get_first_string(char **dst, JsonValue *root, const char *keys[])
{
    for (int i = 0; keys[i]; i++) {
        JsonValue *item = get_nested_item(root, keys[i]);
        if (item && item->type == JSON_STRING && item->value.string && item->value.string[0]) {
            *dst = dup_cstring(item->value.string);
            return;
        }
    }
}

// The ONVIF credentials mirror the streamer's RTSP auth (same user/pass for
// SOAP and streams). Read them from the installed streamer's own config
// instead of a copy cached in onvif.json: prudynt.json and strero's
// streamer.d/rtsp.json are JSON, timps.conf is flat key=value, and
// raptor.conf is queried through raptorctl. prudynt keeps the writable user
// layer in /etc/prudynt.user.json, so prefer the consolidated /run/prudynt.json
// when it exists and fall back to the static core before the layer is built.
static void load_streamer_auth(void)
{
    JsonValue *cfg;
    char buf[256];
    const char *prudynt_conf = "/etc/prudynt.json";

    if (access("/run/prudynt.json", R_OK) == 0)
        prudynt_conf = "/run/prudynt.json";

    if (access(prudynt_conf, R_OK) == 0) {
        cfg = load_config(prudynt_conf);
        if (cfg) {
            const char *user_keys[] = {"rtsp.username", NULL};
            const char *pass_keys[] = {"rtsp.password", NULL};
            get_first_string(&service_ctx.username, cfg, user_keys);
            get_first_string(&service_ctx.password, cfg, pass_keys);
            free_json_value(cfg);
        }
        return;
    }

    if (access("/etc/streamer.d/rtsp.json", R_OK) == 0) {
        cfg = load_config("/etc/streamer.d/rtsp.json");
        if (cfg) {
            const char *user_keys[] = {"username", "auth.username", "rtsp.username", NULL};
            const char *pass_keys[] = {"password", "auth.password", "rtsp.password", NULL};
            get_first_string(&service_ctx.username, cfg, user_keys);
            get_first_string(&service_ctx.password, cfg, pass_keys);
            free_json_value(cfg);
        }
        return;
    }

    if (access("/etc/timps.conf", R_OK) == 0) {
        read_key_value("/etc/timps.conf", "rtsp.user", buf, sizeof(buf));
        if (buf[0])
            service_ctx.username = dup_cstring(buf);
        read_key_value("/etc/timps.conf", "rtsp.pass", buf, sizeof(buf));
        if (buf[0])
            service_ctx.password = dup_cstring(buf);
        return;
    }

    if (access("/etc/raptor.conf", R_OK) == 0) {
        read_cmd_stdout("raptorctl config get rtsp username", buf, sizeof(buf));
        if (buf[0])
            service_ctx.username = dup_cstring(buf);
        read_cmd_stdout("raptorctl config get rtsp password", buf, sizeof(buf));
        if (buf[0])
            service_ctx.password = dup_cstring(buf);
    }
}

static void event_set_source(event_t *ev, int idx, const char *name, const char *type, const char *value)
{
    if (!ev || idx < 0 || idx >= MAX_EVENT_SOURCES)
        return;

    ev->sources[idx].name = dup_cstring(name);
    ev->sources[idx].type = dup_cstring(type);
    ev->sources[idx].value = dup_cstring(value);
    if (idx >= ev->sources_num)
        ev->sources_num = idx + 1;
}

int process_json_conf_file(char *file)
{
    JsonValue *value, *item;
    char *tmp;
    JsonValue *json_file;

    int i;
    char stmp[MAX_LEN];

    json_file = load_config(file);
    if (json_file == NULL) {
        log_error("Failed to parse JSON configuration file");
        return -1;
    }

    JsonValue *camera_section = NULL;
    JsonValue *server_section = NULL;

    JsonValue *tmp_section = get_object_item(json_file, "camera");
    if (tmp_section && tmp_section->type == JSON_OBJECT)
        camera_section = tmp_section;

    tmp_section = get_object_item(json_file, "server");
    if (tmp_section && tmp_section->type == JSON_OBJECT)
        server_section = tmp_section;

    // Init variables before reading
    service_ctx.port = 80;
    service_ctx.username = NULL;
    service_ctx.password = NULL;
    service_ctx.manufacturer = NULL;
    service_ctx.model = NULL;
    service_ctx.firmware_ver = NULL;
    service_ctx.serial_num = NULL;
    service_ctx.hardware_id = NULL;
    service_ctx.ifs = NULL;
    service_ctx.adv_enable_media2 = 0;
    service_ctx.adv_fault_if_unknown = 0;
    service_ctx.adv_fault_if_set = 0;
    service_ctx.adv_synology_nvr = 0;
    service_ctx.profiles = NULL;
    service_ctx.profiles_num = 0;
    service_ctx.scopes = NULL;
    service_ctx.scopes_num = 0;
    service_ctx.ptz_node.enable = 0;
    service_ctx.relay_outputs = NULL;
    service_ctx.relay_outputs_num = 0;
    service_ctx.events = NULL;
    service_ctx.events_enable = EVENTS_NONE;
    service_ctx.events_num = 0;
    service_ctx.events_min_interval_ms = 0;
    service_ctx.loglevel = 0;
    service_ctx.raw_log_directory = NULL;
    service_ctx.raw_log_on_error_only = 0;
    service_ctx.imaging = NULL;
    service_ctx.imaging_num = 0;
    service_ctx.search.enable = 0;
    service_ctx.search.list = NULL;
    service_ctx.search.gap = 30;
    service_ctx.search.max_segment = 3600;
    service_ctx.recording.enable = 0;
    service_ctx.recording.state = NULL;
    service_ctx.recording.control = NULL;
    memset(&service_ctx.audio, 0, sizeof(service_ctx.audio));
    service_ctx.audio.backchannel.output_level = 1;
    service_ctx.audio.backchannel.output_level_min = 1;
    service_ctx.audio.backchannel.output_level_max = 1;

    service_ctx.ptz_node.min_step_x = 0;
    service_ctx.ptz_node.max_step_x = 360.0;
    service_ctx.ptz_node.min_step_y = 0;
    service_ctx.ptz_node.max_step_y = 180.0;
    service_ctx.ptz_node.min_step_z = 0.0;
    service_ctx.ptz_node.max_step_z = 0.0;
    service_ctx.ptz_node.pan_min = -1.0;
    service_ctx.ptz_node.pan_max = 1.0;
    service_ctx.ptz_node.tilt_min = -1.0;
    service_ctx.ptz_node.tilt_max = 1.0;
    service_ctx.ptz_node.fov_pan = 0.0;
    service_ctx.ptz_node.fov_tilt = 0.0;
    service_ctx.ptz_node.pan_inverted = 0;
    service_ctx.ptz_node.tilt_inverted = 0;
    service_ctx.ptz_node.get_position = NULL;
    service_ctx.ptz_node.is_moving = NULL;
    service_ctx.ptz_node.move_x = NULL;
    service_ctx.ptz_node.move_y = NULL;
    service_ctx.ptz_node.move_both = NULL;
    service_ctx.ptz_node.move_x_speed = NULL;
    service_ctx.ptz_node.move_y_speed = NULL;
    service_ctx.ptz_node.move_both_speed = NULL;
    service_ctx.ptz_node.move_in = NULL;
    service_ctx.ptz_node.move_out = NULL;
    service_ctx.ptz_node.move_stop = NULL;
    service_ctx.ptz_node.move_preset = NULL;
    service_ctx.ptz_node.goto_home_position = NULL;
    service_ctx.ptz_node.set_preset = NULL;
    service_ctx.ptz_node.set_home_position = NULL;
    service_ctx.ptz_node.remove_preset = NULL;
    service_ctx.ptz_node.jump_to_abs = NULL;
    service_ctx.ptz_node.jump_to_rel = NULL;
    service_ctx.ptz_node.get_presets = NULL;
    service_ctx.ptz_node.max_preset_tours = 0;
    service_ctx.ptz_node.start_tracking = NULL;
    service_ctx.ptz_node.preset_tour_start = NULL;
    service_ctx.ptz_node.preset_tour_stop = NULL;
    service_ctx.ptz_node.preset_tour_pause = NULL;
    service_ctx.ptz_node.jump_to_abs_speed = NULL;
    service_ctx.ptz_node.jump_to_rel_speed = NULL;
    service_ctx.ptz_node.reverse_supported = 0;
    service_ctx.ptz_node.reverse_mode_on = 0;
    service_ctx.ptz_node.eflip_supported = 0;
    service_ctx.ptz_node.eflip_mode_on = 0;
    service_ctx.ptz_node.zoom_enable = -1;

    // Camera identity comes from the system itself (single source of truth);
    // the config camera section is only an explicit user override.
    load_camera_identity_from_system(camera_section, json_file);

    // The primary interface is whatever the routing table says right now
    // (per request for the CGI, at start for the notify daemon); the config
    // server.ifs is only a fallback when there is no default route.
    if (get_default_iface(stmp, sizeof(stmp)) == 0) {
        service_ctx.ifs = dup_cstring(stmp);
    } else if (server_section && get_object_item(server_section, "ifs")) {
        get_string_from_json(&(service_ctx.ifs), server_section, "ifs");
    } else {
        get_string_from_json(&(service_ctx.ifs), json_file, "ifs");
    }

    if (server_section && get_object_item(server_section, "port"))
        get_int_from_json(&(service_ctx.port), server_section, "port");
    else
        get_int_from_json(&(service_ctx.port), json_file, "port");

    int loglevel_set = 0;
    if (server_section) {
        if (apply_loglevel_from_json(&(service_ctx.loglevel), server_section, "log_level")) {
            loglevel_set = 1;
        } else if (apply_loglevel_from_json(&(service_ctx.loglevel), server_section, "loglevel")) {
            loglevel_set = 1;
        }
    }
    if (!loglevel_set) {
        if (!apply_loglevel_from_json(&(service_ctx.loglevel), json_file, "log_level")) {
            apply_loglevel_from_json(&(service_ctx.loglevel), json_file, "loglevel");
        }
    }

    if (server_section && get_object_item(server_section, "log_directory")) {
        get_string_from_json(&(service_ctx.raw_log_directory), server_section, "log_directory");
    } else if (server_section && get_object_item(server_section, "raw_log_directory")) {
        get_string_from_json(&(service_ctx.raw_log_directory), server_section, "raw_log_directory");
    } else if (get_object_item(json_file, "log_directory")) {
        get_string_from_json(&(service_ctx.raw_log_directory), json_file, "log_directory");
    } else {
        get_string_from_json(&(service_ctx.raw_log_directory), json_file, "raw_log_directory");
    }

    int log_error_only_set = 0;
    if (server_section) {
        if (apply_bool_from_json(&(service_ctx.raw_log_on_error_only), server_section, "log_on_error_only")) {
            log_error_only_set = 1;
        } else if (apply_bool_from_json(&(service_ctx.raw_log_on_error_only), server_section, "raw_log_on_error_only")) {
            log_error_only_set = 1;
        }
    }
    if (!log_error_only_set) {
        if (!apply_bool_from_json(&(service_ctx.raw_log_on_error_only), json_file, "log_on_error_only")) {
            if (!apply_bool_from_json(&(service_ctx.raw_log_on_error_only), json_file, "raw_log_on_error_only")) {
                service_ctx.raw_log_on_error_only = 0;
            }
        }
    }

    value = get_object_item(json_file, "scopes");
    if (value && value->type == JSON_ARRAY) {
        int array_len = get_array_size(value);
        for (int i = 0; i < array_len; i++) {
            item = get_array_item(value, i);
            if (item && item->type == JSON_STRING) {
                char filled[256];
                service_ctx.scopes_num++;
                service_ctx.scopes = (char **) realloc(service_ctx.scopes, service_ctx.scopes_num * sizeof(char *));
                const char *str_val = item->value.string;
                // "onvif://www.onvif.org/name" and ".../hardware" get the device's value
                if (scope_fill_bare(str_val, OS_RELEASE_FILE, filled, sizeof(filled)))
                    str_val = filled;
                service_ctx.scopes[service_ctx.scopes_num - 1] = (char *) malloc((strlen(str_val) + 1) * sizeof(char));
                strcpy(service_ctx.scopes[service_ctx.scopes_num - 1], str_val);
            }
        }
    }
    // RTSP credentials are the single source of truth: the installed
    // streamer's own config decides ONVIF auth, so a password change on the
    // streamer applies immediately. The server section in onvif.json is only
    // a fallback for hosts without a streamer config.
    load_streamer_auth();
    if (service_ctx.username == NULL) {
        if (server_section && get_object_item(server_section, "username"))
            get_string_from_json(&(service_ctx.username), server_section, "username");
        else
            get_string_from_json(&(service_ctx.username), json_file, "username");
    }
    if (service_ctx.password == NULL) {
        if (server_section && get_object_item(server_section, "password"))
            get_string_from_json(&(service_ctx.password), server_section, "password");
        else
            get_string_from_json(&(service_ctx.password), json_file, "password");
    }
    get_bool_from_json(&(service_ctx.adv_enable_media2), json_file, "adv_enable_media2");
    get_bool_from_json(&(service_ctx.adv_fault_if_unknown), json_file, "adv_fault_if_unknown");
    get_bool_from_json(&(service_ctx.adv_fault_if_set), json_file, "adv_fault_if_set");
    get_bool_from_json(&(service_ctx.adv_synology_nvr), json_file, "adv_synology_nvr");

    // Apply sane defaults for required fields if not provided in config
    if (service_ctx.manufacturer == NULL) {
        service_ctx.manufacturer = (char *) malloc(strlen(DEFAULT_MANUFACTURER) + 1);
        if (service_ctx.manufacturer)
            strcpy(service_ctx.manufacturer, DEFAULT_MANUFACTURER);
    }
    if (service_ctx.model == NULL) {
        service_ctx.model = (char *) malloc(strlen(DEFAULT_MODEL) + 1);
        if (service_ctx.model)
            strcpy(service_ctx.model, DEFAULT_MODEL);
    }
    if (service_ctx.firmware_ver == NULL) {
        service_ctx.firmware_ver = (char *) malloc(strlen(DEFAULT_FW_VER) + 1);
        if (service_ctx.firmware_ver)
            strcpy(service_ctx.firmware_ver, DEFAULT_FW_VER);
    }
    if (service_ctx.serial_num == NULL) {
        service_ctx.serial_num = (char *) malloc(strlen(DEFAULT_SERIAL_NUM) + 1);
        if (service_ctx.serial_num)
            strcpy(service_ctx.serial_num, DEFAULT_SERIAL_NUM);
    }
    if (service_ctx.hardware_id == NULL) {
        service_ctx.hardware_id = (char *) malloc(strlen(DEFAULT_HW_ID) + 1);
        if (service_ctx.hardware_id)
            strcpy(service_ctx.hardware_id, DEFAULT_HW_ID);
    }
    if (service_ctx.ifs == NULL) {
        service_ctx.ifs = (char *) malloc(strlen(DEFAULT_IFS) + 1);
        if (service_ctx.ifs)
            strcpy(service_ctx.ifs, DEFAULT_IFS);
    }

    // Print debug
    log_debug("model: %s", service_ctx.model);
    log_debug("manufacturer: %s", service_ctx.manufacturer);
    log_debug("firmware_ver: %s", service_ctx.firmware_ver);
    log_debug("hardware_id: %s", service_ctx.hardware_id);
    log_debug("serial_num: %s", service_ctx.serial_num);
    log_debug("ifs: %s", service_ctx.ifs);
    log_debug("port: %d", service_ctx.port);
    log_debug("log_directory: %s", service_ctx.raw_log_directory ? service_ctx.raw_log_directory : "(disabled)");
    log_debug("log_on_error_only: %d", service_ctx.raw_log_on_error_only);
    log_debug("scopes:");
    for (i = 0; i < service_ctx.scopes_num; i++) {
        log_debug("\t%s", service_ctx.scopes[i]);
    }
    if (service_ctx.username != NULL) {
        log_debug("username: %s", service_ctx.username);
        log_debug("password: %s", service_ctx.password ? service_ctx.password : "(null)");
    }
    // Load media profiles from main configuration file.
    // Keep only ONVIF stream profiles (with valid dimensions) and cap at 2.
    value = get_object_item(json_file, "profiles");
    if (value && value->type == JSON_OBJECT) {
        JsonKeyValue *kv = value->value.object_head;
        while (kv) {
            const char *key = kv->key;
            item = kv->value;

            stream_profile_t profile;
            memset(&profile, 0, sizeof(profile));
            profile.type = H264;
            profile.audio_encoder = AAC;
            profile.audio_decoder = AUDIO_NONE;
            profile.framerate = 30;
            profile.bitrate = 5000;

            get_string_from_json(&profile.name, item, "name");
            get_int_from_json(&profile.width, item, "width");
            get_int_from_json(&profile.height, item, "height");
            get_int_from_json(&profile.framerate, item, "framerate");
            get_int_from_json(&profile.bitrate, item, "bitrate");
            get_string_from_json(&profile.url, item, "url");
            get_string_from_json(&profile.snapurl, item, "snapurl");

            char *tmp = NULL;
            get_string_from_json(&tmp, item, "type");
            if (tmp) {
                if (!strcasecmp(tmp, "JPEG"))
                    profile.type = JPEG;
                else if (!strcasecmp(tmp, "MPEG4"))
                    profile.type = MPEG4;
                else if (!strcasecmp(tmp, "H264"))
                    profile.type = H264;
                else if (!strcasecmp(tmp, "H265"))
                    profile.type = H265;
                free(tmp);
            }
            tmp = NULL;
            get_string_from_json(&tmp, item, "audio_encoder");
            if (tmp) {
                if (!strcasecmp(tmp, "NONE"))
                    profile.audio_encoder = AUDIO_NONE;
                else if (!strcasecmp(tmp, "G711"))
                    profile.audio_encoder = G711;
                else if (!strcasecmp(tmp, "G726"))
                    profile.audio_encoder = G726;
                else if (!strcasecmp(tmp, "AAC"))
                    profile.audio_encoder = AAC;
                free(tmp);
            }
            tmp = NULL;
            get_string_from_json(&tmp, item, "audio_decoder");
            if (tmp) {
                if (!strcasecmp(tmp, "NONE"))
                    profile.audio_decoder = AUDIO_NONE;
                else if (!strcasecmp(tmp, "G711"))
                    profile.audio_decoder = G711;
                else if (!strcasecmp(tmp, "G726"))
                    profile.audio_decoder = G726;
                else if (!strcasecmp(tmp, "AAC"))
                    profile.audio_decoder = AAC;
                free(tmp);
            }
            service_ctx.profiles_num++;
            service_ctx.profiles = (stream_profile_t *) realloc(
                service_ctx.profiles, service_ctx.profiles_num * sizeof(stream_profile_t));
            if (!service_ctx.profiles) {
                log_error("Failed to allocate memory for profile '%s'", key ? key : "(null)");
                free_stream_profile_strings(&profile);
                return -1;
            }
            service_ctx.profiles[service_ctx.profiles_num - 1] = profile;
            stream_profile_t *profile_ptr = &service_ctx.profiles[service_ctx.profiles_num - 1];

            if (!is_rtsp_profile_url(profile_ptr->url)) {
                log_info("Skipping non-RTSP profile %s (url=%s)", key, profile_ptr->url ? profile_ptr->url : "(null)");
                free_stream_profile_strings(profile_ptr);
                service_ctx.profiles_num--;
                kv = kv->next;
                continue;
            }

            if (service_ctx.profiles_num > 2) {
                log_warn("Skipping extra RTSP profile %s; only two media profiles are currently supported", key);
                free_stream_profile_strings(profile_ptr);
                service_ctx.profiles_num--;
                kv = kv->next;
                continue;
            }

            log_debug("Profile %s (%d): %s %dx%d",
                      key,
                      service_ctx.profiles_num - 1,
                      profile_ptr->name ? profile_ptr->name : "(null)",
                      profile_ptr->width,
                      profile_ptr->height);

            kv = kv->next;
        }
    }

    value = get_object_item(json_file, "audio");
    if (value && value->type == JSON_OBJECT) {
        get_bool_from_json(&(service_ctx.audio.output_enabled), value, "output_enabled");

        JsonValue *backchannel = get_object_item(value, "backchannel");
        JsonValue *audio_cfg = (backchannel && backchannel->type == JSON_OBJECT) ? backchannel : value;

        get_string_from_json(&(service_ctx.audio.backchannel.name), audio_cfg, "name");
        get_string_from_json(&(service_ctx.audio.backchannel.token), audio_cfg, "token");
        get_string_from_json(&(service_ctx.audio.backchannel.configuration_token), audio_cfg, "configuration_token");
        get_string_from_json(&(service_ctx.audio.backchannel.receive_token), audio_cfg, "receive_token");
        get_string_from_json(&(service_ctx.audio.backchannel.uri), audio_cfg, "uri");
        get_string_from_json(&(service_ctx.audio.backchannel.transport), audio_cfg, "transport");
        get_int_from_json(&(service_ctx.audio.backchannel.output_level), audio_cfg, "output_level");

        JsonValue *level_range = get_object_item(audio_cfg, "output_level_range");
        if (level_range && level_range->type == JSON_OBJECT) {
            get_int_from_json(&(service_ctx.audio.backchannel.output_level_min), level_range, "min");
            get_int_from_json(&(service_ctx.audio.backchannel.output_level_max), level_range, "max");
        }
    }

    if (service_ctx.audio.backchannel.name == NULL)
        service_ctx.audio.backchannel.name = dup_cstring(DEFAULT_AUDIO_OUTPUT_NAME);
    if (service_ctx.audio.backchannel.token == NULL)
        service_ctx.audio.backchannel.token = dup_cstring(DEFAULT_AUDIO_OUTPUT_TOKEN);
    if (service_ctx.audio.backchannel.configuration_token == NULL)
        service_ctx.audio.backchannel.configuration_token = dup_cstring(DEFAULT_AUDIO_OUTPUT_CONFIGURATION_TOKEN);
    if (service_ctx.audio.backchannel.receive_token == NULL)
        service_ctx.audio.backchannel.receive_token = dup_cstring(DEFAULT_AUDIO_OUTPUT_RECEIVE_TOKEN);
    if (service_ctx.audio.backchannel.transport == NULL)
        service_ctx.audio.backchannel.transport = dup_cstring(DEFAULT_AUDIO_BACKCHANNEL_TRANSPORT);
    if (service_ctx.audio.backchannel.uri == NULL)
        service_ctx.audio.backchannel.uri = dup_cstring("rtsp://%s/ch0");

    if (service_ctx.audio.backchannel.output_level_min == 0)
        service_ctx.audio.backchannel.output_level_min = 1;
    if (service_ctx.audio.backchannel.output_level_max == 0)
        service_ctx.audio.backchannel.output_level_max = service_ctx.audio.backchannel.output_level_min;
    if (service_ctx.audio.backchannel.output_level == 0)
        service_ctx.audio.backchannel.output_level = service_ctx.audio.backchannel.output_level_min;

    log_debug("audio.output_enabled: %d", service_ctx.audio.output_enabled);
    log_debug("audio.backchannel token: %s", service_ctx.audio.backchannel.token);
    log_debug("audio.backchannel uri: %s", service_ctx.audio.backchannel.uri);

    // Recording Search: on when enabled and a listing command is set
    value = get_object_item(json_file, "search");
    if (value) {
        JsonValue *en = get_object_item(value, "enable");
        if (en && en->type == JSON_BOOL)
            service_ctx.search.enable = en->value.boolean ? 1 : 0;
        else
            get_int_from_json(&(service_ctx.search.enable), value, "enable");
        get_string_from_json(&(service_ctx.search.list), value, "list");
        get_int_from_json(&(service_ctx.search.gap), value, "gap_seconds");
        get_int_from_json(&(service_ctx.search.max_segment), value, "max_segment_seconds");
        if (service_ctx.search.list == NULL || service_ctx.search.list[0] == '\0')
            service_ctx.search.enable = 0;
        if (service_ctx.search.gap < 1)
            service_ctx.search.gap = 30;
        if (service_ctx.search.max_segment < 1)
            service_ctx.search.max_segment = 3600;
        log_debug("search: enable=%d list=%s gap=%d",
                  service_ctx.search.enable,
                  service_ctx.search.list ? service_ctx.search.list : "",
                  service_ctx.search.gap);
    }

    // Recording Control: on when enabled and a state command is set
    value = get_object_item(json_file, "recording");
    if (value) {
        JsonValue *en = get_object_item(value, "enable");
        if (en && en->type == JSON_BOOL)
            service_ctx.recording.enable = en->value.boolean ? 1 : 0;
        else
            get_int_from_json(&(service_ctx.recording.enable), value, "enable");
        get_string_from_json(&(service_ctx.recording.state), value, "state");
        get_string_from_json(&(service_ctx.recording.control), value, "control");
        if (service_ctx.recording.state == NULL || service_ctx.recording.state[0] == '\0')
            service_ctx.recording.enable = 0;
    }

    // Load PTZ configuration from main configuration file. The step range
    // comes from the system (thingino.json motors.steps_pan/tilt, the same
    // source S96 used to copy into this section) and enable mirrors the
    // presence of /bin/motors; the config keys are only fallbacks.
    value = get_object_item(json_file, "ptz");
    if (value) {
        service_ctx.ptz_node.enable = (access("/bin/motors", F_OK) == 0) ? 1 : 0;
        if (read_thingino_double("motors.steps_pan", &(service_ctx.ptz_node.max_step_x)) != 0)
            get_double_from_json(&(service_ctx.ptz_node.max_step_x), value, "max_step_x");
        if (read_thingino_double("motors.steps_tilt", &(service_ctx.ptz_node.max_step_y)) != 0)
            get_double_from_json(&(service_ctx.ptz_node.max_step_y), value, "max_step_y");
        get_double_from_json(&(service_ctx.ptz_node.min_step_x), value, "min_step_x");
        get_double_from_json(&(service_ctx.ptz_node.min_step_y), value, "min_step_y");
        get_double_from_json(&(service_ctx.ptz_node.min_step_z), value, "min_step_z");
        get_double_from_json(&(service_ctx.ptz_node.max_step_z), value, "max_step_z");
        get_double_from_json(&(service_ctx.ptz_node.pan_min), value, "pan_min");
        get_double_from_json(&(service_ctx.ptz_node.pan_max), value, "pan_max");
        get_double_from_json(&(service_ctx.ptz_node.tilt_min), value, "tilt_min");
        get_double_from_json(&(service_ctx.ptz_node.tilt_max), value, "tilt_max");
        get_double_from_json(&(service_ctx.ptz_node.fov_pan), value, "fov_pan");
        get_double_from_json(&(service_ctx.ptz_node.fov_tilt), value, "fov_tilt");
        get_bool_from_json(&(service_ctx.ptz_node.pan_inverted), value, "pan_inverted");
        get_bool_from_json(&(service_ctx.ptz_node.tilt_inverted), value, "tilt_inverted");
        get_string_from_json(&(service_ctx.ptz_node.get_position), value, "get_position");
        get_string_from_json(&(service_ctx.ptz_node.is_moving), value, "is_moving");
        get_string_from_json(&(service_ctx.ptz_node.move_x), value, "move_x");
        get_string_from_json(&(service_ctx.ptz_node.move_y), value, "move_y");
        get_string_from_json(&(service_ctx.ptz_node.move_both), value, "move_both");
        get_string_from_json(&(service_ctx.ptz_node.move_x_speed), value, "move_x_speed");
        get_string_from_json(&(service_ctx.ptz_node.move_y_speed), value, "move_y_speed");
        get_string_from_json(&(service_ctx.ptz_node.move_both_speed), value, "move_both_speed");
        get_string_from_json(&(service_ctx.ptz_node.move_in), value, "move_in");
        get_string_from_json(&(service_ctx.ptz_node.move_out), value, "move_out");
        get_string_from_json(&(service_ctx.ptz_node.move_stop), value, "move_stop");
        get_string_from_json(&(service_ctx.ptz_node.move_preset), value, "move_preset");
        get_string_from_json(&(service_ctx.ptz_node.goto_home_position), value, "goto_home_position");
        get_string_from_json(&(service_ctx.ptz_node.set_preset), value, "set_preset");
        get_string_from_json(&(service_ctx.ptz_node.set_home_position), value, "set_home_position");
        get_string_from_json(&(service_ctx.ptz_node.remove_preset), value, "remove_preset");
        get_string_from_json(&(service_ctx.ptz_node.jump_to_abs), value, "jump_to_abs");
        get_string_from_json(&(service_ctx.ptz_node.jump_to_rel), value, "jump_to_rel");
        get_string_from_json(&(service_ctx.ptz_node.get_presets), value, "get_presets");
        // Extensions
        get_int_from_json(&(service_ctx.ptz_node.max_preset_tours), value, "max_preset_tours");
        get_string_from_json(&(service_ctx.ptz_node.start_tracking), value, "start_tracking");
        get_string_from_json(&(service_ctx.ptz_node.preset_tour_start), value, "preset_tour_start");
        get_string_from_json(&(service_ctx.ptz_node.preset_tour_stop), value, "preset_tour_stop");
        get_string_from_json(&(service_ctx.ptz_node.preset_tour_pause), value, "preset_tour_pause");
        get_string_from_json(&(service_ctx.ptz_node.jump_to_abs_speed), value, "jump_to_abs_speed");
        get_string_from_json(&(service_ctx.ptz_node.jump_to_rel_speed), value, "jump_to_rel_speed");
        get_bool_from_json(&(service_ctx.ptz_node.reverse_supported), value, "reverse_supported");
        get_bool_from_json(&(service_ctx.ptz_node.eflip_supported), value, "eflip_supported");

        JsonValue *zoom_val = get_object_item(value, "zoom");
        if (zoom_val) {
            if (zoom_val->type == JSON_BOOL) {
                service_ctx.ptz_node.zoom_enable = zoom_val->value.boolean ? 1 : 0;
            } else if (zoom_val->type == JSON_NUMBER) {
                service_ctx.ptz_node.zoom_enable = zoom_val->value.number.integer ? 1 : 0;
            }
        }

        JsonValue *rev_mode = get_object_item(value, "reverse_mode");
        if (rev_mode && rev_mode->type == JSON_STRING) {
            service_ctx.ptz_node.reverse_mode_on = (strcasecmp(rev_mode->value.string, "ON") == 0);
        } else {
            get_bool_from_json(&(service_ctx.ptz_node.reverse_mode_on), value, "reverse_mode_on");
        }

        JsonValue *eflip_mode = get_object_item(value, "eflip_mode");
        if (eflip_mode && eflip_mode->type == JSON_STRING) {
            service_ctx.ptz_node.eflip_mode_on = (strcasecmp(eflip_mode->value.string, "ON") == 0);
        } else {
            get_bool_from_json(&(service_ctx.ptz_node.eflip_mode_on), value, "eflip_mode_on");
        }

        log_debug("zoom enable: %d", service_ctx.ptz_node.zoom_enable);

        // Sync PTZ geometry and axis orientation from the camera profile.
        //
        // /etc/thingino.json is the single source of truth for per-camera
        // motor geometry (motors.steps_pan / motors.steps_tilt) and axis
        // orientation (motors.invert_x / motors.invert_y). The generic
        // onvif.json defaults (max_step_x=4000, max_step_y=2000,
        // *_inverted=false) match no real camera, and every ONVIF verb
        // (absolute/relative/continuous move, GetStatus/GetPosition) maps
        // through them, so a wrong span or a mismatched inversion makes
        // ONVIF act on a differently-scaled, mirrored coordinate space
        // than the WebUI (which talks machine units directly):
        //   - presets land at different spots on every call,
        //   - ContinuousMove wedges the axis past its physical end stop
        //     when max_step_y is larger than the real travel,
        //   - tilt direction appears reversed/bouncing near edges.
        // The motor daemon applies invert_x/invert_y by negating logical
        // moves and reporting the raw kernel counter, i.e. machine units
        // here must match the raw counter frame (which the WebUI uses).
        JsonValue *thingino_json = load_config("/etc/thingino.json");
        if (thingino_json) {
            JsonValue *motors_conf = get_object_item(thingino_json, "motors");
            if (motors_conf && motors_conf->type == JSON_OBJECT) {
                int steps_pan = -1;
                int steps_tilt = -1;
                get_int_from_json(&steps_pan, motors_conf, "steps_pan");
                get_int_from_json(&steps_tilt, motors_conf, "steps_tilt");
                if (steps_pan > 0) {
                    log_debug("ptz max_step_x %f -> %d (from thingino.json)",
                              service_ctx.ptz_node.max_step_x, steps_pan);
                    service_ctx.ptz_node.max_step_x = (double) steps_pan;
                }
                if (steps_tilt > 0) {
                    log_debug("ptz max_step_y %f -> %d (from thingino.json)",
                              service_ctx.ptz_node.max_step_y, steps_tilt);
                    service_ctx.ptz_node.max_step_y = (double) steps_tilt;
                }
                int invert_pan = -1;
                int invert_tilt = -1;
                get_bool_from_json_if_present(&invert_pan, motors_conf, "invert_x");
                get_bool_from_json_if_present(&invert_tilt, motors_conf, "invert_y");
                if (invert_pan == 0 || invert_pan == 1) {
                    log_debug("ptz pan_inverted %d -> %d (from thingino.json)",
                              service_ctx.ptz_node.pan_inverted, invert_pan);
                    service_ctx.ptz_node.pan_inverted = invert_pan;
                }
                if (invert_tilt == 0 || invert_tilt == 1) {
                    log_debug("ptz tilt_inverted %d -> %d (from thingino.json)",
                              service_ctx.ptz_node.tilt_inverted, invert_tilt);
                    service_ctx.ptz_node.tilt_inverted = invert_tilt;
                }
                // Hardware GPIO line inversion (motors.gpio_invert) is a
                // wire-level concern handled inside the kernel driver and
                // the motor daemon; it does not affect the ONVIF mapping.
            }
            free_json_value(thingino_json);
        }
    }

    // Load relays configuration from main configuration file
    value = get_object_item(json_file, "relays");
    if (value && value->type == JSON_ARRAY) {
        int array_len = get_array_size(value);
        log_debug("Found %d relay entries in configuration", array_len);
        for (int i = 0; i < array_len; i++) {
            item = get_array_item(value, i);
            if (!item)
                continue;

            service_ctx.relay_outputs_num++;
            log_debug("Processing relay %zu, relay_outputs_num now: %d", i, service_ctx.relay_outputs_num);
            if (service_ctx.relay_outputs_num >= MAX_RELAY_OUTPUTS) {
                log_error("Too many relay outputs, max is: %d", MAX_RELAY_OUTPUTS);
                service_ctx.relay_outputs_num--;
                continue;
            }

            service_ctx.relay_outputs = (relay_output_t *) realloc(service_ctx.relay_outputs, service_ctx.relay_outputs_num * sizeof(relay_output_t));
            service_ctx.relay_outputs[service_ctx.relay_outputs_num - 1].token = NULL;
            service_ctx.relay_outputs[service_ctx.relay_outputs_num - 1].idle_state = IDLE_STATE_CLOSE;
            service_ctx.relay_outputs[service_ctx.relay_outputs_num - 1].close = NULL;
            service_ctx.relay_outputs[service_ctx.relay_outputs_num - 1].open = NULL;
            char *tmp = NULL;
            get_string_from_json(&(service_ctx.relay_outputs[service_ctx.relay_outputs_num - 1].token), item, "token");
            get_string_from_json(&tmp, item, "idle_state");
            if (tmp) {
                if (!strcasecmp(tmp, "open"))
                    service_ctx.relay_outputs[service_ctx.relay_outputs_num - 1].idle_state = IDLE_STATE_OPEN;
                free(tmp);
            }
            get_string_from_json(&(service_ctx.relay_outputs[service_ctx.relay_outputs_num - 1].close), item, "close");
            get_string_from_json(&(service_ctx.relay_outputs[service_ctx.relay_outputs_num - 1].open), item, "open");
            log_debug("Relay %d configured - close: %s, open: %s",
                      service_ctx.relay_outputs_num - 1,
                      service_ctx.relay_outputs[service_ctx.relay_outputs_num - 1].close
                          ? service_ctx.relay_outputs[service_ctx.relay_outputs_num - 1].close
                          : "(null)",
                      service_ctx.relay_outputs[service_ctx.relay_outputs_num - 1].open
                          ? service_ctx.relay_outputs[service_ctx.relay_outputs_num - 1].open
                          : "(null)");
        }
        log_debug("Finished loading relays. Total relay_outputs_num: %d", service_ctx.relay_outputs_num);
    }

    // Load events configuration from main configuration file
    get_int_from_json(&(service_ctx.events_enable), json_file, "events_enable");
    // Optional global debounce for events (milliseconds); 0 disables
    get_int_from_json(&(service_ctx.events_min_interval_ms), json_file, "events_min_interval_ms");
    value = get_object_item(json_file, "events");
    if (value && value->type == JSON_ARRAY) {
        int array_len = get_array_size(value);
        for (int i = 0; i < array_len; i++) {
            item = get_array_item(value, i);
            if (!item)
                continue;

            service_ctx.events_num++;
            if (service_ctx.events_num > MAX_EVENTS) {
                log_error("Too many events, max is: %d", MAX_EVENTS);
                service_ctx.events_num--;
                break;
            }
            service_ctx.events = (event_t *) realloc(service_ctx.events, service_ctx.events_num * sizeof(event_t));
            event_t *ev = &service_ctx.events[service_ctx.events_num - 1];
            ev->topic = NULL;
            ev->input_file = NULL;
            ev->string_value = 0;
            ev->sources_num = 0;
            for (int s = 0; s < MAX_EVENT_SOURCES; s++) {
                ev->sources[s].name = NULL;
                ev->sources[s].type = NULL;
                ev->sources[s].value = NULL;
            }
            get_string_from_json(&(ev->topic), item, "topic");
            get_string_from_json(&(ev->input_file), item, "input_file");
            if ((ev->topic == NULL) || (ev->input_file == NULL)) {
                log_error("Ignore event %d: topic and input_file are required", i);
                free(ev->topic);
                free(ev->input_file);
                service_ctx.events_num--;
                continue;
            }

            // Event sources: the "sources" array (name/type/value each) is the
            // spec-shaped form (CellMotionDetector carries three);
            // source_name/source_type/source_value remain as the single-item
            // shorthand for existing configs.
            JsonValue *sources = get_object_item(item, "sources");
            if (sources && sources->type == JSON_ARRAY) {
                int snum = get_array_size(sources);
                if (snum > MAX_EVENT_SOURCES)
                    snum = MAX_EVENT_SOURCES;
                for (int s = 0; s < snum; s++) {
                    JsonValue *sitem = get_array_item(sources, s);
                    if (!sitem || sitem->type != JSON_OBJECT)
                        continue;
                    char *name = NULL, *type = NULL, *value = NULL;
                    get_string_from_json(&name, sitem, "name");
                    get_string_from_json(&type, sitem, "type");
                    get_string_from_json(&value, sitem, "value");
                    if (name && name[0])
                        event_set_source(ev, s, name, type, value);
                    free(name);
                    free(type);
                    free(value);
                }
            } else {
                char *name = NULL, *type = NULL, *value = NULL;
                get_string_from_json(&name, item, "source_name");
                get_string_from_json(&type, item, "source_type");
                get_string_from_json(&value, item, "source_value");
                if (name && name[0])
                    event_set_source(ev, 0, name, type, value);
                free(name);
                free(type);
                free(value);
            }

            // Spec: tns1:VideoSource/MotionAlarm's Source item is named
            // "Source" (the video source token), whatever the config says.
            if (ev->topic && strstr(ev->topic, "VideoSource/MotionAlarm") && ev->sources_num > 0) {
                char *name = dup_cstring("Source");
                free(ev->sources[0].name);
                ev->sources[0].name = name;
            }
        }
    }

    value = get_object_item(json_file, "imaging");
    if (value && value->type == JSON_ARRAY) {
        int array_len = get_array_size(value);
        for (int i = 0; i < array_len; i++) {
            item = get_array_item(value, i);
            if (!item || item->type != JSON_OBJECT)
                continue;

            if (service_ctx.imaging_num >= MAX_IMAGING_ENTRIES) {
                log_warn("Ignoring imaging entry %d: max %d reached", i, MAX_IMAGING_ENTRIES);
                break;
            }

            service_ctx.imaging_num++;
            service_ctx.imaging = (imaging_entry_t *) realloc(service_ctx.imaging, service_ctx.imaging_num * sizeof(imaging_entry_t));
            imaging_entry_t *entry = &service_ctx.imaging[service_ctx.imaging_num - 1];
            memset(entry, 0, sizeof(*entry));
            entry->ircut_mode = IRCUT_MODE_AUTO;
            entry->focus_state = IMAGING_FOCUS_STATE_IDLE;

            get_string_from_json(&(entry->video_source_token), item, "video_source_token");
            if (entry->video_source_token == NULL) {
                entry->video_source_token = (char *) malloc(strlen("VideoSourceToken") + 1);
                if (entry->video_source_token)
                    strcpy(entry->video_source_token, "VideoSourceToken");
            }

            char *tmp_state = NULL;
            get_string_from_json(&tmp_state, item, "ircut_state");
            if (tmp_state != NULL) {
                ircut_mode_t parsed = parse_ircut_mode_string(tmp_state);
                if (parsed != IRCUT_MODE_UNSPECIFIED) {
                    entry->ircut_mode = parsed;
                }
                free(tmp_state);
            }

            JsonValue *modes = get_object_item(item, "ircut_modes");
            if (modes && modes->type == JSON_ARRAY) {
                int modes_len = get_array_size(modes);
                for (int j = 0; j < modes_len; j++) {
                    JsonValue *mode_val = get_array_item(modes, j);
                    if (mode_val && mode_val->type == JSON_STRING) {
                        ircut_mode_t parsed = parse_ircut_mode_string(mode_val->value.string);
                        if (parsed == IRCUT_MODE_ON)
                            entry->supports_ircut_on = 1;
                        else if (parsed == IRCUT_MODE_OFF)
                            entry->supports_ircut_off = 1;
                        else if (parsed == IRCUT_MODE_AUTO)
                            entry->supports_ircut_auto = 1;
                    }
                }
            }

            if (!entry->supports_ircut_on && !entry->supports_ircut_off && !entry->supports_ircut_auto) {
                // Default to manual day/night if no explicit modes provided
                entry->supports_ircut_on = 1;
                entry->supports_ircut_off = 1;
            }

            get_string_from_json(&(entry->cmd_ircut_on), item, "cmd_ircut_on");
            get_string_from_json(&(entry->cmd_ircut_off), item, "cmd_ircut_off");
            get_string_from_json(&(entry->cmd_ircut_auto), item, "cmd_ircut_auto");

            if (entry->ircut_mode == IRCUT_MODE_UNSPECIFIED) {
                if (entry->supports_ircut_auto)
                    entry->ircut_mode = IRCUT_MODE_AUTO;
                else if (entry->supports_ircut_on)
                    entry->ircut_mode = IRCUT_MODE_ON;
                else if (entry->supports_ircut_off)
                    entry->ircut_mode = IRCUT_MODE_OFF;
                else
                    entry->ircut_mode = IRCUT_MODE_AUTO;
            }

            parse_mode_level(get_object_item(item, "backlight_compensation"), &entry->backlight);
            parse_float_value(get_object_item(item, "brightness"), &entry->brightness);
            parse_float_value(get_object_item(item, "color_saturation"), &entry->color_saturation);
            parse_float_value(get_object_item(item, "contrast"), &entry->contrast);
            parse_float_value(get_object_item(item, "sharpness"), &entry->sharpness);
            parse_exposure(get_object_item(item, "exposure"), &entry->exposure);
            parse_focus_config(get_object_item(item, "focus"), &entry->focus);
            parse_mode_level(get_object_item(item, "wide_dynamic_range"), &entry->wide_dynamic_range);
            parse_white_balance(get_object_item(item, "white_balance"), &entry->white_balance);
            parse_ircut_auto_adjust(get_object_item(item, "ircut_auto_adjustment"), &entry->ircut_auto_adjustment);
            parse_mode_level(get_object_item(item, "image_stabilization"), &entry->image_stabilization);
            parse_mode_level(get_object_item(item, "tone_compensation"), &entry->tone_compensation);
            parse_mode_level(get_object_item(item, "defogging"), &entry->defogging);
            parse_float_value(get_object_item(item, "noise_reduction"), &entry->noise_reduction);
            parse_focus_move(get_object_item(item, "focus_move"), &entry->focus_move);
            get_string_from_json(&(entry->cmd_apply_preset), item, "cmd_apply_preset");
            get_string_from_json(&(entry->default_preset_token), item, "default_preset_token");

            JsonValue *presets = get_object_item(item, "presets");
            if (presets && presets->type == JSON_ARRAY) {
                int preset_len = get_array_size(presets);
                if (preset_len > 0) {
                    entry->presets = (imaging_preset_entry_t *) calloc((size_t) preset_len, sizeof(imaging_preset_entry_t));
                    if (entry->presets) {
                        for (int j = 0; j < preset_len; j++) {
                            JsonValue *preset_node = get_array_item(presets, j);
                            if (!preset_node || preset_node->type != JSON_OBJECT)
                                continue;

                            imaging_preset_entry_t *preset = &entry->presets[entry->preset_count];
                            get_string_from_json(&preset->token, preset_node, "token");
                            if (!preset->token)
                                continue;
                            get_string_from_json(&preset->name, preset_node, "name");
                            get_string_from_json(&preset->type, preset_node, "type");
                            get_string_from_json(&preset->command, preset_node, "command");
                            entry->preset_count++;
                            if (entry->preset_count >= preset_len)
                                break;
                        }
                    }
                }
            }

            if (entry->default_preset_token != NULL) {
                entry->current_preset_token = dup_cstring(entry->default_preset_token);
            } else if (entry->preset_count > 0 && entry->presets && entry->presets[0].token != NULL) {
                entry->current_preset_token = dup_cstring(entry->presets[0].token);
            }

            log_debug("Imaging[%d] token=%s ircut=%d modes on:%d off:%d auto:%d",
                      service_ctx.imaging_num - 1,
                      entry->video_source_token ? entry->video_source_token : "(null)",
                      entry->ircut_mode,
                      entry->supports_ircut_on,
                      entry->supports_ircut_off,
                      entry->supports_ircut_auto);
        }
    }

    log_debug("adv_enable_media2: %d", service_ctx.adv_enable_media2);
    log_debug("adv_fault_if_unknown: %d", service_ctx.adv_fault_if_unknown);
    log_debug("adv_fault_if_set: %d", service_ctx.adv_fault_if_set);
    log_debug("adv_synology_nvr: %d", service_ctx.adv_synology_nvr);
    log_debug("");

    if (service_ctx.relay_outputs != NULL) {
        if (service_ctx.events_enable == EVENTS_NONE)
            service_ctx.events_enable = EVENTS_PULLPOINT;

        for (i = 0; i < service_ctx.relay_outputs_num; i++) {
            service_ctx.events_num++;
            if (service_ctx.events_num > MAX_EVENTS) {
                log_error("Unable to add relay event, too many events, max is: %d", MAX_EVENTS);
                service_ctx.events_num--;
                break;
            }

            log_debug("Adding event for relay output %d", i);
            service_ctx.events = (event_t *) realloc(service_ctx.events, service_ctx.events_num * sizeof(event_t));
            event_t *ev = &service_ctx.events[service_ctx.events_num - 1];
            ev->topic = (char *) malloc(strlen("tns1:Device/Trigger/Relay") + 1);
            strcpy(ev->topic, "tns1:Device/Trigger/Relay");
            log_debug("topic: tns1:Device/Trigger/Relay");
            ev->string_value = 0;
            ev->sources_num = 0;
            for (int s = 0; s < MAX_EVENT_SOURCES; s++) {
                ev->sources[s].name = NULL;
                ev->sources[s].type = NULL;
                ev->sources[s].value = NULL;
            }
            sprintf(stmp, "RelayOutputToken_%d", i);
            event_set_source(ev, 0, "RelayToken", "tt:ReferenceToken", stmp);
            log_debug("source_name: RelayToken");
            log_debug("source_type: tt:ReferenceToken");
            log_debug("source_value: %s", stmp);
            sprintf(stmp, "/tmp/onvif_notify_server/relay_output_%d", i);
            ev->input_file = (char *) malloc(strlen(stmp) + 1);
            strcpy(ev->input_file, stmp);
            log_debug("input_file: %s", stmp);
        }
    }

    // Recording Control: a JobState event for each job of the list the notify
    // server started with, the same in every process so their indices agree
    FILE *jobs = service_ctx.recording.enable ? fopen(RECORDING_JOBS_FILE, "r") : NULL;
    if (jobs) {
        char job[64];
        if (service_ctx.events_enable == EVENTS_NONE)
            service_ctx.events_enable = EVENTS_PULLPOINT;
        while (fgets(job, sizeof(job), jobs)) {
            job[strcspn(job, "\r\n")] = '\0';
            if (!job[0] || strchr(job, '/'))
                continue;
            if (service_ctx.events_num >= MAX_EVENTS) {
                log_error("Unable to add the job state event of %s, too many events, max is: %d", job, MAX_EVENTS);
                break;
            }
            service_ctx.events_num++;
            service_ctx.events = (event_t *) realloc(service_ctx.events, service_ctx.events_num * sizeof(event_t));
            event_t *ev = &service_ctx.events[service_ctx.events_num - 1];
            memset(ev, 0, sizeof(*ev));
            ev->topic = dup_cstring("tns1:RecordingConfig/JobState");
            event_set_source(ev, 0, "RecordingJobToken", "tt:RecordingJobReference", job);
            snprintf(stmp, sizeof(stmp), RECORDING_JOB_FILE "%s", job);
            ev->input_file = dup_cstring(stmp);
            ev->string_value = 1;
        }
        fclose(jobs);
    }

    // Keep json_file alive - it will be freed by the system when the program exits
    // In a long-running program, you would store json_file globally and free it in cleanup

    // Ensure the highest resolution profile is Profile_0 (Main Stream)
    if (service_ctx.profiles_num > 1) {
        // Simple bubble sort for descending resolution
        for (int i = 0; i < service_ctx.profiles_num - 1; i++) {
            for (int j = 0; j < service_ctx.profiles_num - i - 1; j++) {
                long res1 = (long)service_ctx.profiles[j].width * service_ctx.profiles[j].height;
                long res2 = (long)service_ctx.profiles[j + 1].width * service_ctx.profiles[j + 1].height;

                if (res2 > res1) {
                    // Swap
                    stream_profile_t temp = service_ctx.profiles[j];
                    service_ctx.profiles[j] = service_ctx.profiles[j + 1];
                    service_ctx.profiles[j + 1] = temp;
                    log_debug("Swapped Profile_%d and Profile_%d to prioritize higher resolution", j, j+1);
                }
            }
        }
    }

    return 0;
}

void free_conf_file()
{
    int i;

    if (service_ctx.events_enable == 1) {
        for (i = service_ctx.events_num - 1; i >= 0; i--) {
            if (service_ctx.events[i].input_file != NULL)
                free(service_ctx.events[i].input_file);
            for (int s = 0; s < MAX_EVENT_SOURCES; s++) {
                free(service_ctx.events[i].sources[s].name);
                free(service_ctx.events[i].sources[s].type);
                free(service_ctx.events[i].sources[s].value);
            }
            if (service_ctx.events[i].topic != NULL)
                free(service_ctx.events[i].topic);
        }
    }

    if (service_ctx.audio.backchannel.name != NULL)
        free(service_ctx.audio.backchannel.name);
    if (service_ctx.audio.backchannel.token != NULL)
        free(service_ctx.audio.backchannel.token);
    if (service_ctx.audio.backchannel.configuration_token != NULL)
        free(service_ctx.audio.backchannel.configuration_token);
    if (service_ctx.audio.backchannel.receive_token != NULL)
        free(service_ctx.audio.backchannel.receive_token);
    if (service_ctx.audio.backchannel.uri != NULL)
        free(service_ctx.audio.backchannel.uri);
    if (service_ctx.audio.backchannel.transport != NULL)
        free(service_ctx.audio.backchannel.transport);

    if (service_ctx.ptz_node.enable == 1) {
        if (service_ctx.ptz_node.jump_to_rel != NULL)
            free(service_ctx.ptz_node.jump_to_rel);
        if (service_ctx.ptz_node.jump_to_abs != NULL)
            free(service_ctx.ptz_node.jump_to_abs);
        if (service_ctx.ptz_node.remove_preset != NULL)
            free(service_ctx.ptz_node.remove_preset);
        if (service_ctx.ptz_node.set_home_position != NULL)
            free(service_ctx.ptz_node.set_home_position);
        if (service_ctx.ptz_node.set_preset != NULL)
            free(service_ctx.ptz_node.set_preset);
        if (service_ctx.ptz_node.goto_home_position != NULL)
            free(service_ctx.ptz_node.goto_home_position);
        if (service_ctx.ptz_node.move_preset != NULL)
            free(service_ctx.ptz_node.move_preset);
        if (service_ctx.ptz_node.move_out != NULL)
            free(service_ctx.ptz_node.move_out);
        if (service_ctx.ptz_node.move_stop != NULL)
            free(service_ctx.ptz_node.move_stop);
        if (service_ctx.ptz_node.move_in != NULL)
            free(service_ctx.ptz_node.move_in);
        if (service_ctx.ptz_node.move_both != NULL)
            free(service_ctx.ptz_node.move_both);
        if (service_ctx.ptz_node.move_x_speed != NULL)
            free(service_ctx.ptz_node.move_x_speed);
        if (service_ctx.ptz_node.move_y_speed != NULL)
            free(service_ctx.ptz_node.move_y_speed);
        if (service_ctx.ptz_node.move_both_speed != NULL)
            free(service_ctx.ptz_node.move_both_speed);
        if (service_ctx.ptz_node.move_y != NULL)
            free(service_ctx.ptz_node.move_y);
        if (service_ctx.ptz_node.move_x != NULL)
            free(service_ctx.ptz_node.move_x);
        if (service_ctx.ptz_node.is_moving != NULL)
            free(service_ctx.ptz_node.is_moving);
        if (service_ctx.ptz_node.get_position != NULL)
            free(service_ctx.ptz_node.get_position);
        if (service_ctx.ptz_node.get_presets != NULL)
            free(service_ctx.ptz_node.get_presets);
        if (service_ctx.ptz_node.start_tracking != NULL)
            free(service_ctx.ptz_node.start_tracking);
        if (service_ctx.ptz_node.preset_tour_start != NULL)
            free(service_ctx.ptz_node.preset_tour_start);
        if (service_ctx.ptz_node.preset_tour_stop != NULL)
            free(service_ctx.ptz_node.preset_tour_stop);
        if (service_ctx.ptz_node.preset_tour_pause != NULL)
            free(service_ctx.ptz_node.preset_tour_pause);
        if (service_ctx.ptz_node.jump_to_abs_speed != NULL)
            free(service_ctx.ptz_node.jump_to_abs_speed);
        if (service_ctx.ptz_node.jump_to_rel_speed != NULL)
            free(service_ctx.ptz_node.jump_to_rel_speed);
    }

    for (i = service_ctx.relay_outputs_num - 1; i >= 0; i--) {
        if (service_ctx.relay_outputs[i].open != NULL)
            free(service_ctx.relay_outputs[i].open);
        if (service_ctx.relay_outputs[i].close != NULL)
            free(service_ctx.relay_outputs[i].close);
    }
    if (service_ctx.relay_outputs != NULL)
        free(service_ctx.relay_outputs);

    for (i = service_ctx.imaging_num - 1; i >= 0; i--) {
        if (service_ctx.imaging[i].video_source_token != NULL)
            free(service_ctx.imaging[i].video_source_token);
        if (service_ctx.imaging[i].cmd_ircut_on != NULL)
            free(service_ctx.imaging[i].cmd_ircut_on);
        if (service_ctx.imaging[i].cmd_ircut_off != NULL)
            free(service_ctx.imaging[i].cmd_ircut_off);
        if (service_ctx.imaging[i].cmd_ircut_auto != NULL)
            free(service_ctx.imaging[i].cmd_ircut_auto);
        free_mode_level(&service_ctx.imaging[i].backlight);
        free_mode_level(&service_ctx.imaging[i].wide_dynamic_range);
        free_mode_level(&service_ctx.imaging[i].image_stabilization);
        free_mode_level(&service_ctx.imaging[i].tone_compensation);
        free_mode_level(&service_ctx.imaging[i].defogging);
        free_exposure_config(&service_ctx.imaging[i].exposure);
        free_focus_config(&service_ctx.imaging[i].focus);
        free_white_balance_config(&service_ctx.imaging[i].white_balance);
        free_ircut_auto_adjust(&service_ctx.imaging[i].ircut_auto_adjustment);
        if (service_ctx.imaging[i].focus_move.absolute.command)
            free(service_ctx.imaging[i].focus_move.absolute.command);
        if (service_ctx.imaging[i].focus_move.relative.command)
            free(service_ctx.imaging[i].focus_move.relative.command);
        if (service_ctx.imaging[i].focus_move.continuous.command)
            free(service_ctx.imaging[i].focus_move.continuous.command);
        if (service_ctx.imaging[i].focus_move.cmd_stop)
            free(service_ctx.imaging[i].focus_move.cmd_stop);
        if (service_ctx.imaging[i].cmd_apply_preset)
            free(service_ctx.imaging[i].cmd_apply_preset);
        if (service_ctx.imaging[i].default_preset_token)
            free(service_ctx.imaging[i].default_preset_token);
        if (service_ctx.imaging[i].current_preset_token)
            free(service_ctx.imaging[i].current_preset_token);
        if (service_ctx.imaging[i].presets) {
            for (int j = 0; j < service_ctx.imaging[i].preset_count; j++) {
                if (service_ctx.imaging[i].presets[j].token)
                    free(service_ctx.imaging[i].presets[j].token);
                if (service_ctx.imaging[i].presets[j].name)
                    free(service_ctx.imaging[i].presets[j].name);
                if (service_ctx.imaging[i].presets[j].type)
                    free(service_ctx.imaging[i].presets[j].type);
                if (service_ctx.imaging[i].presets[j].command)
                    free(service_ctx.imaging[i].presets[j].command);
            }
            free(service_ctx.imaging[i].presets);
        }
    }
    if (service_ctx.imaging != NULL)
        free(service_ctx.imaging);

    for (i = service_ctx.profiles_num - 1; i >= 0; i--) {
        if (service_ctx.profiles[i].snapurl != NULL)
            free(service_ctx.profiles[i].snapurl);
        if (service_ctx.profiles[i].url != NULL)
            free(service_ctx.profiles[i].url);
        if (service_ctx.profiles[i].name != NULL)
            free(service_ctx.profiles[i].name);
    }
    if (service_ctx.profiles != NULL)
        free(service_ctx.profiles);

    for (i = service_ctx.scopes_num - 1; i >= 0; i--) {
        free(service_ctx.scopes[i]);
    }
    if (service_ctx.scopes != NULL)
        free(service_ctx.scopes);

    if (service_ctx.events != NULL)
        free(service_ctx.events);
    if (service_ctx.ifs != NULL)
        free(service_ctx.ifs);
    if (service_ctx.hardware_id != NULL)
        free(service_ctx.hardware_id);
    if (service_ctx.serial_num != NULL)
        free(service_ctx.serial_num);
    if (service_ctx.firmware_ver != NULL)
        free(service_ctx.firmware_ver);
    if (service_ctx.model != NULL)
        free(service_ctx.model);
    if (service_ctx.manufacturer != NULL)
        free(service_ctx.manufacturer);
    if (service_ctx.password != NULL)
        free(service_ctx.password);
    if (service_ctx.username != NULL)
        free(service_ctx.username);
    if (service_ctx.raw_log_directory != NULL)
        free(service_ctx.raw_log_directory);
}
