#include <errno.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <signal.h>
#include <poll.h>
#include <string.h>

#define SOCKET_PATH "/tmp/chat.sock"
#define MAX_CLIENTS 5
#define MAX_TEXT 256
#define MAX_BROADCAST (2 * MAX_TEXT + 1)

static volatile sig_atomic_t stop_requested = 0;

static void stop_server(int signum)
{
    (void)signum;
    stop_requested = 1;
}

struct client {
    char username[MAX_TEXT];
    char buffer[sizeof(int) + MAX_TEXT];
    size_t used;
};

static void broadcast(struct pollfd fds[], const struct client clients[],
                      int sender, const char *text)
{
    int length = (int)strlen(text) + 1;
    if (length > MAX_BROADCAST)
        return;

    char frame[sizeof(int) + MAX_BROADCAST];
    size_t frame_size = sizeof(length) + (size_t)length;

    memcpy(frame, &length, sizeof(length));
    memcpy(frame + sizeof(length), text, (size_t)length);

    for (int i = 1; i <= MAX_CLIENTS; i++) {
        if (i == sender || fds[i].fd == -1 ||
            clients[i].username[0] == '\0')
            continue;

        ssize_t sent = send(fds[i].fd, frame, frame_size,
                            MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent != (ssize_t)frame_size)
            shutdown(fds[i].fd, SHUT_RDWR);
    }
}

static int read_client(struct pollfd fds[], struct client clients[], int slot)
{
    int fd = fds[slot].fd;
    struct client *client = &clients[slot];
    ssize_t n = read(fd, client->buffer + client->used,
                     sizeof(client->buffer) - client->used);

    if (n == -1 && errno == EINTR)
        return 0;

    if (n <= 0)
        return -1;

    client->used += (size_t)n;

    while (client->used >= sizeof(int)) {
        int length;
        memcpy(&length, client->buffer, sizeof(length));

        if (length < 1 || length > MAX_TEXT)
            return -1;

        size_t frame_size = sizeof(length) + (size_t)length;
        if (client->used < frame_size)
            break;

        const char *text = client->buffer + sizeof(length);
        if (text[length - 1] != '\0')
            return -1;

        if (client->username[0] == '\0') {
            if (text[0] == '\0')
                return -1;

            strcpy(client->username, text);
            printf("Registered: %s\n", client->username);

            char notice[MAX_TEXT];
            snprintf(notice, sizeof(notice), "%.*s joined",
                    MAX_TEXT - (int)sizeof(" joined"), client->username);
            broadcast(fds, clients, slot, notice);
        } else {
            char message[MAX_BROADCAST];
            snprintf(message, sizeof(message), "%s: %s", client->username, text);
            broadcast(fds, clients, slot, message);
        }

        client->used -= frame_size;
        memmove(client->buffer, client->buffer + frame_size, client->used);
    }

    return 0;
}

int main(void)
{
    struct sigaction action = { .sa_handler = stop_server };
    sigemptyset(&action.sa_mask);

    if (sigaction(SIGINT, &action, NULL) == -1 ||
        sigaction(SIGTERM, &action, NULL) == -1) {
        perror("sigaction");
        return 1;
    }

    int server_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server_fd == -1) {
        perror("socket");
        return 1;
    }

    if (unlink(SOCKET_PATH) == -1 && errno != ENOENT) {
        perror("unlink");
        close(server_fd);
        return 1;
    }

    struct sockaddr_un addr = {
        .sun_family = AF_UNIX,
        .sun_path = SOCKET_PATH
    };

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) == -1) {
        perror("bind");
        close(server_fd);
        return 1;
    }

    if (listen(server_fd, 5) == -1) {
        perror("listen");
        close(server_fd);
        unlink(SOCKET_PATH);
        return 1;
    }

    printf("Listening on %s\n", SOCKET_PATH);

    struct pollfd fds[MAX_CLIENTS + 1] = {
        { .fd = server_fd, .events = POLLIN }
    };

    struct client clients[MAX_CLIENTS + 1] = {0};

    for (int i = 1; i <= MAX_CLIENTS; i++)
        fds[i].fd = -1;

    while (!stop_requested) {
        int ready = poll(fds, MAX_CLIENTS + 1, 1000);
        if (ready == -1) {
            if (errno == EINTR)
                continue;
            perror("poll");
            break;
        }

    if (ready == 0)
        continue;

    for (int i = 1; i <= MAX_CLIENTS; i++) {
        if ((fds[i].revents & (POLLIN | POLLHUP| POLLERR)) &&
            read_client(fds, clients, i) == -1) {
                printf("Client disconnected (fd=%d)\n", fds[i].fd);
                close(fds[i].fd);
                fds[i].fd = -1;
                if (clients[i].username[0] != '\0') {
                    char notice[MAX_TEXT];
                    snprintf(notice, sizeof(notice), "%.*s left",
                            MAX_TEXT - (int)sizeof(" left"), clients[i].username);
                    broadcast(fds, clients, i, notice);
}
        }
    }

    if (!(fds[0].revents & POLLIN))
        continue;

    int client_fd = accept(server_fd, NULL, NULL);
    if (client_fd == -1) {
        if (errno == EINTR)
            continue;
        perror("accept");
        break;
    }

    int slot = 1;
    while (slot <= MAX_CLIENTS && fds[slot].fd != -1)
        slot++;

    if (slot > MAX_CLIENTS) {
        puts("Server full");
        close(client_fd);
        continue;
    }

    fds[slot].fd = client_fd;
    fds[slot].events = POLLIN;
    clients[slot] = (struct client){0};
    printf("Accepted client (fd=%d)\n", client_fd);
    }

    for (int i = 1; i <= MAX_CLIENTS; i++) {
        if (fds[i].fd != -1)
            close(fds[i].fd);
    }

    close(server_fd);
    unlink(SOCKET_PATH);
    return 0;
}