#define _GNU_SOURCE
#include "console.h"
#include "debug.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

BOOL open_terminal(int ptmx_fd, const oci_console_size *size, int *slave_fd)
{
    struct stat info;
    int unlock = 0;

    // The container image controls the path, so make sure this is the real ptmx device
    if (fstat(ptmx_fd, &info) != 0 || !S_ISCHR(info.st_mode) || info.st_rdev != makedev(5, 2))
    {
        log_error("the container's ptmx is not a terminal device");
        return FALSE;
    }
    if (ioctl(ptmx_fd, TIOCSPTLCK, &unlock) != 0 ||
        (*slave_fd = ioctl(ptmx_fd, TIOCGPTPEER, O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0)
    {
        log_errno("allocating a terminal");
        return FALSE;
    }

    if (size->height > 0 && size->width > 0)
    {
        struct winsize window = {.ws_row = (unsigned short)size->height, .ws_col = (unsigned short)size->width};
        ioctl(ptmx_fd, TIOCSWINSZ, &window);
    }
    return TRUE;
}

BOOL attach_terminal(int slave_fd)
{
    if (ioctl(slave_fd, TIOCSCTTY, 0) != 0)
    {
        log_errno("setting the controlling terminal");
        return FALSE;
    }
    for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; fd++)
    {
        if (dup2(slave_fd, fd) < 0)
        {
            log_errno("redirecting stdio to the terminal");
            return FALSE;
        }
    }
    return TRUE;
}

BOOL send_terminal(const char *path, int master_fd)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof(address.sun_path))
    {
        log_error("console socket path is too long: %s", path);
        return FALSE;
    }
    strcpy(address.sun_path, path);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    BOOL ok = fd >= 0 && connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0 &&
              send_message(fd, "ptmx", 4, master_fd);
    if (!ok)
        log_errno("sending the terminal to %s", path);
    if (fd >= 0)
        close(fd);
    return ok;
}

/* ====================== relay ====================== */

typedef struct
{
    char data[4096];
    size_t length;
} relay_buffer;

/* Returns FALSE on end of file or error */
static BOOL fill(relay_buffer *buffer, int fd)
{
    ssize_t count = read(fd, buffer->data, sizeof(buffer->data));
    if (count < 0 && (errno == EAGAIN || errno == EINTR))
        return TRUE;
    buffer->length = count > 0 ? (size_t)count : 0;
    return count > 0;
}

static BOOL drain(relay_buffer *buffer, int fd)
{
    ssize_t count = write(fd, buffer->data, buffer->length);
    if (count < 0)
        return errno == EAGAIN || errno == EINTR;
    buffer->length -= (size_t)count;
    memmove(buffer->data, buffer->data + count, buffer->length);
    return TRUE;
}

static void copy_window_size(int master_fd)
{
    struct winsize size;
    if (ioctl(STDIN_FILENO, TIOCGWINSZ, &size) == 0)
        ioctl(master_fd, TIOCSWINSZ, &size);
}

static void handle_signal(int signal_fd, pid_t pid, int master_fd)
{
    struct signalfd_siginfo info;
    if (read(signal_fd, &info, sizeof(info)) != sizeof(info))
        return;
    if (info.ssi_signo == SIGWINCH && master_fd >= 0)
        copy_window_size(master_fd);
    else
        kill(pid, (int)info.ssi_signo);
}

/* What the container printed just before exiting is still buffered in the terminal */
static void flush_output(int master_fd, relay_buffer *output)
{
    fcntl(STDOUT_FILENO, F_SETFL, fcntl(STDOUT_FILENO, F_GETFL) & ~O_NONBLOCK);
    do
    {
        while (output->length > 0)
        {
            if (!drain(output, STDOUT_FILENO))
                return;
        }
    } while (fill(output, master_fd) && output->length > 0);
}

static void relay(pid_t pid, int pidfd, int signal_fd, int master_fd)
{
    relay_buffer input = {.length = 0}, output = {.length = 0};
    BOOL input_open = master_fd >= 0, output_open = master_fd >= 0;
    BOOL exited = FALSE;

    while (!exited)
    {
        struct pollfd fds[5] = {
            {.fd = pidfd, .events = POLLIN},
            {.fd = signal_fd, .events = POLLIN},
            {.fd = input_open && input.length == 0 ? STDIN_FILENO : -1, .events = POLLIN},
            {.fd = output_open && (output.length == 0 || input.length > 0) ? master_fd : -1,
             .events = (short)((output.length == 0 ? POLLIN : 0) | (input.length > 0 ? POLLOUT : 0))},
            {.fd = output.length > 0 ? STDOUT_FILENO : -1, .events = POLLOUT},
        };
        if (poll(fds, 5, -1) < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }

        exited = fds[0].revents != 0;
        if (fds[1].revents != 0)
            handle_signal(signal_fd, pid, master_fd);
        if (fds[2].revents != 0 && !fill(&input, STDIN_FILENO))
        {
            // Tell the program about the end of our input the way a terminal does: Ctrl-D
            input_open = FALSE;
            input.data[0] = 4;
            input.length = 1;
        }
        if (fds[3].revents & POLLOUT && !drain(&input, master_fd))
            input.length = 0;
        if (fds[3].revents & (POLLIN | POLLHUP | POLLERR) && output.length == 0 && !fill(&output, master_fd))
            output_open = input_open = FALSE;
        if (fds[4].revents != 0 && !drain(&output, STDOUT_FILENO))
        {
            output.length = 0;
            output_open = input_open = FALSE;
        }
    }

    if (output_open)
        flush_output(master_fd, &output);
}

int supervise(pid_t pid, int master_fd)
{
    static const int forwarded[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGUSR1, SIGUSR2, SIGWINCH, SIGCONT};
    struct termios saved_terminal;
    BOOL restore_terminal = FALSE;
    sigset_t signals, saved_signals;

    sigemptyset(&signals);
    for (size_t i = 0; i < sizeof(forwarded) / sizeof(forwarded[0]); i++)
        sigaddset(&signals, forwarded[i]);
    sigprocmask(SIG_BLOCK, &signals, &saved_signals);
    int signal_fd = signalfd(-1, &signals, SFD_CLOEXEC);
    int pidfd = pidfd_open_pid(pid);

    if (master_fd >= 0)
    {
        fcntl(master_fd, F_SETFL, fcntl(master_fd, F_GETFL) | O_NONBLOCK);
        if (tcgetattr(STDIN_FILENO, &saved_terminal) == 0)
        {
            struct termios raw = saved_terminal;
            cfmakeraw(&raw);
            restore_terminal = tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0;
            copy_window_size(master_fd);
        }
    }

    if (pidfd >= 0 && signal_fd >= 0)
        relay(pid, pidfd, signal_fd, master_fd);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;

    if (restore_terminal)
        tcsetattr(STDIN_FILENO, TCSANOW, &saved_terminal);
    if (pidfd >= 0)
        close(pidfd);
    if (signal_fd >= 0)
        close(signal_fd);
    if (master_fd >= 0)
        close(master_fd);
    sigprocmask(SIG_SETMASK, &saved_signals, NULL);
    return exit_code_from_status(status);
}
