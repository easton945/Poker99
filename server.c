/*
 * server.c -- Online 99 Server（Group 24）
 *
 * 單一執行檔，包含兩種角色：
 *   - Parent（大廳）：select() 接收連線與 JOIN / START，湊滿 4 人或 2~3 人
 *     房主 START 時 fork() 出 Child，隨即 Close() 該批 connfd 並清空大廳。
 *   - Child（房間）：Close(listenfd) 後以 select() 處理房內 2~4 名玩家與
 *     30 秒回合倒數，遊戲規則全部交給 game_logic.c。
 *
 * 協定見 PROTOCOL.md；實作限制見 CLAUDE.md：
 *   - 進入主迴圈後一律使用小寫 select() / read() / writen()。
 *   - 每個連線有自己的 inbuf[MAXLINE] / inlen，每次 select() 醒來只 read() 一次，
 *     以 '\n' 切出完整指令；不使用 unp 的 readline()。
 *   - 廣播途中寫入失敗只標記 pending_dc，整輪廣播結束後才統一處理離線。
 *
 * 用法：./server [port]     （預設 SERV_PORT）
 */
#include	"unp.h"
#include	<stdarg.h>
#include	"game_logic.h"

#define MAX_LOBBY_CONNS     64      /* 大廳同時連線上限（含尚未 JOIN 者） */
#define MSG_MAX             (PROTO_MAX_LINE * 2)

/* ------------------------------------------------------------------ */
/* 共用：逐行接收緩衝區                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
    char inbuf[MAXLINE];
    int  inlen;
    int  discarding;    /* 1 = 正在丟棄超長行，直到下一個 '\n' */
} LineBuf;

static void
linebuf_reset(LineBuf *lb)
{
    lb->inlen = 0;
    lb->discarding = 0;
}

/*
 * 從 lb 取出下一則完整訊息到 out（大小至少 PROTO_MAX_LINE，去掉 "\r\n"）。
 * 回傳 1 = 取得一行；0 = 沒有完整的行；-1 = 丟棄了一行超長訊息
 * （呼叫端須回 ERROR LINE_TOO_LONG）。已取出的資料會立刻從緩衝區移除，
 * 所以 fork() 當下緩衝區裡剩的正好是尚未處理的位元組。
 */
static int
linebuf_next(LineBuf *lb, char *out)
{
    char   *nl;
    size_t  linelen;
    int     drop, toolong;

    for ( ; ; ) {
        nl = memchr(lb->inbuf, '\n', lb->inlen);
        if (nl == NULL) {
            if (lb->inlen >= PROTO_MAX_LINE) {
                /* 已超過上限仍沒有 '\n'：丟掉並進入丟棄模式 */
                int was = lb->discarding;
                lb->inlen = 0;
                lb->discarding = 1;
                if (!was)
                    return -1;
            } else if (lb->discarding) {
                lb->inlen = 0;
            }
            return 0;
        }

        linelen = (size_t)(nl - lb->inbuf) + 1;     /* 含 '\n' */
        drop    = lb->discarding;
        toolong = linelen > PROTO_MAX_LINE;
        if (!drop && !toolong) {
            memcpy(out, lb->inbuf, linelen - 1);
            out[linelen - 1] = '\0';
            if (linelen >= 2 && out[linelen - 2] == '\r')
                out[linelen - 2] = '\0';
        }
        memmove(lb->inbuf, nl + 1, lb->inlen - linelen);
        lb->inlen -= (int)linelen;
        lb->discarding = 0;

        if (drop)
            continue;       /* 這是之前超長行的尾巴 */
        if (toolong)
            return -1;
        return 1;
    }
}

/* 把 line 切成「關鍵字」與「其餘參數」；回傳參數起點（可能是空字串）。 */
static char *
split_keyword(char *line)
{
    char *p, *end;

    /* 去掉行尾空白 */
    end = line + strlen(line);
    while (end > line && (end[-1] == ' ' || end[-1] == '\t'))
        *--end = '\0';

    p = strchr(line, ' ');
    if (p == NULL)
        return end;         /* 指向 '\0' */
    *p++ = '\0';
    while (*p == ' ')
        p++;
    return p;
}

/* 整行一次寫出；成功回傳 0，失敗（EPIPE 等）回傳 -1。 */
static int
send_line(int fd, const char *msg)
{
    size_t len = strlen(msg);

    return writen(fd, msg, len) == (ssize_t)len ? 0 : -1;
}

/* ERROR 的自由文字說明（僅供顯示） */
static const char *
err_text(const char *code)
{
    static const struct { const char *code, *text; } tbl[] = {
        { "BAD_COMMAND",        "unknown command or wrong number of fields" },
        { "LINE_TOO_LONG",      "line exceeds 256 bytes" },
        { "BAD_NAME",           "nickname must be 1-16 chars of [A-Za-z0-9_]" },
        { "NAME_TAKEN",         "nickname already in use" },
        { "ALREADY_JOINED",     "you have already joined" },
        { "NOT_JOINED",         "send JOIN <nickname> first" },
        { "NOT_HOST",           "only the host can start the game" },
        { "NOT_ENOUGH_PLAYERS", "need at least 2 players to start" },
        { "NOT_PLAYING",        "game has not started" },
        { "NOT_YOUR_TURN",      "it is not your turn" },
        { "ELIMINATED",         "you have been eliminated" },
        { "BAD_INDEX",          "no such card in your hand" },
        { "MISSING_ARG",        "10/Q require + or -, 5 requires a target seat" },
        { "BAD_ARG",            "invalid argument for this card" },
        { "BAD_TARGET",         "target must be another alive player" },
        { "GAME_IN_PROGRESS",   "game already in progress" },
        { "ROOM_FULL",          "lobby is full" },
    };
    size_t i;

    for (i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++)
        if (strcmp(tbl[i].code, code) == 0)
            return tbl[i].text;
    return "error";
}

/* ================================================================== */
/* Child Server（房間）                                                */
/* ================================================================== */

static Room     room;
static LineBuf  seat_in[GL_MAX_PLAYERS];
static int      pending_dc[GL_MAX_PLAYERS];     /* 廣播途中寫入失敗，待統一處理 */
static int      gameover_sent;
static time_t   turn_deadline;

static int
seat_online(int s)
{
    return room.players[s].fd >= 0 && gl_is_online(room.players[s].status);
}

/* 私訊；寫入失敗只做標記，不在這裡處理離線 */
static void
child_send(int s, const char *msg)
{
    if (!seat_online(s) || pending_dc[s])
        return;
    if (send_line(room.players[s].fd, msg) < 0)
        pending_dc[s] = 1;
}

static void
child_sendf(int s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void
child_sendf(int s, const char *fmt, ...)
{
    char    msg[MSG_MAX];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    child_send(s, msg);
}

/* 房內全體（fd 仍開著的 CONNECTED / AUTO_PLAY，含觀戰者） */
static void
child_broadcastf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void
child_broadcastf(const char *fmt, ...)
{
    char    msg[MSG_MAX];
    va_list ap;
    int     s;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    for (s = 0; s < room.num_players; s++)
        child_send(s, msg);
}

static void
child_send_error(int s, const char *code)
{
    child_sendf(s, "ERROR %s %s\n", code, err_text(code));
}

static void child_send_gameover(void);
static void child_begin_turn(void);
static void child_broadcast_state(void);

/* 關閉 fd、轉為 LEFT / DISCONNECTED（永久離線）並廣播 PSTATUS。
 * 牌局中仍存活的玩家會被 gl_player_leave() 直接淘汰（不再代打），接著廣播
 * ELIM <seat> LEFT|DISCONNECTED；只剩 1 人存活時立即 GAMEOVER，否則廣播新的
 * STATE（若離線者正是當前出牌者，回合已順移給下一位存活者並重設倒數）。
 * 只能在一輪廣播結束後呼叫（child_settle / 讀取處理），不可在廣播迴圈內呼叫。 */
static void
child_close_seat(int s, PlayerStatus st)
{
    int was_current, eliminated;

    if (!seat_online(s))
        return;
    Close(room.players[s].fd);
    was_current = (room.phase == ROOM_PLAYING && room.current == s);
    eliminated = gl_player_leave(&room, s, st) == 1;
    pending_dc[s] = 0;
    fprintf(stderr, "[room %ld] seat %d (%s) -> %s%s\n",
            (long)getpid(), s + 1, room.players[s].nick, gl_status_str(st),
            eliminated ? " (eliminated)" : "");
    child_broadcastf("PSTATUS %d %s\n", s + 1, gl_status_str(st));
    if (!eliminated || gameover_sent)
        return;

    child_broadcastf("ELIM %d %s\n", s + 1, gl_elim_str(room.players[s].elim_reason));
    if (room.phase == ROOM_FINISHED) {
        child_send_gameover();
    } else {
        if (was_current)
            child_begin_turn();
        child_broadcast_state();
    }
}

static void
child_send_gameover(void)
{
    if (gameover_sent)
        return;
    if (room.winner >= 0)
        child_broadcastf("GAMEOVER %d %s\n", room.winner + 1,
                         room.players[room.winner].nick);
    else
        child_broadcastf("GAMEOVER 0 NONE\n");
    gameover_sent = 1;
    fprintf(stderr, "[room %ld] game over, winner %d\n",
            (long)getpid(), room.winner >= 0 ? room.winner + 1 : 0);
}

/* 一輪訊息送完後才呼叫：把廣播途中寫入失敗的座位統一轉為 DISCONNECTED，
 * 再檢查牌局是否因此結束。 */
static void
child_settle(void)
{
    int s, progress;

    do {
        progress = 0;
        for (s = 0; s < room.num_players; s++) {
            if (!pending_dc[s])
                continue;
            if (seat_online(s)) {
                child_close_seat(s, PLAYER_DISCONNECTED);   /* 可能再標記他人 */
                progress = 1;
            }
            pending_dc[s] = 0;
        }
    } while (progress);

    if (gameover_sent)
        return;
    if (room.phase == ROOM_PLAYING)
        gl_check_winner(&room);
    if (room.phase == ROOM_FINISHED)
        child_send_gameover();
}

static void
child_send_hand(int s)
{
    char  msg[MSG_MAX], card[8];
    int   i, len;
    const Player *p = &room.players[s];

    if (!p->alive)
        return;
    len = snprintf(msg, sizeof(msg), "HAND");
    for (i = 0; i < p->hand_count; i++) {
        gl_card_to_str(p->hand[i], card, sizeof(card));
        len += snprintf(msg + len, sizeof(msg) - len, " %s", card);
    }
    snprintf(msg + len, sizeof(msg) - len, "\n");
    child_send(s, msg);
}

/* 輪到 CONNECTED 玩家時重設絕對截止時間 */
static void
child_begin_turn(void)
{
    int cur = room.current;

    if (cur >= 0 && room.players[cur].status == PLAYER_CONNECTED)
        turn_deadline = time(NULL) + GL_TURN_TIMEOUT;
}

static void
child_broadcast_state(void)
{
    char   alive[GL_MAX_PLAYERS + 1], status[GL_MAX_PLAYERS + 1], card[8];
    long   left = 0;
    int    cur = room.current;

    gl_alive_mask(&room, alive);
    gl_status_mask(&room, status);
    gl_card_to_str(room.last_card, card, sizeof(card));
    if (cur >= 0 && room.players[cur].status == PLAYER_CONNECTED) {
        left = (long)(turn_deadline - time(NULL));
        if (left < 0)
            left = 0;
    }
    child_broadcastf("STATE %d %d %s %s %s %ld %s\n",
                     room.total, cur + 1, gl_dir_str(room.dir), card,
                     alive, left, status);
}

/* 依 PROTOCOL.md §5 的順序送出一次出牌（含代打）的所有訊息 */
static void
child_announce(const PlayResult *r)
{
    char card[8];

    if (r->auto_played)
        child_broadcastf("AUTO %d %s\n", r->seat + 1,
                         gl_auto_reason_str(r->auto_reason));

    gl_card_to_str(r->card, card, sizeof(card));
    if (r->sign != 0)
        child_broadcastf("PLAYED %d %s %d %c\n", r->seat + 1, card,
                         r->total_after, r->sign > 0 ? '+' : '-');
    else if (r->target >= 0)
        child_broadcastf("PLAYED %d %s %d %d\n", r->seat + 1, card,
                         r->total_after, r->target + 1);
    else
        child_broadcastf("PLAYED %d %s %d\n", r->seat + 1, card, r->total_after);

    if (r->reshuffled)
        child_broadcastf("RESHUFFLE %d\n", room.deck.count);
    if (r->busted)
        child_broadcastf("ELIM %d %s\n", r->seat + 1, gl_elim_str(ELIM_BUST));
    else
        child_send_hand(r->seat);

    if (r->game_over) {
        child_send_gameover();
    } else {
        child_begin_turn();
        child_broadcast_state();
    }
}

/* 替 room.current 代打 */
static void
child_do_auto(AutoReason reason)
{
    PlayResult res;

    if (gl_auto_play(&room, reason, &res) != GL_OK) {
        /* 理論上不會發生（存活者手上必有牌）；保守起見直接結束牌局 */
        fprintf(stderr, "[room %ld] auto play failed, aborting game\n", (long)getpid());
        room.phase  = ROOM_FINISHED;
        room.winner = GL_NO_WINNER;
        child_send_gameover();
        return;
    }
    child_announce(&res);
    child_settle();
}

/* 當前 CONNECTED 玩家 30 秒逾時：PSTATUS AUTO_PLAY → 檢查結束 → AUTO TIMEOUT */
static void
child_timeout(void)
{
    int s = room.current;

    if (gl_mark_auto_play(&room, s))
        child_broadcastf("PSTATUS %d %s\n", s + 1, gl_status_str(PLAYER_AUTO_PLAY));
    child_settle();
    if (!gameover_sent && room.phase == ROOM_PLAYING && room.current == s &&
        room.players[s].status == PLAYER_AUTO_PLAY)
        child_do_auto(AUTO_REASON_TIMEOUT);
    /* 若他在 PSTATUS 廣播時已斷線，child_settle() 已將他淘汰並把回合交給下一位 */
}

static void
child_handle_play(int s, const char *args)
{
    PlayAction act;
    PlayResult res;
    GlError    err;

    /* 先檢查身分，順序同 gl_validate_play()：ELIMINATED -> NOT_YOUR_TURN -> 語法 */
    if (room.phase != ROOM_PLAYING)
        err = GL_ERR_NOT_PLAYING;
    else if (!room.players[s].alive)
        err = GL_ERR_ELIMINATED;
    else if (room.current != s)
        err = GL_ERR_NOT_YOUR_TURN;
    else if ((err = gl_parse_play(args, &act)) == GL_OK)
        err = gl_play_card(&room, s, &act, &res);

    if (err != GL_OK) {
        /* 不改變狀態、不重置倒數 */
        child_send_error(s, gl_error_code(err));
        return;
    }
    child_announce(&res);
}

static void
child_handle_line(int s, char *line)
{
    char *rest = split_keyword(line);

    if (line[0] == '\0')
        return;                                 /* 空行忽略 */
    if (strcmp(line, "LEAVE") == 0) {
        child_close_seat(s, PLAYER_LEFT);
    } else if (strcmp(line, "RESUME") == 0) {
        if (gl_player_resume(&room, s))         /* 非 AUTO_PLAY 時忽略 */
            child_broadcastf("PSTATUS %d %s\n", s + 1, gl_status_str(PLAYER_CONNECTED));
    } else if (strcmp(line, "PLAY") == 0) {
        child_handle_play(s, rest);
    } else if (strcmp(line, "JOIN") == 0 || strcmp(line, "START") == 0) {
        child_send_error(s, "GAME_IN_PROGRESS");
    } else {
        child_send_error(s, "BAD_COMMAND");
    }
    child_settle();
}

/* 處理 seat_in[s] 中所有完整的行 */
static void
child_process_lines(int s)
{
    char line[PROTO_MAX_LINE];
    int  r;

    while (!gameover_sent && seat_online(s) && !pending_dc[s] &&
           (r = linebuf_next(&seat_in[s], line)) != 0) {
        if (r < 0) {
            child_send_error(s, "LINE_TOO_LONG");
            child_settle();
        } else {
            child_handle_line(s, line);
        }
    }
}

/* select() 判定可讀：只呼叫一次小寫 read() */
static void
child_read(int s)
{
    LineBuf *lb = &seat_in[s];
    ssize_t  n;

    n = read(room.players[s].fd, lb->inbuf + lb->inlen, sizeof(lb->inbuf) - lb->inlen);
    if (n < 0 && errno == EINTR)
        return;
    if (n <= 0) {                               /* EOF 或 ECONNRESET 等 */
        child_close_seat(s, PLAYER_DISCONNECTED);
        child_settle();
        return;
    }
    lb->inlen += (int)n;
    child_process_lines(s);
}

static void
child_run(void) __attribute__((noreturn));
static void
child_run(void)
{
    char           msg[MSG_MAX];
    fd_set         rset;
    struct timeval tv;
    int            s, maxfd, n, len;
    time_t         left;

    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    gameover_sent = 0;
    memset(pending_dc, 0, sizeof(pending_dc));

    if (gl_start_game(&room, 0) < 0) {
        fprintf(stderr, "[room %ld] gl_start_game failed\n", (long)getpid());
        for (s = 0; s < room.num_players; s++)
            if (room.players[s].fd >= 0)
                Close(room.players[s].fd);
        exit(1);
    }
    fprintf(stderr, "[room %ld] game started with %d players\n",
            (long)getpid(), room.num_players);

    /* 開局：GAMESTART → HAND → STATE */
    for (s = 0; s < room.num_players; s++) {
        int i;
        len = snprintf(msg, sizeof(msg), "GAMESTART %d %d", room.num_players, s + 1);
        for (i = 0; i < room.num_players; i++)
            len += snprintf(msg + len, sizeof(msg) - len, " %s", room.players[i].nick);
        snprintf(msg + len, sizeof(msg) - len, "\n");
        child_send(s, msg);
    }
    for (s = 0; s < room.num_players; s++)
        child_send_hand(s);
    child_begin_turn();
    child_broadcast_state();
    child_settle();

    /* 大廳時已收到、尚未處理的指令（例如緊接在 START 之後送來的） */
    for (s = 0; s < room.num_players; s++)
        child_process_lines(s);

    for ( ; ; ) {
        /* 1. 當前玩家為 AUTO_PLAY（託管）：不進 select()，直接代打（可能連續多人） */
        while (!gameover_sent && gl_should_auto_play_now(&room))
            child_do_auto(gl_auto_reason_for(room.players[room.current].status));
        if (gameover_sent || room.phase != ROOM_PLAYING)
            break;

        FD_ZERO(&rset);
        maxfd = -1;
        for (s = 0; s < room.num_players; s++) {
            if (seat_online(s)) {
                FD_SET(room.players[s].fd, &rset);
                if (room.players[s].fd > maxfd)
                    maxfd = room.players[s].fd;
            }
        }
        if (maxfd < 0)
            break;                              /* 無人可通知 */

        /* 2. 依絕對時間戳重算 timeout，不依賴 select() 改寫後的 tv */
        left = turn_deadline - time(NULL);
        tv.tv_sec  = left < 0 ? 0 : left;
        tv.tv_usec = 0;

        n = select(maxfd + 1, &rset, NULL, NULL, &tv);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            err_ret("[room %ld] select error", (long)getpid());
            break;
        }

        /* 3. 可讀的 fd */
        for (s = 0; s < room.num_players && !gameover_sent; s++)
            if (seat_online(s) && FD_ISSET(room.players[s].fd, &rset))
                child_read(s);

        /* 4. 逾時（以絕對時間判斷；select 回傳 0 或剛好同時有輸入都適用） */
        if (!gameover_sent && room.phase == ROOM_PLAYING && room.current >= 0 &&
            room.players[room.current].status == PLAYER_CONNECTED &&
            time(NULL) >= turn_deadline)
            child_timeout();
    }

    if (!gameover_sent) {
        if (room.phase == ROOM_PLAYING)
            gl_check_winner(&room);
        if (room.phase != ROOM_FINISHED) {
            room.phase  = ROOM_FINISHED;
            room.winner = GL_NO_WINNER;
        }
        child_send_gameover();
    }
    for (s = 0; s < room.num_players; s++)
        if (room.players[s].fd >= 0)
            Close(room.players[s].fd);
    exit(0);
}

/* ================================================================== */
/* Parent Server（大廳）                                               */
/* ================================================================== */

typedef struct {
    int     fd;         /* -1 = 空槽 */
    int     joined;
    int     dead;       /* 寫入失敗 / LEAVE / EOF：待 lobby_reap() 移除 */
    LineBuf in;
} LobbyConn;

static LobbyConn conns[MAX_LOBBY_CONNS];
static Room      lobby;
static fd_set    allset;
static int       listenfd;
static int       host_start_requested;

static void
sig_chld(int signo)
{
    int   saved_errno = errno, stat;
    pid_t pid;

    (void)signo;
    while ((pid = waitpid(-1, &stat, WNOHANG)) > 0)
        ;
    errno = saved_errno;
}

static LobbyConn *
conn_by_fd(int fd)
{
    int i;

    for (i = 0; i < MAX_LOBBY_CONNS; i++)
        if (conns[i].fd == fd)
            return &conns[i];
    return NULL;
}

static int
lobby_seat_of(int fd)
{
    int i;

    for (i = 0; i < lobby.num_players; i++)
        if (lobby.players[i].fd == fd)
            return i;
    return -1;
}

static void
conn_clear(LobbyConn *c)
{
    c->fd = -1;
    c->joined = 0;
    c->dead = 0;
    linebuf_reset(&c->in);
}

static void
lobby_send(LobbyConn *c, const char *msg)
{
    if (c == NULL || c->fd < 0 || c->dead)
        return;
    if (send_line(c->fd, msg) < 0)
        c->dead = 1;
}

static void
lobby_send_error(LobbyConn *c, const char *code)
{
    char msg[MSG_MAX];

    snprintf(msg, sizeof(msg), "ERROR %s %s\n", code, err_text(code));
    lobby_send(c, msg);
}

/* LOBBY <count> <host_nick> [<nick2> ...] 給大廳全體 */
static void
lobby_broadcast(void)
{
    char msg[MSG_MAX];
    int  i, len;

    len = snprintf(msg, sizeof(msg), "LOBBY %d", lobby.num_players);
    for (i = 0; i < lobby.num_players; i++)
        len += snprintf(msg + len, sizeof(msg) - len, " %s", lobby.players[i].nick);
    snprintf(msg + len, sizeof(msg) - len, "\n");
    for (i = 0; i < lobby.num_players; i++)
        lobby_send(conn_by_fd(lobby.players[i].fd), msg);
}

/* 移除所有標記為 dead 的連線；大廳成員有變動就重送 LOBBY（可能再標記他人） */
static void
lobby_reap(void)
{
    int i, changed;

    do {
        changed = 0;
        for (i = 0; i < MAX_LOBBY_CONNS; i++) {
            LobbyConn *c = &conns[i];
            if (c->fd < 0 || !c->dead)
                continue;
            if (c->joined) {
                int seat = lobby_seat_of(c->fd);
                if (seat >= 0) {
                    printf("[lobby] %s left\n", lobby.players[seat].nick);
                    gl_room_remove_player(&lobby, seat);
                    changed = 1;
                }
            }
            FD_CLR(c->fd, &allset);
            Close(c->fd);
            conn_clear(c);
        }
        if (changed)
            lobby_broadcast();
    } while (changed);
}

/* 湊滿 4 人，或房主 START 且 2~3 人時開局。開局回傳 1。 */
static int
lobby_maybe_start(void)
{
    pid_t pid;
    int   i, want;

    want = lobby.num_players >= GL_MAX_PLAYERS ||
           (host_start_requested && lobby.num_players >= GL_MIN_PLAYERS);
    host_start_requested = 0;
    if (!want)
        return 0;

    fflush(stdout);                     /* 避免 stdio 緩衝在 fork 後重複輸出 */
    if ((pid = fork()) < 0) {
        err_ret("fork error");
        return 0;
    }

    if (pid == 0) {
        /* ---- Child ---- */
        Close(listenfd);
        Signal(SIGPIPE, SIG_IGN);
        Signal(SIGCHLD, SIG_DFL);

        room = lobby;
        for (i = 0; i < MAX_LOBBY_CONNS; i++) {
            LobbyConn *c = &conns[i];
            if (c->fd < 0)
                continue;
            int seat = c->joined ? lobby_seat_of(c->fd) : -1;
            if (seat >= 0)
                seat_in[seat] = c->in;  /* 保留尚未處理的位元組 */
            else
                Close(c->fd);           /* 不屬於本房的大廳連線 */
        }
        child_run();
    }

    /* ---- Parent ---- */
    printf("[lobby] forked room pid %ld with %d players\n", (long)pid, lobby.num_players);
    for (i = 0; i < lobby.num_players; i++) {
        LobbyConn *c = conn_by_fd(lobby.players[i].fd);
        if (c == NULL)
            continue;
        FD_CLR(c->fd, &allset);
        Close(c->fd);
        conn_clear(c);
    }
    gl_room_init(&lobby);
    return 1;
}

static void
lobby_handle_line(LobbyConn *c, char *line)
{
    char    msg[MSG_MAX];
    char   *rest = split_keyword(line);
    GlError err;
    int     seat;

    if (line[0] == '\0')
        return;

    if (strcmp(line, "LEAVE") == 0) {
        c->dead = 1;
    } else if (strcmp(line, "JOIN") == 0) {
        if (c->joined) {
            lobby_send_error(c, "ALREADY_JOINED");
        } else if (rest[0] == '\0') {
            lobby_send_error(c, "BAD_NAME");
        } else if (strchr(rest, ' ') != NULL) {
            lobby_send_error(c, "BAD_COMMAND");
        } else if ((err = gl_room_add_player(&lobby, rest, c->fd, &seat)) != GL_OK) {
            lobby_send_error(c, gl_error_code(err));
        } else {
            c->joined = 1;
            printf("[lobby] %s joined (%d/%d)\n", rest, lobby.num_players, GL_MAX_PLAYERS);
            snprintf(msg, sizeof(msg), "JOINED %s\n", rest);
            lobby_send(c, msg);
            lobby_broadcast();
        }
    } else if (strcmp(line, "START") == 0) {
        if (!c->joined)
            lobby_send_error(c, "NOT_JOINED");
        else if (rest[0] != '\0')
            lobby_send_error(c, "BAD_COMMAND");
        else if (lobby_seat_of(c->fd) != lobby.host)
            lobby_send_error(c, "NOT_HOST");
        else if (lobby.num_players < GL_MIN_PLAYERS)
            lobby_send_error(c, "NOT_ENOUGH_PLAYERS");
        else
            host_start_requested = 1;
    } else if (strcmp(line, "PLAY") == 0) {
        lobby_send_error(c, c->joined ? "NOT_PLAYING" : "NOT_JOINED");
    } else if (strcmp(line, "RESUME") == 0) {
        lobby_send_error(c, "NOT_PLAYING");
    } else {
        lobby_send_error(c, "BAD_COMMAND");
    }
}

static void
lobby_process_lines(LobbyConn *c)
{
    char line[PROTO_MAX_LINE];
    int  r;

    /* 開局後 c->fd 會變成 -1，剩下的位元組已隨 fork 交給 Child */
    while (c->fd >= 0 && !c->dead && (r = linebuf_next(&c->in, line)) != 0) {
        if (r < 0)
            lobby_send_error(c, "LINE_TOO_LONG");
        else
            lobby_handle_line(c, line);
        lobby_reap();
        lobby_maybe_start();
    }
}

int
main(int argc, char **argv)
{
    struct sockaddr_in servaddr, cliaddr;
    socklen_t          clilen;
    fd_set             rset;
    int                i, maxfd, nready, connfd, on = 1, port = SERV_PORT;
    ssize_t            n;

    if (argc > 2)
        err_quit("usage: %s [port]", argv[0]);
    if (argc == 2 && (port = atoi(argv[1])) <= 0)
        err_quit("invalid port: %s", argv[1]);

    setvbuf(stdout, NULL, _IOLBF, 0);   /* 大廳日誌逐行輸出 */
    for (i = 0; i < MAX_LOBBY_CONNS; i++)
        conn_clear(&conns[i]);
    gl_room_init(&lobby);

    listenfd = Socket(AF_INET, SOCK_STREAM, 0);
    Setsockopt(listenfd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    bzero(&servaddr, sizeof(servaddr));
    servaddr.sin_family      = AF_INET;
    servaddr.sin_addr.s_addr = htonl(INADDR_ANY);
    servaddr.sin_port        = htons(port);
    Bind(listenfd, (SA *) &servaddr, sizeof(servaddr));
    Listen(listenfd, LISTENQ);

    Signal(SIGPIPE, SIG_IGN);
    Signal(SIGCHLD, sig_chld);

    FD_ZERO(&allset);
    FD_SET(listenfd, &allset);
    printf("[lobby] listening on port %d\n", port);

    for ( ; ; ) {
        rset  = allset;
        maxfd = listenfd;
        for (i = 0; i < MAX_LOBBY_CONNS; i++)
            if (conns[i].fd > maxfd)
                maxfd = conns[i].fd;

        nready = select(maxfd + 1, &rset, NULL, NULL, NULL);
        if (nready < 0) {
            if (errno == EINTR)
                continue;               /* SIGCHLD 等打斷 */
            err_ret("select error");
            continue;
        }

        if (FD_ISSET(listenfd, &rset)) {
            clilen = sizeof(cliaddr);
            connfd = Accept(listenfd, (SA *) &cliaddr, &clilen);
            for (i = 0; i < MAX_LOBBY_CONNS; i++)
                if (conns[i].fd < 0)
                    break;
            if (i == MAX_LOBBY_CONNS || connfd >= FD_SETSIZE) {
                Close(connfd);          /* 大廳已滿 */
            } else {
                conn_clear(&conns[i]);
                conns[i].fd = connfd;
                FD_SET(connfd, &allset);
            }
            if (--nready <= 0)
                continue;
        }

        for (i = 0; i < MAX_LOBBY_CONNS; i++) {
            LobbyConn *c = &conns[i];
            if (c->fd < 0 || c->dead || !FD_ISSET(c->fd, &rset))
                continue;

            n = read(c->fd, c->in.inbuf + c->in.inlen, sizeof(c->in.inbuf) - c->in.inlen);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                c->dead = 1;            /* EOF（含 Ctrl+D）或錯誤：直接移除 */
            else {
                c->in.inlen += (int)n;
                lobby_process_lines(c);
            }
            lobby_reap();
            lobby_maybe_start();
        }
    }
}
