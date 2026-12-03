CC = gcc
CFLAGS = -Wall -Wextra

all: chat-server chat-client

chat-server: chat-server.c
	$(CC) $(CFLAGS) chat-server.c -o chat-server

chat-client: chat-client.c
	$(CC) $(CFLAGS) chat-client.c -o chat-client -lreadline

clean:
	rm -f chat-server chat-client

.PHONY: all clean