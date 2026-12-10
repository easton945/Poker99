include ../Make.defines

# 純規則模組另以嚴格 C99 旗標編譯（不依賴 unp.h，見 CLAUDE.md）
STRICT_CFLAGS = -std=c99 -Wall -Wextra -pedantic -g -O2

# 網路程式（client 完成後加入 PROGS）
PROGS =	server

all:	game_logic.o test_logic ${PROGS}

# 供日後 server / client 連結用：以 Make.defines 的 CFLAGS 編譯
game_logic.o:	game_logic.c game_logic.h
		${CC} ${CFLAGS} -c -o $@ game_logic.c

# Server：Parent 大廳 + fork 後的 Child 房間，連結 game_logic.o
server.o:	server.c game_logic.h
		${CC} ${CFLAGS} -c -o $@ server.c

server:	server.o game_logic.o
		${CC} ${CFLAGS} -o $@ server.o game_logic.o ${LIBS}

# 單元測試：直接由原始碼以嚴格旗標編譯，不重用上面的 .o
test_logic:	test_logic.c game_logic.c game_logic.h
		${CC} ${STRICT_CFLAGS} -o $@ test_logic.c game_logic.c

test:	test_logic
		./test_logic

clean:
		rm -f ${PROGS} test_logic ${CLEANFILES}

.PHONY:	all test clean
