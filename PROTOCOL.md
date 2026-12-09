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

- TCP 是位元組串流：一次 `Read()` 可能只拿到半行，也可能拿到多行。**每個 fd 必須有自己的接收緩衝區**，累積到 `\n` 才切出一則訊息處理。
- 不要在多 fd 的 `select()` 迴圈中混用 `Readline()`（unp 的 `readline` 內部有共用的 static 緩衝區，多連線時會錯亂，且會和 `select()` 的可讀判斷不同步）。
- 送出時一則訊息用一次 `Writen()` 整行寫出。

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

---

## 2. 訊息總覽

### 2.1 Client → Server

| 指令 | 格式 | 階段 | 說明 |
|------|------|------|------|
| `JOIN`  | `JOIN <nickname>` | 大廳 | 加入大廳。暱稱 1~16 字元，限 `[A-Za-z0-9_]` |
| `START` | `START` | 大廳 | 房主要求以目前 2~3 人開局 |
| `PLAY`  | `PLAY <index> [<arg>]` | 牌局 | 出第 `<index>` 張手牌，`<arg>` 見 §5 |
| `QUIT`  | `QUIT` | 任何 | 主動離開，Server 視同斷線（EOF）處理 |

### 2.2 Server → Client

| 訊息 | 格式 | 對象 | 送出者 |
|------|------|------|--------|
| `JOINED`    | `JOINED <nickname>` | 該玩家 | Parent |
| `LOBBY`     | `LOBBY <count> <host_nick> [<nick2> ...]` | 大廳全體 | Parent |
| `GAMESTART` | `GAMESTART <n> <your_seat> <nick1> ... <nickN>` | 該玩家（每人 your_seat 不同） | Child |
| `HAND`      | `HAND <card1> ... <cardK>` | **僅該玩家（私訊）** | Child |
| `STATE`     | `STATE <total> <turn_seat> <dir> <last_card> <alive_mask> <time_left>` | 房內全體 | Child |
| `PLAYED`    | `PLAYED <seat> <card> <total> [<arg>]` | 房內全體 | Child |
| `TIMEOUT`   | `TIMEOUT <seat>` | 房內全體 | Child |
| `RESHUFFLE` | `RESHUFFLE <deck_count>` | 房內全體 | Child |
| `ELIM`      | `ELIM <seat> <reason>` | 房內全體 | Child |
| `GAMEOVER`  | `GAMEOVER <winner_seat> <winner_nick>` | 房內全體 | Child |
| `ERROR`     | `ERROR <code> <message...>` | 出錯的那位玩家 | Parent / Child |
| `INFO`      | `INFO <text...>` | 任意 | Parent / Child |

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

### 3.2 人數同步

大廳成員有任何變動（加入、斷線）時，Parent 都要對大廳全體重送一次 `LOBBY`。
房主斷線時，由加入順序下一位遞補為房主（自然反映在 `LOBBY` 的第一個暱稱）。

### 3.3 開局

觸發條件（兩者擇一）：

1. 大廳人數達到 **4 人**：Parent 自動開局，不需 `START`。
2. 大廳 2~3 人時，**房主**送出 `START`。

開局流程：

1. Parent `fork()`。
2. **Parent**：`Close()` 這批玩家的 `connfd`、清空大廳。此後 Parent **不得再對這批 fd 寫入任何訊息**。
3. **Child**：`Close(listenfd)`，依大廳順序分配 seat 1~N，然後依序送出：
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
- 送出時機：開局、該玩家每次出牌（含逾時自動出牌）並補牌之後。
- 被淘汰的玩家不再收到 `HAND`。
- 正常情況固定 5 張；Client 須以實際欄位數為準，不可寫死 5。

### 4.2 `STATE` — 公開盤面

```
STATE <total> <turn_seat> <dir> <last_card> <alive_mask> <time_left>
```

| 欄位 | 型別 | 說明 |
|------|------|------|
| `total`      | 0~99 整數 | 目前桌面總點數 |
| `turn_seat`  | 1~N | 當前輪到的出牌者 |
| `dir`        | `CCW` / `CW` | 目前出牌方向 |
| `last_card`  | card / `NONE` | 上一張被打出的牌 |
| `alive_mask` | N 個字元的 `0`/`1` 字串 | 第 i 個字元代表 seat i 是否存活，例如 `1101` 表示 seat 3 已淘汰 |
| `time_left`  | 秒數 | 當前出牌者剩餘秒數（換人時為 `30`） |

- 每次「輪到誰」改變之後都會廣播一次 `STATE`，Client 以最新一則為準重新渲染整個盤面。
- Client 收到 `STATE` 時，若 `turn_seat == your_seat` 才解除出牌鎖定。

### 4.3 `PLAYED` — 出牌事件

```
PLAYED <seat> <card> <total> [<arg>]
```

- `<total>`：結算**後**的總點數（爆點時見 §8 的回溯規則）。
- `<arg>`：與出牌時相同 —— 10/Q 為 `+` 或 `-`；5 為目標 seat；其他牌省略。
- 逾時自動出牌也用 `PLAYED` 廣播，前面會先有一則 `TIMEOUT`。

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
- 合法出牌後的訊息順序（同一次處理內連續送出）：
  1. 廣播 `PLAYED`
  2. （若需要）廣播 `RESHUFFLE`
  3. （若爆點）廣播 `ELIM <seat> BUST`
  4. 私訊出牌者新的 `HAND`（若未被淘汰）
  5. 若只剩 1 人存活：廣播 `GAMEOVER`；否則廣播 `STATE`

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
| `NOT_PLAYING`     | 大廳 | 在大廳送 `PLAY` |
| `NOT_YOUR_TURN`   | 牌局 | 非當前回合玩家送 `PLAY` |
| `ELIMINATED`      | 牌局 | 已淘汰（觀戰中）的玩家送 `PLAY` |
| `BAD_INDEX`       | 牌局 | index 不是 1~手牌張數的整數 |
| `MISSING_ARG`     | 牌局 | 10/Q 未帶 `+`/`-`，或 5 未帶目標 seat |
| `BAD_ARG`         | 牌局 | arg 格式錯誤（如 10 帶了 `x`），或不需 arg 的牌帶了 arg |
| `BAD_TARGET`      | 牌局 | 5 的目標 seat 不存在、已淘汰、或是自己 |
| `GAME_IN_PROGRESS`| 牌局 | 牌局中送 `JOIN` / `START` |

> Client 端的「觀戰鎖定」只是 UX 優化；Server **必須**自行檢查上表所有條件，不可信任 Client。
> 牌局相關 code 與 `game_logic.h` 的 `GlError` 一一對應，字串由 `gl_error_code()` 產生。

---

## 7. 逾時、斷線與淘汰

### 7.1 30 秒回合倒數

- 每次輪到新玩家時，Child 設定 `turn_deadline = time(NULL) + 30`，並在 `STATE` 帶 `time_left = 30`。
- 非當前玩家的任何輸入（包含被 `ERROR` 拒絕的 `PLAY`）**都不會**重置倒數；當前玩家送出非法 `PLAY` 也不會重置。
- 逾時時 Child 代為出牌（規則見 §8.3），並依序送出：

```
TIMEOUT <seat>
PLAYED <seat> <card> <total> [<arg>]
(ELIM <seat> BUST)                 ← 僅當被迫打出爆點牌
HAND ...                           ← 私訊，未淘汰時
STATE ... / GAMEOVER ...
```

### 7.2 斷線（EOF / `QUIT` / `Read` 錯誤）

- **大廳中**：Parent 關閉該 fd、移出大廳，廣播新的 `LOBBY`。
- **牌局中**：Child 立刻 `Close()` 該 fd，將其手牌放入棄牌堆，並廣播：

```
ELIM <seat> DISCONNECT
STATE ...                          ← 若斷線者是當前玩家，turn_seat 換下一位且 time_left = 30
GAMEOVER ...                       ← 若存活者只剩 1 人（取代 STATE）
```

- 已被淘汰（觀戰中）的玩家斷線時，只需關閉 fd，不需廣播 `ELIM`（他已經淘汰過了）。

### 7.3 淘汰 `ELIM`

```
ELIM <seat> <reason>
```

| reason | 意義 |
|--------|------|
| `BUST`       | 出牌後總點數超過 99（包含逾時被迫打出爆點牌） |
| `DISCONNECT` | 斷線、`Ctrl+D` 或 `QUIT` |

被淘汰但仍連線的玩家成為**觀戰者**：繼續收到所有廣播（`STATE`/`PLAYED`/...），但不再收到 `HAND`，送 `PLAY` 會得到 `ERROR ELIMINATED`。

### 7.4 結束 `GAMEOVER`

```
GAMEOVER <winner_seat> <winner_nick>
```

存活者剩 1 人時廣播。送出後 Child 關閉所有玩家連線並 `exit()`；Client 收到後顯示結果，讀到 EOF 即結束程式。

---

## 8. 規則判定細節（SPEC 未明定、本合約補充）

1. **總點數下限**：10/Q 減點後低於 0 時，總點數設為 **0**（不會因此淘汰）。
2. **爆點回溯**：出牌後總點數 > 99 時，該玩家淘汰；**總點數回到出牌前的值**，被打出的牌仍進棄牌堆並成為 `last_card`，下一位玩家從原本的總點數接續。
   `PLAYED` 的 `<total>` 欄位即為回溯後的值。
3. **逾時自動出牌**：從手牌 index 1 開始依序找第一張「安全牌」（打出後 ≤ 99）：
   - 10 / Q 一律選 `-`（因此必為安全牌）
   - 5 的目標選「目前方向上的下一位存活玩家」
   - 4 / J / K 一律安全
   找不到安全牌時強制打出 index 1，觸發 §8.2 爆點淘汰。
4. **5 的目標**：必須是存活中且**不是自己**的玩家。
5. **4 在 2 人局**：方向照常反轉（`STATE` 的 `dir` 會改變），但下一位仍是另一位玩家。
6. **J (Pass)**：總點數不變，輪到目前方向上的下一位存活玩家。
7. **下一位出牌者**：一律跳過已淘汰座位。
8. **補牌**：出牌後立刻從牌堆補 1 張；牌堆空了先把棄牌堆洗回牌堆（廣播 `RESHUFFLE`）。被淘汰者不補牌，其手牌全部進棄牌堆。

---

## 9. 完整範例

以下 `>` 為 Client 送出、`<` 為 Server 送出。三人：alice、bob、carol。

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
all  < STATE 0 1 CCW NONE 111 30

bob  > PLAY 1
bob  < ERROR NOT_YOUR_TURN it is not your turn

alice> PLAY 2
alice< ERROR MISSING_ARG Q requires + or -
alice> PLAY 2 +
all  < PLAYED 1 QS 20 +
alice< HAND 7H 4D 5C KH 6S
all  < STATE 20 2 CCW QS 111 30

bob  > PLAY 2 -
all  < PLAYED 2 10C 10 -
bob  < HAND 9S AD JD 3H 8H
all  < STATE 10 3 CCW 10C 111 30

carol> PLAY 5 1
all  < PLAYED 3 5S 10 1
carol< HAND 2C 6D 8S QH 4S
all  < STATE 10 1 CCW 5S 111 30

alice> PLAY 4
all  < PLAYED 1 KH 99
alice< HAND 7H 4D 5C 6S 2D
all  < STATE 99 2 CCW KH 111 30

# bob 30 秒未出牌：手牌 9S AD JD 3H 8H，第一張安全牌是 JD (index 3)
all  < TIMEOUT 2
all  < PLAYED 2 JD 99
bob  < HAND 9S AD 3H 8H 7C
all  < STATE 99 3 CCW JD 111 30

carol> PLAY 1
all  < PLAYED 3 2C 99
all  < ELIM 3 BUST
all  < STATE 99 1 CCW 2C 110 30

alice> PLAY 2
all  < PLAYED 1 4D 99
alice< HAND 7H 5C 6S 2D JS
all  < STATE 99 2 CW 4D 110 30

# bob 按 Ctrl+D
all  < ELIM 2 DISCONNECT
all  < GAMEOVER 1 alice
(Server 關閉所有連線)
```

> 沒有 arg 的訊息直接以 `\n` 結尾，行尾**不可**留空白，例如 `PLAYED 1 KH 99\n`。
