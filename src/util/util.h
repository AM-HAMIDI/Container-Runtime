#pragma once

#include <stddef.h>
#include <sys/types.h>

#include "typedefs.h"

/* Allocation helpers: abort on out-of-memory, never return NULL */
void *xcalloc(size_t count, size_t size);
char *xstrdup(const char *text);
char *xasprintf(const char *format, ...) __attribute__((format(printf, 1, 2)));

/* Write 'content' with a single write(2); errno is set on failure */
BOOL write_file(const char *path, const char *content);

/* Replace 'path' atomically (write to a temporary file, then rename) */
BOOL write_file_atomic(const char *path, const char *content);

/* Read a whole file into a NUL-terminated buffer; NULL (and errno) on failure */
char *read_file(const char *path);

/* mkdir -p */
BOOL make_directories(const char *path, mode_t mode);

/* rm -rf that never follows symlinks or crosses into another filesystem */
BOOL remove_tree(const char *path);

/* Remove a tree of directories but no files: cgroups, whose files cannot be unlinked */
BOOL remove_directories(const char *path);

/* Unix-socket messages, optionally carrying one file descriptor (-1 = none) */
BOOL send_message(int socket_fd, const void *data, size_t size, int fd);
ssize_t receive_message(int socket_fd, void *data, size_t size, int *fd);

/* Fill a sockaddr for <dir_fd>/<name> without hitting the 108-byte path limit */
struct sockaddr_un;
void socket_address_at(struct sockaddr_un *address, int dir_fd, const char *name);

/*
    Run a program (looked up in PATH) and wait for it. If netns_pid > 0 the
    program runs in the network namespace of that process.
*/
BOOL run_command(const char *const argv[], pid_t netns_pid, BOOL quiet);

int pidfd_open_pid(pid_t pid);

/* Turn a waitpid(2) status into a shell-style exit code */
int exit_code_from_status(int status);
