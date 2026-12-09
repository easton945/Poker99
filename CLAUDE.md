# Project Guidelines (Online 99 - Group 24)

## Build & Environment
- 本專案位於 `unpv13e/poker99/`，透過上層 `../Make.defines` 與 `../libunp.a` 編譯。
- 每次修改 C 程式碼後，必須執行 `make` 確認零 Error 且無未定義符號。

## Architecture & unpv13e Constraints
- 嚴格使用 `unp.h` 包裝函式（`Socket`, `Bind`, `Listen`, `Accept`, `Select`, `Read`, `Writen`, `Close`, `Signal`），禁止引入 `epoll` 或 `pthread`。
- **Parent Server**：用 `select()` 接收大廳玩家連線與暱稱；湊滿開局人數後 `fork()` 出 Child Server。Parent 在 `fork()` 後必須立刻 `Close()` 該批玩家 `connfd`，並以 `SIGCHLD` + `waitpid(-1, &stat, WNOHANG)` 回收子程序。
- **Child Server**：`fork()` 後立刻 `Close(listenfd)`，用 `select()` 處理該房間 2~4 名玩家與 30 秒回合倒數。
- **Timer 實作規範**：禁止直接依賴 `select()` 修改後的 `timeval` 剩餘值；必須記錄回合結束的絕對時間戳 `turn_deadline = time(NULL) + 30`，每次進入 `select()` 前重算 `tv.tv_sec = turn_deadline - time(NULL)`，防止非當前回合玩家誤送輸入重置倒數。
- **模組分離**：純遊戲規則與牌堆邏輯放進 `game_logic.c`（不依賴 `unp.h`），方便獨立單元測試。
