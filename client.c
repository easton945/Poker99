/*
 * client.c -- Online 99 Client（Group 24）
 *
 * 以 select() 同時監聽鍵盤（STDIN_FILENO）與伺服器連線（sockfd），
 * 渲染大廳名單與牌局盤面，並在本地端攔截非自己回合的 PLAY。
 *
 * 協定見 PROTOCOL.md；實作限制見 CLAUDE.md：
 *   - 連線建立階段使用大寫 wrapper（Socket / Connect / Signal）。
 *   - 進入主迴圈後一律使用小寫 select() / read() / writen()，自行處理錯誤。
 *   - sockfd 有自己的 inbuf / inlen，以 '\n' 切出完整訊息；不使用 readline()。
 *   - Ctrl+C（SIGINT）：handler 只設旗標；主迴圈送出 LEAVE、關閉 sockfd 後結束。
 *   - Ctrl+D（stdin EOF）：牌局中只把 STDIN_FILENO 移出 select()，繼續觀戰；
 *     大廳中（尚未 GAMESTART）視同 Ctrl+C（PROTOCOL.md §3.2）。
 *   - 畫面：狀態改變時以 ANSI 清除整個畫面後重畫（最近事件 + 盤面 + 提示），
 *     不保留舊盤面；倒數期間 select() 每秒逾時一次，只就地改寫倒數那一列。
 *
 * 用法：./client <server_ip> [port]     （預設 SERV_PORT）
 */
#include	"unp.h"
#include	<ctype.h>
#include	<stdarg.h>
#include	"game_logic.h"      /* 只用常數與 gl_valid_nick() */

#define MAX_TOKENS      16
#define MAX_HAND        8       /* 協定說「以實際欄位數為準」，多留空間 */
#define LOG_LINES       8       /* 畫面下方保留的最近事件行數 */
#define LOG_WIDTH       256

/* ANSI 控制碼：清除整個畫面與捲動緩衝區、游標回左上角 */
#define ANSI_CLEAR      "\033[H\033[2J\033[3J"

typedef enum {
    PH_NICK = 0,    /* 尚未 JOIN 成功：鍵盤輸入視為暱稱 */
    PH_LOBBY,       /* 已 JOINED，等待開局 */
    PH_PLAYING,     /* 已收到 GAMESTART */
    PH_OVER         /* 已收到 GAMEOVER，等待伺服器關閉連線 */
} Phase;

static struct {
    Phase   phase;
    char    my_nick[GL_NICK_MAX + 1];
    int     join_pending;                   /* 已送 JOIN、尚未收到回應 */

    /* 大廳 */
    int     lobby_count;
    char    lobby[GL_MAX_PLAYERS * 4][GL_NICK_MAX + 1];

    /* 牌局（seat 皆為 1-based，陣列 index 0 不用） */
    int     n;
    int     my_seat;
    char    nick[GL_MAX_PLAYERS + 1][GL_NICK_MAX + 1];
    char    hand[MAX_HAND][GL_CARD_STR_MAX];
    int     hand_count;
    int     have_state;
    int     total;
    int     turn;
    char    dir[4];
    char    last[GL_CARD_STR_MAX + 1];
    int     alive[GL_MAX_PLAYERS + 1];
    char    status[GL_MAX_PLAYERS + 1];     /* 'C' / 'A' / 'D' / 'L' */
    int     time_left;
    int     play_pending;                   /* 已送 PLAY、尚未收到下一個 STATE */
    int     winner;                         /* GAMEOVER：0 = 無勝者 */
    char    winner_nick[GL_NICK_MAX + 1];
} g;

static volatile sig_atomic_t got_sigint = 0;
static int  sockfd = -1;
static int  stdin_eof = 0;

/* 事件紀錄（環狀緩衝區）與重繪旗標 */
static char log_buf[LOG_LINES][LOG_WIDTH];
static int  log_start = 0, log_count = 0;
static int  dirty = 0;

/* 本地端倒數：收到 STATE 時記下回合結束的絕對時間（毫秒） */
static long long turn_deadline_ms = 0;
static int       shown_secs = -1;
static int       out_lines = 0;     /* 本次重畫至今輸出的換行數 */
static int       timer_row = 0;     /* 倒數所在的終端機列（1-based），0 = 畫面上沒有 */

/* ------------------------------------------------------------------ */
/* 小工具                                                               */
/* ------------------------------------------------------------------ */

static void
sig_int(int signo)
{
    (void) signo;
    got_sigint = 1;
}

static void
say(const char *fmt, ...)
{
    char    buf[MAXLINE];
    char   *p;
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    for (p = buf; (p = strchr(p, '\n')) != NULL; p++)
        out_lines++;
    fputs(buf, stdout);
    fflush(stdout);
}

/* 新增一行事件紀錄（不含換行），並標記需要重繪 */
static void
logmsg(const char *fmt, ...)
{
    va_list ap;
    int     idx;

    if (log_count < LOG_LINES)
        idx = (log_start + log_count++) % LOG_LINES;
    else {
        idx = log_start;
        log_start = (log_start + 1) % LOG_LINES;
    }
    va_start(ap, fmt);
    vsnprintf(log_buf[idx], LOG_WIDTH, fmt, ap);
    va_end(ap);
    dirty = 1;
}

static void
log_clear(void)
{
    log_start = log_count = 0;
}

static long long
now_ms(void)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    return (long long) tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

/* 送出一整行（msg 不含 '\n'）。失敗代表伺服器已斷線，直接結束。 */
static void
send_line(const char *msg)
{
    char    buf[PROTO_MAX_LINE + 2];
    int     len;

    len = snprintf(buf, sizeof(buf), "%s\n", msg);
    if (len < 0 || (size_t) len >= sizeof(buf)) {
        logmsg("! 指令過長，未送出");
        return;
    }
    if (writen(sockfd, buf, len) != len) {
        say("\n! 無法送出訊息，與伺服器的連線已中斷（%s）\n", strerror(errno));
        exit(1);
    }
}

/* Ctrl+C / LEAVE / 大廳 Ctrl+D：送 LEAVE（若有意義）、關閉連線並結束。 */
static void
leave_and_exit(const char *why)
{
    if (g.phase == PH_LOBBY || g.phase == PH_PLAYING ||
        (g.phase == PH_NICK && g.join_pending)) {
        /* 忽略錯誤：對方可能早已關閉（SIGPIPE 已設為 SIG_IGN） */
        (void) writen(sockfd, "LEAVE\n", 6);
    }
    close(sockfd);
    say("\n%s，已離開遊戲。再見！\n", why);
    exit(0);
}

static int
split_tokens(char *line, char **tok, int max)
{
    int     n = 0;
    char   *p = line;

    while (n < max) {
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '\0')
            break;
        tok[n++] = p;
        while (*p != '\0' && *p != ' ' && *p != '\t')
            p++;
        if (*p == '\0')
            break;
        *p++ = '\0';
    }
    return n;
}

/* 自由文字欄位：回傳 line 中跳過前 skip 個欄位後的剩餘字串 */
static const char *
rest_after(const char *line, int skip)
{
    const char *p = line;
    int         i;

    for (i = 0; i < skip; i++) {
        while (*p == ' ')
            p++;
        while (*p != '\0' && *p != ' ')
            p++;
    }
    while (*p == ' ')
        p++;
    return p;
}

static int
parse_int(const char *s, int *out)
{
    char   *end;
    long    v;

    if (s == NULL || *s == '\0')
        return -1;
    errno = 0;
    v = strtol(s, &end, 10);
    if (errno != 0 || *end != '\0' || v < -100000 || v > 100000)
        return -1;
    *out = (int) v;
    return 0;
}

static const char *
seat_name(int seat)
{
    if (seat >= 1 && seat <= g.n && g.nick[seat][0] != '\0')
        return g.nick[seat];
    return "?";
}

/* 牌面字串 → rank 字串（去掉最後的花色字元） */
static void
card_rank(const char *card, char *rank, size_t n)
{
    size_t  len = strlen(card);

    if (len < 2 || len - 1 >= n) {
        snprintf(rank, n, "%s", card);
        return;
    }
    memcpy(rank, card, len - 1);
    rank[len - 1] = '\0';
}

static const char *
card_effect(const char *card)
{
    char    r[4];

    card_rank(card, r, sizeof(r));
    if (strcmp(r, "A") == 0)  return "+1";
    if (strcmp(r, "2") == 0)  return "+2";
    if (strcmp(r, "3") == 0)  return "+3";
    if (strcmp(r, "4") == 0)  return "迴轉";
    if (strcmp(r, "5") == 0)  return "指定";
    if (strcmp(r, "6") == 0)  return "+6";
    if (strcmp(r, "7") == 0)  return "+7";
    if (strcmp(r, "8") == 0)  return "+8";
    if (strcmp(r, "9") == 0)  return "+9";
    if (strcmp(r, "10") == 0) return "±10";
    if (strcmp(r, "J") == 0)  return "Pass";
    if (strcmp(r, "Q") == 0)  return "±20";
    if (strcmp(r, "K") == 0)  return "=99";
    return "?";
}

static const char *
status_text(char c)
{
    switch (c) {
    case 'C': return "連線";
    case 'A': return "託管";
    case 'D': return "離線(斷線)";
    case 'L': return "離線(離開)";
    default:  return "未知";
    }
}

static char
status_char_from_str(const char *s)
{
    if (strcmp(s, "CONNECTED") == 0)    return 'C';
    if (strcmp(s, "AUTO_PLAY") == 0)    return 'A';
    if (strcmp(s, "DISCONNECTED") == 0) return 'D';
    if (strcmp(s, "LEFT") == 0)         return 'L';
    return '?';
}

static const char *
dir_text(const char *dir)
{
    if (strcmp(dir, "CCW") == 0) return "CCW 逆時針（1→2→3→4）";
    if (strcmp(dir, "CW") == 0)  return "CW 順時針（4→3→2→1）";
    return dir;
}

static int
is_my_turn(void)
{
    return g.phase == PH_PLAYING && g.have_state && !g.play_pending &&
           g.turn == g.my_seat;
}

/* 目前回合是否需要倒數（輪到的玩家仍連線且存活） */
static int
timer_active(void)
{
    return g.phase == PH_PLAYING && g.have_state &&
           g.turn >= 1 && g.turn <= g.n &&
           g.status[g.turn] == 'C' && g.alive[g.turn];
}

static int
secs_left(void)
{
    long long   r = turn_deadline_ms - now_ms();

    if (r <= 0)
        return 0;
    return (int) ((r + 999) / 1000);    /* 無條件進位：剛收到 STATE 時顯示 30 */
}

/* ------------------------------------------------------------------ */
/* 畫面渲染                                                             */
/*                                                                      */
/* 每次狀態改變都清除整個畫面後重畫（盤面 + 最近事件 + 提示）；          */
/* 每秒倒數只就地改寫 timer_row 那一列，不動到使用者正在輸入的那一行。  */
/* ------------------------------------------------------------------ */

static void
print_prompt(void)
{
    if (stdin_eof) {
        if (g.phase == PH_PLAYING)
            say("（純觀戰模式：鍵盤輸入已停止，伺服器將自動代打）\n");
        return;
    }
    switch (g.phase) {
    case PH_NICK:
        say("請輸入暱稱（1~%d 字元，限英數字與底線）> ", GL_NICK_MAX);
        break;
    case PH_LOBBY:
        if (g.lobby_count > 0 && strcmp(g.lobby[0], g.my_nick) == 0 &&
            g.lobby_count >= GL_MIN_PLAYERS)
            say("你是房主：輸入 START 以目前 %d 人開局（滿 4 人自動開局）> ",
                g.lobby_count);
        else if (g.lobby_count > 0 && strcmp(g.lobby[0], g.my_nick) == 0)
            say("等待其他玩家加入（至少 %d 人才能 START）> ", GL_MIN_PLAYERS);
        else
            say("等待房主 %s 開局（滿 4 人自動開局）> ",
                g.lobby_count > 0 ? g.lobby[0] : "?");
        break;
    case PH_PLAYING:
        if (!g.have_state)
            say("等待伺服器送出盤面…> ");
        else if (!g.alive[g.my_seat])
            say("你已淘汰，觀戰中（Ctrl+C 離開）> ");
        else if (g.status[g.my_seat] == 'A')
            say("你目前為託管狀態，輸入 RESUME 取回控制權 > ");
        else if (g.play_pending)
            say("已出牌，等待伺服器回應…> ");
        else if (is_my_turn())
            say(">>> 輪到你了！PLAY <編號 1~%d> [+|-|座位] > ", g.hand_count);
        else
            say("等待 [%d] %s 出牌…> ", g.turn, seat_name(g.turn));
        break;
    case PH_OVER:
        say("牌局已結束，等待伺服器關閉連線…\n");
        break;
    }
}

static void
render_log(void)
{
    int     i;

    if (log_count == 0)
        return;
    say("------------------- 最近事件 -------------------\n");
    for (i = 0; i < log_count; i++)
        say(" %s\n", log_buf[(log_start + i) % LOG_LINES]);
    say("-----------------------------------------------\n");
}

static void
render_lobby(void)
{
    int     i;

    say("----------------- 大廳 (%d/%d) -----------------\n",
        g.lobby_count, GL_MAX_PLAYERS);
    for (i = 0; i < g.lobby_count; i++)
        say("  %d. %-16s%s%s\n", i + 1, g.lobby[i],
            i == 0 ? " [房主]" : "",
            strcmp(g.lobby[i], g.my_nick) == 0 ? " (你)" : "");
    say("-----------------------------------------------\n");
}

static void
render_hand(void)
{
    int     i;

    say(" 你的手牌：");
    if (g.hand_count == 0)
        say("（無）");
    for (i = 0; i < g.hand_count; i++)
        say(" %d) %s(%s)", i + 1, g.hand[i], card_effect(g.hand[i]));
    say("\n");
}

/* 盤面第 TIMER_ROW 列：上一張 / 輪到誰 / 倒數（不含換行） */
static void
format_turn_line(char *buf, size_t n)
{
    char    tail[64];

    if (g.phase != PH_PLAYING)
        tail[0] = '\0';
    else if (g.status[g.turn] == 'C')
        snprintf(tail, sizeof(tail), "（剩 %d 秒）", secs_left());
    else
        snprintf(tail, sizeof(tail), "（%s，伺服器立即代打）",
                 status_text(g.status[g.turn]));
    snprintf(buf, n, " 上一張：%-4s        輪到：[%d] %s%s%s",
             g.last, g.turn, seat_name(g.turn),
             g.turn == g.my_seat ? "（你）" : "", tail);
}

static void
render_board(void)
{
    char    line[MAXLINE];
    int     s;

    say("================== Online 99 ==================\n");
    say(" 總點數：%2d / 99     方向：%s\n", g.total, dir_text(g.dir));
    timer_row = out_lines + 1;      /* 記下這一列的位置，供每秒就地更新 */
    format_turn_line(line, sizeof(line));
    say("%s\n", line);
    say(" 玩家：\n");
    for (s = 1; s <= g.n; s++)
        say("   %s [%d] %-16s %-4s  %s%s\n",
            s == g.turn && g.phase == PH_PLAYING ? "▶" : " ", s, seat_name(s),
            g.alive[s] ? "存活" : "淘汰", status_text(g.status[s]),
            s == g.my_seat ? "  ← 你" : "");
    if (g.alive[g.my_seat])
        render_hand();
    if (g.phase == PH_PLAYING) {
        say(" 指令：PLAY <編號> | PLAY <編號> +/-（10、Q）| PLAY <編號> <座位>（5）\n");
        say("       RESUME（解除託管）| LEAVE 或 Ctrl+C（離開）| Ctrl+D（停止輸入、觀戰）\n");
    }
    say("===============================================\n");
}

/* 清除整個畫面，依目前階段重畫完整版面 */
static void
redraw(void)
{
    dirty = 0;
    timer_row = 0;
    say(ANSI_CLEAR);
    out_lines = 0;
    if (g.phase == PH_NICK) {
        say("================== Online 99 ==================\n");
        say("                  （Group 24）\n");
        say("===============================================\n");
    }
    render_log();                   /* 事件在上、盤面在下，靠近輸入列 */
    switch (g.phase) {
    case PH_NICK:
        break;
    case PH_LOBBY:
        render_lobby();
        break;
    case PH_PLAYING:
        if (g.have_state)
            render_board();
        else
            say("* 牌局開始！共 %d 人，你是座位 [%d]\n", g.n, g.my_seat);
        break;
    case PH_OVER:
        if (g.have_state)
            render_board();
        say("################ 牌局結束 ################\n");
        if (g.winner == 0)
            say("  無勝者（存活玩家皆已託管）\n");
        else
            say("  勝利者：[%d] %s%s\n", g.winner, g.winner_nick,
                g.winner == g.my_seat ? "  —— 恭喜你獲勝！" : "");
        say("##########################################\n");
        break;
    }
    shown_secs = timer_active() ? secs_left() : -1;
    print_prompt();
}

/* 每秒呼叫：只改寫倒數那一列，游標存回原處，不影響正在輸入的文字 */
static void
tick_timer(void)
{
    char    line[MAXLINE];
    int     s;

    if (!timer_active() || timer_row <= 0)
        return;
    s = secs_left();
    if (s == shown_secs)
        return;
    shown_secs = s;
    format_turn_line(line, sizeof(line));
    say("\0337\033[%d;1H\033[2K%s\0338", timer_row, line);
}

/* ------------------------------------------------------------------ */
/* 伺服器訊息處理                                                        */
/* ------------------------------------------------------------------ */

/* 只更新狀態與事件紀錄並設 dirty；實際重繪由主迴圈在處理完整批訊息後統一做一次 */
static void
handle_server_line(char *line)
{
    char    copy[MAXLINE];
    char    extra[MAXLINE];
    char   *tok[MAX_TOKENS];
    int     nt, i, a, b;

    snprintf(copy, sizeof(copy), "%s", line);     /* 自由文字欄位用 */
    nt = split_tokens(line, tok, MAX_TOKENS);
    if (nt == 0)
        return;

    if (strcmp(tok[0], "JOINED") == 0 && nt >= 2) {
        snprintf(g.my_nick, sizeof(g.my_nick), "%s", tok[1]);
        g.phase = PH_LOBBY;
        g.join_pending = 0;
        logmsg("* 已以暱稱 %s 加入大廳", g.my_nick);

    } else if (strcmp(tok[0], "LOBBY") == 0 && nt >= 2) {
        if (parse_int(tok[1], &a) < 0)
            return;
        g.lobby_count = 0;
        for (i = 2; i < nt && g.lobby_count < (int) (sizeof(g.lobby) / sizeof(g.lobby[0])); i++)
            snprintf(g.lobby[g.lobby_count++], GL_NICK_MAX + 1, "%s", tok[i]);
        dirty = 1;

    } else if (strcmp(tok[0], "GAMESTART") == 0 && nt >= 3) {
        if (parse_int(tok[1], &a) < 0 || parse_int(tok[2], &b) < 0 ||
            a < 1 || a > GL_MAX_PLAYERS || b < 1 || b > a)
            return;
        g.n = a;
        g.my_seat = b;
        memset(g.nick, 0, sizeof(g.nick));
        for (i = 1; i <= a && i + 2 < nt; i++)
            snprintf(g.nick[i], GL_NICK_MAX + 1, "%s", tok[i + 2]);
        for (i = 1; i <= a; i++) {
            g.alive[i] = 1;
            g.status[i] = 'C';
        }
        g.phase = PH_PLAYING;
        g.have_state = 0;
        g.hand_count = 0;
        g.play_pending = 0;
        log_clear();                /* 大廳的紀錄不帶進牌局畫面 */
        logmsg("* 牌局開始！共 %d 人，你是座位 [%d]", g.n, g.my_seat);

    } else if (strcmp(tok[0], "HAND") == 0) {
        g.hand_count = 0;
        for (i = 1; i < nt && g.hand_count < MAX_HAND; i++)
            snprintf(g.hand[g.hand_count++], GL_CARD_STR_MAX, "%s", tok[i]);
        dirty = 1;

    } else if (strcmp(tok[0], "STATE") == 0 && nt >= 8) {
        if (parse_int(tok[1], &g.total) < 0 || parse_int(tok[2], &g.turn) < 0 ||
            g.turn < 1 || g.turn > g.n)
            return;
        snprintf(g.dir, sizeof(g.dir), "%s", tok[3]);
        snprintf(g.last, sizeof(g.last), "%s", tok[4]);
        for (i = 1; i <= g.n; i++) {
            if ((size_t) (i - 1) < strlen(tok[5]))
                g.alive[i] = tok[5][i - 1] == '1';
            if ((size_t) (i - 1) < strlen(tok[7]))
                g.status[i] = tok[7][i - 1];
        }
        if (parse_int(tok[6], &g.time_left) < 0 || g.time_left < 0)
            g.time_left = 0;
        turn_deadline_ms = now_ms() + (long long) g.time_left * 1000;
        g.have_state = 1;
        g.play_pending = 0;
        dirty = 1;

    } else if (strcmp(tok[0], "PLAYED") == 0 && nt >= 4) {
        if (parse_int(tok[1], &a) < 0 || parse_int(tok[3], &b) < 0)
            return;
        extra[0] = '\0';
        if (nt >= 5) {
            if (strcmp(tok[4], "+") == 0 || strcmp(tok[4], "-") == 0)
                snprintf(extra, sizeof(extra), "（%s）", tok[4]);
            else if (parse_int(tok[4], &i) == 0)
                snprintf(extra, sizeof(extra), "（指定 [%d] %s）", i, seat_name(i));
        }
        logmsg("> [%d] %s 打出 %s%s → 總點數 %d", a, seat_name(a), tok[2], extra, b);
        g.total = b;

    } else if (strcmp(tok[0], "AUTO") == 0 && nt >= 3) {
        const char *why = tok[2];

        if (parse_int(tok[1], &a) < 0)
            return;
        if (strcmp(why, "TIMEOUT") == 0)           why = "30 秒逾時";
        else if (strcmp(why, "AUTO_PLAY") == 0)    why = "託管中";
        logmsg("* [%d] %s %s，由伺服器代打", a, seat_name(a), why);

    } else if (strcmp(tok[0], "PSTATUS") == 0 && nt >= 3) {
        char c;

        if (parse_int(tok[1], &a) < 0 || a < 1 || a > g.n)
            return;
        c = status_char_from_str(tok[2]);
        g.status[a] = c;
        logmsg("* [%d] %s 狀態變更為：%s", a, seat_name(a), status_text(c));
        if (a == g.my_seat) {
            if (c == 'A')
                logmsg("* 你已轉為託管，輪到你時伺服器會立即代打；輸入 RESUME 取回控制權");
            else if (c == 'C')
                logmsg("* 已解除託管，下次輪到你時恢復 30 秒倒數");
        }

    } else if (strcmp(tok[0], "RESHUFFLE") == 0 && nt >= 2) {
        logmsg("* 牌堆用完，棄牌堆重洗（牌堆剩 %s 張）", tok[1]);

    } else if (strcmp(tok[0], "ELIM") == 0 && nt >= 2) {
        if (parse_int(tok[1], &a) < 0 || a < 1 || a > g.n)
            return;
        g.alive[a] = 0;
        if (nt >= 3 && strcmp(tok[2], "LEFT") == 0)
            logmsg("* [%d] %s 已離開牌局，判定淘汰（不再代打）", a, seat_name(a));
        else if (nt >= 3 && strcmp(tok[2], "DISCONNECTED") == 0)
            logmsg("* [%d] %s 斷線，判定淘汰（不再代打）", a, seat_name(a));
        else
            logmsg("* [%d] %s 爆點淘汰！%s", a, seat_name(a),
                   a == g.my_seat ? "（你已淘汰，轉為觀戰）" : "");

    } else if (strcmp(tok[0], "GAMEOVER") == 0 && nt >= 3) {
        if (parse_int(tok[1], &a) < 0)
            return;
        g.phase = PH_OVER;
        g.winner = a;
        snprintf(g.winner_nick, sizeof(g.winner_nick), "%s", tok[2]);
        dirty = 1;

    } else if (strcmp(tok[0], "ERROR") == 0 && nt >= 2) {
        if (g.phase == PH_NICK)
            g.join_pending = 0;
        g.play_pending = 0;         /* 出牌被拒：仍是自己的回合 */
        logmsg("! 錯誤 [%s] %s", tok[1], rest_after(copy, 2));

    } else if (strcmp(tok[0], "INFO") == 0) {
        logmsg("* %s", rest_after(copy, 1));

    }
    /* 其他不認得的關鍵字：依協定忽略 */
}

/* ------------------------------------------------------------------ */
/* 鍵盤輸入處理                                                          */
/* ------------------------------------------------------------------ */

static void
upcase(char *s)
{
    for ( ; *s; s++)
        *s = (char) toupper((unsigned char) *s);
}

/* 檢查並送出 PLAY；idx_s/arg 為使用者輸入的欄位（arg 可為 NULL） */
static void
try_play(const char *idx_s, const char *arg)
{
    char    msg[PROTO_MAX_LINE];
    char    rank[4];
    int     idx, t;

    if (g.phase != PH_PLAYING) {
        logmsg("! 牌局尚未開始，無法出牌");
        return;
    }
    if (!g.alive[g.my_seat]) {
        logmsg("! 你已淘汰，目前為觀戰者，無法出牌");
        return;
    }
    if (g.status[g.my_seat] == 'A') {
        logmsg("! 你目前為託管狀態，請先輸入 RESUME 解除託管");
        return;
    }
    if (g.play_pending) {
        logmsg("! 已送出出牌，等待伺服器回應…");
        return;
    }
    if (!is_my_turn()) {
        logmsg("! 現在輪到 [%d] %s，請等待你的回合（指令已在本地攔截，未送出）",
            g.turn, seat_name(g.turn));
        return;
    }
    if (idx_s == NULL || parse_int(idx_s, &idx) < 0 ||
        idx < 1 || idx > g.hand_count) {
        logmsg("! 手牌編號須為 1~%d", g.hand_count);
        return;
    }
    card_rank(g.hand[idx - 1], rank, sizeof(rank));
    if ((strcmp(rank, "10") == 0 || strcmp(rank, "Q") == 0) &&
        (arg == NULL || (strcmp(arg, "+") != 0 && strcmp(arg, "-") != 0))) {
        logmsg("! %s 需指定 + 或 -，例如：PLAY %d +", g.hand[idx - 1], idx);
        return;
    }
    if (strcmp(rank, "5") == 0 &&
        (arg == NULL || parse_int(arg, &t) < 0 || t < 1 || t > g.n ||
         t == g.my_seat || !g.alive[t])) {
        logmsg("! 5 需指定一位存活中的其他玩家座位，例如：PLAY %d <座位>", idx);
        return;
    }
    if (arg != NULL)
        snprintf(msg, sizeof(msg), "PLAY %d %s", idx, arg);
    else
        snprintf(msg, sizeof(msg), "PLAY %d", idx);
    send_line(msg);
    g.play_pending = 1;             /* 收到下一個 STATE 或 ERROR 前不再顯示「輪到你」 */
}

static void
handle_stdin_line(char *line)
{
    char   *tok[MAX_TOKENS];
    char    msg[PROTO_MAX_LINE];
    char    first[MAXLINE];
    int     nt, dummy;

    dirty = 1;          /* 每按一次 Enter 就重畫，清掉剛輸入的那一行 */
    nt = split_tokens(line, tok, MAX_TOKENS);
    if (nt == 0)
        return;
    snprintf(first, sizeof(first), "%s", tok[0]);   /* 保留原始大小寫 */
    upcase(tok[0]);     /* 只轉換關鍵字；暱稱大小寫敏感 */

    if (strcmp(tok[0], "LEAVE") == 0 || strcmp(tok[0], "QUIT") == 0)
        leave_and_exit("收到離開指令");

    if (strcmp(tok[0], "HELP") == 0) {
        logmsg("指令：JOIN <暱稱> | START | PLAY <編號> [+|-|座位] | RESUME | LEAVE");
        return;
    }

    switch (g.phase) {
    case PH_NICK: {
        const char *nick;
        int         ok;

        if (strcmp(tok[0], "JOIN") == 0) {
            nick = nt >= 2 ? tok[1] : "";
            ok = nt == 2;
        } else {
            /* 未加關鍵字：整行就是暱稱（用 first 還原大小寫） */
            nick = first;
            ok = nt == 1;
        }
        if (!ok || !gl_valid_nick(nick)) {
            logmsg("! 暱稱不合法：1~%d 字元，僅限英數字與底線", GL_NICK_MAX);
            return;
        }
        if (g.join_pending) {
            logmsg("! 已送出 JOIN，等待伺服器回應…");
            return;
        }
        snprintf(msg, sizeof(msg), "JOIN %.*s", GL_NICK_MAX, nick);
        send_line(msg);
        g.join_pending = 1;
        return;
    }

    case PH_LOBBY:
        if (strcmp(tok[0], "START") == 0)
            send_line("START");
        else if (strcmp(tok[0], "PLAY") == 0 || parse_int(tok[0], &dummy) == 0)
            logmsg("! 牌局尚未開始，無法出牌");
        else
            logmsg("! 大廳中可用指令：START（房主）、LEAVE");
        return;

    case PH_PLAYING:
        if (strcmp(tok[0], "RESUME") == 0) {
            if (g.status[g.my_seat] == 'A')
                send_line("RESUME");
            else {
                logmsg("! 你目前不是託管狀態，無需 RESUME");
            }
        } else if (strcmp(tok[0], "PLAY") == 0) {
            try_play(nt >= 2 ? tok[1] : NULL, nt >= 3 ? tok[2] : NULL);
        } else if (parse_int(tok[0], &dummy) == 0) {
            /* 簡寫：直接輸入 "<編號> [arg]" */
            try_play(tok[0], nt >= 2 ? tok[1] : NULL);
        } else {
            logmsg("! 未知指令：%s（輸入 HELP 查看指令）", tok[0]);
        }
        return;

    case PH_OVER:
        logmsg("! 牌局已結束");
        return;
    }
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int
main(int argc, char **argv)
{
    struct sockaddr_in  servaddr;
    fd_set              allset, rset;
    char                sbuf[MAXLINE], kbuf[MAXLINE];
    int                 slen = 0, klen = 0, maxfd, n, port = SERV_PORT;
    char               *nl;
    struct timeval      tv, *tvp;
    long long           rem;

    if (argc != 2 && argc != 3)
        err_quit("usage: %s <server_ip> [port]", argv[0]);
    if (argc == 3 && ((port = atoi(argv[2])) <= 0 || port > 65535))
        err_quit("invalid port: %s", argv[2]);

    sockfd = Socket(AF_INET, SOCK_STREAM, 0);
    bzero(&servaddr, sizeof(servaddr));
    servaddr.sin_family = AF_INET;
    servaddr.sin_port   = htons(port);
    if (inet_pton(AF_INET, argv[1], &servaddr.sin_addr) != 1)
        err_quit("invalid IPv4 address: %s", argv[1]);
    Connect(sockfd, (SA *) &servaddr, sizeof(servaddr));

    Signal(SIGPIPE, SIG_IGN);       /* 寫入已關閉的連線時改由 writen() 回報 EPIPE */
    Signal(SIGINT, sig_int);

    logmsg("* 已連線至 %s:%d", argv[1], port);

    FD_ZERO(&allset);
    FD_SET(STDIN_FILENO, &allset);
    FD_SET(sockfd, &allset);

    for ( ; ; ) {
        if (got_sigint)
            leave_and_exit("收到 Ctrl+C");

        /* 狀態有變：整個畫面重畫；否則只更新倒數秒數 */
        if (dirty)
            redraw();
        else
            tick_timer();

        /* 倒數中：睡到下一個整秒跳動點（每輪重算，不依賴 select 改寫後的 tv） */
        tvp = NULL;
        if (timer_active() && (rem = turn_deadline_ms - now_ms()) > 0) {
            rem = rem % 1000;
            if (rem == 0)
                rem = 1000;
            tv.tv_sec  = 0;
            tv.tv_usec = (long) (rem * 1000 + 5000);    /* 多 5ms 確保跨過秒界 */
            if (tv.tv_usec >= 1000000) {
                tv.tv_sec  = 1;
                tv.tv_usec -= 1000000;
            }
            tvp = &tv;
        }

        rset = allset;
        maxfd = max(sockfd, stdin_eof ? -1 : STDIN_FILENO);
        n = select(maxfd + 1, &rset, NULL, NULL, tvp);
        if (n == 0)
            continue;               /* 逾時：回到迴圈開頭更新倒數 */
        if (n < 0) {
            if (errno == EINTR)
                continue;           /* 迴圈開頭會檢查 got_sigint */
            err_ret("select error");
            break;
        }

        /* ---------- 伺服器訊息 ---------- */
        if (FD_ISSET(sockfd, &rset)) {
            n = read(sockfd, sbuf + slen, sizeof(sbuf) - 1 - slen);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                close(sockfd);
                if (dirty)
                    redraw();       /* 先把最後收到的訊息（如 GAMEOVER）畫出來 */
                if (g.phase == PH_OVER) {
                    say("伺服器已關閉連線，程式結束。\n");
                    exit(0);
                }
                say("\n! 與伺服器的連線中斷%s%s，程式結束。\n",
                    n < 0 ? "：" : "", n < 0 ? strerror(errno) : "");
                exit(1);
            }
            slen += n;
            while ((nl = memchr(sbuf, '\n', slen)) != NULL) {
                int linelen = nl - sbuf;

                *nl = '\0';
                if (linelen > 0 && sbuf[linelen - 1] == '\r')
                    sbuf[linelen - 1] = '\0';
                handle_server_line(sbuf);
                slen -= linelen + 1;
                memmove(sbuf, nl + 1, slen);
            }
            if (slen >= (int) sizeof(sbuf) - 1)
                slen = 0;           /* 異常超長行：丟棄 */
        }

        /* ---------- 鍵盤輸入 ---------- */
        if (!stdin_eof && FD_ISSET(STDIN_FILENO, &rset)) {
            n = read(STDIN_FILENO, kbuf + klen, sizeof(kbuf) - 1 - klen);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                /* Ctrl+D（或 stdin 錯誤） */
                if (g.phase == PH_NICK || g.phase == PH_LOBBY)
                    leave_and_exit("大廳中收到 Ctrl+D（視同離開）");
                stdin_eof = 1;
                FD_CLR(STDIN_FILENO, &allset);
                if (g.phase == PH_PLAYING)
                    logmsg("* 已進入純觀戰模式（伺服器將自動代打），"
                           "將持續顯示盤面直到牌局結束");
                continue;
            }
            klen += n;
            while ((nl = memchr(kbuf, '\n', klen)) != NULL) {
                int linelen = nl - kbuf;

                *nl = '\0';
                if (linelen > 0 && kbuf[linelen - 1] == '\r')
                    kbuf[linelen - 1] = '\0';
                handle_stdin_line(kbuf);
                klen -= linelen + 1;
                memmove(kbuf, nl + 1, klen);
            }
            if (klen >= (int) sizeof(kbuf) - 1) {
                logmsg("! 輸入過長，已捨棄");
                klen = 0;
            }
        }
    }
    close(sockfd);
    return 0;
}
