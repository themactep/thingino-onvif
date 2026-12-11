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

#ifndef SEARCH_SERVICE_H
#define SEARCH_SERVICE_H

#include <stddef.h>

int search_get_service_capabilities();
int search_get_recording_summary();
int search_get_recording_information();
int search_get_media_attributes();
int search_find_recordings();
int search_get_recording_search_results();
int search_find_events();
int search_get_event_search_results();
int search_get_search_state();
int search_end_search();

int search_unsupported(const char *method);

/* The search service's <tds:Service> for GetServices (empty when the
 * service is off), and its <tt:Search> for GetCapabilities' Extension. */
void search_service_block(char *buf, size_t size, const char *address, const char *port, int include_capability);
void search_capabilities_block(char *buf, size_t size, const char *address, const char *port);

#endif //SEARCH_SERVICE_H
