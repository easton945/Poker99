include ../Make.defines

STRICT_CFLAGS = -std=c99 -Wall -Wextra -pedantic -g -O2

PROGS =	server client

all:	game_logic.o test_logic ${PROGS}
game_logic.o:	game_logic.c game_logic.h
		${CC} ${CFLAGS} -c -o $@ game_logic.c


server.o:	server.c game_logic.h
		${CC} ${CFLAGS} -c -o $@ server.c

server:	server.o game_logic.o
		${CC} ${CFLAGS} -o $@ server.o game_logic.o ${LIBS}

client.o:	client.c game_logic.h
		${CC} ${CFLAGS} -c -o $@ client.c

client:	client.o game_logic.o
		${CC} ${CFLAGS} -o $@ client.o game_logic.o ${LIBS}

test_logic:	test_logic.c game_logic.c game_logic.h
		${CC} ${STRICT_CFLAGS} -o $@ test_logic.c game_logic.c

test:	test_logic
		./test_logic

e2e:	server client
		python3 test_client.py

clean:
		rm -f ${PROGS} test_logic ${CLEANFILES}

.PHONY:	all test e2e clean
