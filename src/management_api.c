#include "management_api.h"

#include "connection.h"
#include "dashboard.h"
#include "network.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

enum
{
    FORGE_MANAGEMENT_IO_TIMEOUT_MS = 5000
};

typedef struct
{
    char *buffer;
    size_t capacity;
    size_t length;
    bool failed;
} ForgeManagementWriter;

typedef struct
{
    int code;
    const char *text;
} ForgeHttpStatus;

typedef struct
{
    const char *content_type;
    const char *body;
} ForgeHttpResponseContent;

static void forge_management_writer_append(ForgeManagementWriter *writer,
                                           const char *format, ...)
{
    va_list arguments;
    int written;

    if (writer == NULL || writer->failed)
    {
        return;
    }

    va_start(arguments, format);
    /* NOLINTNEXTLINE(clang-analyzer-valist.Uninitialized) */
    written = vsnprintf(writer->buffer + writer->length,
                        writer->capacity - writer->length, format, arguments);
    va_end(arguments);

    if (written < 0 || (size_t)written >= writer->capacity - writer->length)
    {
        writer->failed = true;
        return;
    }

    writer->length += (size_t)written;
}

static void
forge_management_writer_append_json_string(ForgeManagementWriter *writer,
                                           const char *value)
{
    if (writer == NULL || value == NULL)
    {
        return;
    }

    forge_management_writer_append(writer, "\"");

    for (size_t index = 0; value[index] != '\0'; index++)
    {
        unsigned char character = (unsigned char)value[index];

        if (character == '\"' || character == '\\')
        {
            forge_management_writer_append(writer, "\\%c", character);
        }
        else if (character == '\n')
        {
            forge_management_writer_append(writer, "\\n");
        }
        else if (character == '\r')
        {
            forge_management_writer_append(writer, "\\r");
        }
        else if (character == '\t')
        {
            forge_management_writer_append(writer, "\\t");
        }
        else if (character < 0x20U)
        {
            forge_management_writer_append(writer, "\\u%04x", character);
        }
        else
        {
            forge_management_writer_append(writer, "%c", character);
        }
    }

    forge_management_writer_append(writer, "\"");
}

static const char *
forge_management_connection_state_name(ForgeConnectionState state)
{
    switch (state)
    {
    case FORGE_CONNECTION_ACCEPTED:
        return "accepted";
    case FORGE_CONNECTION_ACTIVE:
        return "active";
    case FORGE_CONNECTION_CLOSING:
        return "closing";
    case FORGE_CONNECTION_CLOSED:
        return "closed";
    }

    return "unknown";
}

static void
forge_management_build_status(ForgeManagementWriter *writer,
                              const ForgeMetrics *metrics,
                              const ForgeConnectionManager *connections)
{
    size_t connection_count = connections == NULL ? 0U : connections->count;
    uint64_t total_connections =
        metrics == NULL ? 0U : metrics->total_connections;

    forge_management_writer_append(
        writer,
        "{\"status\":\"running\",\"service\":\"forge\",\"uptime_seconds\":"
        "%" PRIu64 ",\"uptime_ms\":%" PRIu64 ",\"active_connections\":%zu"
        ",\"total_connections\":%" PRIu64 "}",
        forge_metrics_get_uptime_ms(metrics) / 1000U,
        forge_metrics_get_uptime_ms(metrics), connection_count,
        total_connections);
}

static void forge_management_build_metrics(ForgeManagementWriter *writer,
                                           const ForgeMetrics *metrics)
{
    ForgeMetrics empty_metrics = {0};
    const ForgeMetrics *reported_metrics = metrics;

    if (reported_metrics == NULL)
    {
        reported_metrics = &empty_metrics;
    }

    forge_management_writer_append(
        writer,
        "{\"uptime_seconds\":%" PRIu64 ",\"uptime_ms\":%" PRIu64
        ",\"total_connections\":%" PRIu64 ",\"active_connections\":%" PRIu64
        ",\"messages_received\":%" PRIu64 ",\"messages_sent\":%" PRIu64
        ",\"bytes_received\":%" PRIu64 ",\"bytes_sent\":%" PRIu64
        ",\"rejected_connections\":%" PRIu64 ",\"protocol_errors\":%" PRIu64
        "}",
        forge_metrics_get_uptime_ms(reported_metrics) / 1000U,
        forge_metrics_get_uptime_ms(reported_metrics),
        reported_metrics->total_connections,
        reported_metrics->active_connections,
        reported_metrics->messages_received, reported_metrics->messages_sent,
        reported_metrics->bytes_received, reported_metrics->bytes_sent,
        reported_metrics->rejected_connections,
        reported_metrics->protocol_errors);
}

static void
forge_management_build_connections(ForgeManagementWriter *writer,
                                   const ForgeConnectionManager *connections)
{
    uint64_t now_ms = forge_connection_get_time_ms();
    size_t connection_count = connections == NULL ? 0U : connections->count;
    forge_management_writer_append(writer, "{\"count\":%zu,\"connections\":[",
                                   connection_count);

    if (connections != NULL)
    {
        bool is_first = true;

        for (size_t index = 0; index < FORGE_MAX_CONNECTIONS; index++)
        {
            const ForgeConnection *connection = connections->connections[index];
            uint64_t idle_ms;
            size_t pending_output;

            if (connection == NULL)
            {
                continue;
            }

            if (!is_first)
            {
                forge_management_writer_append(writer, ",");
            }

            is_first = false;
            idle_ms = now_ms < connection->last_activity_ms
                          ? 0U
                          : now_ms - connection->last_activity_ms;
            pending_output =
                connection->output_size - connection->output_offset;

            forge_management_writer_append(
                writer,
                "{\"fd\":%d,\"state\":\"%s\",\"input_bytes\":%zu,"
                "\"pending_output_bytes\":%zu,\"idle_ms\":%" PRIu64 "}",
                connection->fd,
                forge_management_connection_state_name(connection->state),
                connection->input_size, pending_output, idle_ms);
        }
    }

    forge_management_writer_append(writer, "]}");
}

static const ForgeConnection *
forge_management_find_connection(const ForgeConnectionManager *connections,
                                 int file_descriptor)
{
    if (connections == NULL)
    {
        return NULL;
    }

    for (size_t index = 0; index < FORGE_MAX_CONNECTIONS; index++)
    {
        const ForgeConnection *connection = connections->connections[index];
        if (connection != NULL && connection->fd == file_descriptor)
        {
            return connection;
        }
    }
    return NULL;
}

static int
forge_management_build_connection(ForgeManagementWriter *writer,
                                  const ForgeConnectionManager *connections,
                                  int file_descriptor)
{
    const ForgeConnection *connection =
        forge_management_find_connection(connections, file_descriptor);
    if (connection == NULL)
    {
        return -1;
    }

    uint64_t now_ms = forge_connection_get_time_ms();
    uint64_t idle_ms = now_ms < connection->last_activity_ms
                           ? 0U
                           : now_ms - connection->last_activity_ms;
    size_t pending_output = connection->output_size - connection->output_offset;
    forge_management_writer_append(
        writer,
        "{\"fd\":%d,\"state\":\"%s\",\"input_bytes\":%zu,"
        "\"pending_output_bytes\":%zu,\"idle_ms\":%" PRIu64 "}",
        connection->fd,
        forge_management_connection_state_name(connection->state),
        connection->input_size, pending_output, idle_ms);
    return writer->failed ? -1 : 0;
}

static int forge_management_parse_connection_fd(const char *path,
                                                int *file_descriptor,
                                                const char *suffix)
{
    static const char prefix[] = "/api/connections/";
    const char *value;
    char *end;
    long parsed;

    if (path == NULL || file_descriptor == NULL ||
        strncmp(path, prefix, sizeof(prefix) - 1U) != 0)
    {
        return 0;
    }

    value = path + sizeof(prefix) - 1U;
    if (*value < '0' || *value > '9')
    {
        return -1;
    }

    errno = 0;
    parsed = strtol(value, &end, 10);
    if (errno != 0 || strcmp(end, suffix) != 0 || parsed < 0 ||
        parsed > INT_MAX)
    {
        return -1;
    }

    *file_descriptor = (int)parsed;
    return 1;
}

static void forge_management_build_logs(ForgeManagementWriter *writer,
                                        const ForgeLogBook *logs)
{
    size_t count = logs == NULL ? 0U : logs->count;

    forge_management_writer_append(writer, "{\"count\":%zu,\"logs\":[", count);

    for (size_t index = 0; index < count; index++)
    {
        const ForgeLogEntry *entry = forge_log_get(logs, index);

        if (entry == NULL)
        {
            continue;
        }

        if (index > 0U)
        {
            forge_management_writer_append(writer, ",");
        }

        forge_management_writer_append(
            writer,
            "{\"uptime_ms\":%" PRIu64 ",\"level\":\"%s\",\"component\":",
            entry->uptime_ms, forge_log_level_name(entry->level));
        forge_management_writer_append_json_string(writer, entry->component);
        forge_management_writer_append(writer, ",\"message\":");
        forge_management_writer_append_json_string(writer, entry->message);
        forge_management_writer_append(writer, "}");
    }

    forge_management_writer_append(writer, "]}");
}

static int
forge_management_write_http_response(char *response, size_t response_size,
                                     ForgeHttpStatus status,
                                     ForgeHttpResponseContent content)
{
    int header_size;
    size_t body_size = strlen(content.body);

    header_size =
        snprintf(response, response_size,
                 "HTTP/1.1 %d %s\r\n"
                 "Content-Type: %s\r\n"
                 "Content-Length: %zu\r\n"
                 "Connection: close\r\n"
                 "Cache-Control: no-store\r\n"
                 "X-Content-Type-Options: nosniff\r\n"
                 "X-Frame-Options: DENY\r\n"
                 "\r\n",
                 status.code, status.text, content.content_type, body_size);

    if (header_size < 0 || (size_t)header_size >= response_size ||
        body_size >= response_size - (size_t)header_size)
    {
        return -1;
    }

    memcpy(response + (size_t)header_size, content.body, body_size + 1U);

    return header_size + (int)body_size;
}

int forge_management_api_build_response(
    char *response, size_t response_size, const char *method, const char *path,
    const ForgeMetrics *metrics, const ForgeConnectionManager *connections,
    const ForgeLogBook *logs)
{
    char body[FORGE_MANAGEMENT_RESPONSE_SIZE];
    ForgeManagementWriter writer = {
        .buffer = body, .capacity = sizeof(body), .length = 0, .failed = false};
    int status_code = 200;
    const char *status_text = "OK";
    int connection_fd = -1;

    if (response == NULL || response_size == 0U || method == NULL ||
        path == NULL)
    {
        return -1;
    }

    if (strcmp(method, "GET") == 0 && strcmp(path, "/api/status") == 0)
    {
        forge_management_build_status(&writer, metrics, connections);
    }
    else if (strcmp(method, "GET") == 0 &&
             strcmp(path, "/api/connections") == 0)
    {
        forge_management_build_connections(&writer, connections);
    }
    else if (strcmp(method, "GET") == 0 && forge_management_parse_connection_fd(
                                               path, &connection_fd, "") == 1)
    {
        if (forge_management_build_connection(&writer, connections,
                                              connection_fd) == -1)
        {
            status_code = 404;
            status_text = "Not Found";
            forge_management_writer_append(
                &writer, "{\"error\":\"connection not found\"}");
        }
    }
    else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/metrics") == 0)
    {
        forge_management_build_metrics(&writer, metrics);
    }
    else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/logs") == 0)
    {
        forge_management_build_logs(&writer, logs);
    }
    else if (strcmp(method, "POST") == 0 &&
             strcmp(path, "/api/control/stop") == 0)
    {
        forge_management_writer_append(&writer, "{\"status\":\"stopping\"}");
    }
    else if (strcmp(method, "GET") != 0)
    {
        status_code = 405;
        status_text = "Method Not Allowed";
        forge_management_writer_append(&writer,
                                       "{\"error\":\"method not allowed\"}");
    }
    else
    {
        status_code = 404;
        status_text = "Not Found";
        forge_management_writer_append(&writer, "{\"error\":\"not found\"}");
    }

    if (writer.failed)
    {
        return -1;
    }

    body[writer.length] = '\0';

    return forge_management_write_http_response(
        response, response_size,
        (ForgeHttpStatus){.code = status_code, .text = status_text},
        (ForgeHttpResponseContent){.content_type = "application/json",
                                   .body = body});
}

static int forge_management_api_build_dashboard_response(char *response,
                                                         size_t response_size)
{
    return forge_management_write_http_response(
        response, response_size, (ForgeHttpStatus){.code = 200, .text = "OK"},
        (ForgeHttpResponseContent){.content_type = "text/html; charset=utf-8",
                                   .body = forge_dashboard_html()});
}

static ForgeManagementClient *
forge_management_api_find_client(ForgeManagementApi *api, int file_descriptor)
{
    if (api == NULL)
    {
        return NULL;
    }

    for (size_t index = 0; index < FORGE_MANAGEMENT_MAX_CLIENTS; index++)
    {
        if (api->clients[index].fd == file_descriptor)
        {
            return &api->clients[index];
        }
    }

    return NULL;
}

static void forge_management_api_remove_client(ForgeEventLoop *event_loop,
                                               ForgeManagementClient *client)
{
    if (client == NULL || client->fd < 0)
    {
        return;
    }

    forge_event_loop_remove(event_loop, client->fd);
    close(client->fd);
    client->fd = -1;
    client->request_size = 0;
    client->response_size = 0;
    client->response_offset = 0;
    client->shutdown_after_response = 0;
    client->is_event_stream = 0;
    client->command = FORGE_MANAGEMENT_COMMAND_NONE;
    client->command_fd = -1;
    client->deadline_ms = 0;
}

static int forge_management_api_build_event(char *response,
                                            size_t response_size,
                                            const ForgeMetrics *metrics,
                                            const char *event_name,
                                            int include_headers)
{
    const ForgeMetrics empty_metrics = {0};
    const ForgeMetrics *reported = metrics == NULL ? &empty_metrics : metrics;
    int written;

    written = snprintf(
        response, response_size,
        include_headers != 0
            ? "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
              "Cache-Control: no-cache\r\nConnection: keep-alive\r\n\r\n"
              "event: %s\r\ndata: {\"uptime_seconds\":%" PRIu64
              ",\"active_connections\":%" PRIu64
              ",\"total_connections\":%" PRIu64 "}\r\n\r\n"
            : "event: %s\r\ndata: {\"uptime_seconds\":%" PRIu64
              ",\"active_connections\":%" PRIu64
              ",\"total_connections\":%" PRIu64 "}\r\n\r\n",
        event_name, forge_metrics_get_uptime_ms(reported) / 1000U,
        reported->active_connections, reported->total_connections);
    return written < 0 || (size_t)written >= response_size ? -1 : written;
}

typedef struct
{
    char *method;
    char *path;
    const char *host;
    const char *origin;
    const char *authorization;
    bool has_content_length;
    bool http11;
} ForgeHttpRequest;

static bool forge_http_is_token_char(unsigned char character)
{
    return (character >= 'a' && character <= 'z') ||
           (character >= 'A' && character <= 'Z') ||
           (character >= '0' && character <= '9') ||
           (character != 0U && strchr("!#$%&'*+-.^_`|~", character) != NULL);
}

static bool forge_http_parse_request_line(char *line, ForgeHttpRequest *request)
{
    char *path = strchr(line, ' ');
    if (path == NULL || path == line)
    {
        return false;
    }

    *path++ = '\0';
    char *version = strchr(path, ' ');
    if (version == NULL || path[0] != '/')
    {
        return false;
    }

    *version++ = '\0';
    request->http11 = strcmp(version, "HTTP/1.1") == 0;
    if (!request->http11 && strcmp(version, "HTTP/1.0") != 0)
    {
        return false;
    }

    for (const char *cursor = line; *cursor != '\0'; cursor++)
    {
        if (!forge_http_is_token_char((unsigned char)*cursor))
        {
            return false;
        }
    }

    for (const char *cursor = path; *cursor != '\0'; cursor++)
    {
        if ((unsigned char)*cursor < 0x21U || (unsigned char)*cursor > 0x7eU ||
            *cursor == '#')
        {
            return false;
        }
    }

    char *query = strchr(path, '?');
    if (query != NULL)
    {
        *query = '\0';
    }

    request->method = line;
    request->path = path;
    return true;
}

static bool forge_http_set_header(const char **header, const char *value)
{
    if (*header != NULL || *value == '\0')
    {
        return false;
    }

    *header = value;
    return true;
}

static bool forge_http_parse_header(char *line, ForgeHttpRequest *request)
{
    char *value = line;
    while (forge_http_is_token_char((unsigned char)*value))
    {
        value++;
    }

    if (value == line || *value != ':')
    {
        return false;
    }
    *value++ = '\0';
    value += strspn(value, " \t");

    char *end = value;
    for (char *cursor = value; *cursor != '\0'; cursor++)
    {
        unsigned char character = (unsigned char)*cursor;
        if (character != '\t' && (character < 0x20U || character == 0x7fU))
        {
            return false;
        }
        if (character != ' ' && character != '\t')
        {
            end = cursor + 1;
        }
    }
    *end = '\0';

    if (strcasecmp(line, "Host") == 0)
    {
        return forge_http_set_header(&request->host, value);
    }
    if (strcasecmp(line, "Origin") == 0)
    {
        return forge_http_set_header(&request->origin, value);
    }
    if (strcasecmp(line, "Authorization") == 0)
    {
        return forge_http_set_header(&request->authorization, value);
    }
    if (strcasecmp(line, "Transfer-Encoding") == 0 ||
        strcasecmp(line, "Expect") == 0)
    {
        return false;
    }
    if (strcasecmp(line, "Content-Length") == 0)
    {
        bool empty_body = *value != '\0' && value[strspn(value, "0")] == '\0';
        if (request->has_content_length || !empty_body)
        {
            return false;
        }
        request->has_content_length = true;
    }
    return true;
}

static bool forge_http_parse_request(ForgeManagementClient *client,
                                     ForgeHttpRequest *request)
{
    char *line = client->request;
    char *end = strstr(line, "\r\n");
    if (end == NULL)
    {
        return false;
    }
    *end = '\0';
    if (!forge_http_parse_request_line(line, request))
    {
        return false;
    }

    for (line = end + 2; strncmp(line, "\r\n", 2U) != 0; line = end + 2)
    {
        end = strstr(line, "\r\n");
        if (end == NULL)
        {
            return false;
        }
        *end = '\0';
        if (!forge_http_parse_header(line, request))
        {
            return false;
        }
    }

    return (size_t)(line + 2 - client->request) == client->request_size &&
           (!request->http11 || request->host != NULL);
}

static bool forge_http_is_local_host(const char *host, uint16_t port)
{
    char address[sizeof("127.0.0.1:65535")];
    char localhost[sizeof("localhost:65535")];

    if (host == NULL)
    {
        return true;
    }
    if (port == 80U &&
        (strcmp(host, "127.0.0.1") == 0 || strcasecmp(host, "localhost") == 0))
    {
        return true;
    }

    (void)snprintf(address, sizeof(address), "127.0.0.1:%u",
                   (unsigned int)port);
    (void)snprintf(localhost, sizeof(localhost), "localhost:%u",
                   (unsigned int)port);
    return strcmp(host, address) == 0 || strcasecmp(host, localhost) == 0;
}

static bool forge_http_is_local_origin(const ForgeHttpRequest *request)
{
    static const char scheme[] = "http://";
    return request->origin == NULL ||
           (request->host != NULL &&
            strncmp(request->origin, scheme, sizeof(scheme) - 1U) == 0 &&
            strcasecmp(request->origin + sizeof(scheme) - 1U, request->host) ==
                0);
}

static bool forge_management_api_is_authorized(const ForgeManagementApi *api,
                                               const char *authorization)
{
    static const char scheme[] = "Bearer ";
    size_t token_size = strlen(api->auth_token);

    if (token_size == 0U)
    {
        return true;
    }
    if (authorization == NULL ||
        strncasecmp(authorization, scheme, sizeof(scheme) - 1U) != 0)
    {
        return false;
    }

    const char *token = authorization + sizeof(scheme) - 1U;
    if (strlen(token) != token_size)
    {
        return false;
    }

    unsigned char differences = 0U;
    for (size_t index = 0; index < token_size; index++)
    {
        differences |=
            (unsigned char)token[index] ^ (unsigned char)api->auth_token[index];
    }
    return differences == 0U;
}

static int forge_management_json_response(ForgeManagementClient *client,
                                          ForgeHttpStatus status,
                                          const char *body)
{
    return forge_management_write_http_response(
        client->response, sizeof(client->response), status,
        (ForgeHttpResponseContent){.content_type = "application/json",
                                   .body = body});
}

static int
forge_management_api_prepare_command(ForgeManagementClient *client,
                                     const char *path,
                                     const ForgeConnectionManager *connections)
{
    const ForgeHttpStatus ok = {.code = 200, .text = "OK"};
    int disconnect_fd;

    if (strcmp(path, "/api/control/stop") == 0)
    {
        client->shutdown_after_response = 1;
        return forge_management_json_response(client, ok,
                                              "{\"status\":\"stopping\"}");
    }
    if (strcmp(path, "/api/control/pause") == 0)
    {
        client->command = FORGE_MANAGEMENT_COMMAND_PAUSE_ACCEPTING;
        return forge_management_json_response(client, ok,
                                              "{\"status\":\"paused\"}");
    }
    if (strcmp(path, "/api/control/resume") == 0)
    {
        client->command = FORGE_MANAGEMENT_COMMAND_RESUME_ACCEPTING;
        return forge_management_json_response(client, ok,
                                              "{\"status\":\"accepting\"}");
    }
    if (forge_management_parse_connection_fd(path, &disconnect_fd,
                                             "/disconnect") != 1)
    {
        return forge_management_json_response(
            client,
            (ForgeHttpStatus){.code = 405, .text = "Method Not Allowed"},
            "{\"error\":\"method not allowed\"}");
    }

    const ForgeConnection *connection =
        forge_management_find_connection(connections, disconnect_fd);
    if (connection == NULL)
    {
        return forge_management_json_response(
            client, (ForgeHttpStatus){.code = 404, .text = "Not Found"},
            "{\"error\":\"connection not found\"}");
    }

    client->command = FORGE_MANAGEMENT_COMMAND_DISCONNECT;
    client->command_fd = disconnect_fd;
    client->command_connection_id = connection->id;
    return forge_management_json_response(client, ok,
                                          "{\"status\":\"disconnecting\"}");
}

static int forge_management_api_start_stream(const ForgeManagementApi *api,
                                             ForgeManagementClient *client,
                                             const ForgeMetrics *metrics)
{
    size_t streams = 0;
    for (size_t index = 0; index < FORGE_MANAGEMENT_MAX_CLIENTS; index++)
    {
        if (api->clients[index].is_event_stream != 0)
        {
            streams++;
        }
    }

    /* Keep a slot available for HTTP requests while streams are open. */
    if (streams >= FORGE_MANAGEMENT_MAX_CLIENTS - 1U)
    {
        return forge_management_json_response(
            client,
            (ForgeHttpStatus){.code = 503, .text = "Service Unavailable"},
            "{\"error\":\"event stream limit reached\"}");
    }

    client->is_event_stream = 1;
    return forge_management_api_build_event(
        client->response, sizeof(client->response), metrics, "metrics", 1);
}

static int forge_management_api_prepare_response(
    const ForgeManagementApi *api, ForgeManagementClient *client,
    const ForgeMetrics *metrics, const ForgeConnectionManager *connections,
    const ForgeLogBook *logs)
{
    ForgeHttpRequest request = {0};

    if (!forge_http_parse_request(client, &request))
    {
        return forge_management_json_response(
            client, (ForgeHttpStatus){.code = 400, .text = "Bad Request"},
            "{\"error\":\"invalid request\"}");
    }
    if (!forge_http_is_local_host(request.host, api->port) ||
        !forge_http_is_local_origin(&request))
    {
        return forge_management_json_response(
            client, (ForgeHttpStatus){.code = 403, .text = "Forbidden"},
            "{\"error\":\"forbidden\"}");
    }
    if (strcmp(request.method, "GET") == 0 &&
        (strcmp(request.path, "/") == 0 ||
         strcmp(request.path, "/dashboard") == 0))
    {
        return forge_management_api_build_dashboard_response(
            client->response, sizeof(client->response));
    }
    if (!forge_management_api_is_authorized(api, request.authorization))
    {
        return forge_management_json_response(
            client, (ForgeHttpStatus){.code = 401, .text = "Unauthorized"},
            "{\"error\":\"unauthorized\"}");
    }
    if (strcmp(request.method, "POST") == 0)
    {
        return forge_management_api_prepare_command(client, request.path,
                                                    connections);
    }
    if (strcmp(request.method, "GET") == 0 &&
        strcmp(request.path, "/api/events") == 0)
    {
        return forge_management_api_start_stream(api, client, metrics);
    }
    return forge_management_api_build_response(
        client->response, sizeof(client->response), request.method,
        request.path, metrics, connections, logs);
}

static void forge_management_api_accept_clients(ForgeManagementApi *api,
                                                ForgeEventLoop *event_loop)
{
    for (size_t accepted = 0; accepted < FORGE_MANAGEMENT_MAX_CLIENTS;
         accepted++)
    {
        int client_file_descriptor =
            forge_network_accept_client(api->listener_fd);
        ForgeManagementClient *client = NULL;

        if (client_file_descriptor == -1)
        {
            return;
        }

        for (size_t index = 0; index < FORGE_MANAGEMENT_MAX_CLIENTS; index++)
        {
            if (api->clients[index].fd < 0)
            {
                client = &api->clients[index];
                break;
            }
        }

        if (client == NULL ||
            forge_network_set_nonblocking(client_file_descriptor) == -1 ||
            forge_event_loop_add(event_loop, client_file_descriptor, EPOLLIN) ==
                -1)
        {
            close(client_file_descriptor);
            continue;
        }

        client->fd = client_file_descriptor;
        client->deadline_ms =
            forge_connection_get_time_ms() + FORGE_MANAGEMENT_IO_TIMEOUT_MS;
    }
}

static void forge_management_api_handle_read(
    const ForgeManagementApi *api, ForgeManagementClient *client,
    ForgeEventLoop *event_loop, const ForgeMetrics *metrics,
    const ForgeConnectionManager *connections, const ForgeLogBook *logs)
{
    ssize_t received;
    do
    {
        received = recv(client->fd, client->request + client->request_size,
                        sizeof(client->request) - 1U - client->request_size, 0);
    } while (received < 0 && errno == EINTR);

    if (received <= 0)
    {
        if (received == 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
        {
            forge_management_api_remove_client(event_loop, client);
        }
        return;
    }

    client->request_size += (size_t)received;
    client->request[client->request_size] = '\0';

    int response_size;
    if (memchr(client->request, '\0', client->request_size) != NULL)
    {
        response_size = forge_management_json_response(
            client, (ForgeHttpStatus){.code = 400, .text = "Bad Request"},
            "{\"error\":\"invalid request\"}");
    }
    else if (strstr(client->request, "\r\n\r\n") != NULL)
    {
        response_size = forge_management_api_prepare_response(
            api, client, metrics, connections, logs);
    }
    else if (client->request_size == sizeof(client->request) - 1U)
    {
        response_size = forge_management_json_response(
            client,
            (ForgeHttpStatus){.code = 431,
                              .text = "Request Header Fields Too Large"},
            "{\"error\":\"request headers too large\"}");
    }
    else
    {
        return;
    }

    if (response_size < 0)
    {
        client->shutdown_after_response = 0;
        client->command = FORGE_MANAGEMENT_COMMAND_NONE;
        client->is_event_stream = 0;
        response_size = forge_management_json_response(
            client,
            (ForgeHttpStatus){.code = 500, .text = "Internal Server Error"},
            "{\"error\":\"response unavailable\"}");
    }
    if (response_size < 0 ||
        forge_event_loop_modify(event_loop, client->fd, EPOLLOUT) == -1)
    {
        forge_management_api_remove_client(event_loop, client);
        return;
    }

    client->response_size = (size_t)response_size;
    client->deadline_ms =
        forge_connection_get_time_ms() + FORGE_MANAGEMENT_IO_TIMEOUT_MS;
}

typedef struct
{
    volatile sig_atomic_t *shutdown_requested;
    int *accepting_connections;
    int *disconnect_file_descriptor;
} ForgeManagementCommandTargets;

static void
forge_management_api_apply_command(const ForgeManagementClient *client,
                                   const ForgeConnectionManager *connections,
                                   ForgeManagementCommandTargets targets)
{
    if (client->shutdown_after_response != 0 &&
        targets.shutdown_requested != NULL)
    {
        *targets.shutdown_requested = 1;
    }

    switch (client->command)
    {
    case FORGE_MANAGEMENT_COMMAND_PAUSE_ACCEPTING:
    case FORGE_MANAGEMENT_COMMAND_RESUME_ACCEPTING:
        if (targets.accepting_connections != NULL)
        {
            *targets.accepting_connections =
                client->command == FORGE_MANAGEMENT_COMMAND_RESUME_ACCEPTING;
        }
        break;
    case FORGE_MANAGEMENT_COMMAND_DISCONNECT:
    {
        const ForgeConnection *connection =
            forge_management_find_connection(connections, client->command_fd);
        if (connection != NULL &&
            connection->id == client->command_connection_id &&
            targets.disconnect_file_descriptor != NULL)
        {
            *targets.disconnect_file_descriptor = client->command_fd;
        }
        break;
    }
    case FORGE_MANAGEMENT_COMMAND_NONE:
        break;
    }
}

static void
forge_management_api_handle_write(ForgeManagementClient *client,
                                  ForgeEventLoop *event_loop,
                                  const ForgeConnectionManager *connections,
                                  ForgeManagementCommandTargets targets)
{
    while (client->response_offset < client->response_size)
    {
        ssize_t sent =
            send(client->fd, client->response + client->response_offset,
                 client->response_size - client->response_offset, MSG_NOSIGNAL);

        if (sent > 0)
        {
            client->response_offset += (size_t)sent;
            continue;
        }

        if (sent < 0 && errno == EINTR)
        {
            continue;
        }

        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        {
            return;
        }

        forge_management_api_remove_client(event_loop, client);
        return;
    }

    forge_management_api_apply_command(client, connections, targets);
    if (client->is_event_stream != 0)
    {
        client->response_size = 0;
        client->response_offset = 0;
        client->deadline_ms = 0;
        if (forge_event_loop_modify(event_loop, client->fd, EPOLLIN) == -1)
        {
            forge_management_api_remove_client(event_loop, client);
        }
        return;
    }

    forge_management_api_remove_client(event_loop, client);
}

void forge_management_api_init(ForgeManagementApi *api)
{
    if (api == NULL)
    {
        return;
    }

    memset(api, 0, sizeof(*api));
    api->listener_fd = -1;

    for (size_t index = 0; index < FORGE_MANAGEMENT_MAX_CLIENTS; index++)
    {
        api->clients[index].fd = -1;
        api->clients[index].command_fd = -1;
    }
}

int forge_management_api_start(ForgeManagementApi *api,
                               ForgeEventLoop *event_loop, uint16_t port)
{
    if (api == NULL || event_loop == NULL)
    {
        return -1;
    }

    const char *token = getenv("FORGE_MANAGEMENT_TOKEN");
    size_t token_size = token == NULL ? 0U : strlen(token);
    if (token_size >= sizeof(api->auth_token))
    {
        fprintf(stderr, "FORGE_MANAGEMENT_TOKEN is too long.\n");
        return -1;
    }
    for (size_t index = 0; index < token_size; index++)
    {
        unsigned char character = (unsigned char)token[index];
        if (character < 0x21U || character > 0x7eU)
        {
            fprintf(stderr, "FORGE_MANAGEMENT_TOKEN contains invalid bytes.\n");
            return -1;
        }
    }

    api->listener_fd = forge_network_create_local_listener(port);

    if (api->listener_fd == -1 ||
        forge_network_set_nonblocking(api->listener_fd) == -1 ||
        forge_event_loop_add(event_loop, api->listener_fd, EPOLLIN) == -1)
    {
        if (api->listener_fd >= 0)
        {
            close(api->listener_fd);
            api->listener_fd = -1;
        }

        return -1;
    }

    api->port = port;
    api->auth_token[0] = '\0';
    if (token_size != 0U)
    {
        memcpy(api->auth_token, token, token_size + 1U);
    }

    return 0;
}

void forge_management_api_stop(ForgeManagementApi *api,
                               ForgeEventLoop *event_loop)
{
    if (api == NULL || event_loop == NULL)
    {
        return;
    }

    for (size_t index = 0; index < FORGE_MANAGEMENT_MAX_CLIENTS; index++)
    {
        forge_management_api_remove_client(event_loop, &api->clients[index]);
    }

    if (api->listener_fd >= 0)
    {
        forge_event_loop_remove(event_loop, api->listener_fd);
        close(api->listener_fd);
        api->listener_fd = -1;
    }
}

int forge_management_api_handles_fd(const ForgeManagementApi *api,
                                    int file_descriptor)
{
    if (api == NULL || file_descriptor < 0)
    {
        return 0;
    }

    if (api->listener_fd == file_descriptor)
    {
        return 1;
    }

    for (size_t index = 0; index < FORGE_MANAGEMENT_MAX_CLIENTS; index++)
    {
        if (api->clients[index].fd == file_descriptor)
        {
            return 1;
        }
    }

    return 0;
}

void forge_management_api_expire_clients(ForgeManagementApi *api,
                                         ForgeEventLoop *event_loop)
{
    uint64_t now_ms = forge_connection_get_time_ms();
    for (size_t index = 0; index < FORGE_MANAGEMENT_MAX_CLIENTS; index++)
    {
        ForgeManagementClient *client = &api->clients[index];
        if (client->fd >= 0 && client->deadline_ms != 0U &&
            now_ms >= client->deadline_ms)
        {
            forge_management_api_remove_client(event_loop, client);
        }
    }
}

void forge_management_api_publish_metrics(ForgeManagementApi *api,
                                          ForgeEventLoop *event_loop,
                                          const ForgeMetrics *metrics)
{
    forge_management_api_publish_event(api, event_loop, metrics, "metrics");
}

void forge_management_api_publish_event(ForgeManagementApi *api,
                                        ForgeEventLoop *event_loop,
                                        const ForgeMetrics *metrics,
                                        const char *event_name)
{
    if (api == NULL || event_loop == NULL || event_name == NULL)
    {
        return;
    }
    for (size_t index = 0; index < FORGE_MANAGEMENT_MAX_CLIENTS; index++)
    {
        ForgeManagementClient *client = &api->clients[index];
        int response_size;
        if (client->fd < 0 || client->is_event_stream == 0 ||
            client->response_size != 0)
        {
            continue;
        }
        response_size = forge_management_api_build_event(
            client->response, sizeof(client->response), metrics, event_name, 0);
        if (response_size < 0)
        {
            forge_management_api_remove_client(event_loop, client);
            continue;
        }
        client->response_size = (size_t)response_size;
        client->response_offset = 0;
        client->deadline_ms =
            forge_connection_get_time_ms() + FORGE_MANAGEMENT_IO_TIMEOUT_MS;
        if (forge_event_loop_modify(event_loop, client->fd, EPOLLOUT) == -1)
        {
            forge_management_api_remove_client(event_loop, client);
        }
    }
}

int forge_management_api_handle_event(
    ForgeManagementApi *api, ForgeEventLoop *event_loop,
    const ForgeEvent *event, const ForgeMetrics *metrics,
    const ForgeConnectionManager *connections, const ForgeLogBook *logs,
    volatile sig_atomic_t *shutdown_requested, int *accepting_connections,
    int *disconnect_file_descriptor)
{
    ForgeManagementClient *client;

    if (api == NULL || event_loop == NULL || event == NULL ||
        !forge_management_api_handles_fd(api, event->fd))
    {
        return 0;
    }

    if (event->fd == api->listener_fd)
    {
        if (event->events & EPOLLIN)
        {
            forge_management_api_accept_clients(api, event_loop);
        }

        return 1;
    }

    client = forge_management_api_find_client(api, event->fd);

    if (client == NULL)
    {
        return 0;
    }

    if (event->events & (EPOLLERR | EPOLLHUP))
    {
        forge_management_api_remove_client(event_loop, client);
        return 1;
    }

    if ((event->events & EPOLLIN) && client->is_event_stream != 0)
    {
        forge_management_api_remove_client(event_loop, client);
        return 1;
    }

    if ((event->events & EPOLLIN) && client->response_size == 0U)
    {
        forge_management_api_handle_read(api, client, event_loop, metrics,
                                         connections, logs);
    }

    if (client->fd >= 0 && event->events & EPOLLOUT)
    {
        forge_management_api_handle_write(
            client, event_loop, connections,
            (ForgeManagementCommandTargets){
                .shutdown_requested = shutdown_requested,
                .accepting_connections = accepting_connections,
                .disconnect_file_descriptor = disconnect_file_descriptor});
    }

    return 1;
}
