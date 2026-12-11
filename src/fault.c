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

#include "http_digest.h"
#include "log.h"
#include "onvif_simple_server.h"
#include "utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern service_context_t service_ctx;

int send_empty_response(char *ns, char *method)
{
    int ret;
    char *response = (char *) malloc(strlen(ns) + strlen(method) + 10);
    sprintf(response, "%s:%sResponse", ns, method);

    long size = cat(NULL, "generic_files/Empty.xml", 2, "%METHOD%", response);
    output_http_headers(size);
    ret = cat("stdout", "generic_files/Empty.xml", 2, "%METHOD%", response);

    free(response);
    return ret;
}

// External declaration of the global flag
extern int g_last_response_was_soap_fault;

int send_fault(char *service, char *rec_send, char *subcode, char *subcode_ex, char *reason, char *detail)
{
    char msg_uuid[UUID_LEN + 1];
    char address[16];
    char netmask[16];

    get_ip_address(address, netmask, service_ctx.ifs);
    char device_address[MAX_LEN];
    char service_address[MAX_LEN];
    char port[8];
    char *cap;

    port[0] = '\0';
    if (service_ctx.port != 80)
        sprintf(port, ":%d", service_ctx.port);
    sprintf(device_address, "http://%s%s/onvif", address, port);
    sprintf(service_address, "http://%s%s/onvif/%s", address, port, service);

    gen_uuid(msg_uuid);

    long size = cat(NULL,
                    "generic_files/Fault.xml",
                    16,
                    "%UUID%",
                    msg_uuid,
                    "%ADDRESS%",
                    device_address,
                    "%SERVICE%",
                    service_address,
                    "%REC_SEND%",
                    rec_send,
                    "%SUBCODE%",
                    subcode,
                    "%SUBCODE_EX%",
                    subcode_ex,
                    "%REASON%",
                    reason,
                    "%DETAIL%",
                    detail);

    // Set flag to indicate this is a SOAP fault response
    g_last_response_was_soap_fault = 1;

    output_http_headers(size);

    return cat("stdout",
               "generic_files/Fault.xml",
               16,
               "%UUID%",
               msg_uuid,
               "%ADDRESS%",
               device_address,
               "%SERVICE%",
               service_address,
               "%REC_SEND%",
               rec_send,
               "%SUBCODE%",
               subcode,
               "%SUBCODE_EX%",
               subcode_ex,
               "%REASON%",
               reason,
               "%DETAIL%",
               detail);
}

int send_pull_messages_fault(char *timeout, char *message_limit)
{
    long size = cat(NULL, "generic_files/PullMessagesFaultResponse.xml", 4, "%MAX_TIMEOUT%", timeout, "%MAX_MESSAGE_LIMIT%", message_limit);

    // Set flag to indicate this is a SOAP fault response
    g_last_response_was_soap_fault = 1;

    output_http_headers(size);

    return cat("stdout", "generic_files/PullMessagesFaultResponse.xml", 4, "%MAX_TIMEOUT%", timeout, "%MAX_MESSAGE_LIMIT%", message_limit);
}

int send_action_failed_fault(char *service, int code)
{
    char error_string[1024];
    sprintf(error_string, "The requested SOAP action failed: error %d", code);
    send_fault(service, "Receiver", "ter:Action", "ter:ActionFailed", "Action failed", error_string);
}

/**
 * An operation the service does not implement: env:Receiver/
 * ter:ActionNotSupported (Core 5.8.2.2), in the form of
 * roleoroleo/onvif_simple_server's function of the same name.
 */
int send_action_not_supported_fault(char *service)
{
    return send_fault(service,
                      "Receiver",
                      "ter:ActionNotSupported",
                      "ter:NotSupported",
                      "Optional Action Not Implemented",
                      "The requested action is not implemented by the device.");
}

/**
 * The Digest challenge of every 401 (RFC 7616 3.3): MD5, the algorithm
 * RFC 2617 clients know, with qop=auth; http_digest_check() also takes a
 * SHA-256 answer. stale=true tells a client its password was right and
 * only the nonce had expired.
 */
static void print_digest_challenge(int stale)
{
    char nonce[64];

    if ((service_ctx.username == NULL) || (http_digest_nonce(nonce, sizeof(nonce)) < 0))
        return;
    fprintf(stdout,
            "WWW-Authenticate: Digest realm=\"%s\", qop=\"auth\", algorithm=MD5, nonce=\"%s\"%s\r\n",
            HTTP_DIGEST_REALM,
            nonce,
            stale ? ", stale=true" : "");
}

/**
 * HTTP 401 with the ter:NotAuthorized fault (Core 5.11.2.1) and a Digest
 * challenge, so an HTTP digest client can answer it (Core 5.9.1).
 */
int send_authentication_error_stale(int stale)
{
    long size = cat(NULL, "generic_files/AuthenticationError.xml", 0);

    fprintf(stdout, "Status: 401 Unauthorized\r\n");
    print_digest_challenge(stale);
    output_http_headers(size);

    return cat("stdout", "generic_files/AuthenticationError.xml", 0);
}

int send_authentication_error()
{
    return send_authentication_error_stale(0);
}

/**
 * The answer to an empty POST, which some clients send to start HTTP
 * Digest negotiation: the same 401 and challenge.
 */
int send_authentication_challenge()
{
    return send_authentication_error_stale(0);
}
