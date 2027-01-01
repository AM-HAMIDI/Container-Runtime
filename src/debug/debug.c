#include "debug.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static log_level current_level = LOG_LEVEL_WARN;
static int error_socket = -1;
static char error_kind = 'E';
static int log_fd = -1;
static BOOL log_json = FALSE;

void set_log_level(log_level level)
{
    current_level = level;
}

void set_error_socket(int socket_fd, char kind)
{
    error_socket = socket_fd;
    error_kind = kind;
}

BOOL open_log_file(const char *path, BOOL json)
{
    log_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    log_json = json;
    return log_fd >= 0;
}

int log_file_descriptor(void)
{
    return log_fd;
}

void close_log_file(void)
{
    if (log_fd >= 0)
        close(log_fd);
    log_fd = -1;
}

static void write_log_file(const char *level, const char *message)
{
    if (!log_json)
    {
        dprintf(log_fd, "%s: %s\n", level, message);
        return;
    }

    char timestamp[32];
    struct tm utc;
    time_t now = time(NULL);
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", gmtime_r(&now, &utc));

    struct json_object *line = json_object_new_object();
    json_object_object_add(line, "level", json_object_new_string(level));
    json_object_object_add(line, "msg", json_object_new_string(message));
    json_object_object_add(line, "time", json_object_new_string(timestamp));
    dprintf(log_fd, "%s\n", json_object_to_json_string_ext(line, JSON_C_TO_STRING_PLAIN));
    json_object_put(line);
}

static void print_line(log_level level, const char *prefix, const char *format, va_list args)
{
    if (level < current_level)
        return;

    char message[2048];
    vsnprintf(message, sizeof(message), format, args);
    if (log_fd >= 0)
        write_log_file(prefix, message);
    else
        dprintf(2, "%s: %s\n", prefix, message);
}

static void emit_error(const char *message)
{
    if (error_socket < 0)
    {
        if (log_fd >= 0)
            write_log_file("error", message);
        dprintf(2, "error: %s\n", message);
        return;
    }

    char packet[2304];
    int length = snprintf(packet, sizeof(packet), "%c%s", error_kind, message);
    if (length >= (int)sizeof(packet))
        length = sizeof(packet) - 1;
    send(error_socket, packet, (size_t)length, MSG_NOSIGNAL);
}

void log_debug(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    print_line(LOG_LEVEL_DEBUG, "debug", format, args);
    va_end(args);
}

void log_warn(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    print_line(LOG_LEVEL_WARN, "warning", format, args);
    va_end(args);
}

void log_error(const char *format, ...)
{
    char message[2048];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    emit_error(message);
}

void log_errno(const char *format, ...)
{
    int saved_errno = errno;
    char message[2048];
    char full[2048 + 256 + 4];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);

    // In lower case, like Go's texts: the docker command looks for "permission denied" and
    // "no such file or directory" to choose its exit code (126 or 127)
    char reason[256];
    snprintf(reason, sizeof(reason), "%s", strerror(saved_errno));
    if (islower((unsigned char)reason[1]))
        reason[0] = (char)tolower((unsigned char)reason[0]);
    snprintf(full, sizeof(full), "%s: %s", message, reason);
    emit_error(full);
    errno = saved_errno;
}
