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

#ifndef RECORDING_SERVICE_H
#define RECORDING_SERVICE_H

#include <stddef.h>

int recording_get_service_capabilities();
int recording_get_recordings();
int recording_get_recording_configuration();
int recording_get_track_configuration();
int recording_get_recording_jobs();
int recording_get_recording_job_configuration();
int recording_get_recording_job_state();
int recording_get_recording_options();
int recording_set_recording_job_mode();
int recording_create_recording_job();
int recording_delete_recording_job();
void recording_write_job_states(int with_list);

int recording_unsupported(const char *method);

/* The recording service's <tds:Service> for GetServices (empty when the
 * service is off), and its <tt:Recording> for GetCapabilities' Extension. */
void recording_service_block(char *buf, size_t size, const char *address, const char *port, int include_capability);
void recording_capabilities_block(char *buf, size_t size, const char *address, const char *port);

#endif //RECORDING_SERVICE_H
