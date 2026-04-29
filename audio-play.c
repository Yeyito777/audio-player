#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define SOCKET_WAIT_MS 5000
#define RESPONSE_WAIT_MS 800
#define DIGIT_COMMIT_MS 450
#define POLL_MS 100
#define IDLE_SLEEP_NS (20 * 1000 * 1000L)

typedef struct {
    int fd;
    pid_t pid;
    int next_request_id;
    char socket_path[108];
} Mpv;

static struct termios g_orig_termios;
static bool g_termios_saved = false;
static volatile sig_atomic_t g_stop = 0;
static Mpv g_mpv = { .fd = -1, .pid = -1, .next_request_id = 1, .socket_path = "" };

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static void restore_terminal(void) {
    if (g_termios_saved) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig_termios);
        g_termios_saved = false;
    }
    if (isatty(STDOUT_FILENO)) {
        printf("\033[?25h");
        fflush(stdout);
    }
}

static void cleanup(void) {
    restore_terminal();

    if (g_mpv.fd >= 0) {
        close(g_mpv.fd);
        g_mpv.fd = -1;
    }

    if (g_mpv.pid > 0) {
        kill(g_mpv.pid, SIGTERM);
        waitpid(g_mpv.pid, NULL, WNOHANG);
        g_mpv.pid = -1;
    }

    if (g_mpv.socket_path[0] != '\0') {
        unlink(g_mpv.socket_path);
    }

    if (isatty(STDOUT_FILENO)) {
        printf("\n");
        fflush(stdout);
    }
}

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static int enable_raw_mode(void) {
    if (!isatty(STDIN_FILENO)) {
        fprintf(stderr, "audio-play: stdin is not a terminal\n");
        return -1;
    }

    if (tcgetattr(STDIN_FILENO, &g_orig_termios) != 0) {
        perror("tcgetattr");
        return -1;
    }

    struct termios raw = g_orig_termios;
    raw.c_iflag &= ~(ICRNL | IXON);
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;

    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
        perror("tcsetattr");
        return -1;
    }

    g_termios_saved = true;
    printf("\033[?25l");
    fflush(stdout);
    return 0;
}

static int write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int read_line_timeout(int fd, char *buf, size_t cap, int timeout_ms) {
    if (cap == 0) {
        return -1;
    }

    size_t len = 0;
    while (len + 1 < cap) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);

        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;

        int ready = select(fd + 1, &rfds, NULL, NULL, &tv);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (ready == 0) {
            return 0;
        }

        char ch;
        ssize_t n = read(fd, &ch, 1);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }

        buf[len++] = ch;
        if (ch == '\n') {
            break;
        }
    }

    buf[len] = '\0';
    return (int)len;
}

static bool parse_request_id(const char *line, int *request_id) {
    const char *p = strstr(line, "\"request_id\":");
    if (!p) {
        return false;
    }
    p += strlen("\"request_id\":");
    while (isspace((unsigned char)*p)) {
        p++;
    }
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p) {
        return false;
    }
    *request_id = (int)v;
    return true;
}

static bool response_success(const char *line) {
    return strstr(line, "\"error\":\"success\"") != NULL;
}

static bool parse_data_double(const char *line, double *value) {
    const char *p = strstr(line, "\"data\":");
    if (!p) {
        return false;
    }

    p += strlen("\"data\":");
    while (isspace((unsigned char)*p)) {
        p++;
    }

    if (strncmp(p, "null", 4) == 0) {
        return false;
    }

    errno = 0;
    char *end = NULL;
    double v = strtod(p, &end);
    if (end == p || errno != 0) {
        return false;
    }

    *value = v;
    return true;
}

static bool parse_data_bool(const char *line, bool *value) {
    const char *p = strstr(line, "\"data\":");
    if (!p) {
        return false;
    }

    p += strlen("\"data\":");
    while (isspace((unsigned char)*p)) {
        p++;
    }

    if (strncmp(p, "true", 4) == 0) {
        *value = true;
        return true;
    }
    if (strncmp(p, "false", 5) == 0) {
        *value = false;
        return true;
    }

    return false;
}

static int mpv_request(Mpv *mpv, const char *command_json, bool want_data, double *data_out) {
    char message[512];
    int request_id = mpv->next_request_id++;
    int written = snprintf(
        message,
        sizeof(message),
        "{\"command\":%s,\"request_id\":%d}\n",
        command_json,
        request_id
    );

    if (written < 0 || (size_t)written >= sizeof(message)) {
        return -1;
    }

    if (write_all(mpv->fd, message, (size_t)written) != 0) {
        return -1;
    }

    long long deadline = now_ms() + RESPONSE_WAIT_MS;
    char line[4096];

    while (now_ms() < deadline) {
        int remaining = (int)(deadline - now_ms());
        if (remaining < 1) {
            remaining = 1;
        }

        int n = read_line_timeout(mpv->fd, line, sizeof(line), remaining);
        if (n < 0) {
            return -1;
        }
        if (n == 0) {
            continue;
        }

        int seen_id = -1;
        if (!parse_request_id(line, &seen_id) || seen_id != request_id) {
            continue;
        }
        if (!response_success(line)) {
            return -1;
        }

        if (want_data) {
            return parse_data_double(line, data_out) ? 0 : -1;
        }
        return 0;
    }

    return -1;
}

static int mpv_get_double(Mpv *mpv, const char *property, double *value_out) {
    char command[256];
    int n = snprintf(command, sizeof(command), "[\"get_property\",\"%s\"]", property);
    if (n < 0 || (size_t)n >= sizeof(command)) {
        return -1;
    }
    return mpv_request(mpv, command, true, value_out);
}

static int mpv_get_bool(Mpv *mpv, const char *property, bool *value_out) {
    char command[256];
    int n = snprintf(command, sizeof(command), "[\"get_property\",\"%s\"]", property);
    if (n < 0 || (size_t)n >= sizeof(command)) {
        return -1;
    }

    char message[512];
    int request_id = mpv->next_request_id++;
    int written = snprintf(
        message,
        sizeof(message),
        "{\"command\":%s,\"request_id\":%d}\n",
        command,
        request_id
    );

    if (written < 0 || (size_t)written >= sizeof(message)) {
        return -1;
    }

    if (write_all(mpv->fd, message, (size_t)written) != 0) {
        return -1;
    }

    long long deadline = now_ms() + RESPONSE_WAIT_MS;
    char line[4096];

    while (now_ms() < deadline) {
        int remaining = (int)(deadline - now_ms());
        if (remaining < 1) {
            remaining = 1;
        }

        int len = read_line_timeout(mpv->fd, line, sizeof(line), remaining);
        if (len < 0) {
            return -1;
        }
        if (len == 0) {
            continue;
        }

        int seen_id = -1;
        if (!parse_request_id(line, &seen_id) || seen_id != request_id) {
            continue;
        }
        if (!response_success(line)) {
            return -1;
        }

        return parse_data_bool(line, value_out) ? 0 : -1;
    }

    return -1;
}

static int mpv_seek_relative(Mpv *mpv, double seconds) {
    char command[256];
    int n = snprintf(command, sizeof(command), "[\"seek\",%.3f,\"relative\"]", seconds);
    if (n < 0 || (size_t)n >= sizeof(command)) {
        return -1;
    }
    return mpv_request(mpv, command, false, NULL);
}

static int mpv_seek_percent(Mpv *mpv, int percent) {
    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }

    char command[256];
    int n = snprintf(command, sizeof(command), "[\"seek\",%d,\"absolute-percent\"]", percent);
    if (n < 0 || (size_t)n >= sizeof(command)) {
        return -1;
    }
    return mpv_request(mpv, command, false, NULL);
}

static int mpv_toggle_pause(Mpv *mpv) {
    return mpv_request(mpv, "[\"cycle\",\"pause\"]", false, NULL);
}

static int connect_socket(const char *socket_path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, socket_path, sizeof(addr.sun_path) - 1);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }

    return fd;
}

static int spawn_mpv(Mpv *mpv, const char *file_path) {
    snprintf(mpv->socket_path, sizeof(mpv->socket_path), "/tmp/audio-play-%ld.sock", (long)getpid());
    unlink(mpv->socket_path);

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return -1;
    }

    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }

        char ipc_arg[160];
        snprintf(ipc_arg, sizeof(ipc_arg), "--input-ipc-server=%s", mpv->socket_path);

        char *const argv[] = {
            "mpv",
            "--video=no",
            "--terminal=no",
            "--input-terminal=no",
            "--force-window=no",
            "--keep-open=yes",
            "--really-quiet",
            ipc_arg,
            "--",
            (char *)file_path,
            NULL,
        };

        execvp("mpv", argv);
        _exit(127);
    }

    mpv->pid = pid;

    long long deadline = now_ms() + SOCKET_WAIT_MS;
    while (now_ms() < deadline) {
        int status = 0;
        pid_t exited = waitpid(pid, &status, WNOHANG);
        if (exited == pid) {
            mpv->pid = -1;
            return -1;
        }

        int fd = connect_socket(mpv->socket_path);
        if (fd >= 0) {
            mpv->fd = fd;
            return 0;
        }

        struct timespec ts = { .tv_sec = 0, .tv_nsec = 50 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }

    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    mpv->pid = -1;
    return -1;
}

static void format_time(double seconds, char *buf, size_t buf_size) {
    if (!(seconds >= 0.0) || isnan(seconds) || isinf(seconds)) {
        snprintf(buf, buf_size, "--:--");
        return;
    }

    int total = (int)floor(seconds + 0.0001);
    int hours = total / 3600;
    int minutes = (total % 3600) / 60;
    int secs = total % 60;

    if (hours > 0) {
        snprintf(buf, buf_size, "%d:%02d:%02d", hours, minutes, secs);
    } else {
        snprintf(buf, buf_size, "%02d:%02d", minutes, secs);
    }
}

static int terminal_columns(void) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
        return ws.ws_col;
    }
    return 80;
}

static void draw_status(double position, double duration, const char *pending_digits) {
    int cols = terminal_columns();
    if (cols < 20) {
        cols = 20;
    }

    double ratio = 0.0;
    if (duration > 0.0) {
        ratio = position / duration;
        if (ratio < 0.0) {
            ratio = 0.0;
        }
        if (ratio > 1.0) {
            ratio = 1.0;
        }
    }

    char pos_buf[32];
    char dur_buf[32];
    format_time(position, pos_buf, sizeof(pos_buf));
    format_time(duration, dur_buf, sizeof(dur_buf));

    int percent = (duration > 0.0) ? (int)lround(ratio * 100.0) : 0;
    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }

    char suffix[128];
    if (pending_digits && pending_digits[0] != '\0') {
        snprintf(suffix, sizeof(suffix), " %s / %s %3d%%  goto:%s%%", pos_buf, dur_buf, percent, pending_digits);
    } else {
        snprintf(suffix, sizeof(suffix), " %s / %s %3d%%", pos_buf, dur_buf, percent);
    }

    int bar_width = cols - (int)strlen(suffix) - 3;
    if (bar_width < 10) {
        bar_width = 10;
    }
    if (bar_width > 512) {
        bar_width = 512;
    }

    char bar[513];
    int filled = (int)lround(ratio * bar_width);
    if (filled < 0) {
        filled = 0;
    }
    if (filled > bar_width) {
        filled = bar_width;
    }

    for (int i = 0; i < bar_width; i++) {
        bar[i] = (i < filled) ? '#' : '-';
    }
    bar[bar_width] = '\0';

    printf("\r[%s]%s\033[K", bar, suffix);
    fflush(stdout);
}

static void print_usage(const char *argv0) {
    fprintf(stderr, "usage: %s <audio-file>\n", argv0);
}

static void commit_pending_digits(Mpv *mpv, char *pending_digits, size_t cap) {
    (void)cap;
    if (!pending_digits || pending_digits[0] == '\0') {
        return;
    }

    int percent = atoi(pending_digits);
    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }

    mpv_seek_percent(mpv, percent);
    pending_digits[0] = '\0';
}

int main(int argc, char **argv) {
    if (argc != 2) {
        print_usage(argv[0]);
        return 1;
    }

    struct stat st;
    if (stat(argv[1], &st) != 0) {
        perror("audio-play");
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    atexit(cleanup);

    if (enable_raw_mode() != 0) {
        return 1;
    }

    if (spawn_mpv(&g_mpv, argv[1]) != 0) {
        fprintf(stderr, "\naudio-play: failed to start mpv (is it installed?)\n");
        return 1;
    }

    double position = 0.0;
    double sampled_position = 0.0;
    double duration = -1.0;
    bool paused = false;
    bool eof_reached = false;
    char pending_digits[4] = "";
    long long sampled_position_at = now_ms();
    long long last_digit_at = 0;
    long long last_poll_at = 0;
    long long last_duration_at = 0;

    while (!g_stop) {
        int status = 0;
        pid_t exited = waitpid(g_mpv.pid, &status, WNOHANG);
        if (exited == g_mpv.pid) {
            g_mpv.pid = -1;
            if (duration > 0.0) {
                position = duration;
            }
            draw_status(position, duration, pending_digits);
            break;
        }

        for (;;) {
            unsigned char c;
            ssize_t n = read(STDIN_FILENO, &c, 1);
            if (n <= 0) {
                break;
            }

            if (c == 27) {
                g_stop = 1;
                break;
            }
            if (c == ' ') {
                pending_digits[0] = '\0';
                mpv_toggle_pause(&g_mpv);
                continue;
            }
            if (c == 'h') {
                pending_digits[0] = '\0';
                mpv_seek_relative(&g_mpv, -5.0);
                continue;
            }
            if (c == 'l') {
                pending_digits[0] = '\0';
                mpv_seek_relative(&g_mpv, 5.0);
                continue;
            }
            if (c == '$') {
                pending_digits[0] = '\0';
                mpv_seek_percent(&g_mpv, 100);
                continue;
            }
            if (c == '\n' || c == '\r') {
                commit_pending_digits(&g_mpv, pending_digits, sizeof(pending_digits));
                continue;
            }
            if ((c == 127 || c == 8) && pending_digits[0] != '\0') {
                size_t len = strlen(pending_digits);
                pending_digits[len - 1] = '\0';
                continue;
            }
            if (isdigit(c)) {
                size_t len = strlen(pending_digits);
                if (c == '0' && len == 0) {
                    mpv_seek_percent(&g_mpv, 0);
                    continue;
                }
                if (len < sizeof(pending_digits) - 1) {
                    pending_digits[len] = (char)c;
                    pending_digits[len + 1] = '\0';
                    last_digit_at = now_ms();
                }
            }
        }

        long long now = now_ms();

        if (pending_digits[0] != '\0' && now - last_digit_at >= DIGIT_COMMIT_MS) {
            commit_pending_digits(&g_mpv, pending_digits, sizeof(pending_digits));
        }

        if (duration <= 0.0 || now - last_duration_at >= 1000) {
            double d = 0.0;
            if (mpv_get_double(&g_mpv, "duration", &d) == 0 && d > 0.0) {
                duration = d;
            }
            last_duration_at = now;
        }

        if (now - last_poll_at >= POLL_MS) {
            double p = 0.0;
            bool new_eof_reached = false;
            bool new_paused = false;

            if (mpv_get_bool(&g_mpv, "eof-reached", &new_eof_reached) == 0) {
                eof_reached = new_eof_reached;
            }
            if (mpv_get_bool(&g_mpv, "pause", &new_paused) == 0) {
                paused = new_paused;
            }
            if (mpv_get_double(&g_mpv, "playback-time", &p) == 0 && p >= 0.0) {
                long long sample_now = now_ms();
                double projected_position = sampled_position;
                if (!paused && !eof_reached) {
                    projected_position += (double)(sample_now - sampled_position_at) / 1000.0;
                }

                if (paused || eof_reached || p < sampled_position - 0.25 || p > projected_position + 0.05) {
                    sampled_position = p;
                    sampled_position_at = sample_now;
                }
            }

            if (eof_reached && duration > 0.0) {
                position = duration;
            } else {
                position = sampled_position;
                if (!paused) {
                    position += (double)(now_ms() - sampled_position_at) / 1000.0;
                }
                if (duration > 0.0 && position > duration) {
                    position = duration;
                }
            }

            draw_status(position, duration, pending_digits);
            last_poll_at = now;
        }

        struct timespec ts = { .tv_sec = 0, .tv_nsec = IDLE_SLEEP_NS };
        nanosleep(&ts, NULL);
    }

    return 0;
}
