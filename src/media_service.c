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

#include "media_service.h"

#include "conf.h"
#include "fault.h"
#include "log.h"
#include "mxml_wrapper.h"
#include "onvif_simple_server.h"
#include "ptz_service.h"
#include "utils.h"

#include <stdio.h>
#include <string.h>

extern service_context_t service_ctx;

static int audio_decoder_profile_count()
{
    int count = 0;
    for (int i = 0; i < service_ctx.profiles_num; i++) {
        if (service_ctx.profiles[i].audio_decoder != AUDIO_NONE)
            count++;
    }
    return count;
}

static int media_audio_output_supported()
{
    if (!service_ctx.audio.output_enabled || audio_decoder_profile_count() == 0) {
        send_fault("media_service",
                   "Receiver",
                   "ter:ActionNotSupported",
                   "ter:AudioOutputNotSupported",
                   "AudioOutputNotSupported",
                   "Audio or Audio Outputs are not supported by the device");
        return 0;
    }
    return 1;
}

/* Same predicate, but silent: GetProfiles/GetProfile use it to decide whether
 * to include the AudioOutputConfiguration block in an otherwise valid answer.
 * The faulting variant used to be called there too, which wrote a SOAP fault
 * into the middle of every GetProfiles/GetProfile response as soon as audio
 * output was disabled (audio.output_enabled=false or all audio_decoder=NONE),
 * breaking profile discovery for every client. */
static int media_audio_output_available()
{
    return service_ctx.audio.output_enabled && audio_decoder_profile_count() > 0;
}

int media_get_service_capabilities()
{
    long size = cat(NULL, "media_service_files/GetServiceCapabilities.xml", 0);

    output_http_headers(size);

    return cat("stdout", "media_service_files/GetServiceCapabilities.xml", 0);
}

int media_get_video_sources()
{
    // Get the video source from the 1st profile
    char stmp_w[16], stmp_h[16];

    sprintf(stmp_w, "%d", service_ctx.profiles[0].width);
    sprintf(stmp_h, "%d", service_ctx.profiles[0].height);
    long size = cat(NULL, "media_service_files/GetVideoSources.xml", 4, "%WIDTH%", stmp_w, "%HEIGHT%", stmp_h);

    output_http_headers(size);

    return cat("stdout", "media_service_files/GetVideoSources.xml", 4, "%WIDTH%", stmp_w, "%HEIGHT%", stmp_h);
}

int media_get_video_source_configurations()
{
    char profiles_num[2], stmp_w[16], stmp_h[16];

    sprintf(profiles_num, "%d", service_ctx.profiles_num);
    sprintf(stmp_w, "%d", service_ctx.profiles[0].width);
    sprintf(stmp_h, "%d", service_ctx.profiles[0].height);
    long size
        = cat(NULL, "media_service_files/GetVideoSourceConfigurations.xml", 6, "%PROFILES_NUM%", profiles_num, "%WIDTH%", stmp_w, "%HEIGHT%", stmp_h);

    output_http_headers(size);

    return cat("stdout",
               "media_service_files/GetVideoSourceConfigurations.xml",
               6,
               "%PROFILES_NUM%",
               profiles_num,
               "%WIDTH%",
               stmp_w,
               "%HEIGHT%",
               stmp_h);
}

int media_get_video_source_configuration()
{
    const char *configuration_token = get_element("ConfigurationToken", "Body");
    char profiles_num[2], stmp_w[16], stmp_h[16];

    if (configuration_token == NULL) {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The requested configuration indicated does not exist");
        return -1;
    }

    if (strncasecmp("VideoSourceConfigToken", configuration_token, 22) == 0) {
        sprintf(profiles_num, "%d", service_ctx.profiles_num);
        sprintf(stmp_w, "%d", service_ctx.profiles[0].width);
        sprintf(stmp_h, "%d", service_ctx.profiles[0].height);
        long size = cat(NULL,
                        "media_service_files/GetVideoSourceConfiguration.xml",
                        6,
                        "%PROFILES_NUM%",
                        profiles_num,
                        "%WIDTH%",
                        stmp_w,
                        "%HEIGHT%",
                        stmp_h);

        output_http_headers(size);

        return cat("stdout",
                   "media_service_files/GetVideoSourceConfiguration.xml",
                   6,
                   "%PROFILES_NUM%",
                   profiles_num,
                   "%WIDTH%",
                   stmp_w,
                   "%HEIGHT%",
                   stmp_h);

    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The requested configuration indicated does not exist");
        return -2;
    }
}

int media_get_compatible_video_source_configurations()
{
    // Get the video source configuration from the 1st profile
    // Ignore the requested token
    char profiles_num[2];
    char stmp_w[16], stmp_h[16];

    sprintf(profiles_num, "%d", service_ctx.profiles_num);
    sprintf(stmp_w, "%d", service_ctx.profiles[0].width);
    sprintf(stmp_h, "%d", service_ctx.profiles[0].height);
    long size = cat(NULL,
                    "media_service_files/GetCompatibleVideoSourceConfigurations.xml",
                    8,
                    "%PROFILES_NUM%",
                    profiles_num,
                    "%WIDTH%",
                    stmp_w,
                    "%HEIGHT%",
                    stmp_h,
                    "%PROFILE_TYPE",
                    "High");

    output_http_headers(size);

    return cat("stdout",
               "media_service_files/GetCompatibleVideoSourceConfigurations.xml",
               8,
               "%PROFILES_NUM%",
               profiles_num,
               "%WIDTH%",
               stmp_w,
               "%HEIGHT%",
               stmp_h,
               "%PROFILE_TYPE",
               "High");
}

int media_get_video_source_configuration_options()
{
    const char *configuration_token = get_element("ConfigurationToken", "Body");
    const char *profile_token = get_element("ProfileToken", "Body");
    char token[23];
    char stmp_w[16], stmp_h[16];

    memset(token, '\0', sizeof(token));
    if (profile_token != NULL) {
        // Extract "Profile_x" from token Profile_x
        strncpy(token, profile_token, 9);
    } else if (configuration_token != NULL) {
        strncpy(token, configuration_token, 22);
    } else {
        strncpy(token, service_ctx.profiles[0].name, 9);
    }

    if ((strcasecmp(service_ctx.profiles[0].name, token) == 0)
        || ((service_ctx.profiles_num > 1) && (strcasecmp(service_ctx.profiles[1].name, token) == 0))
        || (strcasecmp("VideoSourceConfigToken", token) == 0)) {
        sprintf(stmp_w, "%d", service_ctx.profiles[0].width);
        sprintf(stmp_h, "%d", service_ctx.profiles[0].height);
        long size = cat(NULL, "media_service_files/GetVideoSourceConfigurationOptions.xml", 4, "%WIDTH%", stmp_w, "%HEIGHT%", stmp_h);

        output_http_headers(size);

        return cat("stdout", "media_service_files/GetVideoSourceConfigurationOptions.xml", 4, "%WIDTH%", stmp_w, "%HEIGHT%", stmp_h);

    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The requested configuration indicated does not exist");
        return -1;
    }
}

int media_get_profiles()
{
    char profiles_num[2];
    char stmp_vsc_w[16], stmp_vsc_h[16];
    char stmp_w[16], stmp_h[16];
    char stmp_fps[16], stmp_br[16];
    char audio_enc_h[16], audio_enc_l[16];
    char audio_output_level[8];
    long size;
    int c;
    char dest_a[] = "stdout";
    char *dest;
    char min_x[256], max_x[256], min_y[256], max_y[256], min_z[256], max_z[256];
    const char *audio_output_config_token = service_ctx.audio.backchannel.configuration_token ? service_ctx.audio.backchannel.configuration_token : "";
    const char *audio_output_name = service_ctx.audio.backchannel.name ? service_ctx.audio.backchannel.name : "";
    const char *audio_output_token = service_ctx.audio.backchannel.token ? service_ctx.audio.backchannel.token : "";

    audio_enc_h[0] = '\0';
    audio_enc_l[0] = '\0';
    snprintf(audio_output_level, sizeof(audio_output_level), "%d", service_ctx.audio.backchannel.output_level);
    sprintf(profiles_num, "%d", service_ctx.profiles_num);
    sprintf(min_x, "%.1f", service_ctx.ptz_node.min_step_x);
    sprintf(max_x, "%.1f", service_ctx.ptz_node.max_step_x);
    sprintf(min_y, "%.1f", service_ctx.ptz_node.min_step_y);
    sprintf(max_y, "%.1f", service_ctx.ptz_node.max_step_y);
    sprintf(min_z, "%.1f", service_ctx.ptz_node.min_step_z);
    sprintf(max_z, "%.1f", service_ctx.ptz_node.max_step_z);

    if (service_ctx.profiles_num == 1) {
        // We need 1st step to evaluate content length
        for (c = 0; c < 2; c++) {
            if (c == 0) {
                dest = NULL;
            } else {
                dest = dest_a;
                output_http_headers(size);
            }

            size = cat(dest, "media_service_files/GetProfiles_header.xml", 0);

            // Get the video source configuration from the 1st profile
            sprintf(stmp_vsc_w, "%d", service_ctx.profiles[0].width);
            sprintf(stmp_vsc_h, "%d", service_ctx.profiles[0].height);
            size += cat(dest,
                        "media_service_files/GetProfile_VSC.xml",
                        6,
                        "%PROFILES_NUM%",
                        profiles_num,
                        "%VSC_WIDTH%",
                        stmp_vsc_w,
                        "%VSC_HEIGHT%",
                        stmp_vsc_h);

            if (service_ctx.profiles[0].audio_encoder != AUDIO_NONE) {
                size += cat(dest, "media_service_files/GetProfile_ASC.xml", 2, "%PROFILES_NUM%", profiles_num);
            }

            sprintf(stmp_w, "%d", service_ctx.profiles[0].width);
            sprintf(stmp_h, "%d", service_ctx.profiles[0].height);
            sprintf(stmp_fps, "%d", service_ctx.profiles[0].framerate);
            sprintf(stmp_br, "%d", service_ctx.profiles[0].bitrate);
            size += cat(dest,
                        "media_service_files/GetProfile_VEC.xml",
                        12,
                        "%PROFILE%",
                        "Profile_0",
                        "%WIDTH%",
                        stmp_w,
                        "%HEIGHT%",
                        stmp_h,
                        "%H264PROFILE%",
                        "High",
                        "%FRAMERATE%",
                        stmp_fps,
                        "%BITRATE%",
                        stmp_br);

            if (service_ctx.profiles[0].audio_encoder != AUDIO_NONE) {
                set_audio_codec(audio_enc_h, 16, service_ctx.profiles[0].audio_encoder, 1);
                size += cat(dest, "media_service_files/GetProfile_AEC.xml", 4, "%PROFILE%", "Profile_0", "%AUDIO_ENCODING%", audio_enc_h);
            }

            if (service_ctx.ptz_node.enable == 1) {
                        const char *zoom_def_abs = ptz_supports_zoom() ? ZOOM_DEFAULT_ABS_XML : "";
                        const char *zoom_def_rel = ptz_supports_zoom() ? ZOOM_DEFAULT_REL_XML : "";
                        const char *zoom_def_vel = ptz_supports_zoom() ? ZOOM_DEFAULT_VEL_XML : "";
                        const char *zoom_spd = ptz_supports_zoom() ? ZOOM_SPEED_XML : "";
                        const char *zoom_lim = ptz_supports_zoom() ? ZOOM_LIMITS_XML : "";
                size += cat(dest, "media_service_files/GetProfile_PTZ.xml", 14,
                        "%PANTILT_RELATIVE_DEFAULT_SPACE%",
                        ptz_default_relative_pantilt_space(service_ctx.ptz_node.fov_pan, service_ctx.ptz_node.fov_tilt),
                        "%USE_COUNT%", "1",
                        "%ZOOM_DEFAULT_ABS%", zoom_def_abs, "%ZOOM_DEFAULT_REL%", zoom_def_rel, "%ZOOM_DEFAULT_VEL%", zoom_def_vel,
                        "%ZOOM_SPEED%", zoom_spd,
                        "%ZOOM_LIMITS%", zoom_lim);
            }

            if (media_audio_output_available()) {
                size += cat(dest, "media_service_files/GetProfile_AOC.xml", 10,
                    "%AUDIO_OUTPUT_CONFIG_TOKEN%", audio_output_config_token,
                    "%AUDIO_OUTPUT_NAME%", audio_output_name,
                    "%PROFILES_NUM%", profiles_num,
                    "%AUDIO_OUTPUT_TOKEN%", audio_output_token,
                    "%AUDIO_OUTPUT_LEVEL%", audio_output_level);
            }

            size += cat(dest, "media_service_files/GetProfiles_footer.xml", 0);
        }

    } else if (service_ctx.profiles_num == 2) {
        // We need 1st step to evaluate content length
        for (c = 0; c < 2; c++) {
            if (c == 0) {
                dest = NULL;
            } else {
                dest = dest_a;
                output_http_headers(size);
            }

            size = cat(dest, "media_service_files/GetProfiles_header.xml", 0);

            // Get the video source configuration from the 1st profile
            sprintf(stmp_vsc_w, "%d", service_ctx.profiles[0].width);
            sprintf(stmp_vsc_h, "%d", service_ctx.profiles[0].height);
            size += cat(dest,
                        "media_service_files/GetProfile_VSC.xml",
                        6,
                        "%PROFILES_NUM%",
                        profiles_num,
                        "%VSC_WIDTH%",
                        stmp_vsc_w,
                        "%VSC_HEIGHT%",
                        stmp_vsc_h);

            if (service_ctx.profiles[0].audio_encoder != AUDIO_NONE) {
                size += cat(dest, "media_service_files/GetProfile_ASC.xml", 2, "%PROFILES_NUM%", profiles_num);
            }

            sprintf(stmp_w, "%d", service_ctx.profiles[0].width);
            sprintf(stmp_h, "%d", service_ctx.profiles[0].height);
            sprintf(stmp_fps, "%d", service_ctx.profiles[0].framerate);
            sprintf(stmp_br, "%d", service_ctx.profiles[0].bitrate);
            size += cat(dest,
                        "media_service_files/GetProfile_VEC.xml",
                        12,
                        "%PROFILE%",
                        "Profile_0",
                        "%WIDTH%",
                        stmp_w,
                        "%HEIGHT%",
                        stmp_h,
                        "%H264PROFILE%",
                        "High",
                        "%FRAMERATE%",
                        stmp_fps,
                        "%BITRATE%",
                        stmp_br);

            if (service_ctx.profiles[0].audio_encoder != AUDIO_NONE) {
                set_audio_codec(audio_enc_h, 16, service_ctx.profiles[0].audio_encoder, 1);
                size += cat(dest, "media_service_files/GetProfile_AEC.xml", 4, "%PROFILE%", "Profile_0", "%AUDIO_ENCODING%", audio_enc_h);
            }

            if (service_ctx.ptz_node.enable == 1) {
                        const char *zoom_def_abs = ptz_supports_zoom() ? ZOOM_DEFAULT_ABS_XML : "";
                        const char *zoom_def_rel = ptz_supports_zoom() ? ZOOM_DEFAULT_REL_XML : "";
                        const char *zoom_def_vel = ptz_supports_zoom() ? ZOOM_DEFAULT_VEL_XML : "";
                        const char *zoom_spd = ptz_supports_zoom() ? ZOOM_SPEED_XML : "";
                        const char *zoom_lim = ptz_supports_zoom() ? ZOOM_LIMITS_XML : "";
                size += cat(dest, "media_service_files/GetProfile_PTZ.xml", 14,
                        "%PANTILT_RELATIVE_DEFAULT_SPACE%",
                        ptz_default_relative_pantilt_space(service_ctx.ptz_node.fov_pan, service_ctx.ptz_node.fov_tilt),
                        "%USE_COUNT%", "2",
                        "%ZOOM_DEFAULT_ABS%", zoom_def_abs, "%ZOOM_DEFAULT_REL%", zoom_def_rel, "%ZOOM_DEFAULT_VEL%", zoom_def_vel,
                        "%ZOOM_SPEED%", zoom_spd,
                        "%ZOOM_LIMITS%", zoom_lim);
            }

            if (media_audio_output_available()) {
                size += cat(dest, "media_service_files/GetProfile_AOC.xml", 10,
                    "%AUDIO_OUTPUT_CONFIG_TOKEN%", audio_output_config_token,
                    "%AUDIO_OUTPUT_NAME%", audio_output_name,
                    "%PROFILES_NUM%", profiles_num,
                    "%AUDIO_OUTPUT_TOKEN%", audio_output_token,
                    "%AUDIO_OUTPUT_LEVEL%", audio_output_level);
            }

            size += cat(dest, "media_service_files/GetProfiles_middle.xml", 0);

            // Get the video source configuration from the 1st profile
            sprintf(stmp_vsc_w, "%d", service_ctx.profiles[0].width);
            sprintf(stmp_vsc_h, "%d", service_ctx.profiles[0].height);
            size += cat(dest,
                        "media_service_files/GetProfile_VSC.xml",
                        6,
                        "%PROFILES_NUM%",
                        profiles_num,
                        "%VSC_WIDTH%",
                        stmp_vsc_w,
                        "%VSC_HEIGHT%",
                        stmp_vsc_h);

            if (service_ctx.profiles[1].audio_encoder != AUDIO_NONE) {
                size += cat(dest, "media_service_files/GetProfile_ASC.xml", 4, "%USE_COUNT%", "2", "%PROFILES_NUM%", profiles_num);
            }

            sprintf(stmp_w, "%d", service_ctx.profiles[1].width);
            sprintf(stmp_h, "%d", service_ctx.profiles[1].height);
            sprintf(stmp_fps, "%d", service_ctx.profiles[1].framerate);
            sprintf(stmp_br, "%d", service_ctx.profiles[1].bitrate);
            size += cat(dest,
                        "media_service_files/GetProfile_VEC.xml",
                        12,
                        "%PROFILE%",
                        "Profile_1",
                        "%WIDTH%",
                        stmp_w,
                        "%HEIGHT%",
                        stmp_h,
                        "%H264PROFILE%",
                        "Main",
                        "%FRAMERATE%",
                        stmp_fps,
                        "%BITRATE%",
                        stmp_br);

            if (service_ctx.profiles[1].audio_encoder != AUDIO_NONE) {
                set_audio_codec(audio_enc_l, 16, service_ctx.profiles[1].audio_encoder, 1);
                size += cat(dest, "media_service_files/GetProfile_AEC.xml", 4, "%PROFILE%", "Profile_1", "%AUDIO_ENCODING%", audio_enc_l);
            }

            if (service_ctx.ptz_node.enable == 1) {
                        const char *zoom_def_abs = ptz_supports_zoom() ? ZOOM_DEFAULT_ABS_XML : "";
                        const char *zoom_def_rel = ptz_supports_zoom() ? ZOOM_DEFAULT_REL_XML : "";
                        const char *zoom_def_vel = ptz_supports_zoom() ? ZOOM_DEFAULT_VEL_XML : "";
                        const char *zoom_spd = ptz_supports_zoom() ? ZOOM_SPEED_XML : "";
                        const char *zoom_lim = ptz_supports_zoom() ? ZOOM_LIMITS_XML : "";
                size += cat(dest, "media_service_files/GetProfile_PTZ.xml", 14,
                        "%PANTILT_RELATIVE_DEFAULT_SPACE%",
                        ptz_default_relative_pantilt_space(service_ctx.ptz_node.fov_pan, service_ctx.ptz_node.fov_tilt),
                        "%USE_COUNT%", "2",
                        "%ZOOM_DEFAULT_ABS%", zoom_def_abs, "%ZOOM_DEFAULT_REL%", zoom_def_rel, "%ZOOM_DEFAULT_VEL%", zoom_def_vel,
                        "%ZOOM_SPEED%", zoom_spd,
                        "%ZOOM_LIMITS%", zoom_lim);
            }

            if (media_audio_output_available()) {
                size += cat(dest, "media_service_files/GetProfile_AOC.xml", 10,
                    "%AUDIO_OUTPUT_CONFIG_TOKEN%", audio_output_config_token,
                    "%AUDIO_OUTPUT_NAME%", audio_output_name,
                    "%PROFILES_NUM%", profiles_num,
                    "%AUDIO_OUTPUT_TOKEN%", audio_output_token,
                    "%AUDIO_OUTPUT_LEVEL%", audio_output_level);
            }

            size += cat(dest, "media_service_files/GetProfiles_footer.xml", 0);
        }
    } else {
        long size = cat(NULL, "media_service_files/GetProfiles_none.xml", 0);

        output_http_headers(size);

        return cat("stdout", "media_service_files/GetProfiles_none.xml", 0);
    }
}

int media_get_profile()
{
    char profiles_num[2];
    char stmp_vsc_w[16], stmp_vsc_h[16];
    char stmp_w[16], stmp_h[16];
    char stmp_fps[16], stmp_br[16];
    const char *profile_token = get_element("ProfileToken", "Body");
    char audio_enc_h[16], audio_enc_l[16];
    long size;
    int c;
    char dest_a[] = "stdout";
    char *dest;
    char min_x[256], max_x[256], min_y[256], max_y[256], min_z[256], max_z[256];

    if (profile_token == NULL) {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoProfile", "No profile", "The requested profile token does not exist");
        return -1;
    }

    sprintf(profiles_num, "%d", service_ctx.profiles_num);
    sprintf(min_x, "%.1f", service_ctx.ptz_node.min_step_x);
    sprintf(max_x, "%.1f", service_ctx.ptz_node.max_step_x);
    sprintf(min_y, "%.1f", service_ctx.ptz_node.min_step_y);
    sprintf(max_y, "%.1f", service_ctx.ptz_node.max_step_y);
    sprintf(min_z, "%.1f", service_ctx.ptz_node.min_step_z);
    sprintf(max_z, "%.1f", service_ctx.ptz_node.max_step_z);

    const char *audio_output_config_token = service_ctx.audio.backchannel.configuration_token ? service_ctx.audio.backchannel.configuration_token : "";
    const char *audio_output_name = service_ctx.audio.backchannel.name ? service_ctx.audio.backchannel.name : "";
    const char *audio_output_token = service_ctx.audio.backchannel.token ? service_ctx.audio.backchannel.token : "";
    char audio_output_level[8];
    snprintf(audio_output_level, sizeof(audio_output_level), "%d", service_ctx.audio.backchannel.output_level);

    if ((service_ctx.profiles_num > 0) && (strcasecmp(service_ctx.profiles[0].name, profile_token) == 0)) {
        // We need 1st step to evaluate content length
        for (c = 0; c < 2; c++) {
            if (c == 0) {
                dest = NULL;
            } else {
                dest = dest_a;
                output_http_headers(size);
            }

            size = cat(dest, "media_service_files/GetProfile_header.xml", 2, "%PROFILE%", profile_token);

            // Get the video source configuration from the 1st profile
            sprintf(stmp_vsc_w, "%d", service_ctx.profiles[0].width);
            sprintf(stmp_vsc_h, "%d", service_ctx.profiles[0].height);
            size += cat(dest,
                        "media_service_files/GetProfile_VSC.xml",
                        6,
                        "%PROFILES_NUM%",
                        profiles_num,
                        "%VSC_WIDTH%",
                        stmp_vsc_w,
                        "%VSC_HEIGHT%",
                        stmp_vsc_h);

            if (service_ctx.profiles[0].audio_encoder != AUDIO_NONE) {
                size += cat(dest, "media_service_files/GetProfile_ASC.xml", 2, "%PROFILES_NUM%", profiles_num);
            }

            sprintf(stmp_w, "%d", service_ctx.profiles[0].width);
            sprintf(stmp_h, "%d", service_ctx.profiles[0].height);
            sprintf(stmp_fps, "%d", service_ctx.profiles[0].framerate);
            sprintf(stmp_br, "%d", service_ctx.profiles[0].bitrate);
            size += cat(dest,
                        "media_service_files/GetProfile_VEC.xml",
                        12,
                        "%PROFILE%",
                        profile_token,
                        "%WIDTH%",
                        stmp_w,
                        "%HEIGHT%",
                        stmp_h,
                        "%H264PROFILE%",
                        "High",
                        "%FRAMERATE%",
                        stmp_fps,
                        "%BITRATE%",
                        stmp_br);

            if (service_ctx.profiles[0].audio_encoder != AUDIO_NONE) {
                set_audio_codec(audio_enc_h, 16, service_ctx.profiles[0].audio_encoder, 1);
                size += cat(dest, "media_service_files/GetProfile_AEC.xml", 4, "%PROFILE%", "Profile_0", "%AUDIO_ENCODING%", audio_enc_h);
            }

            if (service_ctx.ptz_node.enable == 1) {
                        const char *zoom_def_abs = ptz_supports_zoom() ? ZOOM_DEFAULT_ABS_XML : "";
                        const char *zoom_def_rel = ptz_supports_zoom() ? ZOOM_DEFAULT_REL_XML : "";
                        const char *zoom_def_vel = ptz_supports_zoom() ? ZOOM_DEFAULT_VEL_XML : "";
                        const char *zoom_spd = ptz_supports_zoom() ? ZOOM_SPEED_XML : "";
                        const char *zoom_lim = ptz_supports_zoom() ? ZOOM_LIMITS_XML : "";
                size += cat(dest, "media_service_files/GetProfile_PTZ.xml", 14,
                        "%PANTILT_RELATIVE_DEFAULT_SPACE%",
                        ptz_default_relative_pantilt_space(service_ctx.ptz_node.fov_pan, service_ctx.ptz_node.fov_tilt),
                        "%USE_COUNT%", profiles_num,
                        "%ZOOM_DEFAULT_ABS%", zoom_def_abs, "%ZOOM_DEFAULT_REL%", zoom_def_rel, "%ZOOM_DEFAULT_VEL%", zoom_def_vel,
                        "%ZOOM_SPEED%", zoom_spd,
                        "%ZOOM_LIMITS%", zoom_lim);
            }

            if (media_audio_output_available()) {
                size += cat(dest, "media_service_files/GetProfile_AOC.xml", 10,
                    "%AUDIO_OUTPUT_CONFIG_TOKEN%", audio_output_config_token,
                    "%AUDIO_OUTPUT_NAME%", audio_output_name,
                    "%PROFILES_NUM%", profiles_num,
                    "%AUDIO_OUTPUT_TOKEN%", audio_output_token,
                    "%AUDIO_OUTPUT_LEVEL%", audio_output_level);
            }

            size += cat(dest, "media_service_files/GetProfile_footer.xml", 0);
        }

    } else if ((service_ctx.profiles_num == 2) && (strcasecmp(service_ctx.profiles[1].name, profile_token) == 0)) {
        // We need 1st step to evaluate content length
        for (c = 0; c < 2; c++) {
            if (c == 0) {
                dest = NULL;
            } else {
                dest = dest_a;
                output_http_headers(size);
            }

            size = cat(dest, "media_service_files/GetProfile_header.xml", 2, "%PROFILE%", profile_token);

            // Get the video source configuration from the 1st profile
            sprintf(stmp_vsc_w, "%d", service_ctx.profiles[0].width);
            sprintf(stmp_vsc_h, "%d", service_ctx.profiles[0].height);
            size += cat(dest,
                        "media_service_files/GetProfile_VSC.xml",
                        6,
                        "%PROFILES_NUM%",
                        profiles_num,
                        "%VSC_WIDTH%",
                        stmp_vsc_w,
                        "%VSC_HEIGHT%",
                        stmp_vsc_h);

            if (service_ctx.profiles[1].audio_encoder != AUDIO_NONE) {
                size += cat(dest, "media_service_files/GetProfile_ASC.xml", 2, "%PROFILES_NUM%", profiles_num);
            }

            sprintf(stmp_w, "%d", service_ctx.profiles[1].width);
            sprintf(stmp_h, "%d", service_ctx.profiles[1].height);
            sprintf(stmp_fps, "%d", service_ctx.profiles[1].framerate);
            sprintf(stmp_br, "%d", service_ctx.profiles[1].bitrate);
            size += cat(dest,
                        "media_service_files/GetProfile_VEC.xml",
                        12,
                        "%PROFILE%",
                        profile_token,
                        "%WIDTH%",
                        stmp_w,
                        "%HEIGHT%",
                        stmp_h,
                        "%H264PROFILE%",
                        "Main",
                        "%FRAMERATE%",
                        stmp_fps,
                        "%BITRATE%",
                        stmp_br);

            if (service_ctx.profiles[1].audio_encoder != AUDIO_NONE) {
                set_audio_codec(audio_enc_h, 16, service_ctx.profiles[1].audio_encoder, 1);
                size += cat(dest, "media_service_files/GetProfile_AEC.xml", 4, "%PROFILE%", "Profile_1", "%AUDIO_ENCODING%", audio_enc_h);
            }

            if (service_ctx.ptz_node.enable == 1) {
                        const char *zoom_def_abs = ptz_supports_zoom() ? ZOOM_DEFAULT_ABS_XML : "";
                        const char *zoom_def_rel = ptz_supports_zoom() ? ZOOM_DEFAULT_REL_XML : "";
                        const char *zoom_def_vel = ptz_supports_zoom() ? ZOOM_DEFAULT_VEL_XML : "";
                        const char *zoom_spd = ptz_supports_zoom() ? ZOOM_SPEED_XML : "";
                        const char *zoom_lim = ptz_supports_zoom() ? ZOOM_LIMITS_XML : "";
                size += cat(dest, "media_service_files/GetProfile_PTZ.xml", 14,
                        "%PANTILT_RELATIVE_DEFAULT_SPACE%",
                        ptz_default_relative_pantilt_space(service_ctx.ptz_node.fov_pan, service_ctx.ptz_node.fov_tilt),
                        "%USE_COUNT%", profiles_num,
                        "%ZOOM_DEFAULT_ABS%", zoom_def_abs, "%ZOOM_DEFAULT_REL%", zoom_def_rel, "%ZOOM_DEFAULT_VEL%", zoom_def_vel,
                        "%ZOOM_SPEED%", zoom_spd,
                        "%ZOOM_LIMITS%", zoom_lim);
            }

            if (media_audio_output_available()) {
                size += cat(dest, "media_service_files/GetProfile_AOC.xml", 10,
                    "%AUDIO_OUTPUT_CONFIG_TOKEN%", audio_output_config_token,
                    "%AUDIO_OUTPUT_NAME%", audio_output_name,
                    "%PROFILES_NUM%", profiles_num,
                    "%AUDIO_OUTPUT_TOKEN%", audio_output_token,
                    "%AUDIO_OUTPUT_LEVEL%", audio_output_level);
            }

            size += cat(dest, "media_service_files/GetProfile_footer.xml", 0);
        }

    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoProfile", "No profile", "The requested profile token does not exist");
        return -2;
    }
}

int media_create_profile()
{
    if (service_ctx.adv_fault_if_unknown == 1)
        send_action_failed_fault("media_service", -1);
    else
        send_fault("media_service",
                   "Receiver",
                   "ter:Action",
                   "ter:MaxNVTProfiles",
                   "Max profile number reached",
                   "The maximum number of supported profiles supported by the device has been reached");

    return -1;
}

int media_get_video_encoder_configurations()
{
    char stmp_w_l[16], stmp_h_l[16];
    char stmp_w_h[16], stmp_h_h[16];
    char stmp_fps_l[16], stmp_br_l[16];
    char stmp_fps_h[16], stmp_br_h[16];

    if (service_ctx.profiles_num == 1) {
        sprintf(stmp_w_h, "%d", service_ctx.profiles[0].width);
        sprintf(stmp_h_h, "%d", service_ctx.profiles[0].height);
        sprintf(stmp_fps_h, "%d", service_ctx.profiles[0].framerate);
        sprintf(stmp_br_h, "%d", service_ctx.profiles[0].bitrate);
        long size = cat(NULL, "media_service_files/GetVideoEncoderConfigurations_high.xml", 8, "%WIDTH_HIGH%", stmp_w_h, "%HEIGHT_HIGH%", stmp_h_h, "%FRAMERATE_HIGH%", stmp_fps_h, "%BITRATE_HIGH%", stmp_br_h);

        output_http_headers(size);

        return cat("stdout", "media_service_files/GetVideoEncoderConfigurations_high.xml", 8, "%WIDTH_HIGH%", stmp_w_h, "%HEIGHT_HIGH%", stmp_h_h, "%FRAMERATE_HIGH%", stmp_fps_h, "%BITRATE_HIGH%", stmp_br_h);

    } else if (service_ctx.profiles_num == 2) {
        sprintf(stmp_w_h, "%d", service_ctx.profiles[0].width);
        sprintf(stmp_h_h, "%d", service_ctx.profiles[0].height);
        sprintf(stmp_fps_h, "%d", service_ctx.profiles[0].framerate);
        sprintf(stmp_br_h, "%d", service_ctx.profiles[0].bitrate);
        sprintf(stmp_w_l, "%d", service_ctx.profiles[1].width);
        sprintf(stmp_h_l, "%d", service_ctx.profiles[1].height);
        sprintf(stmp_fps_l, "%d", service_ctx.profiles[1].framerate);
        sprintf(stmp_br_l, "%d", service_ctx.profiles[1].bitrate);
        long size = cat(NULL,
                        "media_service_files/GetVideoEncoderConfigurations_both.xml",
                        16,
                        "%WIDTH_HIGH%",
                        stmp_w_h,
                        "%HEIGHT_HIGH%",
                        stmp_h_h,
                        "%WIDTH_LOW%",
                        stmp_w_l,
                        "%HEIGHT_LOW%",
                        stmp_h_l,
                        "%FRAMERATE_HIGH%",
                        stmp_fps_h,
                        "%BITRATE_HIGH%",
                        stmp_br_h,
                        "%FRAMERATE_LOW%",
                        stmp_fps_l,
                        "%BITRATE_LOW%",
                        stmp_br_l);

        output_http_headers(size);

        return cat("stdout",
                   "media_service_files/GetVideoEncoderConfigurations_both.xml",
                   16,
                   "%WIDTH_HIGH%",
                   stmp_w_h,
                   "%HEIGHT_HIGH%",
                   stmp_h_h,
                   "%WIDTH_LOW%",
                   stmp_w_l,
                   "%HEIGHT_LOW%",
                   stmp_h_l,
                   "%FRAMERATE_HIGH%",
                   stmp_fps_h,
                   "%BITRATE_HIGH%",
                   stmp_br_h,
                   "%FRAMERATE_LOW%",
                   stmp_fps_l,
                   "%BITRATE_LOW%",
                   stmp_br_l);
    }

    send_fault("media_service",
               "Sender",
               "ter:InvalidArgVal",
               "ter:NoConfig",
               "No config",
               "No supported video encoder configuration profiles are available");
    return -1;
}

int media_get_video_encoder_configuration()
{
    char stmp_w_l[16], stmp_h_l[16];
    char stmp_w_h[16], stmp_h_h[16];
    char stmp_fps_l[16], stmp_br_l[16];
    char stmp_fps_h[16], stmp_br_h[16];
    const char *configuration_token = get_element("ConfigurationToken", "Body");
    char token[10];

    if (configuration_token == NULL) {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The requested configuration indicated does not exist");
        return -1;
    }

    memset(token, '\0', sizeof(token));
    strncpy(token, configuration_token, 9);

    if (strcasecmp(service_ctx.profiles[0].name, token) == 0) {
        sprintf(stmp_w_h, "%d", service_ctx.profiles[0].width);
        sprintf(stmp_h_h, "%d", service_ctx.profiles[0].height);
        sprintf(stmp_fps_h, "%d", service_ctx.profiles[0].framerate);
        sprintf(stmp_br_h, "%d", service_ctx.profiles[0].bitrate);
        long size = cat(NULL,
                        "media_service_files/GetVideoEncoderConfiguration.xml",
                        12,
                        "%PROFILE%",
                        token,
                        "%WIDTH%",
                        stmp_w_h,
                        "%HEIGHT%",
                        stmp_h_h,
                        "%PROFILE_TYPE%",
                        "High",
                        "%FRAMERATE%",
                        stmp_fps_h,
                        "%BITRATE%",
                        stmp_br_h);

        output_http_headers(size);

        return cat("stdout",
                   "media_service_files/GetVideoEncoderConfiguration.xml",
                   12,
                   "%PROFILE%",
                   token,
                   "%WIDTH%",
                   stmp_w_h,
                   "%HEIGHT%",
                   stmp_h_h,
                   "%PROFILE_TYPE%",
                   "High",
                   "%FRAMERATE%",
                   stmp_fps_h,
                   "%BITRATE%",
                   stmp_br_h);

    } else if ((service_ctx.profiles_num == 2) && (strcasecmp(service_ctx.profiles[1].name, token) == 0)) {
        sprintf(stmp_w_l, "%d", service_ctx.profiles[1].width);
        sprintf(stmp_h_l, "%d", service_ctx.profiles[1].height);
        sprintf(stmp_fps_l, "%d", service_ctx.profiles[1].framerate);
        sprintf(stmp_br_l, "%d", service_ctx.profiles[1].bitrate);
        long size = cat(NULL,
                        "media_service_files/GetVideoEncoderConfiguration.xml",
                        12,
                        "%PROFILE%",
                        token,
                        "%WIDTH%",
                        stmp_w_l,
                        "%HEIGHT%",
                        stmp_h_l,
                        "%PROFILE_TYPE%",
                        "Main",
                        "%FRAMERATE%",
                        stmp_fps_l,
                        "%BITRATE%",
                        stmp_br_l);

        output_http_headers(size);

        return cat("stdout",
                   "media_service_files/GetVideoEncoderConfiguration.xml",
                   12,
                   "%PROFILE%",
                   token,
                   "%WIDTH%",
                   stmp_w_l,
                   "%HEIGHT%",
                   stmp_h_l,
                   "%PROFILE_TYPE%",
                   "Main",
                   "%FRAMERATE%",
                   stmp_fps_l,
                   "%BITRATE%",
                   stmp_br_l);
    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The requested configuration indicated does not exist");
        return -2;
    }
}

int media_get_compatible_video_encoder_configurations()
{
    char stmp_w_l[16], stmp_h_l[16];
    char stmp_w_h[16], stmp_h_h[16];
    const char *profile_token = get_element("ProfileToken", "Body");

    if (profile_token == NULL) {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoProfile", "No profile", "The requested profile does not exist");
        return -1;
    }

    if (strcasecmp(service_ctx.profiles[0].name, profile_token) == 0) {
        sprintf(stmp_w_h, "%d", service_ctx.profiles[0].width);
        sprintf(stmp_h_h, "%d", service_ctx.profiles[0].height);
        long size = cat(NULL,
                        "media_service_files/GetCompatibleVideoEncoderConfigurations.xml",
                        8,
                        "%PROFILE%",
                        profile_token,
                        "%WIDTH%",
                        stmp_w_h,
                        "%HEIGHT%",
                        stmp_h_h,
                        "%PROFILE_TYPE%",
                        "High");

        output_http_headers(size);

        return cat("stdout",
                   "media_service_files/GetCompatibleVideoEncoderConfigurations.xml",
                   8,
                   "%PROFILE%",
                   profile_token,
                   "%WIDTH%",
                   stmp_w_h,
                   "%HEIGHT%",
                   stmp_h_h,
                   "%PROFILE_TYPE%",
                   "High");

    } else if ((service_ctx.profiles_num == 2) && (strcasecmp(service_ctx.profiles[1].name, profile_token) == 0)) {
        sprintf(stmp_w_l, "%d", service_ctx.profiles[1].width);
        sprintf(stmp_h_l, "%d", service_ctx.profiles[1].height);
        long size = cat(NULL,
                        "media_service_files/GetCompatibleVideoEncoderConfigurations.xml",
                        8,
                        "%PROFILE%",
                        profile_token,
                        "%WIDTH%",
                        stmp_w_l,
                        "%HEIGHT%",
                        stmp_h_l,
                        "%PROFILE_TYPE%",
                        "Main");

        output_http_headers(size);

        return cat("stdout",
                   "media_service_files/GetCompatibleVideoEncoderConfigurations.xml",
                   8,
                   "%PROFILE%",
                   profile_token,
                   "%WIDTH%",
                   stmp_w_l,
                   "%HEIGHT%",
                   stmp_h_l,
                   "%PROFILE_TYPE%",
                   "Main");
    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoProfile", "No profile", "The requested profile does not exist");
        return -2;
    }
}

int media_get_video_encoder_configuration_options()
{
    char stmp_w[16], stmp_h[16];
    const char *configuration_token = get_element("ConfigurationToken", "Body");
    const char *profile_token = get_element("ProfileToken", "Body");
    char token[10];

    memset(token, '\0', sizeof(token));
    if (configuration_token != NULL) {
        // Extract "Profile_x" from token Profile_x_VideoEncoderConfig
        strncpy(token, configuration_token, 9);
    } else if (profile_token != NULL) {
        // Extract "Profile_x" from token Profile_x
        strncpy(token, profile_token, 9);
    } else {
        strncpy(token, service_ctx.profiles[0].name, 9);
    }

    if ((service_ctx.profiles_num > 0) && (strcasecmp(service_ctx.profiles[0].name, token) == 0)) {
        sprintf(stmp_w, "%d", service_ctx.profiles[0].width);
        sprintf(stmp_h, "%d", service_ctx.profiles[0].height);
        long size
            = cat(NULL, "media_service_files/GetVideoEncoderConfigurationOptions.xml", 6, "%WIDTH%", stmp_w, "%HEIGHT%", stmp_h, "%PROFILE%", "High");

        output_http_headers(size);

        return cat("stdout",
                   "media_service_files/GetVideoEncoderConfigurationOptions.xml",
                   6,
                   "%WIDTH%",
                   stmp_w,
                   "%HEIGHT%",
                   stmp_h,
                   "%PROFILE%",
                   "High");

    } else if ((service_ctx.profiles_num == 2) && (strcasecmp(service_ctx.profiles[1].name, token) == 0)) {
        sprintf(stmp_w, "%d", service_ctx.profiles[1].width);
        sprintf(stmp_h, "%d", service_ctx.profiles[1].height);
        long size
            = cat(NULL, "media_service_files/GetVideoEncoderConfigurationOptions.xml", 6, "%WIDTH%", stmp_w, "%HEIGHT%", stmp_h, "%PROFILE%", "Main");

        output_http_headers(size);

        return cat("stdout",
                   "media_service_files/GetVideoEncoderConfigurationOptions.xml",
                   6,
                   "%WIDTH%",
                   stmp_w,
                   "%HEIGHT%",
                   stmp_h,
                   "%PROFILE%",
                   "Main");

    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoProfile", "No profile", "The requested profile does not exist");
        return -1;
    }
}

int media_get_guaranteed_number_of_video_encoder_instances()
{
    char stmp[8];
    const char *configuration_token = get_element("ConfigurationToken", "Body");

    if ((service_ctx.profiles_num >= 0) && (service_ctx.profiles_num <= 2)) {
        sprintf(stmp, "%d", service_ctx.profiles_num);
    } else {
        send_action_failed_fault("media_service", -1);
        return -1;
    }

    if ((configuration_token != NULL) && (strncasecmp("VideoSourceConfigToken", configuration_token, 22) == 0)) {
        long size = cat(NULL, "media_service_files/GetGuaranteedNumberOfVideoEncoderInstances.xml", 4, "%TOTAL_NUMBER%", stmp, "%NUMBER_H264%", stmp);

        output_http_headers(size);

        return cat("stdout", "media_service_files/GetGuaranteedNumberOfVideoEncoderInstances.xml", 4, "%TOTAL_NUMBER%", stmp, "%NUMBER_H264%", stmp);

    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The requested configuration indicated does not exist");
        return -2;
    }
}

int media_get_snapshot_uri()
{
    char address[16];
    char netmask[16];
    char *s;
    char line[MAX_LEN];
    const char *profile_token = get_element("ProfileToken", "Body");

    memset(line, '\0', sizeof(line));

    get_ip_address(address, netmask, service_ctx.ifs);

    if (profile_token == NULL) {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoProfile", "No profile", "The requested profile does not exist");
        return -1;
    }

    if (strcasecmp(service_ctx.profiles[0].name, profile_token) == 0) {
        if (service_ctx.profiles[0].snapurl == NULL) {
            send_fault(
                "media_service",
                "Receiver",
                "ter:Action",
                "ter:IncompleteConfiguration",
                "Incomplete configuration",
                "The specified media profile does not contain either a reference to a video encoder configuration or a reference to a video source configuration");
            return -2;
        }

        // Construct snapshot URL with token authentication
        construct_uri_with_token(line, MAX_LEN, service_ctx.profiles[0].snapurl, address);

        // Escape html chars
        html_escape(line, MAX_LEN);

        long size = cat(NULL, "media_service_files/GetSnapshotUri.xml", 2, "%URI%", line);

        output_http_headers(size);

        return cat("stdout", "media_service_files/GetSnapshotUri.xml", 2, "%URI%", line);

    } else if ((service_ctx.profiles_num == 2) && (strcasecmp(service_ctx.profiles[1].name, profile_token) == 0)) {
        if (service_ctx.profiles[1].snapurl == NULL) {
            send_fault(
                "media_service",
                "Receiver",
                "ter:Action",
                "ter:IncompleteConfiguration",
                "Incomplete configuration",
                "The specified media profile does not contain either a reference to a video encoder configuration or a reference to a video source configuration");
            return -3;
        }

        // Construct snapshot URL with token authentication
        construct_uri_with_token(line, MAX_LEN, service_ctx.profiles[1].snapurl, address);

        // Escape html chars
        html_escape(line, MAX_LEN);

        long size = cat(NULL, "media_service_files/GetSnapshotUri.xml", 2, "%URI%", line);

        output_http_headers(size);

        return cat("stdout", "media_service_files/GetSnapshotUri.xml", 2, "%URI%", line);

    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoProfile", "No profile", "The requested profile does not exist");
        return -4;
    }
}

int media_get_stream_uri()
{
    char address[16];
    char netmask[16];
    char *s;
    char line[MAX_LEN];
    const char *profile_token = get_element("ProfileToken", "Body");

    memset(line, '\0', sizeof(line));

    get_ip_address(address, netmask, service_ctx.ifs);

    if (profile_token == NULL) {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoProfile", "No profile", "The requested profile does not exist");
        return -1;
    }

    if (strcasecmp(service_ctx.profiles[0].name, profile_token) == 0) {
        if (service_ctx.profiles[0].url == NULL) {
            send_fault("media_service",
                       "Receiver",
                       "ter:Action",
                       "ter:IncompleteConfiguration",
                       "Incomplete configuration",
                       "The specified media profile does contain either unused sources or encoder configurations without a corresponding source");
            return -2;
        }

        // Construct RTSP URL
        construct_uri(line, MAX_LEN, service_ctx.profiles[0].url, address);

        // Escape html chars
        html_escape(line, MAX_LEN);

        long size = cat(NULL, "media_service_files/GetStreamUri.xml", 2, "%URI%", line);

        output_http_headers(size);

        return cat("stdout", "media_service_files/GetStreamUri.xml", 2, "%URI%", line);

    } else if ((service_ctx.profiles_num == 2) && (strcasecmp(service_ctx.profiles[1].name, profile_token) == 0)) {
        if (service_ctx.profiles[1].url == NULL) {
            send_fault("media_service",
                       "Receiver",
                       "ter:Action",
                       "ter:IncompleteConfiguration",
                       "Incomplete configuration",
                       "The specified media profile does contain either unused sources or encoder configurations without a corresponding source");
            return -3;
        }

        // Construct RTSP URL
        construct_uri(line, MAX_LEN, service_ctx.profiles[1].url, address);

        // Escape html chars
        html_escape(line, MAX_LEN);

        long size = cat(NULL, "media_service_files/GetStreamUri.xml", 2, "%URI%", line);

        output_http_headers(size);

        return cat("stdout", "media_service_files/GetStreamUri.xml", 2, "%URI%", line);

    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoProfile", "No profile", "The requested profile does not exist");
        return -4;
    }
}

int media_get_audio_sources()
{
    if ((service_ctx.profiles_num > 0 && service_ctx.profiles[0].audio_encoder != AUDIO_NONE)
        || (service_ctx.profiles_num > 1 && service_ctx.profiles[1].audio_encoder != AUDIO_NONE)) {
        long size = cat(NULL, "media_service_files/GetAudioSources.xml", 0);

        output_http_headers(size);

        return cat("stdout", "media_service_files/GetAudioSources.xml", 0);
    } else {
        send_fault("media_service",
                   "Receiver",
                   "ter:ActionNotSupported",
                   "ter:AudioNotSupported",
                   "AudioNotSupported",
                   "The device does not support audio");
        return -1;
    }
}

int media_get_audio_source_configurations()
{
    char s_profiles_num[2];
    int profiles_num;

    profiles_num = service_ctx.profiles_num;

    if (profiles_num == 1) {
        if (service_ctx.profiles[0].audio_encoder == AUDIO_NONE) {
            profiles_num--;
        }
    } else if (profiles_num == 2) {
        if (service_ctx.profiles[0].audio_encoder == AUDIO_NONE) {
            profiles_num--;
        }
        if (service_ctx.profiles[1].audio_encoder == AUDIO_NONE) {
            profiles_num--;
        }
    }

    sprintf(s_profiles_num, "%d", service_ctx.profiles_num);

    if (profiles_num > 0) {
        long size = cat(NULL, "media_service_files/GetAudioSourceConfigurations.xml", 2, "%PROFILES_NUM%", s_profiles_num);

        output_http_headers(size);

        return cat("stdout", "media_service_files/GetAudioSourceConfigurations.xml", 2, "%PROFILES_NUM%", s_profiles_num);
    } else {
        send_fault("media_service",
                   "Receiver",
                   "ter:ActionNotSupported",
                   "ter:AudioNotSupported",
                   "AudioNotSupported",
                   "The device does not support audio");
        return -1;
    }
}

int media_get_audio_source_configuration()
{
    const char *configuration_token = get_element("ConfigurationToken", "Body");
    char s_profiles_num[2];
    int profiles_num;

    if (configuration_token == NULL) {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The requested configuration indicated does not exist");
        return -1;
    }

    if (strncasecmp("AudioSourceConfigToken", configuration_token, 22) == 0) {
        profiles_num = service_ctx.profiles_num;

        if (profiles_num == 1) {
            if (service_ctx.profiles[0].audio_encoder == AUDIO_NONE) {
                profiles_num--;
            }
        } else if (profiles_num == 2) {
            if (service_ctx.profiles[0].audio_encoder == AUDIO_NONE) {
                profiles_num--;
            }
            if (service_ctx.profiles[1].audio_encoder == AUDIO_NONE) {
                profiles_num--;
            }
        }

        sprintf(s_profiles_num, "%d", service_ctx.profiles_num);

        if (profiles_num > 0) {
            long size = cat(NULL, "media_service_files/GetAudioSourceConfiguration.xml", 2, "%PROFILES_NUM%", s_profiles_num);

            output_http_headers(size);

            return cat("stdout", "media_service_files/GetAudioSourceConfiguration.xml", 2, "%PROFILES_NUM%", s_profiles_num);
        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioNotSupported",
                       "AudioNotSupported",
                       "The device does not support audio");
            return -2;
        }
    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The requested configuration indicated does not exist");
        return -3;
    }
}

int media_get_audio_source_configuration_options()
{
    const char *configuration_token = get_element("ConfigurationToken", "Body");
    const char *profile_token = get_element("ProfileToken", "Body");
    char token[23];

    memset(token, '\0', sizeof(token));
    if (profile_token != NULL) {
        // Extract "Profile_x" from token Profile_x
        strncpy(token, profile_token, 9);
    } else if (configuration_token != NULL) {
        strncpy(token, configuration_token, 22);
    } else {
        strncpy(token, service_ctx.profiles[0].name, 9);
    }

    if ((service_ctx.profiles_num <= 0)
        || ((service_ctx.profiles[0].audio_encoder == AUDIO_NONE)
            && ((service_ctx.profiles_num < 2) || (service_ctx.profiles[1].audio_encoder == AUDIO_NONE)))) {
        send_fault("media_service",
                   "Receiver",
                   "ter:ActionNotSupported",
                   "ter:AudioNotSupported",
                   "AudioNotSupported",
                   "The device does not support audio");
        return -1;
    }

    if ((profile_token == NULL) && (configuration_token == NULL)) {
        long size = cat(NULL, "media_service_files/GetAudioSourceConfigurationOptions.xml", 0);

        output_http_headers(size);

        return cat("stdout", "media_service_files/GetAudioSourceConfigurationOptions.xml", 0);
    }
    if ((strcasecmp(service_ctx.profiles[0].name, token) == 0)
        || ((service_ctx.profiles_num == 2) && (strcasecmp(service_ctx.profiles[1].name, token) == 0))
        || (strcasecmp("AudioSourceConfigToken", token) == 0)) {
        long size = cat(NULL, "media_service_files/GetAudioSourceConfigurationOptions.xml", 0);

        output_http_headers(size);

        return cat("stdout", "media_service_files/GetAudioSourceConfigurationOptions.xml", 0);

    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The requested configuration indicated does not exist");
        return -2;
    }
}

int media_get_audio_encoder_configuration()
{
    char audio_encoder[16];
    const char *configuration_token = get_element("ConfigurationToken", "Body");
    char token[10];

    if (configuration_token == NULL) {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The requested configuration indicated does not exist");
        return -1;
    }

    memset(token, '\0', sizeof(token));
    strncpy(token, configuration_token, 9);

    if (strcasecmp(service_ctx.profiles[0].name, token) == 0) {
        if (service_ctx.profiles[0].audio_encoder != AUDIO_NONE) {
            set_audio_codec(audio_encoder, 16, service_ctx.profiles[0].audio_encoder, 1);
        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioNotSupported",
                       "AudioNotSupported",
                       "The device does not support audio");
            return -2;
        }

    } else if ((service_ctx.profiles_num == 2) && (strcasecmp(service_ctx.profiles[1].name, token) == 0)) {
        if (service_ctx.profiles[1].audio_encoder != AUDIO_NONE) {
            set_audio_codec(audio_encoder, 16, service_ctx.profiles[1].audio_encoder, 1);
        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioNotSupported",
                       "AudioNotSupported",
                       "The device does not support audio");
            return -3;
        }

    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The requested configuration indicated does not exist");
        return -4;
    }

    long size = cat(NULL, "media_service_files/GetAudioEncoderConfiguration.xml", 4, "%PROFILE%", token, "%AUDIO_ENCODING%", audio_encoder);

    output_http_headers(size);

    return cat("stdout", "media_service_files/GetAudioEncoderConfiguration.xml", 4, "%PROFILE%", token, "%AUDIO_ENCODING%", audio_encoder);
}

int media_get_audio_encoder_configurations()
{
    char audio_encoder_high[16];
    char audio_encoder_low[16];

    if ((service_ctx.profiles_num <= 0)
        || ((service_ctx.profiles[0].audio_encoder == AUDIO_NONE)
            && ((service_ctx.profiles_num < 2) || (service_ctx.profiles[1].audio_encoder == AUDIO_NONE)))) {
        send_fault("media_service",
                   "Receiver",
                   "ter:ActionNotSupported",
                   "ter:AudioNotSupported",
                   "AudioNotSupported",
                   "The device does not support audio");
        return -1;
    }

    if (service_ctx.profiles_num == 1) {
        if (service_ctx.profiles[0].audio_encoder != AUDIO_NONE) {
            set_audio_codec(audio_encoder_high, 16, service_ctx.profiles[0].audio_encoder, 1);
            long size = cat(NULL,
                            "media_service_files/GetAudioEncoderConfigurations.xml",
                            4,
                            "%PROFILE%",
                            "Profile_0",
                            "%AUDIO_ENCODING%",
                            audio_encoder_high);

            output_http_headers(size);

            return cat("stdout",
                       "media_service_files/GetAudioEncoderConfigurations.xml",
                       4,
                       "%PROFILE%",
                       "Profile_0",
                       "%AUDIO_ENCODING%",
                       audio_encoder_high);

        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioNotSupported",
                       "AudioNotSupported",
                       "The device does not support audio");
            return -2;
        }

    } else if (service_ctx.profiles_num == 2) {
        if ((service_ctx.profiles[0].audio_encoder != AUDIO_NONE) && (service_ctx.profiles[1].audio_encoder != AUDIO_NONE)) {
            set_audio_codec(audio_encoder_high, 16, service_ctx.profiles[0].audio_encoder, 1);
            set_audio_codec(audio_encoder_low, 16, service_ctx.profiles[1].audio_encoder, 1);

            long size = cat(NULL,
                            "media_service_files/GetAudioEncoderConfigurations_both.xml",
                            4,
                            "%AUDIO_ENCODING_HIGH%",
                            audio_encoder_high,
                            "%AUDIO_ENCODING_LOW%",
                            audio_encoder_low);

            output_http_headers(size);

            return cat("stdout",
                       "media_service_files/GetAudioEncoderConfigurations_both.xml",
                       4,
                       "%AUDIO_ENCODING_HIGH%",
                       audio_encoder_high,
                       "%AUDIO_ENCODING_LOW%",
                       audio_encoder_low);

        } else if (service_ctx.profiles[0].audio_encoder != AUDIO_NONE) {
            set_audio_codec(audio_encoder_high, 16, service_ctx.profiles[0].audio_encoder, 1);

            long size = cat(NULL,
                            "media_service_files/GetAudioEncoderConfigurations.xml",
                            4,
                            "%PROFILE%",
                            "Profile_0",
                            "%AUDIO_ENCODING%",
                            audio_encoder_high);

            output_http_headers(size);

            return cat("stdout",
                       "media_service_files/GetAudioEncoderConfigurations.xml",
                       4,
                       "%PROFILE%",
                       "Profile_0",
                       "%AUDIO_ENCODING%",
                       audio_encoder_high);

        } else if (service_ctx.profiles[1].audio_encoder != AUDIO_NONE) {
            set_audio_codec(audio_encoder_low, 16, service_ctx.profiles[1].audio_encoder, 1);

            long size = cat(NULL,
                            "media_service_files/GetAudioEncoderConfigurations.xml",
                            4,
                            "%PROFILE%",
                            "Profile_1",
                            "%AUDIO_ENCODING%",
                            audio_encoder_low);

            output_http_headers(size);

            return cat("stdout",
                       "media_service_files/GetAudioEncoderConfigurations.xml",
                       4,
                       "%PROFILE%",
                       "Profile_1",
                       "%AUDIO_ENCODING%",
                       audio_encoder_low);

        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioNotSupported",
                       "AudioNotSupported",
                       "The device does not support audio");
            return -3;
        }
    }

    send_fault("media_service",
               "Sender",
               "ter:InvalidArgVal",
               "ter:NoConfig",
               "No config",
               "No supported audio encoder configuration profiles are available");
    return -4;
}

int media_get_audio_encoder_configuration_options()
{
    char audio_encoder[16];
    const char *configuration_token = get_element("ConfigurationToken", "Body");
    const char *profile_token = get_element("ProfileToken", "Body");
    char token[10];

    char bitrate[4], samplerate[4];

    memset(token, '\0', sizeof(token));
    if (configuration_token != NULL) {
        // Extract "Profile_x" from token Profile_x_AudioEncoderToken
        strncpy(token, configuration_token, 9);
    } else if (profile_token != NULL) {
        // Extract "Profile_x" from token Profile_x
        strncpy(token, profile_token, 9);
    } else {
        if ((service_ctx.profiles_num > 0) && (service_ctx.profiles[0].audio_encoder != AUDIO_NONE)) {
            strncpy(token, service_ctx.profiles[0].name, 9);
        } else if ((service_ctx.profiles_num == 2) && (service_ctx.profiles[1].audio_encoder != AUDIO_NONE)) {
            strncpy(token, service_ctx.profiles[1].name, 9);
        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioNotSupported",
                       "AudioNotSupported",
                       "The device does not support audio");
            return -1;
        }
    }

    if ((service_ctx.profiles_num > 0) && (strcasecmp(service_ctx.profiles[0].name, token) == 0)) {
        // G726 is not suppoerted
        if ((service_ctx.profiles[0].audio_encoder != AUDIO_NONE) && (service_ctx.profiles[0].audio_encoder != G726)) {
            set_audio_codec(audio_encoder, 16, service_ctx.profiles[0].audio_encoder, 1);

            if (service_ctx.profiles[0].audio_encoder == G711) {
                sprintf(bitrate, "%d", 64);
                sprintf(samplerate, "%d", 8);
            } else if (service_ctx.profiles[0].audio_encoder == AAC) {
                sprintf(bitrate, "%d", 50);
                sprintf(samplerate, "%d", 16);
            }
        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioNotSupported",
                       "AudioNotSupported",
                       "The device does not support audio");
            return -2;
        }
    } else if ((service_ctx.profiles_num == 2) && (strcasecmp(service_ctx.profiles[1].name, token) == 0)) {
        // G726 is not suppoerted
        if ((service_ctx.profiles[1].audio_encoder != AUDIO_NONE) && (service_ctx.profiles[1].audio_encoder != G726)) {
            set_audio_codec(audio_encoder, 16, service_ctx.profiles[1].audio_encoder, 1);

            if (service_ctx.profiles[1].audio_encoder == G711) {
                sprintf(bitrate, "%d", 64);
                sprintf(samplerate, "%d", 8);
            } else if (service_ctx.profiles[1].audio_encoder == AAC) {
                sprintf(bitrate, "%d", 50);
                sprintf(samplerate, "%d", 16);
            }
        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioNotSupported",
                       "AudioNotSupported",
                       "The device does not support audio");
            return -3;
        }
    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoProfile", "No profile", "The requested profile does not exist");
        return -4;
    }

    long size = cat(NULL,
                    "media_service_files/GetAudioEncoderConfigurationOptions.xml",
                    6,
                    "%AUDIO_ENCODING%",
                    audio_encoder,
                    "%BITRATE%",
                    bitrate,
                    "%SAMPLERATE%",
                    samplerate);

    output_http_headers(size);

    return cat("stdout",
               "media_service_files/GetAudioEncoderConfigurationOptions.xml",
               6,
               "%AUDIO_ENCODING%",
               audio_encoder,
               "%BITRATE%",
               bitrate,
               "%SAMPLERATE%",
               samplerate);
}

int media_get_audio_decoder_configuration()
{
    const char *configuration_token = get_element("ConfigurationToken", "Body");
    char token[10];

    if (configuration_token == NULL) {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The requested configuration indicated does not exist");
        return -1;
    }

    memset(token, '\0', sizeof(token));
    strncpy(token, configuration_token, 9);

    if (strcasecmp(service_ctx.profiles[0].name, token) == 0) {
        if (service_ctx.profiles[0].audio_decoder != AUDIO_NONE) {
            long size = cat(NULL, "media_service_files/GetAudioDecoderConfiguration.xml", 2, "%PROFILE%", token);

            output_http_headers(size);

            return cat("stdout", "media_service_files/GetAudioDecoderConfiguration.xml", 2, "%PROFILE%", token);

        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioDecodingNotSupported",
                       "AudioDecodingNotSupported",
                       "Audio or Audio decoding is not supported by the device");
            return -2;
        }

    } else if ((service_ctx.profiles_num == 2) && (strcasecmp(service_ctx.profiles[1].name, token) == 0)) {
        if (service_ctx.profiles[1].audio_decoder != AUDIO_NONE) {
            long size = cat(NULL, "media_service_files/GetAudioDecoderConfiguration.xml", 2, "%PROFILE%", token);

            output_http_headers(size);

            return cat("stdout", "media_service_files/GetAudioDecoderConfiguration.xml", 2, "%PROFILE%", token);

        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioDecodingNotSupported",
                       "AudioDecodingNotSupported",
                       "Audio or Audio decoding is not supported by the device");
            return -3;
        }

    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The requested configuration indicated does not exist");
        return -4;
    }
}

int media_get_audio_decoder_configurations()
{
    if (service_ctx.profiles_num == 1) {
        if (service_ctx.profiles[0].audio_decoder != AUDIO_NONE) {
            long size = cat(NULL, "media_service_files/GetAudioDecoderConfigurations.xml", 2, "%PROFILE%", "Profile_0");

            output_http_headers(size);

            return cat("stdout", "media_service_files/GetAudioDecoderConfigurations.xml", 2, "%PROFILE%", "Profile_0");
        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioDecodingNotSupported",
                       "AudioDecodingNotSupported",
                       "Audio or Audio decoding is not supported by the device");
            return -1;
        }
    } else if (service_ctx.profiles_num == 2) {
        if ((service_ctx.profiles[0].audio_decoder != AUDIO_NONE) && (service_ctx.profiles[1].audio_decoder != AUDIO_NONE)) {
            long size = cat(NULL, "media_service_files/GetAudioDecoderConfigurations_both.xml", 0);

            output_http_headers(size);

            return cat("stdout", "media_service_files/GetAudioDecoderConfigurations_both.xml", 0);

        } else if (service_ctx.profiles[0].audio_decoder != AUDIO_NONE) {
            long size = cat(NULL, "media_service_files/GetAudioDecoderConfigurations.xml", 2, "%PROFILE%", "Profile_0");

            output_http_headers(size);

            return cat("stdout", "media_service_files/GetAudioDecoderConfigurations.xml", 2, "%PROFILE%", "Profile_0");

        } else if (service_ctx.profiles[1].audio_decoder != AUDIO_NONE) {
            long size = cat(NULL, "media_service_files/GetAudioDecoderConfigurations.xml", 2, "%PROFILE%", "Profile_1");

            output_http_headers(size);

            return cat("stdout", "media_service_files/GetAudioDecoderConfigurations.xml", 2, "%PROFILE%", "Profile_1");

        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioDecodingNotSupported",
                       "AudioDecodingNotSupported",
                       "Audio or Audio decoding is not supported by the device");
            return -2;
        }
    }
}

int media_get_audio_decoder_configuration_options()
{
    int decoder_type;
    const char *configuration_token = get_element("ConfigurationToken", "Body");
    const char *profile_token = get_element("ProfileToken", "Body");
    char token[10];
    char audio_decoder[16];
    char bitrate[4], samplerate[4];

    memset(token, '\0', sizeof(token));
    if (configuration_token != NULL) {
        // Extract "Profile_x" from token Profile_x_VideoEncoderConfig
        strncpy(token, configuration_token, 9);
    } else if (profile_token != NULL) {
        // Extract "Profile_x" from token Profile_x
        strncpy(token, profile_token, 9);
    } else {
        strncpy(token, service_ctx.profiles[0].name, 9);
    }

    if (strcasecmp(service_ctx.profiles[0].name, token) == 0) {
        decoder_type = service_ctx.profiles[0].audio_decoder;
    } else if ((service_ctx.profiles_num == 2) && (strcasecmp(service_ctx.profiles[1].name, token) == 0)) {
        decoder_type = service_ctx.profiles[1].audio_decoder;
    }

    // G726 is not suppoerted
    if ((decoder_type != AUDIO_NONE) && (decoder_type != G726)) {
        set_audio_codec(audio_decoder, 16, decoder_type, 1);
        if (decoder_type == G711) {
            sprintf(bitrate, "%d", 64);
            sprintf(samplerate, "%d", 8);
        } else if (decoder_type == AAC) {
            sprintf(bitrate, "%d", 50);
            sprintf(samplerate, "%d", 16);
        }

        long size = cat(NULL,
                        "media_service_files/GetAudioDecoderConfigurationOptions.xml",
                        6,
                        "%AUDIO_DECODING%",
                        audio_decoder,
                        "%BITRATE%",
                        bitrate,
                        "%SAMPLERATE%",
                        samplerate);

        output_http_headers(size);

        return cat("stdout",
                   "media_service_files/GetAudioDecoderConfigurationOptions.xml",
                   6,
                   "%AUDIO_DECODING%",
                   audio_decoder,
                   "%BITRATE%",
                   bitrate,
                   "%SAMPLERATE%",
                   samplerate);

    } else {
        send_fault("media_service",
                   "Receiver",
                   "ter:ActionNotSupported",
                   "ter:AudioDecodingNotSupported",
                   "AudioDecodingNotSupported",
                   "Audio or Audio decoding is not supported by the device");
        return -1;
    }
}

int media_get_audio_outputs()
{
    if (!media_audio_output_supported())
        return -1;

    const char *token = service_ctx.audio.backchannel.token ? service_ctx.audio.backchannel.token : "";
    const char *name = service_ctx.audio.backchannel.name ? service_ctx.audio.backchannel.name : "";
    char output_level[8];
    snprintf(output_level, sizeof(output_level), "%d", service_ctx.audio.backchannel.output_level);

    long size = cat(NULL,
                    "media_service_files/GetAudioOutputs.xml",
                    6,
                    "%AUDIO_OUTPUT_TOKEN%",
                    token,
                    "%AUDIO_OUTPUT_NAME%",
                    name,
                    "%AUDIO_OUTPUT_LEVEL%",
                    output_level);

    output_http_headers(size);

    return cat("stdout",
               "media_service_files/GetAudioOutputs.xml",
               6,
               "%AUDIO_OUTPUT_TOKEN%",
               token,
               "%AUDIO_OUTPUT_NAME%",
               name,
               "%AUDIO_OUTPUT_LEVEL%",
               output_level);
}

int media_get_audio_output_configuration()
{
    if (!media_audio_output_supported())
        return -1;

    char profiles_num[8];
    snprintf(profiles_num, sizeof(profiles_num), "%d", audio_decoder_profile_count());
    const char *config_token = service_ctx.audio.backchannel.configuration_token ? service_ctx.audio.backchannel.configuration_token : "";
    const char *name = service_ctx.audio.backchannel.name ? service_ctx.audio.backchannel.name : "";
    const char *token = service_ctx.audio.backchannel.token ? service_ctx.audio.backchannel.token : "";
    char output_level[8];
    snprintf(output_level, sizeof(output_level), "%d", service_ctx.audio.backchannel.output_level);

    long size = cat(NULL,
                    "media_service_files/GetAudioOutputConfiguration.xml",
                    10,
                    "%PROFILES_NUM%",
                    profiles_num,
                    "%AUDIO_OUTPUT_CONFIG_TOKEN%",
                    config_token,
                    "%AUDIO_OUTPUT_NAME%",
                    name,
                    "%AUDIO_OUTPUT_TOKEN%",
                    token,
                    "%AUDIO_OUTPUT_LEVEL%",
                    output_level);

    output_http_headers(size);

    return cat("stdout",
               "media_service_files/GetAudioOutputConfiguration.xml",
               10,
               "%PROFILES_NUM%",
               profiles_num,
               "%AUDIO_OUTPUT_CONFIG_TOKEN%",
               config_token,
               "%AUDIO_OUTPUT_NAME%",
               name,
               "%AUDIO_OUTPUT_TOKEN%",
               token,
               "%AUDIO_OUTPUT_LEVEL%",
               output_level);
}

int media_get_audio_output_configurations()
{
    if (!media_audio_output_supported())
        return -1;

    char profiles_num[8];
    snprintf(profiles_num, sizeof(profiles_num), "%d", audio_decoder_profile_count());
    const char *config_token = service_ctx.audio.backchannel.configuration_token ? service_ctx.audio.backchannel.configuration_token : "";
    const char *name = service_ctx.audio.backchannel.name ? service_ctx.audio.backchannel.name : "";
    const char *token = service_ctx.audio.backchannel.token ? service_ctx.audio.backchannel.token : "";
    char output_level[8];
    snprintf(output_level, sizeof(output_level), "%d", service_ctx.audio.backchannel.output_level);

    long size = cat(NULL,
                    "media_service_files/GetAudioOutputConfigurations.xml",
                    10,
                    "%PROFILES_NUM%",
                    profiles_num,
                    "%AUDIO_OUTPUT_CONFIG_TOKEN%",
                    config_token,
                    "%AUDIO_OUTPUT_NAME%",
                    name,
                    "%AUDIO_OUTPUT_TOKEN%",
                    token,
                    "%AUDIO_OUTPUT_LEVEL%",
                    output_level);

    output_http_headers(size);

    return cat("stdout",
               "media_service_files/GetAudioOutputConfigurations.xml",
               10,
               "%PROFILES_NUM%",
               profiles_num,
               "%AUDIO_OUTPUT_CONFIG_TOKEN%",
               config_token,
               "%AUDIO_OUTPUT_NAME%",
               name,
               "%AUDIO_OUTPUT_TOKEN%",
               token,
               "%AUDIO_OUTPUT_LEVEL%",
               output_level);
}

int media_get_audio_output_configuration_options()
{
    if (!media_audio_output_supported())
        return -1;

    const char *token = service_ctx.audio.backchannel.token ? service_ctx.audio.backchannel.token : "";
    char min_level[8];
    char max_level[8];
    snprintf(min_level, sizeof(min_level), "%d", service_ctx.audio.backchannel.output_level_min);
    snprintf(max_level, sizeof(max_level), "%d", service_ctx.audio.backchannel.output_level_max);

    long size = cat(NULL,
                    "media_service_files/GetAudioOutputConfigurationOptions.xml",
                    6,
                    "%AUDIO_OUTPUT_TOKEN%",
                    token,
                    "%AUDIO_OUTPUT_LEVEL_MIN%",
                    min_level,
                    "%AUDIO_OUTPUT_LEVEL_MAX%",
                    max_level);

    output_http_headers(size);

    return cat("stdout",
               "media_service_files/GetAudioOutputConfigurationOptions.xml",
               6,
               "%AUDIO_OUTPUT_TOKEN%",
               token,
               "%AUDIO_OUTPUT_LEVEL_MIN%",
               min_level,
               "%AUDIO_OUTPUT_LEVEL_MAX%",
               max_level);
}

int media_get_compatible_audio_source_configurations()
{
    const char *profile_token = get_element("ProfileToken", "Body");
    char profiles_num[2];

    if (profile_token == NULL) {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoProfile", "No profile", "The requested profile does not exist");
        return -1;
    }

    if (((strcasecmp(service_ctx.profiles[0].name, profile_token) == 0) && (service_ctx.profiles[0].audio_encoder != AUDIO_NONE))
        || ((service_ctx.profiles_num == 2) && (strcasecmp(service_ctx.profiles[1].name, profile_token) == 0)
            && (service_ctx.profiles[1].audio_encoder != AUDIO_NONE))) {
        sprintf(profiles_num, "%d", service_ctx.profiles_num);

        long size = cat(NULL, "media_service_files/GetCompatibleAudioSourceConfigurations.xml", 2, "%PROFILES_NUM%", profiles_num);

        output_http_headers(size);

        return cat("stdout", "media_service_files/GetCompatibleAudioSourceConfigurations.xml", 2, "%PROFILES_NUM%", profiles_num);

    } else {
        send_fault("media_service",
                   "Receiver",
                   "ter:ActionNotSupported",
                   "ter:AudioNotSupported",
                   "AudioNotSupported",
                   "The device does not support audio");
        return -2;
    }
}

int media_get_compatible_audio_encoder_configurations()
{
    char audio_encoder[16];
    const char *profile_token = get_element("ProfileToken", "Body");

    if (profile_token == NULL) {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoProfile", "No profile", "The requested profile does not exist");
        return -1;
    }

    if (strcasecmp(service_ctx.profiles[0].name, profile_token) == 0) {
        if (service_ctx.profiles[0].audio_encoder != AUDIO_NONE) {
            set_audio_codec(audio_encoder, 16, service_ctx.profiles[0].audio_encoder, 1);
            long size = cat(NULL,
                            "media_service_files/GetCompatibleAudioEncoderConfigurations.xml",
                            4,
                            "%PROFILE%",
                            profile_token,
                            "%AUDIO_ENCODING%",
                            audio_encoder);

            output_http_headers(size);

            return cat("stdout",
                       "media_service_files/GetCompatibleAudioEncoderConfigurations.xml",
                       4,
                       "%PROFILE%",
                       profile_token,
                       "%AUDIO_ENCODING%",
                       audio_encoder);

        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioNotSupported",
                       "AudioNotSupported",
                       "The device does not support audio");
            return -2;
        }

    } else if ((service_ctx.profiles_num == 2) && (strcasecmp(service_ctx.profiles[1].name, profile_token) == 0)) {
        if (service_ctx.profiles[1].audio_encoder != AUDIO_NONE) {
            set_audio_codec(audio_encoder, 16, service_ctx.profiles[1].audio_encoder, 1);
            long size = cat(NULL,
                            "media_service_files/GetCompatibleAudioEncoderConfigurations.xml",
                            4,
                            "%PROFILE%",
                            profile_token,
                            "%AUDIO_ENCODING%",
                            audio_encoder);

            output_http_headers(size);

            return cat("stdout",
                       "media_service_files/GetCompatibleAudioEncoderConfigurations.xml",
                       4,
                       "%PROFILE%",
                       profile_token,
                       "%AUDIO_ENCODING%",
                       audio_encoder);

        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioNotSupported",
                       "AudioNotSupported",
                       "The device does not support audio");
            return -3;
        }

    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoProfile", "No profile", "The requested profile does not exist");
        return -4;
    }
}

int media_get_compatible_audio_decoder_configurations()
{
    const char *profile_token = get_element("ProfileToken", "Body");

    if (profile_token == NULL) {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoProfile", "No profile", "The requested profile does not exist");
        return -1;
    }

    if (strcasecmp(service_ctx.profiles[0].name, profile_token) == 0) {
        if (service_ctx.profiles[0].audio_decoder != AUDIO_NONE) {
            long size = cat(NULL, "media_service_files/GetCompatibleAudioDecoderConfigurations.xml", 2, "%PROFILE%", profile_token);

            output_http_headers(size);

            return cat("stdout", "media_service_files/GetCompatibleAudioDecoderConfigurations.xml", 2, "%PROFILE%", profile_token);
        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioDecodingNotSupported",
                       "AudioDecodingNotSupported",
                       "Audio or Audio decoding is not supported by the device");
            return -2;
        }
    } else if ((service_ctx.profiles_num == 2) && (strcasecmp(service_ctx.profiles[1].name, profile_token) == 0)) {
        if (service_ctx.profiles[1].audio_decoder != AUDIO_NONE) {
            long size = cat(NULL, "media_service_files/GetCompatibleAudioDecoderConfigurations.xml", 2, "%PROFILE%", profile_token);

            output_http_headers(size);

            return cat("stdout", "media_service_files/GetCompatibleAudioDecoderConfigurations.xml", 2, "%PROFILE%", profile_token);
        } else {
            send_fault("media_service",
                       "Receiver",
                       "ter:ActionNotSupported",
                       "ter:AudioDecodingNotSupported",
                       "AudioDecodingNotSupported",
                       "Audio or Audio decoding is not supported by the device");
            return -3;
        }
    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoProfile", "No profile", "The requested profile does not exist");
        return -4;
    }
}

int media_get_compatible_audio_output_configurations()
{
    // Ignore the requested token
    if (!media_audio_output_supported())
        return -1;

    char profiles_num[8];
    snprintf(profiles_num, sizeof(profiles_num), "%d", audio_decoder_profile_count());
    const char *config_token = service_ctx.audio.backchannel.configuration_token ? service_ctx.audio.backchannel.configuration_token : "";
    const char *name = service_ctx.audio.backchannel.name ? service_ctx.audio.backchannel.name : "";
    const char *token = service_ctx.audio.backchannel.token ? service_ctx.audio.backchannel.token : "";
    char output_level[8];
    snprintf(output_level, sizeof(output_level), "%d", service_ctx.audio.backchannel.output_level);

    long size = cat(NULL,
                    "media_service_files/GetCompatibleAudioOutputConfigurations.xml",
                    10,
                    "%PROFILES_NUM%",
                    profiles_num,
                    "%AUDIO_OUTPUT_CONFIG_TOKEN%",
                    config_token,
                    "%AUDIO_OUTPUT_NAME%",
                    name,
                    "%AUDIO_OUTPUT_TOKEN%",
                    token,
                    "%AUDIO_OUTPUT_LEVEL%",
                    output_level);

    output_http_headers(size);

    return cat("stdout",
               "media_service_files/GetCompatibleAudioOutputConfigurations.xml",
               10,
               "%PROFILES_NUM%",
               profiles_num,
               "%AUDIO_OUTPUT_CONFIG_TOKEN%",
               config_token,
               "%AUDIO_OUTPUT_NAME%",
               name,
               "%AUDIO_OUTPUT_TOKEN%",
               token,
               "%AUDIO_OUTPUT_LEVEL%",
               output_level);
}

int media_set_video_source_configuration()
{
    const char *token = NULL;
    mxml_node_t *node;

    node = get_element_ptr(NULL, "Configuration", "Body");
    if (node != NULL) {
        token = get_attribute(node, "token");
    }

    if ((node == NULL) || (token == NULL)) {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The configuration does not exist");
        return -1;
    }

    if (strcasecmp("VideoSourceConfigToken", token) == 0) {
        send_fault("media_service",
                   "Sender",
                   "ter:InvalidArgVal",
                   "ter:ConfigModify",
                   "Config modify",
                   "The configuration parameters are not possible to set");
        return -2;
    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The configuration does not exist");
        return -3;
    }
}

int media_set_audio_source_configuration()
{
    const char *token = NULL;
    mxml_node_t *node;

    node = get_element_ptr(NULL, "Configuration", "Body");
    if (node != NULL) {
        token = get_attribute(node, "token");
    }

    if ((node == NULL) || (token == NULL)) {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The configuration does not exist");
        return -1;
    }

    if (strcasecmp("AudioSourceConfigToken", token) == 0) {
        send_fault("media_service",
                   "Sender",
                   "ter:InvalidArgVal",
                   "ter:ConfigModify",
                   "Config modify",
                   "The configuration parameters are not possible to set");
        return -2;
    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The configuration does not exist");
        return -3;
    }
}

int media_set_video_encoder_configuration()
{
    send_fault("media_service",
               "Sender",
               "ter:InvalidArgVal",
               "ter:ConfigModify",
               "Config modify",
               "The configuration parameters are not possible to set");
    return -1;
}

int media_set_audio_encoder_configuration()
{
    send_fault("media_service",
               "Sender",
               "ter:InvalidArgVal",
               "ter:ConfigModify",
               "Config modify",
               "The configuration parameters are not possible to set");
    return -1;
}

int media_set_audio_output_configuration()
{
    const char *token = NULL;
    mxml_node_t *node;

    node = get_element_ptr(NULL, "Configuration", "Body");
    if (node != NULL) {
        token = get_attribute(node, "token");
    }

    if ((node == NULL) || (token == NULL)) {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The configuration does not exist");
        return -1;
    }

    if (strcasecmp("AudioOutputConfigToken", token) == 0) {
        send_fault("media_service",
                   "Sender",
                   "ter:InvalidArgVal",
                   "ter:ConfigModify",
                   "Config modify",
                   "The configuration parameters are not possible to set");
        return -2;
    } else {
        send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig", "No config", "The configuration does not exist");
        return -3;
    }
}

int media_delete_profile()
{
#ifdef HAVE_SYNOLOGY_COMPAT
    /* Synthetic profile created for Synology Surveillance Station setup
     * (see the CreateProfile shim in onvif_simple_server.c).  Only that
     * token is deletable; real profiles stay fixed. */
    const char *token = get_element("ProfileToken", "Body");

    if ((service_ctx.adv_synology_nvr == 1)
        && (token != NULL)
        && (strcasecmp(token, "SynoProfileToken") == 0)) {
        long size = cat(NULL, "media_service_files/DeleteProfile.xml", 0);
        output_http_headers(size);
        return cat("stdout", "media_service_files/DeleteProfile.xml", 0);
    }
#endif

    // All profiles are fixed — deletion is not permitted
    send_fault("media_service",
               "Sender",
               "ter:InvalidArgVal",
               "ter:DeletionOfFixedProfile",
               "Deletion of fixed profile",
               "The profile cannot be deleted because it is a fixed profile");
    return -1;
}

int media_get_metadata_configurations()
{
    // Return an empty list: no configurable metadata configurations on this device
    send_empty_response("trt", "GetMetadataConfigurations");
    return 0;
}

int media_get_metadata_configuration()
{
    send_fault("media_service", "Sender", "ter:InvalidArgVal", "ter:NoConfig",
               "No config", "The requested metadata configuration does not exist");
    return -1;
}

int media_get_compatible_metadata_configurations()
{
    send_empty_response("trt", "GetCompatibleMetadataConfigurations");
    return 0;
}

int media_get_metadata_configuration_options()
{
    send_empty_response("trt", "GetMetadataConfigurationOptions");
    return 0;
}

int media_set_metadata_configuration()
{
    if (service_ctx.adv_fault_if_set) {
        send_fault("media_service", "Receiver", "ter:Action", "ter:ConfigModify",
                   "Configuration modification not supported",
                   "The configuration parameters are not possible to set");
    } else {
        send_empty_response("trt", "SetMetadataConfiguration");
    }
    return 0;
}

int media_add_video_encoder_configuration()
{
    send_empty_response("trt", "AddVideoEncoderConfiguration");
    return 0;
}

int media_add_video_source_configuration()
{
    send_empty_response("trt", "AddVideoSourceConfiguration");
    return 0;
}

int media_add_audio_encoder_configuration()
{
    send_empty_response("trt", "AddAudioEncoderConfiguration");
    return 0;
}

int media_add_audio_source_configuration()
{
    send_empty_response("trt", "AddAudioSourceConfiguration");
    return 0;
}

int media_add_ptz_configuration()
{
    send_empty_response("trt", "AddPTZConfiguration");
    return 0;
}

int media_remove_video_encoder_configuration()
{
    send_empty_response("trt", "RemoveVideoEncoderConfiguration");
    return 0;
}

int media_remove_video_source_configuration()
{
    send_empty_response("trt", "RemoveVideoSourceConfiguration");
    return 0;
}

int media_remove_audio_encoder_configuration()
{
    send_empty_response("trt", "RemoveAudioEncoderConfiguration");
    return 0;
}

int media_remove_audio_source_configuration()
{
    send_empty_response("trt", "RemoveAudioSourceConfiguration");
    return 0;
}

int media_remove_ptz_configuration()
{
    send_empty_response("trt", "RemovePTZConfiguration");
    return 0;
}

int media_start_multicast_streaming()
{
    send_fault("media_service", "Receiver", "ter:Action", "ter:InvalidMulticastSettings",
               "Invalid multicast settings", "Multicast streaming is not supported");
    return -1;
}

int media_stop_multicast_streaming()
{
    send_empty_response("trt", "StopMulticastStreaming");
    return 0;
}

int media_set_synchronization_point()
{
    // Signal streaming backend to produce an I-frame (best-effort via system call)
    // The actual I-frame forcing depends on the streaming backend
    log_info("SetSynchronizationPoint requested for media_service");
    system("kill -USR2 $(cat /var/run/streaming.pid 2>/dev/null) > /dev/null 2>&1");
    send_empty_response("trt", "SetSynchronizationPoint");
    return 0;
}

int media_unsupported(const char *method)
{
    if (service_ctx.adv_fault_if_unknown == 1)
        send_action_not_supported_fault("media_service");
    else
        send_empty_response("trt", (char *) method);
    return -1;
}
