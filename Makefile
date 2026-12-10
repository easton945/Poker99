include ../Make.defines

# 純規則模組另以嚴格 C99 旗標編譯（不依賴 unp.h，見 CLAUDE.md）
STRICT_CFLAGS = -std=c99 -Wall -Wextra -pedantic -g -O2

# 網路程式（server / client）完成後加入 PROGS
PROGS =

all:	game_logic.o test_logic ${PROGS}

# 供日後 server / client 連結用：以 Make.defines 的 CFLAGS 編譯
game_logic.o:	game_logic.c game_logic.h
		${CC} ${CFLAGS} -c -o $@ game_logic.c

# 單元測試：直接由原始碼以嚴格旗標編譯，不重用上面的 .o
test_logic:	test_logic.c game_logic.c game_logic.h
		${CC} ${STRICT_CFLAGS} -o $@ test_logic.c game_logic.c

test:	test_logic
		./test_logic

clean:
		rm -f ${PROGS} test_logic ${CLEANFILES}

.PHONY:	all test clean
