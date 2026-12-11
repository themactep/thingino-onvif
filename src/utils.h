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

#ifndef UTILS_H
#define UTILS_H

#include "onvif_simple_server.h"

#include <semaphore.h>
#include <stdarg.h>
#include <stdint.h>
#include <time.h>

#define MAX_LEN 1024
#define MAX_CAT_LEN 32768

#define UUID_LEN 36

#define MAX_RELAY_OUTPUTS 8
#define MAX_IMAGING_ENTRIES 4
#define MAX_SUBSCRIPTIONS 32 // MAX 32 - Increased from 8 to prevent subscription flooding
#define EVENT_VALUE_LEN 16
#define MAX_EVENTS 8         // MAX 32
#define CONSUMER_REFERENCE_MAX_SIZE 256

#define EVENTS_NONE 0
#define EVENTS_PULLPOINT 1        // PullPoint
#define EVENTS_BASESUBSCRIPTION 2 // Base Subscription
#define EVENTS_BOTH 3             // PullPoint and Base Subscription

typedef enum { SUB_UNUSED, SUB_PULL, SUB_PUSH } subscription_type;

typedef struct {
    int id;
    char reference[CONSUMER_REFERENCE_MAX_SIZE];
    subscription_type used;
    time_t expire;
    int push_need_sync;
    char topic_expression[MAX_LEN];
} subscription_shm_t;

typedef struct {
    time_t e_time;
    int is_on;
    char value[EVENT_VALUE_LEN];    // a string event's value (event_t.string_value)
    uint32_t pull_send_initialized; // Bit mask: 1 if the value is not known to the client (new subscription) and must be sent
    uint32_t pull_send_deleted;     // Bit mask: 1 if a string event's file was removed: send Deleted with its last value
    char last[EVENT_VALUE_LEN];     // a removed string event's last value
    uint32_t pull_notify;           // Bit mask: 1 if the client must be notified
} event_shm_t;

typedef struct {
    subscription_shm_t subscriptions[MAX_SUBSCRIPTIONS];
    event_shm_t events[MAX_EVENTS];
    int last_id; // The last subscription id handed out (next_subscription_id())
} shm_t;

typedef struct {
    char *topic;
    int match_sub_tree;
} topic_expression_t;

typedef struct {
    topic_expression_t *topics;
    int number;
} topic_expressions_t;

void *create_shared_memory(int create);
void destroy_shared_memory(void *shared_area, int destroy_all);
int sem_memory_wait();
int sem_memory_post();
void free_subscription_slot(shm_t *shm, int sub_index);
long cat(char *out, char *filename, int num, ...);
long cat_soap_fault(char *out, const char *fault_subcode, const char *fault_reason, const char *fault_detail);
void output_http_headers(long content_length);

// Global flag to indicate if the last cat() call returned a SOAP fault
extern int g_last_response_was_soap_fault;

// Response buffering for XML logging
void response_buffer_init(void);
void response_buffer_enable(int enable);
void response_buffer_append(const char *data, size_t len);
const char *response_buffer_get(size_t *size);
void response_buffer_clear(void);
int get_ip_address(char *address, char *netmask, char *name);
int get_ip6_address(char *address, size_t len, const char *name);
int get_ip6_address_info(char *link_local, size_t ll_len, int *ll_prefix, char *global, size_t gl_len, int *gl_prefix, const char *name);
int get_mac_address(char *address, char *name);
int get_persistent_mac(char *address, size_t len);
int gen_uuid_v5(const char *name, char *uuid_out);
void run_command_silent(const char *command);
int read_event_value(const char *path, char *buf, size_t size);
void build_event_sources(char *out, size_t outlen, const event_t *ev);
void build_event_source_descriptions(char *out, size_t outlen, const event_t *ev);
void event_data_item(const char *topic, const char **name, const char **type);
int netmask2prefixlen(char *netmask);
int get_mtu(char *if_name);
char *trim(char *s);
char *trim_mf(char *s);
int html_escape(char *url, int max_len);
int hashSHA1(char *input, unsigned long inputSize, char *output, int output_size);
int hashMD5(char *input, unsigned long input_size, char *output, int output_size);
int hashSHA256(char *input, unsigned long input_size, char *output, int output_size);
void b64_decode(unsigned char *input, unsigned int input_size, unsigned char *output, unsigned long *output_size);
void b64_encode(unsigned char *input, unsigned int input_size, unsigned char *output, unsigned long *output_size);
int interval2sec(const char *interval);
int to_iso_date(char *iso_date, int size, time_t timestamp);
time_t from_iso_date(const char *date);
int gen_uuid(char *g_uuid);
int get_from_query_string(char **ret, int *ret_size, char *par);
int set_video_codec(char *buffer, int buffer_len, int codec, int ver);
int set_audio_codec(char *buffer, int buffer_len, int codec, int ver);
int construct_uri(char *output_buffer, size_t buffer_size, const char *uri_template, const char *address);
int construct_uri_with_token(char *output_buffer, size_t buffer_size, const char *uri_template, const char *address);
int construct_uri_with_credentials(
    char *output_buffer, size_t buffer_size, const char *uri_template, const char *address, const char *username, const char *password);

topic_expressions_t *parseTopicExpression(const char *input);
void free_topic_expression(topic_expressions_t *p);
int is_topic_in_expression(const char *topic_expression, char *topic);
int next_subscription_id(shm_t *shm);

#endif //UTILS_H
