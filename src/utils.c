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

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <json_config.h>
#include <limits.h>
#include <netdb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef HAVE_WOLFSSL
#include <wolfssl/options.h>
#include <wolfssl/wolfcrypt/coding.h>
#include <wolfssl/wolfcrypt/md5.h>
#include <wolfssl/wolfcrypt/sha.h>
#include <wolfssl/wolfcrypt/sha256.h>
#else
#ifdef HAVE_MBEDTLS
#include <mbedtls/base64.h>
#include <mbedtls/md5.h>
#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>
#else
#include <tomcrypt.h>
#endif
#endif

#include "log.h"
#include "onvif_simple_server.h"
#include "utils.h"

#define SHMOBJ_PATH "/onvif_subscription"
#define MEM_LOCK_FILE "/sub_mem_lock"

sem_t *sem_memory_lock = SEM_FAILED;

// Response buffer for XML logging - now process-local to prevent race conditions
#define RESPONSE_BUFFER_SIZE (64 * 1024)                    // 64KB should be enough for most SOAP responses
static __thread char response_buffer[RESPONSE_BUFFER_SIZE]; // Thread-local storage
static __thread size_t response_buffer_pos = 0;             // Thread-local position
static __thread int response_buffer_enabled = 0;            // Thread-local flag

/**
 * Open a semaphore
 * @return 0 on success, -1 on error
 */
int sem_memory_open()
{
    sem_memory_lock = sem_open(MEM_LOCK_FILE, O_CREAT, S_IRUSR | S_IWUSR, 1);
    if (sem_memory_lock == SEM_FAILED) {
        fprintf(stderr, "Error opening semaphore file %s\n", MEM_LOCK_FILE);
        return -1;
    }
    return 0;
}

/**
 * Close a semaphore
 */
void sem_memory_close()
{
    if (sem_memory_lock != SEM_FAILED) {
        sem_close(sem_memory_lock);
        sem_memory_lock = SEM_FAILED;
        sem_unlink(MEM_LOCK_FILE);
    }
    return;
}

/**
 * Create or open shared memory to share subscriptions and events
 * @param create Set to 1 if the memory must be created, 0 if not
 * @return a pointer to the shared memory
 */
void *create_shared_memory(int create)
{
    int shmfd, rc;
    int shared_seg_size = sizeof(shm_t);
    char *shared_area; /* the pointer to the shared segment */

    /* creating the shared memory object.
    int shm_open(const char *name, int oflag, mode_t mode);
    oflags:
       O_CREAT    Create the shared memory object if it does not  exist.
       O_RDWR     Open the object for read-write access.
       O_RDONLY   Open the object for read access.
       O_EXCL     If  O_CREAT  was  also specified, and a shared memory object
                  with the given name already exists, return  an  error.   The
                  check  for  the existence of the object, and its creation if
                  it does not exist, are performed atomically.
       O_TRUNC    If the shared memory object already exists, truncate  it  to
                  zero bytes.
    mode:
       S_IRWXU    file owner has read, write and execute permission.
       S_IRWXG    group has read, write and execute permission.
       S_IRWXO    others have read, write and execute permission.
       S_IROTH    others have read permission.

    A new shared memory object  initially  has  zero  length.
    The size of the object can be set using ftruncate(2).
    Return Value: On successful completion  shm_open()  returns  a  new
               nonnegative file  descriptor referring to the shared memory object.
               On failure,  shm_open()  returns -1.
    */
    if (create) {
        shmfd = shm_open(SHMOBJ_PATH, O_CREAT | O_EXCL | O_RDWR, S_IRWXU | S_IRWXG);
    } else {
        shmfd = shm_open(SHMOBJ_PATH, O_RDWR, S_IRWXU | S_IRWXG);
    }
    if (shmfd < 0) {
        log_error("shm_open() failed");
        return NULL;
    }
    log_debug("Created shared memory object %s", SHMOBJ_PATH);

    /* adjusting mapped file size (make room for the whole segment to map) */
    rc = ftruncate(shmfd, shared_seg_size);
    if (rc != 0) {
        log_error("ftruncate() failed");
        shm_unlink(SHMOBJ_PATH);
        return NULL;
    }

    /* requesting the shared segment */
    shared_area = (char *) mmap(NULL, shared_seg_size, PROT_READ | PROT_WRITE, MAP_SHARED, shmfd, 0);
    if (shared_area == MAP_FAILED /* is ((void*)-1) */) {
        log_error("mmap() failed");
        shm_unlink(SHMOBJ_PATH);
        return NULL;
    }
    log_debug("Shared memory segment allocated correctly (%d bytes) at address %p", shared_seg_size, shared_area);

    if (sem_memory_open() != 0) {
        fprintf(stderr, "Error, could not open semaphore\n");
        munmap(shared_area, shared_seg_size);
        shm_unlink(SHMOBJ_PATH);
        return NULL;
    }

    return shared_area;
}

/**
 * Destroy shared memory with enhanced safety checks
 * @param shared_area Pointer to the shared memory
 * @param destroy_all Set to 1 to unlink the file
 */
void destroy_shared_memory(void *shared_area, int destroy_all)
{
    int shared_seg_size = sizeof(shm_t);

    // Check for NULL pointer to prevent segfaults
    if (shared_area == NULL) {
        log_debug("destroy_shared_memory called with NULL pointer, skipping");
        return;
    }

    // Additional safety: validate the pointer is within reasonable range
    // This helps catch corrupted pointers that could cause segfaults
    if ((uintptr_t) shared_area < 0x1000 || (uintptr_t) shared_area == 0xFFFFFFFFFFFFFFFF) {
        log_error("destroy_shared_memory called with invalid pointer %p, skipping", shared_area);
        return;
    }

    sem_memory_close();

    if (munmap(shared_area, shared_seg_size) != 0) {
        log_error("munmap() failed: %s", strerror(errno));
        return;
    }

    if (destroy_all) {
        if (shm_unlink(SHMOBJ_PATH) != 0) {
            log_error("shm_unlink() failed: %s", strerror(errno));
            return;
        }
    }
    log_debug("Shared memory segment deallocated correctly");
}

int sem_memory_wait()
{
    if (sem_memory_lock == SEM_FAILED) {
        log_error("Semaphore not initialized");
        return -1;
    }
    return sem_wait(sem_memory_lock);
}

int sem_memory_post()
{
    if (sem_memory_lock == SEM_FAILED) {
        log_error("Semaphore not initialized");
        return -1;
    }
    return sem_post(sem_memory_lock);
}

/**
 * Free a subscription slot: clear the subscription and its pending bits
 * (pull_notify, pull_send_initialized) on every event, so that messages the
 * subscription did not pull are not delivered to the next one in the slot.
 * The caller holds the semaphore.
 * @param shm The shared memory
 * @param sub_index The slot
 */
void free_subscription_slot(shm_t *shm, int sub_index)
{
    uint32_t mask = ~((uint32_t) 1 << sub_index);
    int i;

    memset(&shm->subscriptions[sub_index], '\0', sizeof(subscription_shm_t));
    for (i = 0; i < MAX_EVENTS; i++) {
        shm->events[i].pull_notify &= mask;
        shm->events[i].pull_send_initialized &= mask;
        shm->events[i].pull_send_deleted &= mask;
    }
}

/**
 * Initialize response buffer for XML logging with safety checks
 */
void response_buffer_init(void)
{
    // Clear the entire buffer to prevent stale data
    memset(response_buffer, 0, RESPONSE_BUFFER_SIZE);
    response_buffer_pos = 0;
    response_buffer_enabled = 0; // Will be set by caller if needed
    log_debug("Response buffer initialized for process %d", getpid());
}

/**
 * Enable or disable response buffer
 */
void response_buffer_enable(int enable)
{
    response_buffer_enabled = enable;
    if (enable) {
        log_debug("Response buffer enabled for XML logging");
    }
}

/**
 * Append data to response buffer with enhanced safety checks
 */
void response_buffer_append(const char *data, size_t len)
{
    // Enhanced safety checks to prevent segfaults
    if (!response_buffer_enabled || data == NULL || len == 0) {
        return;
    }

    // Validate buffer state to prevent corruption
    if (response_buffer_pos >= RESPONSE_BUFFER_SIZE) {
        log_error("Response buffer position corrupted, resetting");
        response_buffer_pos = 0;
        return;
    }

    // Check if we have space with additional safety margin
    if (response_buffer_pos + len < RESPONSE_BUFFER_SIZE - 1) {
        // Safe to copy - use memmove for overlapping memory safety
        memmove(response_buffer + response_buffer_pos, data, len);
        response_buffer_pos += len;
        // Ensure null termination
        response_buffer[response_buffer_pos] = '\0';
    } else {
        log_warn("Response buffer overflow, XML response logging may be incomplete");
        // Copy what we can safely
        size_t remaining = RESPONSE_BUFFER_SIZE - response_buffer_pos - 1;
        if (remaining > 0) {
            memmove(response_buffer + response_buffer_pos, data, remaining);
            response_buffer_pos += remaining;
        }
        // Ensure null termination
        response_buffer[RESPONSE_BUFFER_SIZE - 1] = '\0';
        response_buffer_pos = RESPONSE_BUFFER_SIZE - 1;
    }
}

/**
 * Get response buffer content with safety validation
 */
const char *response_buffer_get(size_t *size)
{
    // Validate buffer state before returning
    if (response_buffer_pos >= RESPONSE_BUFFER_SIZE) {
        log_error("Response buffer position corrupted in get, resetting");
        response_buffer_pos = 0;
        response_buffer[0] = '\0';
    }

    if (size) {
        *size = response_buffer_pos;
    }

    // Ensure null termination before returning
    if (response_buffer_pos < RESPONSE_BUFFER_SIZE) {
        response_buffer[response_buffer_pos] = '\0';
    } else {
        response_buffer[RESPONSE_BUFFER_SIZE - 1] = '\0';
    }

    return response_buffer;
}

/**
 * Clear response buffer with complete cleanup
 */
void response_buffer_clear(void)
{
    // Clear the entire buffer to prevent stale data
    memset(response_buffer, 0, RESPONSE_BUFFER_SIZE);
    response_buffer_pos = 0;
    response_buffer_enabled = 0;
    log_debug("Response buffer cleared for process %d", getpid());
}

/**
 * Generate ONVIF-compliant SOAP fault response
 * @param out The output type: "stdout", char *ptr or NULL
 * @param fault_subcode The ONVIF fault subcode (e.g., "ter:ActionNotSupported")
 * @param fault_reason The human-readable fault reason
 * @param fault_detail Additional fault details
 * @return the number of bytes written
 */
// Global flag to indicate if the last cat() call returned a SOAP fault
int g_last_response_was_soap_fault = 0;

/**
 * Output appropriate HTTP headers based on whether the response is a SOAP fault
 * @param content_length The content length to include in headers
 */
void output_http_headers(long content_length)
{
    // Note: We don't capture HTTP headers in the response buffer
    // Only the XML body is logged for debugging purposes
    if (g_last_response_was_soap_fault) {
        fprintf(stdout, "Status: 500 Internal Server Error\r\n");
    }
    fprintf(stdout, "Content-type: application/soap+xml\r\n");
    fprintf(stdout, "Content-Length: %ld\r\n", content_length);
    fprintf(stdout, "\r\n");
}

long cat_soap_fault(char *out, const char *fault_subcode, const char *fault_reason, const char *fault_detail)
{
    const char *soap_fault_template = "<?xml version=\"1.0\" ?>"
                                      "<soapenv:Envelope xmlns:soapenv=\"http://www.w3.org/2003/05/soap-envelope\""
                                      " xmlns:ter=\"http://www.onvif.org/ver10/error\""
                                      " xmlns:xs=\"http://www.w3.org/2000/10/XMLSchema\">"
                                      "<soapenv:Body>"
                                      "<soapenv:Fault>"
                                      "<soapenv:Code>"
                                      "<soapenv:Value>env:Receiver</soapenv:Value>"
                                      "<soapenv:Subcode>"
                                      "<soapenv:Value>%s</soapenv:Value>"
                                      "</soapenv:Subcode>"
                                      "</soapenv:Code>"
                                      "<soapenv:Reason>"
                                      "<soapenv:Text xml:lang=\"en\">%s</soapenv:Text>"
                                      "</soapenv:Reason>"
                                      "<soapenv:Node>http://www.w3.org/2003/05/soap-envelope/node/ultimateReceiver</soapenv:Node>"
                                      "<soapenv:Role>http://www.w3.org/2003/05/soap-envelope/role/ultimateReceiver</soapenv:Role>"
                                      "<soapenv:Detail>"
                                      "<soapenv:Text>%s</soapenv:Text>"
                                      "</soapenv:Detail>"
                                      "</soapenv:Fault>"
                                      "</soapenv:Body>"
                                      "</soapenv:Envelope>\r\n";

    char soap_fault[4096];
    int len = snprintf(soap_fault, sizeof(soap_fault), soap_fault_template, fault_subcode, fault_reason, fault_detail);

    // Set global flag to indicate this is a SOAP fault
    g_last_response_was_soap_fault = 1;

    if (out == NULL) {
        // First call - just return size for Content-Length calculation
        return len;
    } else if (strcmp(out, "stdout") == 0) {
        // Second call - output the SOAP fault body only
        // The service function will handle HTTP status and headers
        printf("%s", soap_fault);
        fflush(stdout);
        // Capture for XML logging
        response_buffer_append(soap_fault, len);
    } else {
        // Output to buffer
        strcpy(out, soap_fault);
    }

    return len;
}

/**
 * Read a file line by line and send to output after replacing arguments
 * @param out The output type: "stdout", char *ptr or NULL
 * @param filename The input file to process
 * @param num The number of variable arguments
 * @param ... The argument list to replace: src1, dst1, src2, dst2, etc...
 * @return the number of processed bytes (always >= 0), or 0 on error
 */
long cat(char *out, char *filename, int num, ...)
{
    va_list valist;
    char new_line[MAX_CAT_LEN];
    char *l;
    char *ptr = out;
    char *pars, *pare, *par_to_find, *par_to_sub;
    int i;
    long ret = 0;
    FILE *file;

    // Reset SOAP fault flag for normal file operations
    g_last_response_was_soap_fault = 0;

    file = fopen(filename, "r");
    if (!file) {
        // Try absolute onvif web root as fallback
        char alt[PATH_MAX];
        snprintf(alt, sizeof(alt), "/var/www/onvif/%s", filename);
        file = fopen(alt, "r");
    }
    if (!file) {
        log_error("Unable to open file %s (and fallback under /var/www/onvif)", filename);
        // Return ONVIF-compliant SOAP fault instead of empty response
        return cat_soap_fault(out,
                              "ter:ActionNotSupported",
                              "Optional Action Not Implemented",
                              "The requested XML template is not available on this device");
    }

    char line[MAX_CAT_LEN];

    while (fgets(line, sizeof(line), file)) {
        va_start(valist, num);

        memset(new_line, '\0', sizeof(new_line));
        for (i = 0; i < num / 2; i++) {
            par_to_find = va_arg(valist, char *);
            par_to_sub = va_arg(valist, char *);

            // Safety check: skip if either parameter is NULL
            if (par_to_find == NULL || par_to_sub == NULL) {
                log_warn("cat() received NULL parameter: par_to_find=%p, par_to_sub=%p", par_to_find, par_to_sub);
                continue;
            }

            pars = strstr(line, par_to_find);
            if (pars != NULL) {
                pare = pars + strlen(par_to_find);
                size_t prefix_len = pars - line;
                size_t sub_len = strlen(par_to_sub);
                size_t suffix_len = line + strlen(line) - pare;

                // Check if the replacement will fit in new_line buffer
                if (prefix_len + sub_len + suffix_len < MAX_CAT_LEN - 1) {
                    strncpy(new_line, line, prefix_len);
                    new_line[prefix_len] = '\0'; // Ensure null termination
                    // Safe string copy - par_to_sub is already validated as non-NULL above
                    strcpy(&new_line[prefix_len], par_to_sub);
                    strncpy(&new_line[prefix_len + sub_len], pare, suffix_len);
                    new_line[prefix_len + sub_len + suffix_len] = '\0'; // Ensure null termination
                } else {
                    log_error("String replacement would overflow buffer in cat function");
                    // Keep original line unchanged if replacement would overflow
                }
            }
            if (new_line[0] != '\0') {
                strcpy(line, new_line);
                memset(new_line, '\0', sizeof(new_line));
            }
        }
        if (new_line[0] == '\0') {
            l = trim(line);
        } else {
            l = trim(new_line);
        }

        if ((out != NULL) && (*l != '\0')) {
            if (strcmp("stdout", out) == 0) {
                if (*l != '<') {
                    fprintf(stdout, " ");
                    response_buffer_append(" ", 1);
                }
                fprintf(stdout, "%s", l);
                response_buffer_append(l, strlen(l));
            } else {
                if (*l != '<') {
                    sprintf(ptr, " ");
                    ptr++;
                }
                sprintf(ptr, "%s", l);
                ptr += strlen(l);
            }
        }
        if ((*l != '\0') && (*l != '<')) {
            ret++;
        }
        ret += strlen(l);
        va_end(valist);
    }
    fclose(file);

    return ret;
}

/**
 * Get the IP address/netmask of an interface "name"
 * @param name The name of the interface
 * @param netmask String that will contain the netmask
 * @param address String that will contain the address
 * @return 0 on success, negative on error
 */
int get_ip_address(char *address, char *netmask, char *name)
{
    struct ifaddrs *ifaddr, *ifa;
    int family, s;
    char *host;
    char *mask;
    struct sockaddr_in *sa, *san;
    int found = 0;

    if (getifaddrs(&ifaddr) == -1) {
        log_error("Error in getifaddrs()");
        return -1;
    }

    for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == NULL)
            continue;

        if ((strcmp(ifa->ifa_name, name) == 0) && (ifa->ifa_addr->sa_family == AF_INET)) {
            sa = (struct sockaddr_in *) ifa->ifa_addr;
            inet_ntop(AF_INET, &(((struct sockaddr_in *) sa)->sin_addr), address, 16);
            san = (struct sockaddr_in *) ifa->ifa_netmask;
            inet_ntop(AF_INET, &(((struct sockaddr_in *) san)->sin_addr), netmask, 16);

            log_debug("Interface: <%s>", ifa->ifa_name);
            log_debug("Address: <%s>", address);
            log_debug("Netmask: <%s>", netmask);
            found = 1;
        }
    }

    freeifaddrs(ifaddr);

    if (found != 1)
        return -2;

    return 0;
}

static int prefix_len_from_mask6(const struct sockaddr_in6 *mask)
{
    const unsigned char *p = (const unsigned char *) &mask->sin6_addr;
    int bits = 0;
    int i;

    for (i = 0; i < 16; i++) {
        unsigned char b = p[i];
        while (b & 0x80) {
            bits++;
            b <<= 1;
        }
        if (b != 0)
            break;
    }

    return bits;
}

/**
 * Get the IPv6 addresses of an interface.
 *
 * Prefers a global unicast address over a link-local one. Returns a bitmask:
 * 1 = link-local address found, 2 = global address found.
 */
int get_ip6_address_info(char *link_local, size_t ll_len, int *ll_prefix, char *global, size_t gl_len, int *gl_prefix, const char *name)
{
    struct ifaddrs *ifaddr, *ifa;
    int found = 0;

    if (link_local && ll_len)
        link_local[0] = '\0';
    if (global && gl_len)
        global[0] = '\0';
    if (ll_prefix)
        *ll_prefix = 64;
    if (gl_prefix)
        *gl_prefix = 64;

    if (getifaddrs(&ifaddr) == -1) {
        log_error("Error in getifaddrs()");
        return 0;
    }

    for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
        struct sockaddr_in6 *sa;
        int prefix;

        if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_INET6)
            continue;
        if (strcmp(ifa->ifa_name, name) != 0)
            continue;

        sa = (struct sockaddr_in6 *) ifa->ifa_addr;
        if (IN6_IS_ADDR_LOOPBACK(&sa->sin6_addr))
            continue;

        prefix = ifa->ifa_netmask ? prefix_len_from_mask6((struct sockaddr_in6 *) ifa->ifa_netmask) : 64;

        if (IN6_IS_ADDR_LINKLOCAL(&sa->sin6_addr)) {
            if ((found & 1) == 0 && link_local && ll_len) {
                inet_ntop(AF_INET6, &sa->sin6_addr, link_local, ll_len);
                if (ll_prefix)
                    *ll_prefix = prefix;
                found |= 1;
            }
        } else if ((found & 2) == 0 && global && gl_len) {
            inet_ntop(AF_INET6, &sa->sin6_addr, global, gl_len);
            if (gl_prefix)
                *gl_prefix = prefix;
            found |= 2;
        }
    }

    freeifaddrs(ifaddr);

    return found;
}

int get_ip6_address(char *address, size_t len, const char *name)
{
    char link_local[INET6_ADDRSTRLEN];
    char global[INET6_ADDRSTRLEN];
    int found;

    found = get_ip6_address_info(link_local, sizeof(link_local), NULL, global, sizeof(global), NULL, name);
    if (found & 2) {
        snprintf(address, len, "%s", global);
        return 0;
    }
    if (found & 1) {
        snprintf(address, len, "%s", link_local);
        return 0;
    }

    return -1;
}

// Run a backend command with stdout silenced. The CGIs serve the HTTP response
// on stdout; ircut/motors scripts print chatter that would corrupt the headers
// (uhttpd then kills the CGI: "Bad Gateway").
void run_command_silent(const char *command)
{
    int saved, nullfd;

    if (!command || !command[0])
        return;

    saved = dup(STDOUT_FILENO);
    if (saved < 0)
        return;
    nullfd = open("/dev/null", O_WRONLY);
    if (nullfd < 0) {
        close(saved);
        return;
    }
    dup2(nullfd, STDOUT_FILENO);
    (void) system(command);
    dup2(saved, STDOUT_FILENO);
    close(saved);
    close(nullfd);
}

/* A string event's value: the first word of its file's first line; 0 when
 * there is one, -1 when the file is missing or empty (being written, say) */
int read_event_value(const char *path, char *buf, size_t size)
{
    FILE *f = fopen(path, "r");

    buf[0] = '\0';
    if (!f)
        return -1;
    if (!fgets(buf, (int) size, f))
        buf[0] = '\0';
    fclose(f);
    buf[strcspn(buf, " \t\r\n")] = '\0';
    return buf[0] ? 0 : -1;
}

#define EVENT_SOURCE_CLOSE "</tt:Source>"

// Room for source items, keeping space to close the <tt:Source> element.
static size_t event_source_room(size_t outlen)
{
    return outlen > sizeof(EVENT_SOURCE_CLOSE) ? outlen - (sizeof(EVENT_SOURCE_CLOSE) - 1) : 0;
}

// Drop a partly written item and close <tt:Source> if one was opened.
static void close_event_source(char *out, size_t used)
{
    out[used] = '\0';
    if (used)
        strcpy(out + used, EVENT_SOURCE_CLOSE);
}

// Build the <tt:Source> element for an event notification (one SimpleItem per
// configured source, all on a single line for the template engine). An event
// without sources gets no Source element, e.g. TemperatureCritical (ONVIF Core
// 8.9.10).
void build_event_sources(char *out, size_t outlen, const event_t *ev)
{
    size_t used = 0;
    size_t room = event_source_room(outlen);

    if (outlen)
        out[0] = '\0';
    if (!ev || !room)
        return;

    for (int i = 0; i < ev->sources_num; i++) {
        const event_source_t *src = &ev->sources[i];
        if (!src->name || !src->name[0] || !src->value || !src->value[0])
            continue;
        int n = snprintf(out + used, room - used, "%s<tt:SimpleItem Name=\"%s\" Value=\"%s\"/>", used ? "" : "<tt:Source>", src->name, src->value);
        if (n < 0 || (size_t) n >= room - used)
            break;
        used += (size_t) n;
    }
    close_event_source(out, used);
}

// Build the <tt:Source> element of a GetEventProperties MessageDescription
// (one SimpleItemDescription per configured source); none without sources.
void build_event_source_descriptions(char *out, size_t outlen, const event_t *ev)
{
    size_t used = 0;
    size_t room = event_source_room(outlen);

    if (outlen)
        out[0] = '\0';
    if (!ev || !room)
        return;

    for (int i = 0; i < ev->sources_num; i++) {
        const event_source_t *src = &ev->sources[i];
        if (!src->name || !src->name[0])
            continue;
        const char *type = (src->type && src->type[0]) ? src->type : "tt:ReferenceToken";
        int n = snprintf(out + used, room - used, "%s<tt:SimpleItemDescription Name=\"%s\" Type=\"%s\"/>", used ? "" : "<tt:Source>", src->name, type);
        if (n < 0 || (size_t) n >= room - used)
            break;
        used += (size_t) n;
    }
    close_event_source(out, used);
}

// The ONVIF data item an event topic carries, with its type for
// GetEventProperties. Shared by PullMessages, Notify and GetEventProperties.
void event_data_item(const char *topic, const char **name, const char **type)
{
    *name = "State"; // also VideoSource/MotionAlarm
    *type = "xsd:boolean";
    if (!topic)
        return;
    if (strcmp(topic, "tns1:Device/Trigger/Relay") == 0) {
        *name = "LogicalState";
        *type = "tt:RelayLogicalState";
    } else if (strstr(topic, "CellMotionDetector/Motion")) {
        *name = "IsMotion";
    } else if (strstr(topic, "HardwareFailure/TemperatureCritical")) {
        // ONVIF Core 25.12 8.9.10
        *name = "Critical";
    } else if (strstr(topic, "HardwareFailure/")) {
        // ONVIF Core 25.12 8.9.10: FanFailure, PowerSupplyFailure, StorageFailure
        *name = "Failed";
    }
}

/**
 * Get the persistent device MAC from /etc/thingino.json.
 * This value is identical across all network interfaces.
 */
int get_persistent_mac(char *address, size_t len)
{
    JsonValue *config;
    JsonValue *mac;

    if (len)
        address[0] = '\0';
    if (access("/etc/thingino.json", R_OK) != 0)
        return -1;

    config = load_config("/etc/thingino.json");
    if (config == NULL)
        return -1;

    mac = get_nested_item(config, "eth.mac");
    if (mac && mac->type == JSON_STRING && mac->value.string && mac->value.string[0])
        snprintf(address, len, "%s", mac->value.string);
    free_json_value(config);

    return address[0] ? 0 : -1;
}

/**
 * Get the MAC address of an interface "name"
 * @param name The name of the interface
 * @param address String that will contain the address
 * @return 0 on success, negative on error
 */
int get_mac_address(char *address, char *name)
{
    struct ifreq ifr;
    struct ifconf ifc;
    char buf[MAX_LEN];
    int success = 0;

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock == -1) {
        return -1;
    }

    ifc.ifc_len = sizeof(buf);
    ifc.ifc_buf = buf;
    if (ioctl(sock, SIOCGIFCONF, &ifc) == -1) {
        close(sock);
        return -2;
    }

    struct ifreq *it = ifc.ifc_req;
    const struct ifreq *const end = it + (ifc.ifc_len / sizeof(struct ifreq));

    for (; it != end; ++it) {
        strcpy(ifr.ifr_name, it->ifr_name);
        if (strcmp(name, ifr.ifr_name) == 0) {
            if (ioctl(sock, SIOCGIFFLAGS, &ifr) == 0) {
                if (!(ifr.ifr_flags & IFF_LOOPBACK)) {
                    if (ioctl(sock, SIOCGIFHWADDR, &ifr) == 0) {
                        success = 1;
                        break;
                    }
                }
            }
        }
    }

    if (success) {
        sprintf(address,
                "%02x:%02x:%02x:%02x:%02x:%02x",
                (unsigned char) ifr.ifr_hwaddr.sa_data[0],
                (unsigned char) ifr.ifr_hwaddr.sa_data[1],
                (unsigned char) ifr.ifr_hwaddr.sa_data[2],
                (unsigned char) ifr.ifr_hwaddr.sa_data[3],
                (unsigned char) ifr.ifr_hwaddr.sa_data[4],
                (unsigned char) ifr.ifr_hwaddr.sa_data[5]);
    } else {
        // The interface is down or 'name' matches nothing: fall back to the
        // persistent device MAC in /etc/thingino.json (eth.mac, written by
        // S03mac from the silicon serial at first boot).
        if (get_persistent_mac(address, 18) == 0) {
            close(sock);
            log_debug("MAC address: <%s>", address);
            return 0;
        }
        log_error("Unable to get  mac address");
        close(sock);
        return -4;
    }

    log_debug("MAC address: <%s>", address);
    close(sock);

    return 0;
}

/**
 * Convert the netmask to a len
 * @param netmask The netmask to convert
 * @return the len of the netmask
 */
int netmask2prefixlen(char *netmask)
{
    int n;
    int i = 0;

    inet_pton(AF_INET, netmask, &n);

    while (n > 0) {
        n = n >> 1;
        i++;
    }

    log_debug("Prefix length: %d", i);

    return i;
}

/**
 * Get MTU for interface if_name
 * @param if_name The name of the interface
 * @return The value of the MTU
 */
int get_mtu(char *if_name)
{
    int ret = 0;
    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    struct ifreq ifr;
    strcpy(ifr.ifr_name, if_name);
    if (ioctl(sock, SIOCGIFMTU, &ifr) == 0) {
        ret = ifr.ifr_mtu;
    }
    return ret;
}

/**
 * Remove spaces from the left of the string
 * @param s The input string
 * @return A pointer to the resulting string
 */
char *ltrim(char *s)
{
    char *p = s;

    while (isspace(*p))
        p++;
    return p;
}

/**
 * Remove spaces from the right of the string
 * @param s The input string
 * @return A pointer to the resulting string
 */
char *rtrim(char *s)
{
    int iret = strlen(s);
    char *back = s + iret;

    while ((back > s) && isspace((unsigned char) back[-1])) {
        back--;
        *back = '\0';
    }
    return s;
}

/**
 * Remove spaces from the left and the right of the string
 * @param s The input string
 * @return A pointer to the resulting string
 */
char *trim(char *s)
{
    return ltrim(rtrim(s));
}

/**
 * Remove space, tab, CR and LF from the left of the string
 * @param s The input string
 * @return A pointer to the resulting string
 */
char *ltrim_mf(char *s)
{
    char *p = s;

    while ((*p == ' ') || (*p == '\t') || (*p == '\n') || (*p == '\r'))
        p++;
    return p;
}

/**
 * Remove space, tab, CR and LF from the right of the string
 * @param s The input string
 * @return A pointer to the resulting string
 */
char *rtrim_mf(char *s)
{
    int iret = strlen(s);
    char *back = s + iret;

    if (iret == 0)
        return s;
    back--;
    while (back >= s && ((*back == ' ') || (*back == '\t') || (*back == '\n') || (*back == '\r'))) {
        *back = '\0';
        back--;
    }
    return s;
}

/**
 * Remove space, tab, CR and LF from the left and the right of the string
 * @param s The input string
 * @return A pointer to the resulting string
 */
char *trim_mf(char *s)
{
    return ltrim_mf(rtrim_mf(s));
}

int html_escape(char *url, int max_len)
{
    int i, count = 0;
    char s_tmp[max_len];
    char *f, *t;

    memset(s_tmp, '\0', max_len);

    // Count chars to escape
    for (i = 0; i < strlen(url); i++) {
        switch (url[i]) {
        case '\"':
            count += 5;
            break;
        case '&':
            count += 4;
            break;
        case '\'':
            count += 4;
            break;
        case '<':
            count += 3;
            break;
        case '>':
            count += 3;
            break;
        }
    }

    if (strlen(url) + count + 1 > max_len) {
        return -1;
    }

    f = url;
    t = (char *) &s_tmp[0];
    while (*f != '\0') {
        switch (*f) {
        case '\"':
            if ((t - s_tmp) < (max_len - 6)) { // &quot; = 6 chars
                *t = '&';
                t++;
                *t = 'q';
                t++;
                *t = 'u';
                t++;
                *t = 'o';
                t++;
                *t = 't';
                t++;
                *t = ';';
            } else {
                *t = *f; // Fallback if no room for escape
            }
            break;
        case '&':
            if ((t - s_tmp) < (max_len - 5)) { // &amp; = 5 chars
                *t = '&';
                t++;
                *t = 'a';
                t++;
                *t = 'm';
                t++;
                *t = 'p';
                t++;
                *t = ';';
            } else {
                *t = *f;
            }
            break;
        case '\'':
            if ((t - s_tmp) < (max_len - 5)) { // &#39; = 5 chars
                *t = '&';
                t++;
                *t = '#';
                t++;
                *t = '3';
                t++;
                *t = '9';
                t++;
                *t = ';';
            } else {
                *t = *f;
            }
            break;
        case '<':
            if ((t - s_tmp) < (max_len - 4)) { // &lt; = 4 chars
                *t = '&';
                t++;
                *t = 'l';
                t++;
                *t = 't';
                t++;
                *t = ';';
            } else {
                *t = *f;
            }
            break;
        case '>':
            if ((t - s_tmp) < (max_len - 4)) { // &gt; = 4 chars
                *t = '&';
                t++;
                *t = 'g';
                t++;
                *t = 't';
                t++;
                *t = ';';
            } else {
                *t = *f;
            }
            break;
        default:
            *t = *f;
        }
        t++;
        f++;
    }
    *t = '\0'; // Ensure null termination

    strcpy(url, (char *) s_tmp);

    return 0;
}

/**
 * Hashes a given sequence of bytes using the SHA1 algorithm
 * @param output The hash
 * @param output_size The size of the buffer containing the hash (>= 20)
 * @param input The input sequence pointer
 * @param input_size The size of the input sequence
 * @return A malloc-allocated pointer to the resulting data. 20 bytes long.
 */
int hashSHA1(char *input, unsigned long input_size, char *output, int output_size)
{
    if (output_size < 20)
        return -1;

#ifdef HAVE_WOLFSSL
    wc_Sha sha;
    wc_InitSha(&sha);
    wc_ShaUpdate(&sha, input, input_size);
    wc_ShaFinal(&sha, output);
#else
#ifdef HAVE_MBEDTLS
    //Initial
    mbedtls_sha1_context ctx;

    //Initialize a state variable for the hash
    mbedtls_sha1_init(&ctx);
    mbedtls_sha1_starts(&ctx);
    //Process the text - remember you can call process() multiple times
    mbedtls_sha1_update(&ctx, (const unsigned char *) input, input_size);
    //Finish the hash calculation
    mbedtls_sha1_finish(&ctx, output);
    mbedtls_sha1_free(&ctx);
#else
    //Initial
    hash_state md;

    //Initialize a state variable for the hash
    sha1_init(&md);
    //Process the text - remember you can call process() multiple times
    sha1_process(&md, (const unsigned char *) input, input_size);
    //Finish the hash calculation
    sha1_done(&md, output);
#endif //HAVE_MBEDTLS
#endif //HAVE_WOLFSSL

    return 0;
}

int hashMD5(char *input, unsigned long input_size, char *output, int output_size)
{
    if (output_size < 16)
        return -1;

#ifdef HAVE_WOLFSSL
    wc_Md5 md5;
    wc_InitMd5(&md5);
    wc_Md5Update(&md5, (const byte *) input, input_size);
    wc_Md5Final(&md5, (byte *) output);
#else
#ifdef HAVE_MBEDTLS
    mbedtls_md5_context ctx;

    mbedtls_md5_init(&ctx);
    mbedtls_md5_starts(&ctx);
    mbedtls_md5_update(&ctx, (const unsigned char *) input, input_size);
    mbedtls_md5_finish(&ctx, (unsigned char *) output);
    mbedtls_md5_free(&ctx);
#else
    hash_state md;

    md5_init(&md);
    md5_process(&md, (const unsigned char *) input, input_size);
    md5_done(&md, (unsigned char *) output);
#endif //HAVE_MBEDTLS
#endif //HAVE_WOLFSSL

    return 0;
}

int hashSHA256(char *input, unsigned long input_size, char *output, int output_size)
{
    if (output_size < 32)
        return -1;

#ifdef HAVE_WOLFSSL
    wc_Sha256 sha;
    wc_InitSha256(&sha);
    wc_Sha256Update(&sha, (const byte *) input, input_size);
    wc_Sha256Final(&sha, (byte *) output);
#else
#ifdef HAVE_MBEDTLS
    mbedtls_sha256_context ctx;

    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, (const unsigned char *) input, input_size);
    mbedtls_sha256_finish(&ctx, (unsigned char *) output);
    mbedtls_sha256_free(&ctx);
#else
    hash_state md;

    sha256_init(&md);
    sha256_process(&md, (const unsigned char *) input, input_size);
    sha256_done(&md, (unsigned char *) output);
#endif //HAVE_MBEDTLS
#endif //HAVE_WOLFSSL

    return 0;
}

/**
 * Build an RFC 4122 version 5 UUID from a stable device identity string.
 */
int gen_uuid_v5(const char *name, char *uuid_out)
{
    static const unsigned char dns_ns[16] = {
        0x6b, 0xa7, 0xb8, 0x10, 0x9d, 0xad, 0x11, 0xd1,
        0x80, 0xb4, 0x00, 0xc0, 0x4f, 0xd4, 0x30, 0xc8
    };
    unsigned char input[256];
    unsigned char hash[20];
    size_t name_len;

    if (name == NULL || uuid_out == NULL)
        return -1;

    name_len = strlen(name);
    if (name_len > sizeof(input) - sizeof(dns_ns))
        name_len = sizeof(input) - sizeof(dns_ns);

    memcpy(input, dns_ns, sizeof(dns_ns));
    memcpy(input + sizeof(dns_ns), name, name_len);

    if (hashSHA1((char *) input, (unsigned long) (sizeof(dns_ns) + name_len), (char *) hash, sizeof(hash)) < 0)
        return -1;

    hash[6] = (unsigned char) ((hash[6] & 0x0F) | 0x50);
    hash[8] = (unsigned char) ((hash[8] & 0x3F) | 0x80);

    snprintf(uuid_out, UUID_LEN + 1,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             hash[0], hash[1], hash[2], hash[3], hash[4], hash[5],
             hash[6], hash[7], hash[8], hash[9], hash[10], hash[11],
             hash[12], hash[13], hash[14], hash[15]);

    return 0;
}

/**
 * Decode a base64 string
 * @param output The decoded sequence pointer
 * @param output_size The size of the buffer/decoded sequence, 0 on a decode error
 * @param input The input sequence pointer
 * @param input_size The size of the input sequence
 */
void b64_decode(unsigned char *input, unsigned int input_size, unsigned char *output, unsigned long *output_size)
{
#ifdef HAVE_WOLFSSL
    word32 olen = *output_size;
    if (Base64_Decode((const unsigned char *) input, input_size, output, &olen) != 0)
        olen = 0;
    *output_size = olen;
#else
#ifdef HAVE_MBEDTLS
    size_t olen;
    if (mbedtls_base64_decode(output, *output_size, &olen, input, input_size) != 0)
        olen = 0;
    *output_size = olen;
#else
    if (base64_decode(input, input_size, output, output_size) != CRYPT_OK)
        *output_size = 0;
#endif
#endif
}

/**
 * Encode a base64 string
 * @param output The encoded sequence pointer
 * @param output_size The size of the buffer/encoded sequence
 * @param input The input sequence pointer
 * @param input_size The size of the input sequence
 */
void b64_encode(unsigned char *input, unsigned int input_size, unsigned char *output, unsigned long *output_size)
{
#ifdef HAVE_WOLFSSL
    word32 olen;
    Base64_Encode_NoNl((const unsigned char *) input, input_size, output, &olen);
    *output_size = olen;
#else
#ifdef HAVE_MBEDTLS
    size_t olen;
    mbedtls_base64_encode(output, *output_size, &olen, input, input_size);
    *output_size = olen;
#else
    base64_encode(input, input_size, output, output_size);
#endif
#endif
}

/**
 * Convert an interval in ONVIF notation to a interval in seconds
 * @param interval String that represents the interval
 * @return Time interval in seconds
 */
int interval2sec(const char *interval)
{
    int d1 = -1, d2 = -1, d3 = -1, n, ret;
    char c1 = 'c', c2 = 'c', c3 = 'c';

    n = sscanf(interval, "PT%d%c%d%c%d%c", &d1, &c1, &d2, &c2, &d3, &c3);
    if (n % 2 == 1)
        return -1;
    if ((n < 2) || (n > 6))
        return -1;

    ret = -2;

    switch (c1) {
    case 's':
    case 'S':
        ret = d1;
        break;
    case 'm':
    case 'M':
        ret = d1 * 60;
        break;
    case 'h':
    case 'H':
        ret = d1 * 3600;
        break;
    default:
        return ret;
    }
    switch (c2) {
    case 's':
    case 'S':
        ret += d2;
        break;
    case 'm':
    case 'M':
        ret += d2 * 60;
        break;
    case 'h':
    case 'H':
        ret += d2 * 3600;
        break;
    default:
        return ret;
    }
    switch (c3) {
    case 's':
    case 'S':
        ret += d3;
        break;
    case 'm':
    case 'M':
        ret += d3 * 60;
        break;
    case 'h':
    case 'H':
        ret += d3 * 3600;
        break;
    default:
        return ret;
    }

    return ret;
}

/**
 * Convert a time_t to a datetime in ISO format
 * @param timestamp Time in time_t
 * @param iso_date Output time in ISO format
 * @return 0 on success, negative on error
 */
int to_iso_date(char *iso_date, int size, time_t timestamp)
{
    struct tm my_tm;
    gmtime_r(&timestamp, &my_tm);

    if (size < 21)
        return -1;

    sprintf(iso_date,
            "%04d-%02d-%02dT%02d:%02d:%02dZ",
            my_tm.tm_year + 1900,
            my_tm.tm_mon + 1,
            my_tm.tm_mday,
            my_tm.tm_hour,
            my_tm.tm_min,
            my_tm.tm_sec);

    return 0;
}

/**
 * Convert a datetime in ISO format to a time_t
 * @param iso_date Time in ISO format
 * @return Time in time_t
 */
time_t from_iso_date(const char *date)
{
    struct tm tt = {0};
    double seconds = 0;

    // Try date with seconds
    if (sscanf(date, "%04d-%02d-%02dT%02d:%02d:%lfZ", &tt.tm_year, &tt.tm_mon, &tt.tm_mday, &tt.tm_hour, &tt.tm_min, &seconds) != 6) {
        // Try date without seconds
        if (sscanf(date, "%04d-%02d-%02dT%02d:%02dZ", &tt.tm_year, &tt.tm_mon, &tt.tm_mday, &tt.tm_hour, &tt.tm_min) != 5) {
            return 0;
        }
    }

    tt.tm_sec = (int) seconds;
    tt.tm_mon -= 1;
    tt.tm_year -= 1900;
    tt.tm_isdst = -1;

    return timegm(&tt);
}

/**
 * Create a random UUID
 * @param g_uuid output to store the UUID
 * @return 0 on success, negative on error
 */
int gen_uuid(char *g_uuid)
{
    int i;
    char v[] = {'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    //3fb17ebc-bc38-4939-bc8b-74f2443281d4
    //8 dash 4 dash 4 dash 4 dash 12

    //gen random for all spaces because lazy
    for (i = 0; i < UUID_LEN; ++i) {
        g_uuid[i] = v[rand() % 16];
    }

    //put dashes in place
    g_uuid[8] = '-';
    g_uuid[13] = '-';
    g_uuid[18] = '-';
    g_uuid[23] = '-';

    //put 4 in place
    g_uuid[14] = '4';

    //needs end byte
    g_uuid[36] = '\0';

    return 0;
}

/**
 * Get the value of a parameter in the query string
 * @param par The name of the parameter
 * @param ret_size the size of the destination string
 * @param ret The output string
 * @return 0 on success, negative on error
 */
int get_from_query_string(char **ret, int *ret_size, char *par)
{
    // Validate inputs
    if (!ret || !ret_size || !par) {
        if (ret)
            *ret = NULL;
        if (ret_size)
            *ret_size = -1;
        return -1;
    }

    char *query_string = getenv("QUERY_STRING");
    if (query_string == NULL || query_string[0] == '\0') {
        *ret = NULL;
        *ret_size = -1;
        return -1;
    }

    char *query = strdup(query_string);
    if (query == NULL) {
        *ret = NULL;
        *ret_size = -1;
        return -1;
    }

    char *tokens = query;
    char *p = query;

    while ((p = strsep(&tokens, "&\n"))) {
        char *var = strtok(p, "=");
        char *val = NULL;

        if (var && (val = strtok(NULL, "="))) {
            if (strcasecmp(par, var) == 0) {
                int offset = (int) (val - query);
                *ret = query_string + offset; // pointer into original
                *ret_size = strlen(val);
                free(query);
                return 0;
            }
        }
    }

    free(query);
    *ret = NULL;
    *ret_size = -1;
    return -1;
}

/**
 * Convert a video codec from number to string
 * @param ver The version of media service
 * @param codec The number of the codec
 * @param buffer_len The size of the destination buffer
 * @param buffer The output buffer
 * @return 0 on success, negative on error
 */
int set_video_codec(char *buffer, int buffer_len, int codec, int ver)
{
    if (buffer_len < 16)
        return -1;

    if (codec == JPEG) {
        sprintf(buffer, "JPEG");
    } else if (codec == MPEG4) {
        sprintf(buffer, "MPEG4");
    } else if (codec == H264) {
        sprintf(buffer, "H264");
    } else if (codec == H265) {
        if (ver == 1) {
            sprintf(buffer, "H264");
        } else {
            sprintf(buffer, "H265");
        }
    } else {
        return -2;
    }

    return 0;
}

/**
 * Convert an audio codec from number to string
 * @param ver The version of media service
 * @param codec The number of the codec
 * @param buffer_len The size of the destination buffer
 * @param buffer The output buffer
 * @return 0 on success, negative on error
 */
int set_audio_codec(char *buffer, int buffer_len, int codec, int ver)
{
    if (buffer_len < 16)
        return -1;

    if (codec == G711) {
        if (ver == 1) {
            sprintf(buffer, "G711");
        } else {
            sprintf(buffer, "PCMU");
        }
    } else if (codec == G726) {
        sprintf(buffer, "G726");
    } else if (codec == AAC) {
        if (ver == 1) {
            sprintf(buffer, "AAC");
        } else {
            sprintf(buffer, "MPEG4-GENERIC");
        }
    } else {
        return -2;
    }

    return 0;
}

/**
 * Convert a TopicExpression string to a struct
 * @param input The string containing the expression
 * @return The pointer to a new allocated struct: remember to free it
 */
topic_expressions_t *parse_topic_expression(const char *input)
{
    char input_copy[MAX_LEN];
    char *str;
    int number = 0;
    int len;
    int error = 0;
    topic_expressions_t *out = (topic_expressions_t *) malloc(sizeof(topic_expressions_t));
    out->topics = NULL;

    if (strlen(input) > MAX_LEN - 1) {
        free(out);
        return NULL;
    }
    if (strlen(input) <= 3) {
        free(out);
        return NULL;
    }

    strcpy(input_copy, input);

    char *token = strtok(input_copy, "|");
    while (token != NULL) {
        number++;
        len = strlen(token);
        if (len <= 3) {
            error = 1;
            break;
        }

        topic_expression_t *temp = (topic_expression_t *) realloc(out->topics, number * sizeof(topic_expression_t));
        if (temp == NULL) {
            error = 1;
            break;
        }
        out->topics = temp;
        out->topics[number - 1].topic = malloc((len + 1) * sizeof(char));
        if (out->topics[number - 1].topic == NULL) {
            error = 1;
            break;
        }
        out->topics[number - 1].match_sub_tree = 0;
        str = out->topics[number - 1].topic;
        strcpy(str, token);

        if (str[len - 3] == '/' && str[len - 2] == '/' && str[len - 1] == '.') {
            str[len - 3] = '\0';
            out->topics[number - 1].match_sub_tree = 1;
        }

        token = strtok(NULL, "|");
    }

    if (error) {
        // Clean up any allocated memory before returning
        if (out->topics != NULL) {
            for (int j = 0; j < number - 1; j++) {
                if (out->topics[j].topic != NULL) {
                    free(out->topics[j].topic);
                }
            }
            free(out->topics);
        }
        free(out);
        return NULL;
    }
    out->number = number;

    return out;
}

/**
 * Free the struct topic_expressions_t
 * @param p The pointer to the struct
 */
void free_topic_expression(topic_expressions_t *p)
{
    int i;

    if (p == NULL) {
        return;
    }

    if (p->topics != NULL) {
        for (i = p->number - 1; i >= 0; i--) {
            if (p->topics[i].topic != NULL) {
                free(p->topics[i].topic);
            }
        }
        free(p->topics);
    }

    free(p);
}

/**
 * Check if a TopicExpression contains a topic
 * @param topic The topic to find
 * @param topic_expression The TopicExpression string
 * @return 1 on success or if topic_expression is empty, 1 if not found
 */
int is_topic_in_expression(const char *topic_expression, char *topic)
{
    int i;
    topic_expressions_t *te;

    if ((topic_expression == NULL) || (topic_expression[0] == '\0')) {
        return 1;
    }

    if (topic == NULL) {
        return 0;
    }

    te = parse_topic_expression(topic_expression);

    if (te == NULL)
        return 0;

    for (i = 0; i < te->number; i++) {
        if (te->topics[i].topic == NULL) {
            continue;
        }
        if (te->topics[i].match_sub_tree) {
            if (strncmp(te->topics[i].topic, topic, strlen(te->topics[i].topic)) == 0) {
                free_topic_expression(te);
                return 1;
            }
        } else {
            if (strcmp(te->topics[i].topic, topic) == 0) {
                free_topic_expression(te);
                return 1;
            }
        }
    }
    free_topic_expression(te); // Fix memory leak
    return 0;
}

/**
 * Construct URI with embedded authentication credentials if provided
 * @param output_buffer Buffer to store the constructed URI
 * @param buffer_size Size of the output buffer
 * @param uri_template URI template with %s placeholder for address
 * @param address IP address to substitute in the template
 * @param username Username for authentication (can be NULL or empty)
 * @param password Password for authentication (can be NULL or empty)
 * @return 0 on success, -1 on error
 */
int construct_uri_with_token(char *output_buffer, size_t buffer_size, const char *uri_template, const char *address)
{
    if (output_buffer == NULL || uri_template == NULL || address == NULL || buffer_size == 0) {
        return -1;
    }

    // Build base URL from template
    char base_url[MAX_LEN];
    if (snprintf(base_url, sizeof(base_url), uri_template, address) >= (int) sizeof(base_url)) {
        strncpy(base_url, uri_template, sizeof(base_url) - 1);
        base_url[sizeof(base_url) - 1] = '\0';
    }

    // Append API key as ?token= query parameter for HTTP snapshot URLs
    const char *api_key_file = "/etc/thingino-api.key";
    char api_key[256] = {0};
    FILE *f = fopen(api_key_file, "r");
    if (f) {
        if (fgets(api_key, sizeof(api_key), f)) {
            char *end = api_key + strlen(api_key) - 1;
            while (end >= api_key && (*end == '\n' || *end == '\r' || *end == ' '))
                *end-- = '\0';
        }
        fclose(f);
    }

    if (api_key[0] != '\0') {
        snprintf(output_buffer, buffer_size, "%s?token=%s", base_url, api_key);
    } else {
        strncpy(output_buffer, base_url, buffer_size - 1);
        output_buffer[buffer_size - 1] = '\0';
    }
    return 0;
}

int construct_uri(char *output_buffer, size_t buffer_size, const char *uri_template, const char *address)
{
    if (output_buffer == NULL || uri_template == NULL || address == NULL || buffer_size == 0) {
        return -1;
    }

    if (snprintf(output_buffer, buffer_size, uri_template, address) >= (int) buffer_size) {
        strncpy(output_buffer, uri_template, buffer_size - 1);
        output_buffer[buffer_size - 1] = '\0';
    }

    return 0;
}

int construct_uri_with_credentials(
    char *output_buffer, size_t buffer_size, const char *uri_template, const char *address, const char *username, const char *password)
{
    return construct_uri_with_token(output_buffer, buffer_size, uri_template, address);
}

/**
 * The id of a new subscription: the one after the last id handed out,
 * from 1 to 65535 and round again, skipping an id still in use. An id
 * is not handed out again at once when its subscription ends, so a late
 * request to the address of an ended subscription (sub=<id>) does not
 * reach the next one. The caller holds the semaphore.
 * @param shm The shared memory
 * @return The id
 */
int next_subscription_id(shm_t *shm)
{
    int id = shm->last_id;
    int in_use, i;

    do {
        id = ((id < 1) || (id >= 65535)) ? 1 : id + 1;
        in_use = 0;
        for (i = 0; i < MAX_SUBSCRIPTIONS; i++) {
            if ((shm->subscriptions[i].used != SUB_UNUSED) && (shm->subscriptions[i].id == id)) {
                in_use = 1;
                break;
            }
        }
    } while (in_use);
    shm->last_id = id;

    return id;
}
