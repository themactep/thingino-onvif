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

#ifndef PTZ_SERVICE_H
#define PTZ_SERVICE_H

typedef struct {
    int number;
    char *name;
    double x; // pan
    double y; // tilt
    double z; // zoom
} preset_t;

typedef struct {
    int count;
    preset_t *items;
} presets_t;

int ptz_get_service_capabilities();
int ptz_get_configurations();
int ptz_get_configuration();
int ptz_get_configuration_options();
int ptz_get_nodes();
int ptz_get_node();
int ptz_get_presets();
int ptz_goto_preset();
int ptz_goto_home_position();
int ptz_continuous_move();
int ptz_relative_move();
int ptz_absolute_move();
int ptz_stop();
int ptz_get_status();
int ptz_set_preset();
int ptz_set_home_position();
int ptz_remove_preset();
int ptz_send_auxiliary_command();
int ptz_set_configuration();
int ptz_get_compatible_configurations();

int ptz_move_and_start_tracking();
// Preset Tours
int ptz_get_preset_tours();
int ptz_get_preset_tour();
int ptz_get_preset_tour_options();
int ptz_create_preset_tour();
int ptz_modify_preset_tour();
int ptz_operate_preset_tour();
int ptz_remove_preset_tour();

int ptz_unsupported(const char *method);

int ptz_supports_zoom();

#define PANTILT_RELATIVE_GENERIC_SPACE_URI \
    "http://www.onvif.org/ver10/tptz/PanTiltSpaces/TranslationGenericSpace"
#define PANTILT_RELATIVE_FOV_SPACE_URI \
    "http://www.onvif.org/ver10/tptz/PanTiltSpaces/TranslationSpaceFov"

static inline const char *ptz_default_relative_pantilt_space(double fov_pan, double fov_tilt)
{
    return fov_pan > 0.0 && fov_tilt > 0.0 ? PANTILT_RELATIVE_FOV_SPACE_URI : PANTILT_RELATIVE_GENERIC_SPACE_URI;
}

// The speed a ContinuousMove *_speed command receives: the size of the ONVIF
// velocity, clamped to the generic space's 0-1, with the sign of the axis's
// machine-frame value (after reverse and an inverted axis), so the direction
// matches the plain move_x/move_y/move_both commands.
static inline double ptz_continuous_speed(double velocity, double machine)
{
    double s = velocity < 0.0 ? -velocity : velocity;

    if (s > 1.0)
        s = 1.0;
    return machine > 0.0 ? s : machine < 0.0 ? -s : 0.0;
}

// Zoom template sections – passed as replacements for %ZOOM_*% placeholders.
// When ptz_supports_zoom() is false, these expand to empty strings.
// The three zoom defaults go in three places: PTZConfiguration is an
// xs:sequence (absolute pan/tilt, absolute zoom, relative pan/tilt, relative
// zoom, continuous pan/tilt, continuous zoom), and strict parsers such as
// zeep (Frigate's) drop elements that arrive out of order.
#define ZOOM_DEFAULT_ABS_XML \
    "                <tt:DefaultAbsoluteZoomPositionSpace>http://www.onvif.org/ver10/tptz/ZoomSpaces/PositionGenericSpace</tt:DefaultAbsoluteZoomPositionSpace>"
#define ZOOM_DEFAULT_REL_XML \
    "                <tt:DefaultRelativeZoomTranslationSpace>http://www.onvif.org/ver10/tptz/ZoomSpaces/TranslationGenericSpace</tt:DefaultRelativeZoomTranslationSpace>"
#define ZOOM_DEFAULT_VEL_XML \
    "                <tt:DefaultContinuousZoomVelocitySpace>http://www.onvif.org/ver10/tptz/ZoomSpaces/VelocityGenericSpace</tt:DefaultContinuousZoomVelocitySpace>"

#define ZOOM_SPEED_XML \
    "                    <tt:Zoom x=\"1.0\"\n" \
    "                             space=\"http://www.onvif.org/ver10/tptz/ZoomSpaces/ZoomGenericSpeedSpace\"/>"

#define ZOOM_LIMITS_XML \
    "                <tt:ZoomLimits>\n" \
    "                    <tt:Range>\n" \
    "                        <tt:URI>http://www.onvif.org/ver10/tptz/ZoomSpaces/PositionGenericSpace</tt:URI>\n" \
    "                        <tt:XRange>\n" \
    "                            <tt:Min>0.0</tt:Min>\n" \
    "                            <tt:Max>1.0</tt:Max>\n" \
    "                        </tt:XRange>\n" \
    "                    </tt:Range>\n" \
    "                </tt:ZoomLimits>"

#define ZOOM_ABS_SPACE_XML \
    "                    <tt:AbsoluteZoomPositionSpace>\n" \
    "                        <tt:URI>http://www.onvif.org/ver10/tptz/ZoomSpaces/PositionGenericSpace</tt:URI>\n" \
    "                        <tt:XRange>\n" \
    "                            <tt:Min>0.0</tt:Min>\n" \
    "                            <tt:Max>1.0</tt:Max>\n" \
    "                        </tt:XRange>\n" \
    "                    </tt:AbsoluteZoomPositionSpace>"

#define ZOOM_REL_SPACE_XML \
    "                    <tt:RelativeZoomTranslationSpace>\n" \
    "                        <tt:URI>http://www.onvif.org/ver10/tptz/ZoomSpaces/TranslationGenericSpace</tt:URI>\n" \
    "                        <tt:XRange>\n" \
    "                            <tt:Min>-1.0</tt:Min>\n" \
    "                            <tt:Max>1.0</tt:Max>\n" \
    "                        </tt:XRange>\n" \
    "                    </tt:RelativeZoomTranslationSpace>"

#define ZOOM_VEL_SPACE_XML \
    "                    <tt:ContinuousZoomVelocitySpace>\n" \
    "                        <tt:URI>http://www.onvif.org/ver10/tptz/ZoomSpaces/VelocityGenericSpace</tt:URI>\n" \
    "                        <tt:XRange>\n" \
    "                            <tt:Min>-1.0</tt:Min>\n" \
    "                            <tt:Max>1.0</tt:Max>\n" \
    "                        </tt:XRange>\n" \
    "                    </tt:ContinuousZoomVelocitySpace>"

#define ZOOM_SPEED_SPACE_XML \
    "                    <tt:ZoomSpeedSpace>\n" \
    "                        <tt:URI>http://www.onvif.org/ver10/tptz/ZoomSpaces/ZoomGenericSpeedSpace</tt:URI>\n" \
    "                        <tt:XRange>\n" \
    "                            <tt:Min>0.0</tt:Min>\n" \
    "                            <tt:Max>1.0</tt:Max>\n" \
    "                        </tt:XRange>\n" \
    "                    </tt:ZoomSpeedSpace>"

#endif //PTZ_SERVICE_H
