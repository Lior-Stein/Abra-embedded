# Unix Socket Chat

A multi-client chat in C using a Unix domain socket at `/tmp/chat.sock`.

- The server registers each client using its first message, announces joins and departures, and forwards chat messages to the other connected clients.
- The client uses `poll()` to watch both the keyboard and the socket. It calls non-blocking `recv()` in a loop to read all available data and keeps incomplete messages in a buffer until the rest arrives.
- GNU Readline redraws the prompt and any text already typed when a message arrives. The client exits cleanly on `/quit`, `Ctrl+D`, or server disconnect.

## Build and run

The client requires the GNU Readline development package (`readline-devel` on Oracle Linux).

```bash
gcc -Wall -Wextra chat-server.c -o chat-server
gcc -Wall -Wextra chat-client.c -o chat-client -lreadline
```

Run `./chat-server` in one terminal, then start `./chat-client Naor` and `./chat-client Dan` in two other terminals.