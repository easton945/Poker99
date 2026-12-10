/*
 * game_logic.h -- Online 99 純遊戲邏輯介面（Group 24）
 *
 * 規範：
 *   - 本模組不得 #include "unp.h"，也不做任何 socket / select / 時間相關 I/O，
 *     以便在沒有網路的情況下撰寫單元測試。
 *   - 所有座位 (seat) 與手牌編號 (hand index) 在本模組內一律 0-based；
 *     協定 (PROTOCOL.md) 上是 1-based。轉換點只有兩處：
 *       (1) gl_parse_play()      把 Client 的 "PLAY ..." 參數轉成 0-based
 *       (2) Server 組訊息時自行 +1
 *   - 規則判定細節以 PROTOCOL.md §8 為準；連線狀態機見 PROTOCOL.md §7。
 *   - 亂數使用 rand()；Server 啟動時呼叫一次 srand()，測試可 srand(固定值) 重現結果。
 */
#ifndef GAME_LOGIC_H
#define GAME_LOGIC_H

#include <stddef.h>     /* size_t */

/* ------------------------------------------------------------------ */
/* 常數                                                                */
/* ------------------------------------------------------------------ */

#define GL_MAX_PLAYERS      4
#define GL_MIN_PLAYERS      2
#define GL_HAND_SIZE        5
#define GL_DECK_SIZE        52
#define GL_BUST_LIMIT       99      /* total > 99 即爆點 */
#define GL_TURN_TIMEOUT     30      /* 秒；計時由 Child Server 負責 */
#define GL_NICK_MAX         16      /* 暱稱最大字元數（不含 '\0'） */
#define GL_CARD_STR_MAX     4       /* "10H" + '\0' */
#define PROTO_MAX_LINE      256     /* 單行訊息上限（含 '\n'） */
#define GL_RECONNECT_GRACE  0       /* 斷線重連寬限秒數；0 = 本版本不支援重連 */

/* gl_check_winner() 的特殊回傳值 */
#define GL_GAME_CONTINUES   (-1)    /* 牌局繼續 */
#define GL_NO_WINNER        (-2)    /* 牌局結束但無勝者（存活者中已無 CONNECTED） */

/* 牌面點數 rank：1=A, 2~10, 11=J, 12=Q, 13=K；0 代表「沒有牌」 */
#define GL_RANK_NONE        0
#define GL_RANK_A           1
#define GL_RANK_J           11
#define GL_RANK_Q           12
#define GL_RANK_K           13

/* ------------------------------------------------------------------ */
/* 基本型別                                                            */
/* ------------------------------------------------------------------ */

typedef enum {
    SUIT_S = 0,     /* 黑桃 Spades   */
    SUIT_H = 1,     /* 紅心 Hearts   */
    SUIT_D = 2,     /* 方塊 Diamonds */
    SUIT_C = 3      /* 梅花 Clubs    */
} Suit;

typedef struct {
    unsigned char rank;     /* GL_RANK_NONE 或 1~13 */
    unsigned char suit;     /* Suit */
} Card;

/* 牌堆 / 棄牌堆：cards[0 .. count-1]，頂端為 cards[count-1] */
typedef struct {
    Card cards[GL_DECK_SIZE];
    int  count;
} CardPile;

/* 出牌方向；數值即為 seat 遞進量 */
typedef enum {
    DIR_CCW = +1,   /* 逆時針（預設）：seat 0 -> 1 -> 2 -> 3 */
    DIR_CW  = -1    /* 順時針：        seat 3 -> 2 -> 1 -> 0 */
} Direction;

typedef enum {
    ROOM_WAITING  = 0,  /* 大廳等待中（Parent 使用） */
    ROOM_PLAYING  = 1,  /* 牌局進行中（Child 使用）  */
    ROOM_FINISHED = 2   /* 已分出勝負                */
} RoomPhase;

/* 淘汰原因，對應 PROTOCOL.md 的 ELIM <seat> <reason>。
 * 爆點（BUST）以外，永久離線（LEFT / DISCONNECTED）也視為淘汰。 */
typedef enum {
    ELIM_NONE         = 0,
    ELIM_BUST         = 1,  /* "BUST"：出牌後總點數 > 99 */
    ELIM_LEFT         = 2,  /* "LEFT"：Ctrl+C 送出 LEAVE */
    ELIM_DISCONNECTED = 3   /* "DISCONNECTED"：TCP 斷線（read()=0 / 錯誤 / EPIPE） */
} ElimReason;

/* 玩家連線狀態（PROTOCOL.md §1.4 / §7.2）。
 * 「託管」與「永久離線」徹底分開：
 *   - AUTO_PLAY：TCP 仍連線（逾時或 Ctrl+D），保留座位、輪到時立即代打。
 *   - LEFT / DISCONNECTED：永久退出，牌局中存活的玩家會被直接淘汰、不再代打。
 *
 *            回合逾時                RESUME
 * CONNECTED ───────────▶ AUTO_PLAY ─────────▶ CONNECTED
 *     │                      │
 *     ├── LEAVE ─────────────┼──────────────▶ LEFT          (終態)
 *     └── read()=0 / 錯誤 ───┴──────────────▶ DISCONNECTED  (終態)
 */
typedef enum {
    PLAYER_CONNECTED    = 0,    /* 'C' 正常連線、可輸入；輪到時等 30 秒 */
    PLAYER_AUTO_PLAY    = 1,    /* 'A' 連線中但託管（逾時過一次或 Ctrl+D）；輪到時立即代打 */
    PLAYER_DISCONNECTED = 2,    /* 'D' 連線異常中斷（未送 LEAVE）；fd 已關閉，牌局中即淘汰 */
    PLAYER_LEFT         = 3     /* 'L' 主動 LEAVE（Ctrl+C）；fd 已關閉，牌局中即淘汰 */
} PlayerStatus;

/* 代打原因，對應 PROTOCOL.md 的 AUTO <seat> <reason>。
 * 只有仍連線的玩家會被代打；離線者直接淘汰，沒有對應的代打原因。 */
typedef enum {
    AUTO_REASON_TIMEOUT      = 0,   /* "TIMEOUT"：CONNECTED 玩家逾時 */
    AUTO_REASON_AUTO_PLAY    = 1    /* "AUTO_PLAY"：輪到託管玩家 */
} AutoReason;

typedef struct {
    char         nick[GL_NICK_MAX + 1];
    int          fd;            /* 本模組不使用；供 Server 綁定連線。DISCONNECTED/LEFT 後為 -1 */
    Card         hand[GL_HAND_SIZE];
    int          hand_count;
    int          alive;         /* 1 = 仍在牌局中；0 = 已淘汰（爆點者可能仍在觀戰；離線者已不在） */
    ElimReason   elim_reason;
    PlayerStatus status;        /* 連線狀態，見上方狀態機 */
    int          sit_out_next;  /* 1 = 不參與下一局發牌（進入 AUTO_PLAY / 離線時設為 1，
                                   RESUME 時清為 0）；本版本一局一 Child，保留給「再來一局」 */
} Player;

typedef struct {
    RoomPhase phase;
    Player    players[GL_MAX_PLAYERS];  /* index 即 seat（0-based） */
    int       num_players;              /* 入座人數（開局後固定） */
    int       alive_count;
    int       host;                     /* 大廳房主 seat（加入順序第一位） */

    int       current;                  /* 當前出牌者 seat */
    Direction dir;
    int       total;                    /* 桌面總點數 0~99 */
    Card      last_card;                /* rank == GL_RANK_NONE 代表尚無 */

    CardPile  deck;                     /* 抽牌堆 */
    CardPile  discard;                  /* 棄牌堆 */

    int       winner;                   /* 勝者 seat；GL_GAME_CONTINUES 或 GL_NO_WINNER */
} Room;

/* 一次出牌動作（皆為 0-based） */
typedef struct {
    int hand_idx;   /* 0 ~ hand_count-1 */
    int sign;       /* 10/Q 使用：+1 或 -1；其他牌為 0 */
    int target;     /* 5 使用：目標 seat；其他牌為 -1 */
} PlayAction;

/* 一次出牌（含逾時代打、斷線處理）的結算結果，供 Server 組廣播訊息 */
typedef struct {
    int        seat;          /* 出牌者 */
    int        auto_played;   /* 1 = 這次是代打（Server 需先廣播 AUTO） */
    AutoReason auto_reason;   /* auto_played 時有效 */
    Card      card;          /* 打出的牌 */
    int       sign;          /* 同 PlayAction.sign   */
    int       target;        /* 同 PlayAction.target */
    int       total_before;
    int       total_after;   /* 爆點時等於 total_before（回溯規則） */
    int       busted;        /* 1 = 出牌者因此淘汰 */
    int       reshuffled;    /* 1 = 補牌時棄牌堆重洗回牌堆 */
    int       dir_changed;   /* 1 = 打出 4 */
    int       next_seat;     /* 下一位出牌者；遊戲結束時為 -1 */
    int       game_over;     /* 1 = 牌局結束（只剩一人存活，或存活者全部託管） */
    int       winner;        /* 勝者 seat；無勝者為 GL_NO_WINNER；未結束為 GL_GAME_CONTINUES */
} PlayResult;

/* 錯誤碼；字串對應 PROTOCOL.md §6，用 gl_error_code() 取得 */
typedef enum {
    GL_OK = 0,
    GL_ERR_NOT_PLAYING,      /* "NOT_PLAYING"   */
    GL_ERR_NOT_YOUR_TURN,    /* "NOT_YOUR_TURN" */
    GL_ERR_ELIMINATED,       /* "ELIMINATED"    */
    GL_ERR_BAD_INDEX,        /* "BAD_INDEX"     */
    GL_ERR_MISSING_ARG,      /* "MISSING_ARG"   */
    GL_ERR_BAD_ARG,          /* "BAD_ARG"       */
    GL_ERR_BAD_TARGET,       /* "BAD_TARGET"    */
    GL_ERR_BAD_COMMAND,      /* "BAD_COMMAND"   */
    GL_ERR_ROOM_FULL,        /* gl_room_add_player 用；不會送給 Client */
    GL_ERR_NAME_TAKEN,       /* "NAME_TAKEN"    */
    GL_ERR_BAD_NAME          /* "BAD_NAME"      */
} GlError;

/* ------------------------------------------------------------------ */
/* 房間 / 大廳管理                                                     */
/* ------------------------------------------------------------------ */

/* 清空房間：phase=WAITING、所有 fd=-1、status=CONNECTED、
 * winner=GL_GAME_CONTINUES、current=-1。 */
void    gl_room_init(Room *room);

/* 檢查暱稱是否合法：1~GL_NICK_MAX 字元且只含 [A-Za-z0-9_]。 */
int     gl_valid_nick(const char *nick);

/* 大廳加入玩家（附在最後一個 seat）。
 * 成功回傳 GL_OK 並把 seat 寫入 *out_seat；失敗回傳 BAD_NAME / NAME_TAKEN / ROOM_FULL。 */
GlError gl_room_add_player(Room *room, const char *nick, int fd, int *out_seat);

/* 大廳移除玩家（僅 ROOM_WAITING 時使用），後方玩家往前遞補 seat，
 * host 維持為 seat 0（即下一位遞補為房主）。 */
void    gl_room_remove_player(Room *room, int seat);

/* 開局：建立 52 張牌、洗牌、每人發 GL_HAND_SIZE 張、total=0、dir=DIR_CCW、
 * current=first_seat、phase=PLAYING、所有人 alive=1、status=CONNECTED、sit_out_next=0。
 * num_players 不在 2~4 時回傳 -1，成功回傳 0。 */
int     gl_start_game(Room *room, int first_seat);

/* ------------------------------------------------------------------ */
/* 牌堆                                                                */
/* ------------------------------------------------------------------ */

/* 依序放入 52 張牌（未洗）。 */
void    gl_deck_init(CardPile *pile);

/* Fisher-Yates 洗牌（使用 rand()）。 */
void    gl_shuffle(CardPile *pile);

/* 從 room->deck 抽一張到 *out。牌堆空時先把 discard 全部移回 deck 並洗牌，
 * 此時若 reshuffled 非 NULL 則設為 1。兩者皆空回傳 -1，成功回傳 0。 */
int     gl_draw(Room *room, Card *out, int *reshuffled);

/* 每位玩家發牌至 GL_HAND_SIZE 張。成功回傳 0。 */
int     gl_deal(Room *room);

/* 把一張牌放到棄牌堆頂端。 */
void    gl_discard(Room *room, Card c);

/* ------------------------------------------------------------------ */
/* 出牌：解析、驗證、結算                                              */
/* ------------------------------------------------------------------ */

/* 解析 "PLAY " 之後的參數字串（例如 "3", "2 +", "1 4"），
 * 把 1-based 的 index / seat 轉成 0-based 填入 *out。
 * 只檢查語法（數字、+/- 格式、欄位數），不檢查是否符合手中那張牌。
 * 回傳 GL_OK / GL_ERR_BAD_COMMAND / GL_ERR_BAD_INDEX / GL_ERR_BAD_ARG。 */
GlError gl_parse_play(const char *args, PlayAction *out);

/* 驗證 seat 能否執行 act（不修改 room）。檢查順序：
 *   NOT_PLAYING -> ELIMINATED -> NOT_YOUR_TURN -> BAD_INDEX
 *   -> MISSING_ARG / BAD_ARG（依牌種） -> BAD_TARGET（5：須存活且非自己） */
GlError gl_validate_play(const Room *room, int seat, const PlayAction *act);

/* 純計算：從 total 打出 c 後的新總點數（套用下限 0，不做爆點判斷）。
 * 4/5/J 回傳原值，K 回傳 99。 */
int     gl_card_value_apply(int total, Card c, int sign);

/* 回傳 1 表示打出後 total <= GL_BUST_LIMIT（act 須已通過驗證）。 */
int     gl_is_safe_play(const Room *room, int seat, const PlayAction *act);

/* 套用特殊牌效果（4 迴轉、5 指定、J Pass、10/Q ±、K 設 99、其他加點），
 * 更新 room->total / room->dir / room->last_card，並填寫 res 的
 * total_before / total_after / dir_changed / next_seat。
 * 不處理爆點、補牌與換人，這些由 gl_play_card() 負責。 */
void    gl_resolve_card(Room *room, int seat, Card c, const PlayAction *act,
                        PlayResult *res);

/* 完整出牌流程（Server 收到合法語法的 PLAY 後呼叫這一個即可）：
 *   驗證 -> 移出手牌放入棄牌堆 -> gl_resolve_card
 *   -> 若 total > 99：回溯 total、gl_eliminate(BUST)
 *   -> 未淘汰則補 1 張（託管者照常補牌）-> gl_check_winner -> 推進 current
 *      （只跳過已淘汰座位，不跳過託管座位；離線者已淘汰）
 * 驗證失敗時回傳對應錯誤碼且 room 完全不變。 */
GlError gl_play_card(Room *room, int seat, const PlayAction *act, PlayResult *res);

/* 代打的選牌規則（PROTOCOL.md §8.3，逾時與託管共用）：依手牌順序找第一張安全牌，
 * 10/Q 用 sign=-1，5 的 target 為方向上下一位存活者。
 * 找到回傳 1；找不到則填入 index 0 的強制出牌並回傳 0。 */
int     gl_choose_auto_play(const Room *room, int seat, PlayAction *out);

/* 替 room->current 代打：gl_choose_auto_play + gl_play_card，
 * 並設定 res->auto_played = 1、res->auto_reason = reason。
 * 不改變玩家的連線狀態（逾時轉 AUTO_PLAY 請先呼叫 gl_mark_auto_play）。 */
GlError gl_auto_play(Room *room, AutoReason reason, PlayResult *res);

/* ------------------------------------------------------------------ */
/* 輪轉、淘汰與勝負                                                    */
/* ------------------------------------------------------------------ */

/* 從 from 沿 room->dir 找下一位 alive 的玩家（不含 from 自己）；
 * 沒有其他存活者時回傳 -1。 */
int     gl_next_alive(const Room *room, int from);

/* 淘汰 seat：alive=0、手牌全部進棄牌堆、alive_count--、記錄 reason。
 * 不改變 current，也不判定勝負。 */
void    gl_eliminate(Room *room, int seat, ElimReason reason);

/* 判定牌局是否結束（PROTOCOL.md §7.5）：
 *   alive_count == 1            -> 回傳勝者 seat（不論他是 CONNECTED 或 AUTO_PLAY）
 *   alive_count == 0            -> 回傳 GL_NO_WINNER
 *   存活者（≥2 人）全部 AUTO_PLAY -> 回傳 GL_NO_WINNER（避免代打互打的無限迴圈）
 *   其他                        -> 回傳 GL_GAME_CONTINUES
 * 結束時設定 phase=FINISHED、room->winner，並對所有非 CONNECTED 玩家設 sit_out_next=1。 */
int     gl_check_winner(Room *room);

/* ------------------------------------------------------------------ */
/* 連線狀態（PROTOCOL.md §7）                                          */
/* ------------------------------------------------------------------ */

/* CONNECTED 或 AUTO_PLAY（fd 仍開著、可接收廣播）回傳 1。 */
int     gl_is_online(PlayerStatus st);

/* 玩家永久離線：status 設為 PLAYER_DISCONNECTED 或 PLAYER_LEFT（其他值視為錯誤，回傳 -1），
 * fd=-1、sit_out_next=1。已經是 DISCONNECTED/LEFT 時不變並回傳 0。
 * 牌局進行中且該玩家仍存活時：
 *   - 直接淘汰（gl_eliminate，reason = ELIM_LEFT / ELIM_DISCONNECTED），手牌進棄牌堆，不再代打；
 *   - 若他正是 current，回合順移給「目前方向上的下一位存活者」（總點數、方向不變）；
 *   - 立即呼叫 gl_check_winner()：只剩 1 人存活時牌局當場結束、該人獲勝。
 *   回傳 1（Server 須依序廣播 PSTATUS、ELIM <seat> <reason>，再 GAMEOVER 或 STATE）。
 * 已淘汰的觀戰者、或不在牌局中（大廳 / 已結算）：只改狀態，回傳 0（Server 只廣播 PSTATUS）。
 * Server 呼叫前自行 Close(fd)。 */
int     gl_player_leave(Room *room, int seat, PlayerStatus st);

/* 回合逾時：CONNECTED -> AUTO_PLAY，sit_out_next=1。
 * 回傳 1 表示狀態有改變（Server 須廣播 PSTATUS），否則 0。
 * 之後 Server 呼叫 gl_check_winner()，未結束再 gl_auto_play(AUTO_REASON_TIMEOUT)。 */
int     gl_mark_auto_play(Room *room, int seat);

/* 收到 RESUME：AUTO_PLAY -> CONNECTED，sit_out_next=0。
 * 回傳 1 表示狀態有改變（Server 須廣播 PSTATUS），其他狀態回傳 0（忽略、不回 ERROR）。 */
int     gl_player_resume(Room *room, int seat);

/* phase==PLAYING 且 current 為 AUTO_PLAY 時回傳 1：Server 不進 select()、直接代打。
 * （LEFT / DISCONNECTED 的玩家在牌局中已被淘汰，不會是 current。） */
int     gl_should_auto_play_now(const Room *room);

/* PLAYER_AUTO_PLAY -> AUTO_REASON_AUTO_PLAY；其他（逾時情境）-> AUTO_REASON_TIMEOUT。 */
AutoReason gl_auto_reason_for(PlayerStatus st);

/* 存活且 status==CONNECTED 的玩家數。 */
int     gl_count_connected_alive(const Room *room);

/* 可參與下一局發牌：status==CONNECTED 且 sit_out_next==0。 */
int     gl_eligible_next_round(const Player *p);

/* ------------------------------------------------------------------ */
/* 字串輔助（協定格式化用，皆不含 '\n'）                               */
/* ------------------------------------------------------------------ */

/* Card -> "AS" / "10H" / "KD"；rank 為 NONE 時輸出 "NONE"。回傳寫入長度。 */
int         gl_card_to_str(Card c, char *buf, size_t n);

/* "10H" -> Card；格式錯誤回傳 -1，成功回傳 0（Client 渲染/測試用）。 */
int         gl_card_from_str(const char *s, Card *out);

/* DIR_CCW -> "CCW"，DIR_CW -> "CW" */
const char *gl_dir_str(Direction d);

/* GlError -> PROTOCOL.md 的 ERROR code 字串，例如 "NOT_YOUR_TURN"。 */
const char *gl_error_code(GlError e);

/* ElimReason -> "BUST" / "LEFT" / "DISCONNECTED"（ELIM 用） */
const char *gl_elim_str(ElimReason r);

/* PlayerStatus -> "CONNECTED" / "AUTO_PLAY" / "DISCONNECTED" / "LEFT"（PSTATUS 用） */
const char *gl_status_str(PlayerStatus st);

/* PlayerStatus -> 'C' / 'A' / 'D' / 'L'（status_mask 用） */
char        gl_status_char(PlayerStatus st);

/* AutoReason -> "TIMEOUT" / "AUTO_PLAY"（AUTO 用） */
const char *gl_auto_reason_str(AutoReason r);

/* 產生 STATE 的 alive_mask（例如 "1101"），buf 至少 GL_MAX_PLAYERS+1。 */
void        gl_alive_mask(const Room *room, char *buf);

/* 產生 STATE 的 status_mask（例如 "CALC"），buf 至少 GL_MAX_PLAYERS+1。 */
void        gl_status_mask(const Room *room, char *buf);

#endif /* GAME_LOGIC_H */
