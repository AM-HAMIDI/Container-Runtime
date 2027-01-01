#include "debug.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

static log_level current_level = LOG_LEVEL_WARN;
static int error_socket = -1;
static char error_kind = 'E';

void set_log_level(log_level level)
{
    current_level = level;
}

void set_error_socket(int socket_fd, char kind)
{
    error_socket = socket_fd;
    error_kind = kind;
}

static void print_line(log_level level, const char *prefix, const char *format, va_list args)
{
    if (level < current_level)
        return;

    char message[2048];
    vsnprintf(message, sizeof(message), format, args);
    dprintf(2, "%s: %s\n", prefix, message);
}

static void emit_error(const char *message)
{
    if (error_socket < 0)
    {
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
    char full[2200];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    snprintf(full, sizeof(full), "%s: %s", message, strerror(saved_errno));
    emit_error(full);
    errno = saved_errno;
}
