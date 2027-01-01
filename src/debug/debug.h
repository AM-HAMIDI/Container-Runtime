#pragma once

#include "typedefs.h"

typedef enum
{
    LOG_LEVEL_DEBUG = 0,
    LOG_LEVEL_WARN,
    LOG_LEVEL_ERROR
} log_level;

void set_log_level(log_level level);

/*
    Append all messages to a file, as containerd expects from a runtime. Errors are still
    printed to stderr as well. With 'json', every line is an object with the properties
    "level", "msg" and "time". Returns FALSE if the file cannot be opened.
*/
BOOL open_log_file(const char *path, BOOL json);

/* Descriptor of the log file, or -1. Needed when closing all other descriptors. */
int log_file_descriptor(void);
void close_log_file(void);

void log_debug(const char *format, ...) __attribute__((format(printf, 1, 2)));
void log_warn(const char *format, ...) __attribute__((format(printf, 1, 2)));
void log_error(const char *format, ...) __attribute__((format(printf, 1, 2)));

/* Like log_error, with strerror(errno) appended */
void log_errno(const char *format, ...) __attribute__((format(printf, 1, 2)));

/*
    Send errors to a socket instead of stderr. The container init process uses
    this to report failures to the runtime command that is waiting for it.
    Each message is prefixed with the byte 'kind'. Pass -1 to restore stderr.
*/
void set_error_socket(int socket_fd, char kind);
