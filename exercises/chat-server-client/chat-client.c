#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <poll.h>
#include <locale.h>
#include <stdlib.h>
#include <readline/readline.h>

#define SOCKET_PATH "/tmp/chat.sock"
#define MAX_TEXT 256
#define MAX_BROADCAST (2 * MAX_TEXT + 1)

static int send_all(int fd, const void *data, size_t length)
{
    const char *p = data;

    while (length > 0) {
        ssize_t sent = send(fd, p, length, MSG_NOSIGNAL);
        if (sent == -1 && errno == EINTR)
            continue;
        if (sent <= 0)
            return -1;

        p += sent;
        length -= (size_t)sent;
    }

    return 0;
}

static int send_text(int fd, const char *text)
{
    int length = (int)strlen(text) + 1;

    if (send_all(fd, &length, sizeof(length)) == -1)
        return -1;

    return send_all(fd, text, (size_t)length);
}

struct receiver {
    char buffer[sizeof(int) + MAX_BROADCAST];
    size_t used;
};

static int receive_available(int fd, struct receiver *rx)
{
    for (;;) {
        ssize_t n = recv(fd, rx->buffer + rx->used,
                         sizeof(rx->buffer) - rx->used, MSG_DONTWAIT);

        if (n == -1) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 1;
            return -1;
        }

        if (n == 0) {
            if (rx->used == 0)
                return 0;
            errno = EPROTO;
            return -1;
        }

        rx->used += (size_t)n;

        while (rx->used >= sizeof(int)) {
            int length;
            memcpy(&length, rx->buffer, sizeof(length));

            if (length < 1 || length > MAX_BROADCAST) {
                errno = EPROTO;
                return -1;
            }

            size_t frame_size = sizeof(length) + (size_t)length;
            if (rx->used < frame_size)
                break;

            const char *text = rx->buffer + sizeof(length);
            if (text[length - 1] != '\0') {
                errno = EPROTO;
                return -1;
            }

            rl_clear_visible_line();
            puts(text);
            rl_on_new_line();
            rl_redisplay();

            rx->used -= frame_size;
            memmove(rx->buffer, rx->buffer + frame_size, rx->used);
        }
    }
}

static int input_fd;
static int input_result = 1;

static void handle_line(char *line)
{
    if (line == NULL || strcmp(line, "/quit") == 0) {
        input_result = 0;
    } else if (strlen(line) >= MAX_TEXT) {
        fprintf(stderr, "Message too long (max %d bytes)\n", MAX_TEXT - 1);
    } else if (line[0] != '\0' && send_text(input_fd, line) == -1) {
        perror("send");
        input_result = -1;
    }

    free(line);

    if (input_result != 1)
        rl_callback_handler_remove();
}

int main(int argc, char *argv[])
{
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <username>\n", argv[0]);
        return 1;
    }

    const char *username = argv[1];
    if (username[0] == '\0' || strlen(username) >= MAX_TEXT) {
        fprintf(stderr, "Username must be between 1 and %d bytes\n",
                MAX_TEXT - 1);
        return 1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd == -1) {
        perror("socket");
        return 1;
    }

    struct sockaddr_un addr = {
        .sun_family = AF_UNIX,
        .sun_path = SOCKET_PATH
    };

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == -1) {
        perror("connect");
        close(fd);
        return 1;
    }

    if (send_text(fd, username) == -1) {
        perror("send");
        close(fd);
        return 1;
    }

    printf("Connected as %s\n", username);

    input_fd = fd;
    setlocale(LC_CTYPE, "");
    rl_persistent_signal_handlers = 1;
    rl_callback_handler_install("> ", handle_line);

    struct receiver rx = {0};

    struct pollfd fds[] = {
        { .fd = fd, .events = POLLIN },
        { .fd = STDIN_FILENO, .events = POLLIN }
    };

    int status = 0;

    while (input_result == 1) {
        rl_check_signals();

        if (poll(fds, 2, 1000) == -1) {
            if (errno == EINTR)
                continue;

            perror("poll");
            status = 1;
            break;
        }

        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            int result = receive_available(fd, &rx);

            if (result <= 0) {
                rl_clear_visible_line();

                if (result == 0) {
                    puts("Server disconnected");
                } else {
                    perror("receive");
                    status = 1;
                }

                break;
            }
        }

        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR))
            rl_callback_read_char();
    }

    if (input_result == 1)
        rl_callback_handler_remove();

    close(fd);
    return input_result == -1 ? 1 : status;
}