# Project Guidelines (Online 99 - Group 24)

## Build & Environment
- 本專案位於 `unpv13e/poker99/`，透過上層 `../Make.defines` 與 `../libunp.a` 編譯，以其 `CFLAGS` 編譯須零 Error／零 Warning。
- `game_logic.c` / `game_logic.h`（不含 `unp.h`）另須通過 `gcc -std=c99 -Wall -Wextra -pedantic` 零警告。注意：`unp.h` 本身無法在 `-std=c99 -pedantic` 下編譯（`u_char`、`u_int` 等型別未定義），網路程式不適用此規則。
- 每次修改 C 程式碼後，必須執行 `make` 確認零 Error 且無未定義符號。

## Architecture & unpv13e Constraints
- 單行程事件驅動架構，**禁止引入 `epoll` 或 `pthread`**。
- **Wrapper 使用規範（對齊 `PROTOCOL.md §10`）**：
  - 建立與關閉連線階段（`Socket`, `Setsockopt`, `Bind`, `Listen`, `Accept`, `Connect`, `Close`, `Signal`）使用 `unp.h` 大寫包裝函式。
  - **進入主迴圈後的 I/O（`select`, `read`, `writen`）一律改用小寫版本**，嚴禁呼叫會觸發 `err_sys()` 直接終止行程的大寫 `Read`/`Writen`/`Select`：
    - `select()` 回傳 `-1` 且 `errno == EINTR` 時：Client 先檢查 `SIGINT` 旗標，成立則送出 `LEAVE` 後正常結束；其餘情況（含 Parent 的 `SIGCHLD`）`continue` 重新進入 `select()`，不可結束程式。
    - `read()` 回傳 `0` 或 `< 0`（如 `ECONNRESET`）、以及 `writen()` 遇到 `EPIPE` 時，視為該玩家離線並安全清理，絕不可讓整間房崩潰。
    - **廣播途中寫入失敗時不可立即處理**：先標記該玩家為待離線，等整輪廣播結束後再統一呼叫 `gl_player_leave()` 並廣播 `PSTATUS`；禁止在廣播迴圈內直接觸發代打（會遞迴送訊息）。
  - **Server 端禁止使用 `unpv13e` 內建的 `readline()`**（內部使用 `static` 緩衝區且會阻塞等待 `\n`）；必須為每個玩家連線維護獨立的 `inbuf[MAXLINE]` 與 `inlen`，每次 `select()` 醒來僅呼叫一次小寫 `read()` 並以 `\n` 切分完整指令。
- **Parent Server**：`listenfd` 須設 `SO_REUSEADDR` 並設定 `Signal(SIGPIPE, SIG_IGN)`；用 `select()` 接收大廳連線與 `JOIN`，湊滿 4 人或 2~3 人房主輸入 `START` 後 `fork()` 出 Child Server。Parent 在 `fork()` 後必須立刻 `Close()` 該批玩家 `connfd`，並以 `SIGCHLD` + `waitpid(-1, &stat, WNOHANG)` 回收子程序。
- **Child Server**：`fork()` 後立刻 `Close(listenfd)` 並設定 `Signal(SIGPIPE, SIG_IGN)`；用 `select()` 處理房內 2~4 名玩家與 30 秒回合倒數。
- **Timer 實作規範**：禁止依賴 `select()` 修改後的 `timeval` 剩餘值；必須記錄回合結束的絕對時間戳 `turn_deadline = time(NULL) + 30`，每次進入 `select()` 前重算 `tv.tv_sec = turn_deadline - time(NULL)`（若結果 `< 0` 則設為 `0`；`tv.tv_usec = 0`，否則小寫 `select()` 會回傳 `EINVAL`），防止非當前回合玩家誤送輸入重置倒數。
- **斷線與狀態機**：嚴格遵守 `SPEC.md` 與 `PROTOCOL.md` 定義的 `Ctrl+C`（送 `LEAVE`、標記離線並直接淘汰、不再代打）與 `Ctrl+D`（Client 僅將 `STDIN_FILENO` 移出 `select()` 保持連線觀戰、Server 逾時轉 `AUTO_PLAY` 並支援 `RESUME`）規則。
- **模組分離**：純遊戲規則與牌堆邏輯放進 `game_logic.c`（不依賴 `unp.h`），方便獨立單元測試。