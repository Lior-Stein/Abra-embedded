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
#define SEND_BUFFER_SIZE 4096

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

    char send_buffer[SEND_BUFFER_SIZE];
    size_t send_used;
};

static int send_pending(struct pollfd *pfd, struct client *client)
{
    while (client->send_used > 0) {
        ssize_t n = send(pfd->fd, client->send_buffer, client->send_used,
                         MSG_NOSIGNAL | MSG_DONTWAIT);

        if (n > 0) {
            client->send_used -= (size_t)n;
            memmove(client->send_buffer, client->send_buffer + n,
                    client->send_used);
        } else if (n == -1 && errno == EINTR) {
            continue;
        } else if (n == -1 &&
                   (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pfd->events |= POLLOUT;
            return 0;
        } else {
            return -1;
        }
    }

    pfd->events &= ~POLLOUT;
    return 0;
}

static void broadcast(struct pollfd fds[], struct client clients[],
                      int sender, const char *text)
{
    size_t text_len = strnlen(text, MAX_BROADCAST);
    if (text_len == MAX_BROADCAST) {
        fprintf(stderr, "Broadcast skipped: text exceeds %d bytes\n",
                MAX_BROADCAST - 1);
        return;
    }

    int length = (int)text_len + 1;


    char frame[sizeof(int) + MAX_BROADCAST];
    size_t frame_size = sizeof(length) + (size_t)length;

    memcpy(frame, &length, sizeof(length));
    memcpy(frame + sizeof(length), text, (size_t)length);

    for (int i = 1; i <= MAX_CLIENTS; i++) {
        if (i == sender || fds[i].fd == -1 ||
            clients[i].username[0] == '\0')
            continue;
        
        struct client *client = &clients[i];

        if (frame_size > sizeof(client->send_buffer) - client->send_used) {
            if (send_pending(&fds[i], client) == -1 ||
                frame_size > sizeof(client->send_buffer) - client->send_used) {
                shutdown(fds[i].fd, SHUT_RDWR);
                continue;
            }
        }

        memcpy(client->send_buffer + client->send_used, frame, frame_size);
        client->send_used += frame_size;
        fds[i].events |= POLLOUT;

      
    }
}


static void disconnect_client(struct pollfd fds[], struct client clients[],
                              int slot)
{
    char notice[MAX_TEXT] = "";

    if (clients[slot].username[0] != '\0') {
        snprintf(notice, sizeof(notice), "%.*s left",
                 MAX_TEXT - (int)sizeof(" left"), clients[slot].username);
    }

    printf("Client disconnected (fd=%d)\n", fds[slot].fd);
    close(fds[slot].fd);
    fds[slot] = (struct pollfd){ .fd = -1 };
    clients[slot] = (struct client){0};

    if (notice[0] != '\0')
        broadcast(fds, clients, slot, notice);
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

            snprintf(client->username, sizeof(client->username), "%s", text);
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
        if (fds[i].fd == -1)
            continue;

        short events = fds[i].revents;

        if (events & POLLIN) {
            if (read_client(fds, clients, i) == -1)
                disconnect_client(fds, clients, i);
        } else if (events & (POLLHUP | POLLERR)) {
            disconnect_client(fds, clients, i);
        }

        if (fds[i].fd != -1 && (events & POLLOUT) &&
            !(events & (POLLHUP | POLLERR))) {
            if (send_pending(&fds[i], &clients[i]) == -1)
                disconnect_client(fds, clients, i);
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