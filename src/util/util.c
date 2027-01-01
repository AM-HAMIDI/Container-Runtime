#define _GNU_SOURCE
#include "util.h"
#include "debug.h"

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

void *xcalloc(size_t count, size_t size)
{
    void *memory = calloc(count ? count : 1, size ? size : 1);
    if (memory == NULL)
    {
        log_error("out of memory");
        abort();
    }
    return memory;
}

char *xstrdup(const char *text)
{
    size_t size = strlen(text) + 1;
    return memcpy(xcalloc(1, size), text, size);
}

char *xasprintf(const char *format, ...)
{
    char *text = NULL;
    va_list args;
    va_start(args, format);
    int result = vasprintf(&text, format, args);
    va_end(args);
    if (result < 0)
    {
        log_error("out of memory");
        abort();
    }
    return text;
}

static BOOL write_all(int fd, const char *content)
{
    size_t left = strlen(content);

    // An empty write still matters for some kernel files
    do
    {
        ssize_t written = write(fd, content, left);
        if (written < 0)
        {
            if (errno == EINTR)
                continue;
            return FALSE;
        }
        content += written;
        left -= (size_t)written;
    } while (left > 0);

    return TRUE;
}

static BOOL close_after_write(int fd, BOOL ok)
{
    int saved_errno = errno;
    if (close(fd) != 0 && ok)
        return FALSE;
    errno = saved_errno;
    return ok;
}

BOOL write_file(const char *path, const char *content)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return FALSE;
    return close_after_write(fd, write_all(fd, content));
}

BOOL write_file_atomic(const char *path, const char *content)
{
    char *temporary = xasprintf("%s.tmp", path);
    BOOL ok = FALSE;

    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0)
        ok = close_after_write(fd, write_all(fd, content)) && rename(temporary, path) == 0;

    free(temporary);
    return ok;
}

char *read_file(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;

    size_t capacity = 4096, length = 0;
    char *buffer = xcalloc(1, capacity);

    while (TRUE)
    {
        ssize_t count = read(fd, buffer + length, capacity - length - 1);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
        {
            int saved_errno = errno;
            free(buffer);
            close(fd);
            errno = saved_errno;
            return NULL;
        }
        if (count == 0)
            break;

        length += (size_t)count;
        if (length + 1 == capacity)
        {
            char *larger = xcalloc(2, capacity);
            memcpy(larger, buffer, length);
            free(buffer);
            buffer = larger;
            capacity *= 2;
        }
    }

    buffer[length] = '\0';
    close(fd);
    return buffer;
}

BOOL make_directories(const char *path, mode_t mode)
{
    char *copy = xstrdup(path);
    BOOL ok = TRUE;

    for (char *cursor = copy + 1; ok; cursor++)
    {
        if (*cursor != '/' && *cursor != '\0')
            continue;

        char separator = *cursor;
        *cursor = '\0';
        if (mkdir(copy, mode) != 0 && errno != EEXIST)
            ok = FALSE;
        *cursor = separator;
        if (separator == '\0')
            break;
    }

    int saved_errno = errno;
    free(copy);
    errno = saved_errno;
    return ok;
}

static int remove_entry(const char *path, const struct stat *info, int type, struct FTW *ftw)
{
    (void)info;
    (void)type;
    (void)ftw;
    return remove(path);
}

BOOL remove_tree(const char *path)
{
    if (nftw(path, remove_entry, 32, FTW_DEPTH | FTW_PHYS | FTW_MOUNT) != 0 && errno != ENOENT)
        return FALSE;
    return TRUE;
}

static int remove_directory(const char *path, const struct stat *info, int type, struct FTW *ftw)
{
    (void)info;
    (void)ftw;
    return type == FTW_DP || type == FTW_D ? rmdir(path) : 0;
}

BOOL remove_directories(const char *path)
{
    return nftw(path, remove_directory, 32, FTW_DEPTH | FTW_PHYS | FTW_MOUNT) == 0 || errno == ENOENT;
}

BOOL send_message(int socket_fd, const void *data, size_t size, int fd)
{
    struct iovec vector = {.iov_base = (void *)data, .iov_len = size};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1};
    union
    {
        char buffer[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } control = {0};

    if (fd >= 0)
    {
        message.msg_control = control.buffer;
        message.msg_controllen = sizeof(control.buffer);
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(header), &fd, sizeof(int));
    }

    ssize_t sent;
    do
        sent = sendmsg(socket_fd, &message, MSG_NOSIGNAL);
    while (sent < 0 && errno == EINTR);
    return sent == (ssize_t)size;
}

ssize_t receive_message(int socket_fd, void *data, size_t size, int *fd)
{
    struct iovec vector = {.iov_base = data, .iov_len = size};
    union
    {
        char buffer[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } control = {0};
    struct msghdr message = {
        .msg_iov = &vector,
        .msg_iovlen = 1,
        .msg_control = control.buffer,
        .msg_controllen = sizeof(control.buffer),
    };

    if (fd != NULL)
        *fd = -1;

    ssize_t received;
    do
        received = recvmsg(socket_fd, &message, MSG_CMSG_CLOEXEC);
    while (received < 0 && errno == EINTR);
    if (received < 0)
        return -1;

    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    if (header != NULL && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS)
    {
        int received_fd;
        memcpy(&received_fd, CMSG_DATA(header), sizeof(int));
        if (fd != NULL)
            *fd = received_fd;
        else
            close(received_fd);
    }
    return received;
}

void socket_address_at(struct sockaddr_un *address, int dir_fd, const char *name)
{
    memset(address, 0, sizeof(*address));
    address->sun_family = AF_UNIX;
    snprintf(address->sun_path, sizeof(address->sun_path), "/proc/self/fd/%d/%s", dir_fd, name);
}

BOOL run_command(const char *const argv[], pid_t netns_pid, BOOL quiet)
{
    pid_t pid = fork();
    if (pid < 0)
        return FALSE;

    if (pid == 0)
    {
        if (netns_pid > 0)
        {
            char path[64];
            snprintf(path, sizeof(path), "/proc/%d/ns/net", netns_pid);
            int ns_fd = open(path, O_RDONLY | O_CLOEXEC);
            if (ns_fd < 0 || setns(ns_fd, CLONE_NEWNET) != 0)
                _exit(126);
        }
        if (quiet)
        {
            int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
            if (null_fd >= 0)
            {
                dup2(null_fd, STDOUT_FILENO);
                dup2(null_fd, STDERR_FILENO);
            }
        }
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }

    int status;
    while (waitpid(pid, &status, 0) < 0)
    {
        if (errno != EINTR)
            return FALSE;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int pidfd_open_pid(pid_t pid)
{
    return (int)syscall(SYS_pidfd_open, pid, 0);
}

int exit_code_from_status(int status)
{
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}
