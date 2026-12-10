# Online 99 通訊協定（Group 24）

> 本文件是 Server 與 Client 之間的**唯一合約**。任何訊息格式的變更都必須先改這份文件，再改程式。
> 遊戲規則細節以 `SPEC.md` 為準；本文件補足 SPEC 未定義的規則判定（見 §8）。
> 對應的 C 資料結構與函式宣告見 `game_logic.h`。

---

## 1. 傳輸層與編碼

| 項目 | 規定 |
|------|------|
| 傳輸 | TCP，單一長連線 |
| 編碼 | 純 ASCII 文字 |
| 訊息邊界 | 一則訊息 = 一行，以 `\n` 結尾。接收端收到 `\r\n` 時須忽略 `\r` |
| 欄位分隔 | 單一空白字元 `' '`；欄位本身不得包含空白 |
| 單行上限 | 含 `\n` 最多 **256 bytes**（`PROTO_MAX_LINE`）。Server 收到超長行時回 `ERROR LINE_TOO_LONG` 並丟棄至下一個 `\n` |
| 關鍵字 | 指令關鍵字一律**大寫**、大小寫敏感（Client 負責把使用者輸入轉成大寫關鍵字） |
| 編號 | 協定上的**座位編號 (seat)** 與**手牌編號 (index)** 一律 **1-based**（seat 1~4、index 1~5）。`game_logic.h` 內部為 0-based，轉換由 `gl_parse_play()` 與 Server 送出訊息時負責 |

### 1.1 接收端實作注意

- TCP 是位元組串流：一次 `read()` 可能只拿到半行，也可能拿到多行。**每個 fd 必須有自己的接收緩衝區**，累積到 `\n` 才切出一則訊息處理。
- 不要在多 fd 的 `select()` 迴圈中混用 `Readline()`（unp 的 `readline` 內部有共用的 static 緩衝區，多連線時會錯亂，且會和 `select()` 的可讀判斷不同步）。
- 送出時一則訊息整行一次寫出。斷線相關的 wrapper 使用限制見 §10。

### 1.2 牌面字串（Card）

```
card  := rank suit
rank  := "A" | "2" | "3" | "4" | "5" | "6" | "7" | "8" | "9" | "10" | "J" | "Q" | "K"
suit  := "S" | "H" | "D" | "C"        (黑桃 / 紅心 / 方塊 / 梅花)
```

範例：`AS`、`7H`、`10D`、`QC`、`KS`。花色不影響規則，只用於顯示。
「沒有牌」以 `NONE` 表示（例如開局時的上一張牌）。

### 1.3 出牌方向（Direction）

| 字串 | 意義 | 座位遞進 |
|------|------|----------|
| `CCW` | 逆時針（**開局預設**） | seat 1 → 2 → 3 → 4 → 1 |
| `CW`  | 順時針 | seat 4 → 3 → 2 → 1 → 4 |

### 1.4 玩家連線狀態（Status）

| 字串 | 遮罩字元 | 意義 |
|------|----------|------|
| `CONNECTED`    | `C` | 正常連線、可輸入 |
| `AUTO_PLAY`    | `A` | 連線中但託管：輪到他時立即代打 |
| `DISCONNECTED` | `D` | 連線異常中斷（未送 `LEAVE`）。永久離線：牌局中存活者會被淘汰 |
| `LEFT`         | `L` | 主動離開（送了 `LEAVE`）。永久離線：牌局中存活者會被淘汰 |

**託管與離線徹底分開**：`AUTO_PLAY` 的 TCP 連線仍在，保留座位、輪到時代打；`DISCONNECTED` / `LEFT` 的連線已關閉，視為永久退出、直接淘汰、不再代打。狀態轉換見 §7。

---

## 2. 訊息總覽

### 2.1 Client → Server

| 指令 | 格式 | 階段 | 說明 |
|------|------|------|------|
| `JOIN`   | `JOIN <nickname>` | 大廳 | 加入大廳。暱稱 1~16 字元，限 `[A-Za-z0-9_]` |
| `START`  | `START` | 大廳 | 房主要求以目前 2~3 人開局 |
| `PLAY`   | `PLAY <index> [<arg>]` | 牌局 | 出第 `<index>` 張手牌，`<arg>` 見 §5 |
| `LEAVE`  | `LEAVE` | 任何 | 主動離線（`Ctrl+C`）。送出後 Client 立即關閉連線，不等待回應 |
| `RESUME` | `RESUME` | 牌局 | 託管中（`AUTO_PLAY`）的玩家恢復為 `CONNECTED`；其他狀態下送出則忽略、不回應 |

### 2.2 Server → Client

| 訊息 | 格式 | 對象 | 送出者 |
|------|------|------|--------|
| `JOINED`    | `JOINED <nickname>` | 該玩家 | Parent |
| `LOBBY`     | `LOBBY <count> <host_nick> [<nick2> ...]` | 大廳全體 | Parent |
| `GAMESTART` | `GAMESTART <n> <your_seat> <nick1> ... <nickN>` | 該玩家（每人 your_seat 不同） | Child |
| `HAND`      | `HAND <card1> ... <cardK>` | **僅該玩家（私訊）** | Child |
| `STATE`     | `STATE <total> <turn_seat> <dir> <last_card> <alive_mask> <time_left> <status_mask>` | 房內全體 | Child |
| `PLAYED`    | `PLAYED <seat> <card> <total> [<arg>]` | 房內全體 | Child |
| `AUTO`      | `AUTO <seat> <reason>` | 房內全體 | Child |
| `PSTATUS`   | `PSTATUS <seat> <status>` | 房內全體 | Child |
| `RESHUFFLE` | `RESHUFFLE <deck_count>` | 房內全體 | Child |
| `ELIM`      | `ELIM <seat> <reason>`（`BUST` / `LEFT` / `DISCONNECTED`） | 房內全體 | Child |
| `GAMEOVER`  | `GAMEOVER <winner_seat> <winner_nick>` | 房內全體 | Child |
| `ERROR`     | `ERROR <code> <message...>` | 出錯的那位玩家 | Parent / Child |
| `INFO`      | `INFO <text...>` | 任意 | Parent / Child |

- 「房內全體」指所有 fd 仍開著的玩家（`CONNECTED` / `AUTO_PLAY`，含已淘汰的觀戰者）。`DISCONNECTED` / `LEFT` 的 fd 已關閉，不再送任何訊息。
- `ERROR` 與 `INFO` 的最後一個欄位是**自由文字**（可含空白，直到行尾），僅供顯示；程式邏輯只能依 `<code>` 判斷。
- Client 遇到不認得的訊息關鍵字時**必須忽略**該行（不可當機），以便日後擴充。

---

## 3. 大廳階段（Parent Server）

### 3.1 加入

```
C: JOIN <nickname>
S: JOINED <nickname>                    (只給該玩家)
S: LOBBY <count> <host_nick> ...        (廣播給大廳所有人，含剛加入者)
```

- 連線建立後 Server **不主動送任何訊息**，等待 Client 送出 `JOIN`。
- `JOIN` 失敗時回 `ERROR`，連線保持，Client 可修改暱稱後重送。
- `LOBBY` 的暱稱依加入順序排列，**第一個就是房主**。

### 3.2 人數同步與離開

- 大廳成員有任何變動（加入、離開）時，Parent 都要對大廳全體重送一次 `LOBBY`。
- 大廳中收到 `LEAVE`、`read()` 回傳 0 或錯誤，一律：`Close()` 該 fd、移出大廳、廣播新的 `LOBBY`。大廳階段**沒有** `DISCONNECTED`/`LEFT` 的區分，也不保留座位。
- 房主離開時，由加入順序下一位遞補為房主（自然反映在 `LOBBY` 的第一個暱稱）。
- Client 在大廳（尚未收到 `GAMESTART`）按 `Ctrl+D` 時，因沒有牌局可觀看，**視同 `Ctrl+C`**：送 `LEAVE` 並結束。

### 3.3 開局

觸發條件（兩者擇一）：

1. 大廳人數達到 **4 人**：Parent 自動開局，不需 `START`。
2. 大廳 2~3 人時，**房主**送出 `START`。

開局流程：

1. Parent `fork()`。
2. **Parent**：`Close()` 這批玩家的 `connfd`、清空大廳。此後 Parent **不得再對這批 fd 寫入任何訊息**。
3. **Child**：`Close(listenfd)`，依大廳順序分配 seat 1~N，所有人狀態為 `CONNECTED`，然後依序送出：
   1. 對每位玩家各送一則 `GAMESTART <n> <your_seat> <nick1> ... <nickN>`
   2. 對每位玩家各送一則 `HAND ...`（5 張）
   3. 廣播 `STATE ...`（第一位出牌者為 seat 1，總點數 0，方向 `CCW`，上一張 `NONE`）

---

## 4. 牌局狀態訊息（Child Server）

### 4.1 `HAND` — 私訊手牌

```
HAND <card1> <card2> <card3> <card4> <card5>
```

- 只送給手牌擁有者。卡牌順序即 `PLAY <index>` 的編號（第一張為 index 1）。
- 送出時機：開局、該玩家每次出牌（含代打）並補牌之後。
- 被淘汰的玩家，以及 `DISCONNECTED` / `LEFT` 的玩家不再收到 `HAND`（`AUTO_PLAY` 仍會收到）。
- 正常情況固定 5 張；Client 須以實際欄位數為準，不可寫死 5。

### 4.2 `STATE` — 公開盤面

```
STATE <total> <turn_seat> <dir> <last_card> <alive_mask> <time_left> <status_mask>
```

| 欄位 | 型別 | 說明 |
|------|------|------|
| `total`       | 0~99 整數 | 目前桌面總點數 |
| `turn_seat`   | 1~N | 當前輪到的出牌者 |
| `dir`         | `CCW` / `CW` | 目前出牌方向 |
| `last_card`   | card / `NONE` | 上一張被打出的牌 |
| `alive_mask`  | N 個 `0`/`1` 字元 | 第 i 個字元代表 seat i 是否存活（未淘汰；爆點與離線都算淘汰），例如 `1101` 表示 seat 3 已淘汰 |
| `time_left`   | 秒數 | 當前出牌者剩餘秒數。`CONNECTED` 者換人時為 `30`；當前出牌者為 `AUTO_PLAY` 時為 `0`（表示即將立即代打） |
| `status_mask` | N 個 `C`/`A`/`D`/`L` 字元 | 第 i 個字元代表 seat i 的連線狀態（§1.4），例如 `CALC`。`D`/`L` 的座位在 `alive_mask` 中必為 `0` |

- 每次「輪到誰」改變之後、以及有玩家因離線被淘汰之後，都會廣播一次 `STATE`，Client 以最新一則為準重新渲染整個盤面。
- Client 收到 `STATE` 時，若 `turn_seat == your_seat` 且自己的狀態是 `C`，才解除出牌鎖定。

### 4.3 `PLAYED` — 出牌事件

```
PLAYED <seat> <card> <total> [<arg>]
```

- `<total>`：結算**後**的總點數（爆點時見 §8 的回溯規則）。
- `<arg>`：與出牌時相同 —— 10/Q 為 `+` 或 `-`；5 為目標 seat；其他牌省略。
- 代打的出牌也用 `PLAYED` 廣播，前面一定緊接一則 `AUTO`（§7.4）。

### 4.4 `RESHUFFLE` — 牌堆重洗

```
RESHUFFLE <deck_count>
```

牌堆抽完、將棄牌堆重洗回牌堆時廣播（不影響總點數）。`deck_count` 為重洗後牌堆張數，僅供顯示。

---

## 5. 出牌指令 `PLAY`

```
PLAY <index>            一般牌（A,2,3,4,6,7,8,9,J,K）
PLAY <index> +          10 或 Q：加點
PLAY <index> -          10 或 Q：減點
PLAY <index> <seat>     5：指定下一位出牌者
```

| 牌 | 需要 arg | 效果 |
|----|----------|------|
| `A` | 否 | +1 |
| `2`,`3`,`6`~`9` | 否 | +點數 |
| `4` | 否 | 迴轉方向（`CCW` ↔ `CW`），總點數不變 |
| `5` | **是：目標 seat** | 下一位出牌者為目標玩家，總點數不變 |
| `10` | **是：`+`/`-`** | ±10 |
| `J` | 否 | Pass，總點數不變 |
| `Q` | **是：`+`/`-`** | ±20 |
| `K` | 否 | 總點數直接設為 99 |

- 不需 arg 的牌如果多帶了 arg → `ERROR BAD_ARG`。
- 合法出牌（含代打）後的訊息順序（同一次處理內連續送出）：
  1. （代打時）廣播 `AUTO <seat> <reason>`
  2. 廣播 `PLAYED`
  3. （若需要）廣播 `RESHUFFLE`
  4. （若爆點）廣播 `ELIM <seat> BUST`
  5. 私訊出牌者新的 `HAND`（若未被淘汰且 fd 仍開著）
  6. 若牌局結束（§7.5）：廣播 `GAMEOVER`；否則廣播 `STATE`

---

## 6. 錯誤 `ERROR`

```
ERROR <code> <message...>
```

收到 `ERROR` 時 Server **不改變任何狀態**：仍是同一位玩家的回合，且**不重置 30 秒倒數**。

| code | 階段 | 觸發條件 |
|------|------|----------|
| `BAD_COMMAND`     | 任何 | 未知關鍵字、欄位數錯誤 |
| `LINE_TOO_LONG`   | 任何 | 單行超過 256 bytes |
| `BAD_NAME`        | 大廳 | 暱稱為空、過長或含非法字元 |
| `NAME_TAKEN`      | 大廳 | 暱稱已被大廳其他人使用 |
| `ALREADY_JOINED`  | 大廳 | 已 JOIN 過又送 JOIN |
| `NOT_JOINED`      | 大廳 | 尚未 JOIN 就送 START / PLAY |
| `NOT_HOST`        | 大廳 | 非房主送 `START` |
| `NOT_ENOUGH_PLAYERS` | 大廳 | 大廳不足 2 人時送 `START` |
| `NOT_PLAYING`     | 大廳 | 在大廳送 `PLAY` / `RESUME` |
| `NOT_YOUR_TURN`   | 牌局 | 非當前回合玩家送 `PLAY` |
| `ELIMINATED`      | 牌局 | 已淘汰（觀戰中）的玩家送 `PLAY` |
| `BAD_INDEX`       | 牌局 | index 不是 1~手牌張數的整數 |
| `MISSING_ARG`     | 牌局 | 10/Q 未帶 `+`/`-`，或 5 未帶目標 seat |
| `BAD_ARG`         | 牌局 | arg 格式錯誤（如 10 帶了 `x`），或不需 arg 的牌帶了 arg |
| `BAD_TARGET`      | 牌局 | 5 的目標 seat 不存在、已淘汰、或是自己 |
| `GAME_IN_PROGRESS`| 牌局 | 牌局中送 `JOIN` / `START` |

- `LEAVE` 永遠不會產生 `ERROR`（Client 送出後就關閉連線，收不到）。
- `RESUME` 在牌局中但自己不是 `AUTO_PLAY` 時直接忽略，不回 `ERROR`。

> Client 端的「觀戰鎖定」只是 UX 優化；Server **必須**自行檢查上表所有條件，不可信任 Client。
> 牌局相關 code 與 `game_logic.h` 的 `GlError` 一一對應，字串由 `gl_error_code()` 產生。

---

## 7. 連線狀態、逾時、離線與淘汰

### 7.1 `Ctrl+C` 與 `Ctrl+D` 的差異

| | `Ctrl+C`（離線） | `Ctrl+D`（停止輸入、繼續觀戰） |
|---|---|---|
| Client 偵測 | `SIGINT` | `stdin` 讀到 `EOF` |
| Client 送出 | `LEAVE\n` | **不送任何訊息** |
| Client 連線 | 關閉 `sockfd` 並結束程式 | **保持** `sockfd`；只把 `STDIN_FILENO` 移出 `select()` 集合 |
| Server 看到 | `LEAVE`（或之後的 `read()` = 0） | 什麼都沒有 |
| Server 狀態 | → `LEFT`（沒收到 `LEAVE` 就斷線則為 `DISCONNECTED`），**牌局中存活者同時淘汰** | 維持 `CONNECTED`，第一次逾時後 → `AUTO_PLAY` |
| 輪到他時 | **不會再輪到**：已淘汰、不代打；離線當下若正輪到他，回合直接順移給下一位存活者 | 第一次：等 30 秒後代打；之後（已 `AUTO_PLAY`）立即代打 |
| 牌局結束 | 收不到 `GAMEOVER`；若因此只剩 1 人存活，該人立即獲勝 | 收到 `GAMEOVER`；標記為不參與下一局發牌 |

> 大廳階段（收到 `GAMESTART` 之前）的 `Ctrl+D` 視同 `Ctrl+C`，見 §3.2。

### 7.2 狀態轉換表（牌局中，Child Server）

| 目前狀態 | 事件 | 新狀態 | Server 動作 |
|----------|------|--------|-------------|
| `CONNECTED` | 自己的回合 30 秒逾時 | `AUTO_PLAY` | 廣播 `PSTATUS <seat> AUTO_PLAY`，再代打（`AUTO <seat> TIMEOUT`） |
| `AUTO_PLAY` | 收到 `RESUME` | `CONNECTED` | 廣播 `PSTATUS <seat> CONNECTED`（下次輪到他時才恢復 30 秒倒數） |
| `CONNECTED` / `AUTO_PLAY` | 收到 `LEAVE` | `LEFT` | `Close()` fd，廣播 `PSTATUS <seat> LEFT`；存活者再淘汰（§7.6） |
| `CONNECTED` / `AUTO_PLAY` | `read()` 回傳 0、`read()` 錯誤（`ECONNRESET` 等）、寫入失敗（`EPIPE`） | `DISCONNECTED` | `Close()` fd，廣播 `PSTATUS <seat> DISCONNECTED`；存活者再淘汰（§7.6） |
| `DISCONNECTED` / `LEFT` | — | （終態） | 本版本不支援重連 |

- 離線（`DISCONNECTED` / `LEFT`）**等於淘汰**：牌局中仍存活的玩家離線時，手牌全部進棄牌堆、`alive_mask` 對應位元變 `0`，**不再代打**。
- 只有 TCP 仍連線的 `AUTO_PLAY` 會保留座位並被代打。
- 已爆點淘汰的觀戰者 `LEAVE` / 斷線時只廣播 `PSTATUS`，不送 `ELIM`、不影響輪轉。
- 離線當下**正好輪到他**時，回合直接順移給目前方向上的下一位存活者（總點數、方向不變）；若新的出牌者是 `CONNECTED`，重新開始 30 秒倒數。

```
            回合逾時                RESUME
CONNECTED ───────────▶ AUTO_PLAY ─────────▶ CONNECTED
    │                      │
    ├── LEAVE ─────────────┼──────────────▶ LEFT          (終態)
    └── read()=0 / 錯誤 ───┴──────────────▶ DISCONNECTED  (終態)
```

### 7.3 30 秒回合倒數

- 每次輪到 `CONNECTED` 玩家時，Child 設定 `turn_deadline = time(NULL) + 30`，並在 `STATE` 帶 `time_left = 30`。
- 輪到 `AUTO_PLAY` 玩家時不設倒數：廣播 `STATE`（`time_left = 0`）後立即代打。（`DISCONNECTED` / `LEFT` 已淘汰，不會輪到。）
- 當前出牌者離線、回合順移給 `CONNECTED` 玩家時，視同新回合：重設 `turn_deadline = time(NULL) + 30`。
- 非當前玩家的任何輸入（包含被 `ERROR` 拒絕的 `PLAY`、`RESUME`）**都不會**重置倒數；當前玩家送出非法 `PLAY` 也不會重置。

### 7.4 代打 `AUTO`

```
AUTO <seat> <reason>
```

| reason | 觸發 |
|--------|------|
| `TIMEOUT`      | `CONNECTED` 玩家 30 秒逾時（同時轉為 `AUTO_PLAY`） |
| `AUTO_PLAY`    | 輪到已託管的玩家 |

> 只有仍連線的玩家會被代打；`DISCONNECTED` / `LEFT` 直接淘汰，因此沒有對應的 `AUTO` reason。

代打選牌規則見 §8.3；`AUTO` 之後的訊息順序同 §5。

### 7.5 淘汰與牌局結束

```
ELIM <seat> <reason>
GAMEOVER <winner_seat> <winner_nick>
```

| reason | 觸發 |
|--------|------|
| `BUST`         | 出牌（含代打被迫打出爆點牌）後總點數 > 99 |
| `LEFT`         | 存活中的玩家送出 `LEAVE`（`Ctrl+C`） |
| `DISCONNECTED` | 存活中的玩家 `read()` = 0 / 錯誤、或寫入失敗 |

- 因 `BUST` 淘汰但仍連線的玩家成為**觀戰者**：繼續收到所有廣播，但不再收到 `HAND`，送 `PLAY` 會得到 `ERROR ELIMINATED`。`LEFT` / `DISCONNECTED` 淘汰者的 fd 已關閉，收不到任何訊息。
- 牌局結束條件（每次出牌、狀態變更後**立即**檢查）：
  1. 存活者只剩 1 人（不論他是 `CONNECTED` 或 `AUTO_PLAY`）→ `GAMEOVER <seat> <nick>`。例如三人局兩人先後 `Ctrl+C`，第三人當場獲勝。
  2. 存活者仍有 2 人以上但**全部是 `AUTO_PLAY`**（沒有任何 `CONNECTED` 玩家）→ `GAMEOVER 0 NONE`（無勝者），避免全由代打互打的無限迴圈。
- 送出 `GAMEOVER` 後 Child 關閉所有玩家連線並 `exit()`。所有 fd 都已關閉（無人可通知）時，Child 直接 `exit()`。
- 結算時狀態不是 `CONNECTED` 的玩家會被標記 `sit_out_next`（不參與下一局發牌）。本版本一個 Child 只打一局，此旗標保留給日後「再來一局」功能使用。
- Client 收到 `GAMEOVER` 後顯示結果，讀到 socket `EOF` 即結束程式（`Ctrl+D` 觀戰者也是在這時結束）。

### 7.6 離線淘汰的訊息順序

牌局中存活的玩家送 `LEAVE`、或被偵測到斷線時（同一次處理內連續送出）：

1. `Close()` fd，呼叫 `gl_player_leave()`（淘汰；若他是當前出牌者則順移回合；立即判定勝負）
2. 廣播 `PSTATUS <seat> LEFT|DISCONNECTED`
3. 廣播 `ELIM <seat> LEFT|DISCONNECTED`
4. 若只剩 1 人存活（或剩下的全部託管）：廣播 `GAMEOVER`；否則廣播 `STATE`（回合若有順移，`turn_seat` 即為新的出牌者）

廣播途中寫入失敗的玩家同樣先標記，等該輪廣播結束後才依上述順序處理（§10）。

### 7.7 Child Server 主迴圈（參考）

```
for (;;) {
    /* 1. 當前玩家為 AUTO_PLAY：不進 select，直接代打（可能連續多人） */
    while (room.phase == ROOM_PLAYING && gl_should_auto_play_now(&room)) {
        gl_auto_play(&room, gl_auto_reason_for(cur_status), &res);
        broadcast AUTO / PLAYED / ... / STATE or GAMEOVER;
        if (輪到 CONNECTED 玩家) turn_deadline = time(NULL) + 30;
    }
    if (room.phase != ROOM_PLAYING) break;

    /* 2. 依絕對時間重算 timeout（CLAUDE.md Timer 規範） */
    tv.tv_sec = turn_deadline - time(NULL); if (tv.tv_sec < 0) tv.tv_sec = 0;
    tv.tv_usec = 0;
    n = select(maxfd + 1, &rset, NULL, NULL, &tv);

    /* 3. 逾時：標記 AUTO_PLAY → PSTATUS → 檢查結束條件 → 代打(TIMEOUT) */
    /* 4. 可讀的 fd：read() 0/錯誤 → DISCONNECTED；LEAVE → LEFT（皆依 §7.6 淘汰）；RESUME；PLAY */
}
送出 GAMEOVER（若尚未送）、Close 所有 fd、exit(0);
```

---

## 8. 規則判定細節（SPEC 未明定、本合約補充）

1. **總點數下限**：10/Q 減點後低於 0 時，總點數設為 **0**（不會因此淘汰）。
2. **爆點回溯**：出牌後總點數 > 99 時，該玩家淘汰；**總點數回到出牌前的值**，被打出的牌仍進棄牌堆並成為 `last_card`，下一位玩家從原本的總點數接續。
   `PLAYED` 的 `<total>` 欄位即為回溯後的值。
3. **代打選牌**（逾時、託管共用）：從手牌 index 1 開始依序找第一張「安全牌」（打出後 ≤ 99）：
   - 10 / Q 一律選 `-`（因此必為安全牌）
   - 5 的目標選「目前方向上的下一位存活玩家」
   - 4 / J / K 一律安全
   找不到安全牌時強制打出 index 1，觸發 §8.2 爆點淘汰。
4. **5 的目標**：必須是存活中且**不是自己**的玩家（託管中的玩家可以被指定；離線者已淘汰，不可指定）。
5. **4 在 2 人局**：方向照常反轉（`STATE` 的 `dir` 會改變），但下一位仍是另一位玩家。
6. **J (Pass)**：總點數不變，輪到目前方向上的下一位存活玩家。
7. **下一位出牌者**：一律跳過已淘汰座位（含離線淘汰者）；**不**跳過託管的座位（輪到時代打）。
8. **補牌**：出牌後立刻從牌堆補 1 張；牌堆空了先把棄牌堆洗回牌堆（廣播 `RESHUFFLE`）。被淘汰者（爆點或離線）不補牌，其手牌全部進棄牌堆。託管者照常補牌。

---

## 9. 完整範例

以下 `>` 為 Client 送出、`<` 為 Server 送出。

### 9.1 三人局：逾時託管、RESUME、Ctrl+C

三人：alice、bob、carol。

```
# --- 大廳（Parent）---
alice> JOIN alice
alice< JOINED alice
alice< LOBBY 1 alice
bob  > JOIN bob
bob  < JOINED bob
all  < LOBBY 2 alice bob
bob  > START
bob  < ERROR NOT_HOST only the host can start the game
carol> JOIN carol
carol< JOINED carol
all  < LOBBY 3 alice bob carol
alice> START

# --- fork 之後（Child）---
alice< GAMESTART 3 1 alice bob carol
bob  < GAMESTART 3 2 alice bob carol
carol< GAMESTART 3 3 alice bob carol
alice< HAND 7H QS 4D 5C KH
bob  < HAND 9S 10C AD JD 3H
carol< HAND 2C 6D 8S QH 5S
all  < STATE 0 1 CCW NONE 111 30 CCC

bob  > PLAY 1
bob  < ERROR NOT_YOUR_TURN it is not your turn

alice> PLAY 2
alice< ERROR MISSING_ARG Q requires + or -
alice> PLAY 2 +
all  < PLAYED 1 QS 20 +
alice< HAND 7H 4D 5C KH 6S
all  < STATE 20 2 CCW QS 111 30 CCC

bob  > PLAY 2 -
all  < PLAYED 2 10C 10 -
bob  < HAND 9S AD JD 3H 8H
all  < STATE 10 3 CCW 10C 111 30 CCC

carol> PLAY 5 1
all  < PLAYED 3 5S 10 1
carol< HAND 2C 6D 8S QH 4S
all  < STATE 10 1 CCW 5S 111 30 CCC

alice> PLAY 4
all  < PLAYED 1 KH 99
alice< HAND 7H 4D 5C 6S 2D
all  < STATE 99 2 CCW KH 111 30 CCC

# bob 30 秒未出牌 → 轉為託管，代打第一張安全牌 JD (index 3)
all  < PSTATUS 2 AUTO_PLAY
all  < AUTO 2 TIMEOUT
all  < PLAYED 2 JD 99
bob  < HAND 9S AD 3H 8H 7C
all  < STATE 99 3 CCW JD 111 30 CAC

# bob 回到鍵盤前打字，Client 發現自己是 A，先送 RESUME
bob  > RESUME
all  < PSTATUS 2 CONNECTED

carol> PLAY 1
all  < PLAYED 3 2C 99
all  < ELIM 3 BUST
all  < STATE 99 1 CCW 2C 110 30 CCC

alice> PLAY 2
all  < PLAYED 1 4D 99
alice< HAND 7H 5C 6S 2D JS
all  < STATE 99 2 CW 4D 110 30 CCC

# 輪到 bob，bob 按 Ctrl+C：Client 送 LEAVE 後關閉連線
bob  > LEAVE
# bob 永久離線 → 直接淘汰、不代打；carol 先前已爆點，存活者只剩 alice → alice 立即獲勝
all  < PSTATUS 2 LEFT
all  < ELIM 2 LEFT
all  < GAMEOVER 1 alice
(Child 關閉所有連線並結束；carol 是觀戰者，也收到 GAMEOVER)
```

（`all` 指當下 fd 仍開著的玩家；bob 送出 `LEAVE` 後就收不到後續訊息。）

### 9.2 兩人局：Ctrl+D 觀戰

dave (seat 1)、erin (seat 2)。輪到 erin 時，erin 按了 `Ctrl+D`。

```
all  < STATE 40 2 CCW 7H 11 30 CC
# erin 的 Client：stdin EOF → 停止讀鍵盤，不送任何訊息，sockfd 保持開啟
(30 秒後)
all  < PSTATUS 2 AUTO_PLAY
all  < AUTO 2 TIMEOUT
all  < PLAYED 2 10S 30 -
erin < HAND ...
all  < STATE 30 1 CCW 10S 11 30 CA

dave > PLAY 1
all  < PLAYED 1 9C 39
dave < HAND ...
all  < STATE 39 2 CCW 9C 11 0 CA      ← erin 已託管，time_left = 0
all  < AUTO 2 AUTO_PLAY               ← 立即代打，不等 30 秒
all  < PLAYED 2 ...
...
all  < GAMEOVER 1 dave                ← erin 仍連線，看得到結算畫面
(Child 關閉連線 → erin 的 Client 讀到 socket EOF 後結束)
```

> 沒有 arg 的訊息直接以 `\n` 結尾，行尾**不可**留空白，例如 `PLAYED 1 KH 99\n`。

---

## 10. 斷線處理的實作注意（unp wrapper 限制）

unp 的 wrapper 遇到錯誤會呼叫 `err_sys()` 直接結束**整個行程**，在下列地方必須改用原始系統呼叫並自行處理錯誤：

| 位置 | 不可用 | 改用 | 原因 |
|------|--------|------|------|
| Server 讀玩家 fd | `Read()` | `read()`：`0` 或 `<0`（`EINTR` 除外）→ `DISCONNECTED` | `ECONNRESET` 會讓 `Read()` 結束整個 Child，全房間一起斷 |
| Server 寫玩家 fd | `Writen()` | `writen()`：回傳 `!= len` → `DISCONNECTED` | 對已斷線的對端寫入會 `EPIPE`。Child 開頭需 `Signal(SIGPIPE, SIG_IGN)`，否則 `SIGPIPE` 直接殺掉 Child |
| Client 主迴圈 | `Select()` | `select()`：`< 0 && errno == EINTR` → 檢查 `SIGINT` 旗標 | 有 `SIGINT` handler 時 `select()` 會以 `EINTR` 返回（Linux 上 `select` 不受 `SA_RESTART` 自動重啟） |
| Parent 主迴圈 | `Select()` | `select()`：`EINTR` 時 `continue` | 同理，`SIGCHLD` 會打斷 Parent 的 `select()` |

- **廣播中途發現寫入失敗**：不要在廣播迴圈裡直接觸發代打（會遞迴送訊息）。先把該玩家標記為待處理，廣播完再統一呼叫 `gl_player_leave()`，並依 §7.6 廣播 `PSTATUS`、`ELIM`，再 `GAMEOVER` 或 `STATE`。
- **Client `SIGINT`**：handler 內只做 `got_sigint = 1;`（`static volatile sig_atomic_t`）。主迴圈 `select()` 返回後檢查旗標：`writen(sockfd, "LEAVE\n", 6)`（忽略錯誤）→ `close(sockfd)` → `exit(0)`。另一種做法是 handler 內直接 `write(sockfd, "LEAVE\n", 6); _exit(0);`（兩者都是 async-signal-safe）。尚未 `JOIN` 時直接結束即可。
- **Client `Ctrl+D`**：建議用 `read(STDIN_FILENO, ...)` 回傳 `0` 判斷 `EOF`；若用 `fgets() == NULL`，注意 stdio 緩衝會和 `select()` 的可讀判斷不同步（UNPv1 §6.5）。偵測到後 `FD_CLR(STDIN_FILENO, &allset)`、設 `stdin_eof = 1`，之後只讀 `sockfd`。
