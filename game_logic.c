/*
 * game_logic.c -- Online 99 純遊戲邏輯實作（Group 24）
 *
 * 不得 #include "unp.h"；不做任何 I/O。介面說明見 game_logic.h，
 * 規則判定細節見 PROTOCOL.md §8，連線狀態機見 PROTOCOL.md §7。
 */
#include "game_logic.h"

#include <stdio.h>      /* snprintf */
#include <stdlib.h>     /* rand */
#include <string.h>

/* ------------------------------------------------------------------ */
/* 內部輔助                                                            */
/* ------------------------------------------------------------------ */

static const char *const rank_names[14] = {
    "NONE", "A", "2", "3", "4", "5", "6", "7", "8", "9", "10", "J", "Q", "K"
};
static const char suit_chars[4] = { 'S', 'H', 'D', 'C' };

static int valid_seat(const Room *room, int seat)
{
    return seat >= 0 && seat < room->num_players;
}

static void clear_player(Player *p)
{
    memset(p, 0, sizeof(*p));
    p->fd          = -1;
    p->hand_count  = 0;
    p->alive       = 0;
    p->elim_reason = ELIM_NONE;
    p->status      = PLAYER_CONNECTED;
    p->sit_out_next = 0;
}

static Card no_card(void)
{
    Card c;
    c.rank = GL_RANK_NONE;
    c.suit = SUIT_S;
    return c;
}

/* 牌種是否需要 +/- 參數 */
static int needs_sign(int rank)
{
    return rank == 10 || rank == GL_RANK_Q;
}

/* ------------------------------------------------------------------ */
/* 房間 / 大廳管理                                                     */
/* ------------------------------------------------------------------ */

void gl_room_init(Room *room)
{
    int i;

    memset(room, 0, sizeof(*room));
    room->phase       = ROOM_WAITING;
    for (i = 0; i < GL_MAX_PLAYERS; i++)
        clear_player(&room->players[i]);
    room->num_players = 0;
    room->alive_count = 0;
    room->host        = 0;
    room->current     = -1;
    room->dir         = DIR_CCW;
    room->total       = 0;
    room->last_card   = no_card();
    room->deck.count    = 0;
    room->discard.count = 0;
    room->winner      = GL_GAME_CONTINUES;
}

int gl_valid_nick(const char *nick)
{
    size_t i, len;

    if (nick == NULL)
        return 0;
    len = strlen(nick);
    if (len < 1 || len > GL_NICK_MAX)
        return 0;
    for (i = 0; i < len; i++) {
        char ch = nick[i];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
              (ch >= '0' && ch <= '9') || ch == '_'))
            return 0;
    }
    return 1;
}

GlError gl_room_add_player(Room *room, const char *nick, int fd, int *out_seat)
{
    int i, seat;
    Player *p;

    if (!gl_valid_nick(nick))
        return GL_ERR_BAD_NAME;
    for (i = 0; i < room->num_players; i++)
        if (strcmp(room->players[i].nick, nick) == 0)
            return GL_ERR_NAME_TAKEN;
    if (room->num_players >= GL_MAX_PLAYERS)
        return GL_ERR_ROOM_FULL;

    seat = room->num_players++;
    p = &room->players[seat];
    clear_player(p);
    strcpy(p->nick, nick);      /* 長度已由 gl_valid_nick 保證 */
    p->fd = fd;
    room->host = 0;
    if (out_seat != NULL)
        *out_seat = seat;
    return GL_OK;
}

void gl_room_remove_player(Room *room, int seat)
{
    int i;

    if (!valid_seat(room, seat))
        return;
    for (i = seat; i < room->num_players - 1; i++)
        room->players[i] = room->players[i + 1];
    room->num_players--;
    clear_player(&room->players[room->num_players]);
    room->host = 0;
}

int gl_start_game(Room *room, int first_seat)
{
    int i;

    if (room->num_players < GL_MIN_PLAYERS || room->num_players > GL_MAX_PLAYERS)
        return -1;
    if (!valid_seat(room, first_seat))
        return -1;

    gl_deck_init(&room->deck);
    gl_shuffle(&room->deck);
    room->discard.count = 0;

    for (i = 0; i < room->num_players; i++) {
        Player *p = &room->players[i];
        p->hand_count   = 0;
        p->alive        = 1;
        p->elim_reason  = ELIM_NONE;
        p->status       = PLAYER_CONNECTED;
        p->sit_out_next = 0;
    }
    room->alive_count = room->num_players;
    room->total       = 0;
    room->dir         = DIR_CCW;
    room->last_card   = no_card();
    room->winner      = GL_GAME_CONTINUES;
    room->current     = first_seat;
    room->phase       = ROOM_PLAYING;

    return gl_deal(room);
}

/* ------------------------------------------------------------------ */
/* 牌堆                                                                */
/* ------------------------------------------------------------------ */

void gl_deck_init(CardPile *pile)
{
    int s, r;

    pile->count = 0;
    for (s = 0; s < 4; s++)
        for (r = 1; r <= 13; r++) {
            pile->cards[pile->count].rank = (unsigned char)r;
            pile->cards[pile->count].suit = (unsigned char)s;
            pile->count++;
        }
}

void gl_shuffle(CardPile *pile)
{
    int i, j;
    Card tmp;

    for (i = pile->count - 1; i > 0; i--) {
        j = rand() % (i + 1);
        tmp = pile->cards[i];
        pile->cards[i] = pile->cards[j];
        pile->cards[j] = tmp;
    }
}

int gl_draw(Room *room, Card *out, int *reshuffled)
{
    if (room->deck.count == 0) {
        if (room->discard.count == 0)
            return -1;
        /* 棄牌堆整疊洗回牌堆；桌面總點數與 last_card 不受影響 */
        memcpy(room->deck.cards, room->discard.cards,
               (size_t)room->discard.count * sizeof(Card));
        room->deck.count    = room->discard.count;
        room->discard.count = 0;
        gl_shuffle(&room->deck);
        if (reshuffled != NULL)
            *reshuffled = 1;
    }
    *out = room->deck.cards[--room->deck.count];
    return 0;
}

int gl_deal(Room *room)
{
    int i;

    for (i = 0; i < room->num_players; i++) {
        Player *p = &room->players[i];
        if (!p->alive)
            continue;
        while (p->hand_count < GL_HAND_SIZE) {
            if (gl_draw(room, &p->hand[p->hand_count], NULL) < 0)
                return -1;
            p->hand_count++;
        }
    }
    return 0;
}

void gl_discard(Room *room, Card c)
{
    if (room->discard.count < GL_DECK_SIZE)
        room->discard.cards[room->discard.count++] = c;
}

/* ------------------------------------------------------------------ */
/* 出牌：解析、驗證、結算                                              */
/* ------------------------------------------------------------------ */

/* 讀一個以空白分隔的欄位；回傳欄位長度，*pp 前進到欄位之後。 */
static size_t next_token(const char **pp, const char **start)
{
    const char *p = *pp;
    size_t len = 0;

    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    *start = p;
    while (p[len] != '\0' && p[len] != ' ' && p[len] != '\t' &&
           p[len] != '\r' && p[len] != '\n')
        len++;
    *pp = p + len;
    return len;
}

/* 欄位全為數字且長度 1~3 時回傳其值，否則 -1 */
static int parse_small_uint(const char *s, size_t len)
{
    size_t i;
    int v = 0;

    if (len < 1 || len > 3)
        return -1;
    for (i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        v = v * 10 + (s[i] - '0');
    }
    return v;
}

GlError gl_parse_play(const char *args, PlayAction *out)
{
    const char *p = args, *tok;
    size_t len;
    int n;

    out->hand_idx = -1;
    out->sign     = 0;
    out->target   = -1;
    if (args == NULL)
        return GL_ERR_BAD_COMMAND;

    /* 欄位 1：index（1-based） */
    len = next_token(&p, &tok);
    if (len == 0)
        return GL_ERR_BAD_COMMAND;
    n = parse_small_uint(tok, len);
    if (n < 1)
        return GL_ERR_BAD_INDEX;
    out->hand_idx = n - 1;

    /* 欄位 2（選用）：+ / - / seat */
    len = next_token(&p, &tok);
    if (len > 0) {
        if (len == 1 && tok[0] == '+') {
            out->sign = +1;
        } else if (len == 1 && tok[0] == '-') {
            out->sign = -1;
        } else {
            n = parse_small_uint(tok, len);
            if (n < 0)
                return GL_ERR_BAD_ARG;
            /* seat 0 或超出上限：給一個必定越界的值，交由驗證回 BAD_TARGET，
             * 不能用 -1（-1 代表「沒有帶 arg」）。 */
            out->target = (n >= 1 && n <= GL_MAX_PLAYERS) ? n - 1 : GL_MAX_PLAYERS;
        }
    }

    /* 不可有第 3 個欄位 */
    len = next_token(&p, &tok);
    if (len > 0)
        return GL_ERR_BAD_COMMAND;
    return GL_OK;
}

GlError gl_validate_play(const Room *room, int seat, const PlayAction *act)
{
    const Player *p;
    Card c;
    int has_sign, has_target;

    if (room->phase != ROOM_PLAYING)
        return GL_ERR_NOT_PLAYING;
    if (!valid_seat(room, seat))
        return GL_ERR_NOT_YOUR_TURN;
    p = &room->players[seat];
    if (!p->alive)
        return GL_ERR_ELIMINATED;
    if (seat != room->current)
        return GL_ERR_NOT_YOUR_TURN;
    if (act->hand_idx < 0 || act->hand_idx >= p->hand_count)
        return GL_ERR_BAD_INDEX;

    c = p->hand[act->hand_idx];
    has_sign   = (act->sign != 0);
    has_target = (act->target != -1);

    if (needs_sign(c.rank)) {
        if (has_target || (has_sign && act->sign != 1 && act->sign != -1))
            return GL_ERR_BAD_ARG;
        if (!has_sign)
            return GL_ERR_MISSING_ARG;
    } else if (c.rank == 5) {
        if (has_sign)
            return GL_ERR_BAD_ARG;
        if (!has_target)
            return GL_ERR_MISSING_ARG;
        if (!valid_seat(room, act->target) || act->target == seat ||
            !room->players[act->target].alive)
            return GL_ERR_BAD_TARGET;
    } else {
        if (has_sign || has_target)
            return GL_ERR_BAD_ARG;
    }
    return GL_OK;
}

int gl_card_value_apply(int total, Card c, int sign)
{
    int t;

    switch (c.rank) {
    case 4:
    case 5:
    case GL_RANK_J:
        t = total;
        break;
    case 10:
        t = total + 10 * sign;
        break;
    case GL_RANK_Q:
        t = total + 20 * sign;
        break;
    case GL_RANK_K:
        t = GL_BUST_LIMIT;
        break;
    default:            /* A, 2, 3, 6~9 */
        t = total + c.rank;
        break;
    }
    return t < 0 ? 0 : t;
}

int gl_is_safe_play(const Room *room, int seat, const PlayAction *act)
{
    const Player *p = &room->players[seat];
    Card c = p->hand[act->hand_idx];

    return gl_card_value_apply(room->total, c, act->sign) <= GL_BUST_LIMIT;
}

void gl_resolve_card(Room *room, int seat, Card c, const PlayAction *act,
                     PlayResult *res)
{
    res->seat         = seat;
    res->card         = c;
    res->sign         = needs_sign(c.rank) ? act->sign : 0;
    res->target       = (c.rank == 5) ? act->target : -1;
    res->total_before = room->total;
    res->total_after  = gl_card_value_apply(room->total, c, res->sign);
    res->dir_changed  = 0;

    if (c.rank == 4) {
        room->dir = (room->dir == DIR_CCW) ? DIR_CW : DIR_CCW;
        res->dir_changed = 1;
    }
    room->total     = res->total_after;
    room->last_card = c;

    if (c.rank == 5)
        res->next_seat = act->target;
    else
        res->next_seat = gl_next_alive(room, seat);   /* 4 已先轉向；J 即 Pass */
}

GlError gl_play_card(Room *room, int seat, const PlayAction *act, PlayResult *res)
{
    GlError err;
    Player *p;
    Card c;
    int i;

    err = gl_validate_play(room, seat, act);
    if (err != GL_OK)
        return err;

    memset(res, 0, sizeof(*res));
    res->auto_reason = AUTO_REASON_TIMEOUT;
    res->winner      = GL_GAME_CONTINUES;

    /* 1. 移出手牌（保留其餘順序）並放入棄牌堆 */
    p = &room->players[seat];
    c = p->hand[act->hand_idx];
    for (i = act->hand_idx; i < p->hand_count - 1; i++)
        p->hand[i] = p->hand[i + 1];
    p->hand_count--;
    gl_discard(room, c);

    /* 2. 套用效果 */
    gl_resolve_card(room, seat, c, act, res);

    /* 3. 爆點：回溯總點數並淘汰 */
    if (room->total > GL_BUST_LIMIT) {
        room->total      = res->total_before;
        res->total_after = res->total_before;
        res->busted      = 1;
        gl_eliminate(room, seat, ELIM_BUST);
        res->next_seat   = gl_next_alive(room, seat);
    } else {
        /* 4. 補 1 張（託管者照常補牌） */
        Card nc;
        if (gl_draw(room, &nc, &res->reshuffled) == 0)
            p->hand[p->hand_count++] = nc;
    }

    /* 5. 勝負判定與換人 */
    res->winner = gl_check_winner(room);
    if (res->winner != GL_GAME_CONTINUES) {
        res->game_over = 1;
        res->next_seat = -1;
        room->current  = -1;
    } else {
        room->current = res->next_seat;
    }
    return GL_OK;
}

/* 為 hand_idx 這張牌組出代打用的 PlayAction */
static void auto_action_for(const Room *room, int seat, int hand_idx, PlayAction *out)
{
    Card c = room->players[seat].hand[hand_idx];

    out->hand_idx = hand_idx;
    out->sign     = needs_sign(c.rank) ? -1 : 0;
    out->target   = (c.rank == 5) ? gl_next_alive(room, seat) : -1;
}

int gl_choose_auto_play(const Room *room, int seat, PlayAction *out)
{
    const Player *p = &room->players[seat];
    int i;

    for (i = 0; i < p->hand_count; i++) {
        auto_action_for(room, seat, i, out);
        if (gl_is_safe_play(room, seat, out))
            return 1;
    }
    auto_action_for(room, seat, 0, out);
    return 0;
}

GlError gl_auto_play(Room *room, AutoReason reason, PlayResult *res)
{
    PlayAction act;
    GlError err;
    int seat = room->current;

    if (room->phase != ROOM_PLAYING)
        return GL_ERR_NOT_PLAYING;
    if (!valid_seat(room, seat))
        return GL_ERR_NOT_YOUR_TURN;
    if (room->players[seat].hand_count <= 0)
        return GL_ERR_BAD_INDEX;

    gl_choose_auto_play(room, seat, &act);
    err = gl_play_card(room, seat, &act, res);
    if (err != GL_OK)
        return err;
    res->auto_played = 1;
    res->auto_reason = reason;
    return GL_OK;
}

/* ------------------------------------------------------------------ */
/* 輪轉、淘汰與勝負                                                    */
/* ------------------------------------------------------------------ */

int gl_next_alive(const Room *room, int from)
{
    int n = room->num_players, k, s;

    if (n <= 0)
        return -1;
    for (k = 1; k < n; k++) {
        s = ((from + k * (int)room->dir) % n + n) % n;
        if (room->players[s].alive)
            return s;
    }
    return -1;
}

void gl_eliminate(Room *room, int seat, ElimReason reason)
{
    Player *p;
    int i;

    if (!valid_seat(room, seat))
        return;
    p = &room->players[seat];
    if (!p->alive)
        return;
    for (i = 0; i < p->hand_count; i++)
        gl_discard(room, p->hand[i]);
    p->hand_count  = 0;
    p->alive       = 0;
    p->elim_reason = reason;
    room->alive_count--;
}

int gl_check_winner(Room *room)
{
    int i, result = GL_GAME_CONTINUES;

    if (room->phase == ROOM_FINISHED)
        return room->winner;
    if (room->phase != ROOM_PLAYING)
        return GL_GAME_CONTINUES;

    if (room->alive_count == 1) {
        for (i = 0; i < room->num_players; i++)
            if (room->players[i].alive)
                result = i;
    } else if (room->alive_count <= 0 || gl_count_connected_alive(room) == 0) {
        /* 0 人存活，或 ≥2 名存活者全部託管（離線者已淘汰，不會留在這裡） */
        result = GL_NO_WINNER;
    }

    if (result != GL_GAME_CONTINUES) {
        room->phase  = ROOM_FINISHED;
        room->winner = result;
        for (i = 0; i < room->num_players; i++)
            if (room->players[i].status != PLAYER_CONNECTED)
                room->players[i].sit_out_next = 1;
    }
    return result;
}

/* ------------------------------------------------------------------ */
/* 連線狀態                                                            */
/* ------------------------------------------------------------------ */

int gl_is_online(PlayerStatus st)
{
    return st == PLAYER_CONNECTED || st == PLAYER_AUTO_PLAY;
}

int gl_player_leave(Room *room, int seat, PlayerStatus st)
{
    Player *p;

    if (st != PLAYER_DISCONNECTED && st != PLAYER_LEFT)
        return -1;
    if (!valid_seat(room, seat))
        return -1;
    p = &room->players[seat];
    if (!gl_is_online(p->status))
        return 0;

    p->status       = st;
    p->fd           = -1;
    p->sit_out_next = 1;
    if (room->phase != ROOM_PLAYING || !p->alive)
        return 0;

    /* 永久離線 = 淘汰：不保留座位、不再代打 */
    gl_eliminate(room, seat, st == PLAYER_LEFT ? ELIM_LEFT : ELIM_DISCONNECTED);
    if (room->current == seat)
        room->current = gl_next_alive(room, seat);
    gl_check_winner(room);      /* 只剩 1 人存活 → 立即結束、該人獲勝 */
    return 1;
}

int gl_mark_auto_play(Room *room, int seat)
{
    Player *p;

    if (!valid_seat(room, seat))
        return 0;
    p = &room->players[seat];
    if (p->status != PLAYER_CONNECTED)
        return 0;
    p->status       = PLAYER_AUTO_PLAY;
    p->sit_out_next = 1;
    return 1;
}

int gl_player_resume(Room *room, int seat)
{
    Player *p;

    if (!valid_seat(room, seat))
        return 0;
    p = &room->players[seat];
    if (p->status != PLAYER_AUTO_PLAY)
        return 0;
    p->status       = PLAYER_CONNECTED;
    p->sit_out_next = 0;
    return 1;
}

int gl_should_auto_play_now(const Room *room)
{
    if (room->phase != ROOM_PLAYING || !valid_seat(room, room->current))
        return 0;
    return room->players[room->current].alive &&
           room->players[room->current].status == PLAYER_AUTO_PLAY;
}

AutoReason gl_auto_reason_for(PlayerStatus st)
{
    return st == PLAYER_AUTO_PLAY ? AUTO_REASON_AUTO_PLAY : AUTO_REASON_TIMEOUT;
}

int gl_count_connected_alive(const Room *room)
{
    int i, n = 0;

    for (i = 0; i < room->num_players; i++)
        if (room->players[i].alive && room->players[i].status == PLAYER_CONNECTED)
            n++;
    return n;
}

int gl_eligible_next_round(const Player *p)
{
    return p->status == PLAYER_CONNECTED && p->sit_out_next == 0;
}

/* ------------------------------------------------------------------ */
/* 字串輔助                                                            */
/* ------------------------------------------------------------------ */

int gl_card_to_str(Card c, char *buf, size_t n)
{
    int w;

    if (buf == NULL || n == 0)
        return 0;
    if (c.rank == GL_RANK_NONE || c.rank > GL_RANK_K || c.suit > SUIT_C)
        w = snprintf(buf, n, "NONE");
    else
        w = snprintf(buf, n, "%s%c", rank_names[c.rank], suit_chars[c.suit]);
    return w < 0 ? 0 : w;
}

int gl_card_from_str(const char *s, Card *out)
{
    size_t len;
    int r, su;

    if (s == NULL)
        return -1;
    if (strcmp(s, "NONE") == 0) {
        *out = no_card();
        return 0;
    }
    len = strlen(s);
    if (len < 2 || len > 3)
        return -1;
    for (su = 0; su < 4; su++)
        if (s[len - 1] == suit_chars[su])
            break;
    if (su == 4)
        return -1;
    for (r = 1; r <= GL_RANK_K; r++) {
        const char *name = rank_names[r];
        if (strlen(name) == len - 1 && strncmp(s, name, len - 1) == 0) {
            out->rank = (unsigned char)r;
            out->suit = (unsigned char)su;
            return 0;
        }
    }
    return -1;
}

const char *gl_dir_str(Direction d)
{
    return d == DIR_CW ? "CW" : "CCW";
}

const char *gl_error_code(GlError e)
{
    switch (e) {
    case GL_OK:                return "OK";
    case GL_ERR_NOT_PLAYING:   return "NOT_PLAYING";
    case GL_ERR_NOT_YOUR_TURN: return "NOT_YOUR_TURN";
    case GL_ERR_ELIMINATED:    return "ELIMINATED";
    case GL_ERR_BAD_INDEX:     return "BAD_INDEX";
    case GL_ERR_MISSING_ARG:   return "MISSING_ARG";
    case GL_ERR_BAD_ARG:       return "BAD_ARG";
    case GL_ERR_BAD_TARGET:    return "BAD_TARGET";
    case GL_ERR_BAD_COMMAND:   return "BAD_COMMAND";
    case GL_ERR_ROOM_FULL:     return "ROOM_FULL";
    case GL_ERR_NAME_TAKEN:    return "NAME_TAKEN";
    case GL_ERR_BAD_NAME:      return "BAD_NAME";
    }
    return "BAD_COMMAND";
}

const char *gl_elim_str(ElimReason r)
{
    switch (r) {
    case ELIM_BUST:         return "BUST";
    case ELIM_LEFT:         return "LEFT";
    case ELIM_DISCONNECTED: return "DISCONNECTED";
    case ELIM_NONE:         break;
    }
    return "NONE";
}

const char *gl_status_str(PlayerStatus st)
{
    switch (st) {
    case PLAYER_CONNECTED:    return "CONNECTED";
    case PLAYER_AUTO_PLAY:    return "AUTO_PLAY";
    case PLAYER_DISCONNECTED: return "DISCONNECTED";
    case PLAYER_LEFT:         return "LEFT";
    }
    return "CONNECTED";
}

char gl_status_char(PlayerStatus st)
{
    switch (st) {
    case PLAYER_CONNECTED:    return 'C';
    case PLAYER_AUTO_PLAY:    return 'A';
    case PLAYER_DISCONNECTED: return 'D';
    case PLAYER_LEFT:         return 'L';
    }
    return 'C';
}

const char *gl_auto_reason_str(AutoReason r)
{
    switch (r) {
    case AUTO_REASON_TIMEOUT:      return "TIMEOUT";
    case AUTO_REASON_AUTO_PLAY:    return "AUTO_PLAY";
    }
    return "TIMEOUT";
}

void gl_alive_mask(const Room *room, char *buf)
{
    int i;

    for (i = 0; i < room->num_players; i++)
        buf[i] = room->players[i].alive ? '1' : '0';
    buf[i] = '\0';
}

void gl_status_mask(const Room *room, char *buf)
{
    int i;

    for (i = 0; i < room->num_players; i++)
        buf[i] = gl_status_char(room->players[i].status);
    buf[i] = '\0';
}
