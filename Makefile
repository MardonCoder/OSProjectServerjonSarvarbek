CC = gcc
CFLAGS = -Wall -pthread

all: server worker client

server: src/server.c src/protocol.h src/util/net.h src/journal.h
	$(CC) $(CFLAGS) -o server src/server.c

worker: src/worker.c src/protocol.h src/util/net.h
	$(CC) $(CFLAGS) -o worker src/worker.c

client: src/client.c src/protocol.h src/util/net.h
	$(CC) $(CFLAGS) -o client src/client.c

clean:
	rm -f server worker client

test:
	bash tests/run_all.sh
