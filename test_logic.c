/*
 * test_logic.c -- game_logic.c 單元測試（Group 24）
 *
 * 編譯：make test_logic   （gcc -std=c99 -Wall -Wextra -pedantic）
 * 執行：./test_logic      全部通過時印出 "ALL TESTS PASSED" 並回傳 0；
 *                         任一 assert 失敗即中止並回傳非 0。
 */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "game_logic.h"

static int tests_run = 0;
#define RUN(fn) do { fn(); tests_run++; printf("  [PASS] %s\n", #fn); } while (0)

/* ------------------------------------------------------------------ */
/* 測試輔助                                                            */
/* ------------------------------------------------------------------ */

static Card C(const char *s)
{
    Card c;
    int rc = gl_card_from_str(s, &c);
    assert(rc == 0);
    return c;
}

static int card_eq(Card a, Card b)
{
    return a.rank == b.rank && a.suit == b.suit;
}

/* 建立 n 人、已開局的房間（seat 0 先出），固定亂數種子 */
static void setup_game(Room *room, int n)
{
    static const char *const names[GL_MAX_PLAYERS] = { "alice", "bob", "carol", "dave" };
    int i, seat;

    srand(12345);
    gl_room_init(room);
    for (i = 0; i < n; i++) {
        assert(gl_room_add_player(room, names[i], 100 + i, &seat) == GL_OK);
        assert(seat == i);
    }
    assert(gl_start_game(room, 0) == 0);
}

/* 以空白分隔的牌面字串設定某玩家的手牌，例如 "7H QS 4D 5C KH" */
static void set_hand(Room *room, int seat, const char *cards)
{
    char buf[64];
    char *tok;
    Player *p = &room->players[seat];

    assert(strlen(cards) < sizeof(buf));
    strcpy(buf, cards);
    p->hand_count = 0;
    for (tok = strtok(buf, " "); tok != NULL; tok = strtok(NULL, " "))
        p->hand[p->hand_count++] = C(tok);
}

/* 52 張牌守恆：牌堆 + 棄牌堆 + 所有手牌 == 52，且每張恰好出現一次 */
static void assert_card_conservation(const Room *room)
{
    int seen[4][14];
    int i, j, total = 0;

    memset(seen, 0, sizeof(seen));
    for (i = 0; i < room->deck.count; i++)
        seen[room->deck.cards[i].suit][room->deck.cards[i].rank]++;
    for (i = 0; i < room->discard.count; i++)
        seen[room->discard.cards[i].suit][room->discard.cards[i].rank]++;
    for (i = 0; i < room->num_players; i++)
        for (j = 0; j < room->players[i].hand_count; j++)
            seen[room->players[i].hand[j].suit][room->players[i].hand[j].rank]++;
    for (i = 0; i < 4; i++)
        for (j = 1; j <= 13; j++) {
            assert(seen[i][j] == 1);
            total++;
        }
    assert(total == GL_DECK_SIZE);
}

/* 解析 + 出牌的捷徑；回傳 gl_play_card 的錯誤碼 */
static GlError play(Room *room, int seat, const char *args, PlayResult *res)
{
    PlayAction act;
    GlError e = gl_parse_play(args, &act);
    if (e != GL_OK)
        return e;
    return gl_play_card(room, seat, &act, res);
}

/* ------------------------------------------------------------------ */
/* 牌堆與開局                                                          */
/* ------------------------------------------------------------------ */

static void test_deck_init_and_shuffle(void)
{
    CardPile pile;
    int seen[4][14];
    int i, moved = 0;

    gl_deck_init(&pile);
    assert(pile.count == GL_DECK_SIZE);
    assert(card_eq(pile.cards[0], C("AS")));
    assert(card_eq(pile.cards[51], C("KC")));

    srand(1);
    gl_shuffle(&pile);
    assert(pile.count == GL_DECK_SIZE);
    memset(seen, 0, sizeof(seen));
    for (i = 0; i < pile.count; i++) {
        assert(pile.cards[i].rank >= 1 && pile.cards[i].rank <= 13);
        assert(pile.cards[i].suit <= SUIT_C);
        seen[pile.cards[i].suit][pile.cards[i].rank]++;
        if (!(pile.cards[i].suit == i / 13 && pile.cards[i].rank == i % 13 + 1))
            moved++;
    }
    for (i = 0; i < 52; i++)
        assert(seen[i / 13][i % 13 + 1] == 1);
    assert(moved > 0);      /* 確實有洗亂 */
}

static void test_start_game(void)
{
    Room room;
    int i;
    char mask[GL_MAX_PLAYERS + 1];

    setup_game(&room, 4);
    assert(room.phase == ROOM_PLAYING);
    assert(room.num_players == 4 && room.alive_count == 4);
    assert(room.current == 0 && room.dir == DIR_CCW && room.total == 0);
    assert(room.last_card.rank == GL_RANK_NONE);
    assert(room.winner == GL_GAME_CONTINUES);
    assert(room.deck.count == 52 - 4 * GL_HAND_SIZE);
    assert(room.discard.count == 0);
    for (i = 0; i < 4; i++) {
        assert(room.players[i].hand_count == GL_HAND_SIZE);
        assert(room.players[i].alive == 1);
        assert(room.players[i].status == PLAYER_CONNECTED);
        assert(room.players[i].fd == 100 + i);
    }
    assert_card_conservation(&room);
    gl_alive_mask(&room, mask);
    assert(strcmp(mask, "1111") == 0);
    gl_status_mask(&room, mask);
    assert(strcmp(mask, "CCCC") == 0);

    /* 人數不足無法開局 */
    gl_room_init(&room);
    assert(gl_start_game(&room, 0) == -1);
    assert(gl_room_add_player(&room, "solo", 3, NULL) == GL_OK);
    assert(gl_start_game(&room, 0) == -1);
    assert(room.phase == ROOM_WAITING);
}

static void test_lobby(void)
{
    Room room;
    int seat = -1;

    gl_room_init(&room);
    assert(gl_valid_nick("Player_1"));
    assert(!gl_valid_nick(""));
    assert(!gl_valid_nick("has space"));
    assert(!gl_valid_nick("bad-char"));
    assert(gl_valid_nick("abcdefghijklmnop"));      /* 16 字元 */
    assert(!gl_valid_nick("abcdefghijklmnopq"));    /* 17 字元 */

    assert(gl_room_add_player(&room, "a!", 3, &seat) == GL_ERR_BAD_NAME);
    assert(gl_room_add_player(&room, "alice", 3, &seat) == GL_OK && seat == 0);
    assert(gl_room_add_player(&room, "alice", 4, &seat) == GL_ERR_NAME_TAKEN);
    assert(gl_room_add_player(&room, "bob", 4, &seat) == GL_OK && seat == 1);
    assert(gl_room_add_player(&room, "carol", 5, &seat) == GL_OK && seat == 2);
    assert(gl_room_add_player(&room, "dave", 6, &seat) == GL_OK && seat == 3);
    assert(gl_room_add_player(&room, "eve", 7, &seat) == GL_ERR_ROOM_FULL);
    assert(room.num_players == 4 && room.host == 0);

    /* 房主離開：後方遞補 */
    gl_room_remove_player(&room, 0);
    assert(room.num_players == 3 && room.host == 0);
    assert(strcmp(room.players[0].nick, "bob") == 0 && room.players[0].fd == 4);
    assert(strcmp(room.players[2].nick, "dave") == 0);
    assert(room.players[3].fd == -1);
    gl_room_remove_player(&room, 1);
    assert(room.num_players == 2);
    assert(strcmp(room.players[1].nick, "dave") == 0);
    assert(gl_room_add_player(&room, "alice", 8, &seat) == GL_OK && seat == 2);
}

static void test_card_strings(void)
{
    static const char *const all[] = {
        "AS", "2H", "3D", "4C", "5S", "6H", "7D", "8C", "9S", "10H", "JD", "QC", "KS"
    };
    char buf[GL_CARD_STR_MAX];
    Card c;
    size_t i;

    for (i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        assert(gl_card_from_str(all[i], &c) == 0);
        assert(gl_card_to_str(c, buf, sizeof(buf)) == (int)strlen(all[i]));
        assert(strcmp(buf, all[i]) == 0);
    }
    assert(gl_card_from_str("NONE", &c) == 0 && c.rank == GL_RANK_NONE);
    c.rank = GL_RANK_NONE;
    {
        char big[8];
        gl_card_to_str(c, big, sizeof(big));
        assert(strcmp(big, "NONE") == 0);
    }
    assert(gl_card_from_str("1S", &c) == -1);
    assert(gl_card_from_str("11H", &c) == -1);
    assert(gl_card_from_str("AX", &c) == -1);
    assert(gl_card_from_str("10", &c) == -1);
    assert(gl_card_from_str("", &c) == -1);
    assert(gl_card_from_str("10HH", &c) == -1);

    assert(strcmp(gl_dir_str(DIR_CCW), "CCW") == 0);
    assert(strcmp(gl_dir_str(DIR_CW), "CW") == 0);
    assert(strcmp(gl_error_code(GL_ERR_NOT_YOUR_TURN), "NOT_YOUR_TURN") == 0);
    assert(strcmp(gl_error_code(GL_ERR_MISSING_ARG), "MISSING_ARG") == 0);
    assert(strcmp(gl_elim_str(ELIM_BUST), "BUST") == 0);
    assert(strcmp(gl_elim_str(ELIM_LEFT), "LEFT") == 0);
    assert(strcmp(gl_elim_str(ELIM_DISCONNECTED), "DISCONNECTED") == 0);
    assert(strcmp(gl_status_str(PLAYER_AUTO_PLAY), "AUTO_PLAY") == 0);
    assert(strcmp(gl_status_str(PLAYER_DISCONNECTED), "DISCONNECTED") == 0);
    assert(gl_status_char(PLAYER_LEFT) == 'L');
    assert(strcmp(gl_auto_reason_str(AUTO_REASON_TIMEOUT), "TIMEOUT") == 0);
    assert(strcmp(gl_auto_reason_str(AUTO_REASON_AUTO_PLAY), "AUTO_PLAY") == 0);
}

/* ------------------------------------------------------------------ */
/* 解析與驗證                                                          */
/* ------------------------------------------------------------------ */

static void test_parse_play(void)
{
    PlayAction a;

    assert(gl_parse_play("3", &a) == GL_OK);
    assert(a.hand_idx == 2 && a.sign == 0 && a.target == -1);
    assert(gl_parse_play("2 +", &a) == GL_OK && a.hand_idx == 1 && a.sign == 1);
    assert(gl_parse_play("2 -", &a) == GL_OK && a.sign == -1 && a.target == -1);
    assert(gl_parse_play("1 4", &a) == GL_OK && a.hand_idx == 0 && a.target == 3);
    assert(gl_parse_play("5\r\n", &a) == GL_OK && a.hand_idx == 4);

    assert(gl_parse_play("", &a) == GL_ERR_BAD_COMMAND);
    assert(gl_parse_play("1 + 2", &a) == GL_ERR_BAD_COMMAND);
    assert(gl_parse_play("0", &a) == GL_ERR_BAD_INDEX);
    assert(gl_parse_play("x", &a) == GL_ERR_BAD_INDEX);
    assert(gl_parse_play("-1", &a) == GL_ERR_BAD_INDEX);
    assert(gl_parse_play("99999", &a) == GL_ERR_BAD_INDEX);
    assert(gl_parse_play("1 x", &a) == GL_ERR_BAD_ARG);
    assert(gl_parse_play("1 +-", &a) == GL_ERR_BAD_ARG);
    assert(gl_parse_play("1 -2", &a) == GL_ERR_BAD_ARG);

    /* 數字但不存在的 seat：語法合法，交給驗證回 BAD_TARGET */
    assert(gl_parse_play("1 0", &a) == GL_OK && a.target != -1);
    assert(gl_parse_play("1 9", &a) == GL_OK && a.target != -1);
}

static void test_validate_errors(void)
{
    Room room, snapshot;
    PlayAction a;
    PlayResult res;

    setup_game(&room, 3);
    set_hand(&room, 0, "10H QS 5C 7D JH");

    /* 非當前回合 */
    assert(play(&room, 1, "1", &res) == GL_ERR_NOT_YOUR_TURN);
    /* 手牌編號越界 */
    assert(play(&room, 0, "6", &res) == GL_ERR_BAD_INDEX);
    /* 10 / Q 缺 +/- */
    assert(play(&room, 0, "1", &res) == GL_ERR_MISSING_ARG);
    assert(play(&room, 0, "2", &res) == GL_ERR_MISSING_ARG);
    /* 10 帶 seat → 格式錯 */
    assert(play(&room, 0, "1 2", &res) == GL_ERR_BAD_ARG);
    /* 5 缺目標 / 帶 +/- */
    assert(play(&room, 0, "3", &res) == GL_ERR_MISSING_ARG);
    assert(play(&room, 0, "3 +", &res) == GL_ERR_BAD_ARG);
    /* 5 指定自己 / 不存在的 seat */
    assert(play(&room, 0, "3 1", &res) == GL_ERR_BAD_TARGET);
    assert(play(&room, 0, "3 4", &res) == GL_ERR_BAD_TARGET);
    assert(play(&room, 0, "3 0", &res) == GL_ERR_BAD_TARGET);
    /* 一般牌多帶 arg */
    assert(play(&room, 0, "4 +", &res) == GL_ERR_BAD_ARG);
    assert(play(&room, 0, "5 2", &res) == GL_ERR_BAD_ARG);

    /* 5 指定已淘汰者 */
    gl_eliminate(&room, 2, ELIM_BUST);
    assert(play(&room, 0, "3 3", &res) == GL_ERR_BAD_TARGET);
    /* 已淘汰者出牌 → ELIMINATED（先於 NOT_YOUR_TURN） */
    assert(play(&room, 2, "1", &res) == GL_ERR_ELIMINATED);

    /* 錯誤時 room 完全不變 */
    memcpy(&snapshot, &room, sizeof(room));
    a.hand_idx = 0; a.sign = 0; a.target = -1;
    assert(gl_play_card(&room, 0, &a, &res) == GL_ERR_MISSING_ARG);
    assert(memcmp(&snapshot, &room, sizeof(room)) == 0);

    /* 大廳中出牌 → NOT_PLAYING */
    gl_room_init(&room);
    assert(gl_room_add_player(&room, "x", 3, NULL) == GL_OK);
    a.hand_idx = 0;
    assert(gl_validate_play(&room, 0, &a) == GL_ERR_NOT_PLAYING);
}

/* ------------------------------------------------------------------ */
/* 特殊牌                                                              */
/* ------------------------------------------------------------------ */

static void test_number_cards(void)
{
    Room room;
    PlayResult res;

    setup_game(&room, 3);
    set_hand(&room, 0, "AS 2H 3D 6C 9S");
    room.total = 10;
    assert(play(&room, 0, "1", &res) == GL_OK);
    assert(res.seat == 0 && card_eq(res.card, C("AS")));
    assert(res.total_before == 10 && res.total_after == 11 && room.total == 11);
    assert(!res.busted && !res.game_over && res.winner == GL_GAME_CONTINUES);
    assert(res.next_seat == 1 && room.current == 1);
    assert(card_eq(room.last_card, C("AS")));
    assert(card_eq(room.discard.cards[room.discard.count - 1], C("AS")));
    /* 補 1 張：仍 5 張，其餘手牌順序保留，新牌接在最後 */
    assert(room.players[0].hand_count == GL_HAND_SIZE);
    assert(card_eq(room.players[0].hand[0], C("2H")));
    assert(card_eq(room.players[0].hand[3], C("9S")));

    assert(gl_card_value_apply(0, C("2H"), 0) == 2);
    assert(gl_card_value_apply(0, C("3D"), 0) == 3);
    assert(gl_card_value_apply(0, C("6C"), 0) == 6);
    assert(gl_card_value_apply(0, C("7C"), 0) == 7);
    assert(gl_card_value_apply(0, C("8C"), 0) == 8);
    assert(gl_card_value_apply(90, C("9S"), 0) == 99);
}

static void test_card_4_reverse(void)
{
    Room room;
    PlayResult res;

    /* 4 人局：seat0 出 4 → 方向變 CW，下一位是 seat3 */
    setup_game(&room, 4);
    set_hand(&room, 0, "4D 7H 7S 7C 7D");
    room.total = 50;
    assert(play(&room, 0, "1", &res) == GL_OK);
    assert(res.dir_changed == 1 && room.dir == DIR_CW);
    assert(room.total == 50 && res.total_after == 50);
    assert(res.next_seat == 3 && room.current == 3);

    /* 再出 4 → 回到 CCW，seat3 的下一位是 seat0 */
    set_hand(&room, 3, "4S 7H 7S 7C 7D");
    assert(play(&room, 3, "1", &res) == GL_OK);
    assert(room.dir == DIR_CCW && room.current == 0);

    /* CW 時跳過已淘汰座位 */
    room.dir = DIR_CW;
    gl_eliminate(&room, 3, ELIM_BUST);
    set_hand(&room, 0, "8H 7H 7S 7C 7D");
    assert(play(&room, 0, "1", &res) == GL_OK);
    assert(room.current == 2);

    /* 2 人局：方向照常反轉，但下一位仍是對方 */
    setup_game(&room, 2);
    set_hand(&room, 0, "4H 7H 7S 7C 7D");
    assert(play(&room, 0, "1", &res) == GL_OK);
    assert(room.dir == DIR_CW && res.dir_changed && room.current == 1);
}

static void test_card_5_target(void)
{
    Room room;
    PlayResult res;

    setup_game(&room, 4);
    set_hand(&room, 0, "5H 5S 7S 7C 7D");
    room.total = 30;
    /* seat0 指定 seat3（協定 seat 4） */
    assert(play(&room, 0, "1 4", &res) == GL_OK);
    assert(res.target == 3 && res.next_seat == 3 && room.current == 3);
    assert(room.total == 30 && res.total_after == 30 && room.dir == DIR_CCW);

    /* 離線者已被淘汰，不可再被指定 */
    assert(gl_player_leave(&room, 2, PLAYER_LEFT) == 1);
    set_hand(&room, 3, "5D 7H 7S 7C 7D");
    assert(play(&room, 3, "1 3", &res) == GL_ERR_BAD_TARGET);
    /* 託管（仍連線）的玩家可以被指定，且輪到他時立即代打 */
    assert(gl_mark_auto_play(&room, 1) == 1);
    assert(play(&room, 3, "1 2", &res) == GL_OK);
    assert(room.current == 1);
    assert(gl_should_auto_play_now(&room));
}

static void test_card_J_pass(void)
{
    Room room;
    PlayResult res;

    setup_game(&room, 3);
    set_hand(&room, 0, "JH 7H 7S 7C 7D");
    room.total = 99;
    assert(play(&room, 0, "1", &res) == GL_OK);
    assert(!res.busted && room.total == 99 && room.current == 1);
    assert(card_eq(room.last_card, C("JH")));
}

static void test_card_10_and_Q(void)
{
    Room room;
    PlayResult res;

    setup_game(&room, 2);
    set_hand(&room, 0, "10H QS 10D QD 7D");
    set_hand(&room, 1, "10C QC 7S 7C 7H");
    room.total = 40;

    assert(play(&room, 0, "1 +", &res) == GL_OK);
    assert(room.total == 50 && res.sign == 1);
    assert(play(&room, 1, "1 -", &res) == GL_OK);
    assert(room.total == 40 && res.sign == -1);
    /* 此時 seat0 手牌：QS 10D QD 7D + 新牌 */
    assert(play(&room, 0, "1 +", &res) == GL_OK);
    assert(room.total == 60);
    /* seat1 手牌：QC 7S 7C 7H + 新牌 */
    assert(play(&room, 1, "1 -", &res) == GL_OK);
    assert(room.total == 40);

    /* 下限 0 */
    room.total = 5;
    assert(play(&room, 0, "1 -", &res) == GL_OK);     /* 10D */
    assert(room.total == 0 && !res.busted);
    room.total = 15;
    set_hand(&room, 1, "QH 7S 7C 7H 7D");
    assert(play(&room, 1, "1 -", &res) == GL_OK);
    assert(room.total == 0);

    /* 10 / Q 加點爆點 */
    room.total = 90;
    set_hand(&room, 0, "10S 7S 7C 7H 7D");
    assert(gl_card_value_apply(90, C("10S"), +1) == 100);
    assert(play(&room, 0, "1 +", &res) == GL_OK);
    assert(res.busted && room.total == 90);
}

static void test_card_K(void)
{
    Room room;
    PlayResult res;

    setup_game(&room, 3);
    set_hand(&room, 0, "KH 7H 7S 7C 7D");
    room.total = 12;
    assert(play(&room, 0, "1", &res) == GL_OK);
    assert(room.total == 99 && res.total_after == 99 && !res.busted);
    /* 99 時再出 K 仍安全 */
    set_hand(&room, 1, "KS 7H 7S 7C 7D");
    assert(play(&room, 1, "1", &res) == GL_OK);
    assert(room.total == 99 && !res.busted);
}

/* ------------------------------------------------------------------ */
/* 爆點、牌堆重洗、勝負                                                */
/* ------------------------------------------------------------------ */

static void test_bust_elimination(void)
{
    Room room;
    PlayResult res;
    int discard_before;
    char mask[GL_MAX_PLAYERS + 1];

    setup_game(&room, 3);
    set_hand(&room, 0, "2H 7H 7S 7C 7D");
    room.total = 95;
    room.current = 1;
    set_hand(&room, 1, "9S 8H 3D 2C AD");
    discard_before = room.discard.count;

    assert(play(&room, 1, "1", &res) == GL_OK);
    assert(res.busted == 1);
    assert(res.total_before == 95 && res.total_after == 95 && room.total == 95);
    assert(card_eq(room.last_card, C("9S")));
    assert(room.players[1].alive == 0);
    assert(room.players[1].elim_reason == ELIM_BUST);
    assert(room.players[1].hand_count == 0);
    assert(room.discard.count == discard_before + 5);   /* 打出的 1 張 + 剩餘 4 張 */
    assert(room.alive_count == 2);
    assert(!res.game_over && res.next_seat == 2 && room.current == 2);
    gl_alive_mask(&room, mask);
    assert(strcmp(mask, "101") == 0);

    /* 淘汰者仍在線（觀戰），出牌得 ELIMINATED */
    assert(room.players[1].status == PLAYER_CONNECTED);
    assert(play(&room, 1, "1", &res) == GL_ERR_ELIMINATED);

    /* 輪轉跳過已淘汰座位：seat2 → seat0 → seat2 */
    set_hand(&room, 2, "JH 7H 7S 7C 7D");
    assert(play(&room, 2, "1", &res) == GL_OK && room.current == 0);
    assert(gl_next_alive(&room, 0) == 2);
}

static void test_winner_last_alive(void)
{
    Room room;
    PlayResult res;

    setup_game(&room, 2);
    set_hand(&room, 0, "8H 7H 7S 7C 7D");
    room.total = 95;
    assert(play(&room, 0, "1", &res) == GL_OK);
    assert(res.busted && res.game_over);
    assert(res.winner == 1 && room.winner == 1);
    assert(res.next_seat == -1);
    assert(room.phase == ROOM_FINISHED);
    assert(gl_check_winner(&room) == 1);
    /* 結束後不能再出牌 */
    assert(play(&room, 1, "1", &res) == GL_ERR_NOT_PLAYING);
}

static void test_reshuffle(void)
{
    Room room;
    PlayResult res;
    Card c;
    Player *p;
    int reshuffled = 0, i, k, cur, pile_before, expected;

    setup_game(&room, 3);
    /* 先正常打幾手讓棄牌堆有牌 */
    for (i = 0; i < 6; i++) {
        PlayAction a;
        gl_choose_auto_play(&room, room.current, &a);
        assert(gl_play_card(&room, room.current, &a, &res) == GL_OK);
        assert(!res.reshuffled);
    }
    assert(room.discard.count == 6);
    assert_card_conservation(&room);

    /* 模擬牌堆抽完：牌堆與 current 的手牌全部移進棄牌堆 */
    cur = room.current;
    p = &room.players[cur];
    for (i = 0; i < room.deck.count; i++)
        gl_discard(&room, room.deck.cards[i]);
    room.deck.count = 0;
    for (i = 0; i < p->hand_count; i++)
        gl_discard(&room, p->hand[i]);
    p->hand_count = 0;

    /* 從棄牌堆挑 5 張小數字牌（2/3/6/7）當作 current 的手牌，維持 52 張守恆 */
    k = 0;
    while (p->hand_count < GL_HAND_SIZE && k < room.discard.count) {
        Card d = room.discard.cards[k];
        if (d.rank == 2 || d.rank == 3 || d.rank == 6 || d.rank == 7) {
            p->hand[p->hand_count++] = d;
            room.discard.cards[k] = room.discard.cards[--room.discard.count];
        } else {
            k++;
        }
    }
    assert(p->hand_count == GL_HAND_SIZE);
    assert_card_conservation(&room);
    pile_before = room.discard.count;

    room.total = 50;
    expected = 50 + p->hand[0].rank;
    assert(play(&room, cur, "1", &res) == GL_OK);
    assert(res.reshuffled == 1 && !res.busted);
    assert(room.total == expected && res.total_after == expected);  /* 保留桌面點數 */
    assert(room.discard.count == 0);
    /* 棄牌堆（含剛打出的那張）全部洗回牌堆，再抽走 1 張補牌 */
    assert(room.deck.count == pile_before + 1 - 1);
    assert(room.players[cur].hand_count == GL_HAND_SIZE);
    assert(card_eq(room.last_card, res.card));      /* last_card 不受重洗影響 */
    assert_card_conservation(&room);

    /* 牌堆與棄牌堆皆空 → 抽牌失敗 */
    room.deck.count = 0;
    room.discard.count = 0;
    assert(gl_draw(&room, &c, &reshuffled) == -1);
    assert(reshuffled == 0);
}

static void test_reshuffle_conservation(void)
{
    Room room;
    PlayResult res;
    int i, saw_reshuffle = 0;

    /* 4 人連續打到重洗為止，全程檢查 52 張守恆 */
    setup_game(&room, 4);
    for (i = 0; i < 200 && room.phase == ROOM_PLAYING; i++) {
        PlayAction a;
        int before;
        room.total = 0;                     /* 避免爆點，專心測牌堆循環 */
        before = room.total;
        gl_choose_auto_play(&room, room.current, &a);
        assert(gl_play_card(&room, room.current, &a, &res) == GL_OK);
        assert(!res.busted);
        if (res.reshuffled) {
            saw_reshuffle = 1;
            assert(room.total == gl_card_value_apply(before, res.card, res.sign));
        }
        assert_card_conservation(&room);
    }
    assert(saw_reshuffle);
}

/* ------------------------------------------------------------------ */
/* 代打選牌                                                            */
/* ------------------------------------------------------------------ */

static void test_choose_auto_play(void)
{
    Room room;
    PlayAction a;
    PlayResult res;

    setup_game(&room, 3);

    /* 95 點：9、8 不安全，第一張安全牌是 index 2 的 10（選 -） */
    set_hand(&room, 0, "9H 8H 10S 5C QD");
    room.total = 95;
    assert(gl_choose_auto_play(&room, 0, &a) == 1);
    assert(a.hand_idx == 2 && a.sign == -1 && a.target == -1);

    /* Q 一律選 - */
    set_hand(&room, 0, "9H QD 10S 5C 8D");
    assert(gl_choose_auto_play(&room, 0, &a) == 1);
    assert(a.hand_idx == 1 && a.sign == -1);

    /* 5 的目標 = 目前方向上的下一位存活者 */
    set_hand(&room, 0, "9H 8H 5C 7C 6D");
    assert(gl_choose_auto_play(&room, 0, &a) == 1);
    assert(a.hand_idx == 2 && a.target == 1);
    room.dir = DIR_CW;
    assert(gl_choose_auto_play(&room, 0, &a) == 1 && a.target == 2);
    room.dir = DIR_CCW;
    gl_eliminate(&room, 1, ELIM_BUST);
    assert(gl_choose_auto_play(&room, 0, &a) == 1 && a.target == 2);

    /* 4 / J / K 一律安全 */
    set_hand(&room, 0, "9H 8H 7H KD 4D");
    room.total = 99;
    assert(gl_choose_auto_play(&room, 0, &a) == 1 && a.hand_idx == 3);

    /* 沒有安全牌 → 強制 index 0，並爆點 */
    set_hand(&room, 0, "9S AD 3H 8H 7C");
    room.total = 99;
    assert(gl_choose_auto_play(&room, 0, &a) == 0);
    assert(a.hand_idx == 0 && a.sign == 0 && a.target == -1);
    assert(gl_auto_play(&room, AUTO_REASON_AUTO_PLAY, &res) == GL_OK);
    assert(res.auto_played == 1 && res.auto_reason == AUTO_REASON_AUTO_PLAY);
    assert(res.busted && card_eq(res.card, C("9S")) && res.total_after == 99);
    /* seat1 已淘汰、seat0 爆點 → seat2 勝 */
    assert(res.game_over && res.winner == 2);
}

/* ------------------------------------------------------------------ */
/* 連線狀態：逾時託管、RESUME、離線                                    */
/* ------------------------------------------------------------------ */

static void test_timeout_to_auto_play(void)
{
    Room room;
    PlayResult res;
    char mask[GL_MAX_PLAYERS + 1];

    setup_game(&room, 3);
    room.current = 1;
    room.total = 99;
    set_hand(&room, 1, "9S 10C JD 3H 8H");

    /* 輪到 CONNECTED 玩家：要等倒數，不立即代打 */
    assert(!gl_should_auto_play_now(&room));
    assert(gl_auto_reason_for(PLAYER_CONNECTED) == AUTO_REASON_TIMEOUT);

    /* 30 秒逾時 → AUTO_PLAY */
    assert(gl_mark_auto_play(&room, 1) == 1);
    assert(room.players[1].status == PLAYER_AUTO_PLAY);
    assert(room.players[1].sit_out_next == 1);
    assert(!gl_eligible_next_round(&room.players[1]));
    assert(gl_mark_auto_play(&room, 1) == 0);          /* 已是 AUTO_PLAY：不變 */
    gl_status_mask(&room, mask);
    assert(strcmp(mask, "CAC") == 0);
    assert(gl_check_winner(&room) == GL_GAME_CONTINUES);

    /* 代打 TIMEOUT：99 點時第一張安全牌是 10C（-） */
    assert(gl_auto_play(&room, AUTO_REASON_TIMEOUT, &res) == GL_OK);
    assert(res.auto_played && res.auto_reason == AUTO_REASON_TIMEOUT);
    assert(res.seat == 1 && card_eq(res.card, C("10C")) && res.sign == -1);
    assert(room.total == 89 && room.current == 2);
    assert(room.players[1].status == PLAYER_AUTO_PLAY);   /* 代打不改連線狀態 */

    /* 下次輪到託管者：立即代打，reason = AUTO_PLAY */
    room.current = 1;
    assert(gl_should_auto_play_now(&room));
    assert(gl_auto_reason_for(room.players[1].status) == AUTO_REASON_AUTO_PLAY);
    assert(gl_auto_play(&room, gl_auto_reason_for(room.players[1].status), &res) == GL_OK);
    assert(res.auto_reason == AUTO_REASON_AUTO_PLAY);

    /* 已離線者不會被 mark_auto_play 改回 AUTO_PLAY */
    assert(gl_player_leave(&room, 0, PLAYER_LEFT) == 1);
    assert(gl_mark_auto_play(&room, 0) == 0);
    assert(room.players[0].status == PLAYER_LEFT);
}

static void test_resume(void)
{
    Room room;

    setup_game(&room, 3);
    assert(gl_mark_auto_play(&room, 2) == 1);
    assert(gl_player_resume(&room, 2) == 1);
    assert(room.players[2].status == PLAYER_CONNECTED);
    assert(room.players[2].sit_out_next == 0);
    assert(gl_eligible_next_round(&room.players[2]));

    /* CONNECTED 再 RESUME：忽略 */
    assert(gl_player_resume(&room, 2) == 0);
    assert(room.players[2].status == PLAYER_CONNECTED);

    /* 輪到他時恢復為等待輸入 */
    room.current = 2;
    assert(!gl_should_auto_play_now(&room));

    /* LEFT / DISCONNECTED 為終態，RESUME 無效 */
    assert(gl_player_leave(&room, 1, PLAYER_DISCONNECTED) == 1);
    assert(gl_player_resume(&room, 1) == 0);
    assert(room.players[1].status == PLAYER_DISCONNECTED);
}

static void test_player_leave(void)
{
    Room room;
    char mask[GL_MAX_PLAYERS + 1];
    int  discard_before;

    setup_game(&room, 4);

    /* 非法狀態參數 */
    assert(gl_player_leave(&room, 1, PLAYER_AUTO_PLAY) == -1);
    assert(gl_player_leave(&room, 1, PLAYER_CONNECTED) == -1);
    assert(gl_player_leave(&room, 9, PLAYER_LEFT) == -1);

    /* 非 current 的存活玩家斷線：直接淘汰，手牌進棄牌堆，回合不動 */
    discard_before = room.discard.count;
    assert(gl_player_leave(&room, 2, PLAYER_DISCONNECTED) == 1);
    assert(room.players[2].status == PLAYER_DISCONNECTED);
    assert(room.players[2].fd == -1 && room.players[2].sit_out_next == 1);
    assert(room.players[2].alive == 0 && room.players[2].hand_count == 0);
    assert(room.players[2].elim_reason == ELIM_DISCONNECTED);
    assert(room.discard.count == discard_before + GL_HAND_SIZE);
    assert(room.alive_count == 3 && room.current == 0);
    assert(room.phase == ROOM_PLAYING);
    assert(!gl_is_online(room.players[2].status));
    assert_card_conservation(&room);
    /* 重複離線：不變 */
    assert(gl_player_leave(&room, 2, PLAYER_LEFT) == 0);
    assert(room.players[2].status == PLAYER_DISCONNECTED);
    assert(room.alive_count == 3);

    /* current 送 LEAVE：淘汰、不代打，回合順移給下一位存活者（總點數、方向不變） */
    room.total = 42;
    assert(gl_player_leave(&room, 0, PLAYER_LEFT) == 1);
    assert(room.players[0].alive == 0 && room.players[0].elim_reason == ELIM_LEFT);
    assert(room.current == 1 && room.total == 42 && room.dir == DIR_CCW);
    assert(!gl_should_auto_play_now(&room));          /* seat1 是 CONNECTED，要等倒數 */
    assert(room.phase == ROOM_PLAYING);

    gl_status_mask(&room, mask);
    assert(strcmp(mask, "LCDC") == 0);
    gl_alive_mask(&room, mask);
    assert(strcmp(mask, "0101") == 0);

    /* 順時針時沿目前方向順移：seat3 為 current、方向 CW → 下一位是 seat2 */
    setup_game(&room, 4);
    room.dir = DIR_CW;
    room.current = 3;
    assert(gl_player_leave(&room, 3, PLAYER_LEFT) == 1);
    assert(room.current == 2);

    /* 已爆點淘汰的觀戰者離線：只改狀態，回傳 0，不影響輪轉 */
    setup_game(&room, 4);
    gl_eliminate(&room, 3, ELIM_BUST);
    room.current = 1;
    assert(gl_player_leave(&room, 3, PLAYER_LEFT) == 0);
    assert(room.players[3].status == PLAYER_LEFT);
    assert(room.players[3].elim_reason == ELIM_BUST);
    assert(room.current == 1 && room.alive_count == 3);

    /* 牌局結束後離線：只改狀態 */
    setup_game(&room, 2);
    gl_eliminate(&room, 1, ELIM_BUST);
    assert(gl_check_winner(&room) == 0);
    assert(gl_player_leave(&room, 0, PLAYER_LEFT) == 0);
    assert(room.winner == 0 && room.players[0].alive == 1);
}

/* ------------------------------------------------------------------ */
/* 結束條件：離線即時判定勝負；全部託管則無勝者                        */
/* ------------------------------------------------------------------ */

static void test_three_players_two_leave_last_wins(void)
{
    Room room;

    /* 三人局：輪到 seat0 時 seat0 Ctrl+C → 回合交給 seat1；
     * seat1 再 Ctrl+C → 只剩 seat2，立即獲勝（不經任何代打） */
    setup_game(&room, 3);
    assert(gl_player_leave(&room, 0, PLAYER_LEFT) == 1);
    assert(room.phase == ROOM_PLAYING && room.current == 1);
    assert(gl_player_leave(&room, 1, PLAYER_LEFT) == 1);
    assert(room.phase == ROOM_FINISHED);
    assert(room.winner == 2 && gl_check_winner(&room) == 2);
    assert(room.alive_count == 1 && room.players[2].alive);
    assert(!gl_should_auto_play_now(&room));
    /* 離線者不參與下一局，勝者可以 */
    assert(room.players[0].sit_out_next == 1 && room.players[1].sit_out_next == 1);
    assert(gl_eligible_next_round(&room.players[2]));

    /* 非 current 的兩人斷線也一樣 */
    setup_game(&room, 3);
    assert(gl_player_leave(&room, 1, PLAYER_DISCONNECTED) == 1);
    assert(gl_player_leave(&room, 2, PLAYER_LEFT) == 1);
    assert(room.phase == ROOM_FINISHED && room.winner == 0);
}

static void test_leave_survivor_wins_even_if_auto_play(void)
{
    Room room;

    /* 2 人局：一人託管（仍連線）、另一人斷線 → 託管者是最後存活者，直接獲勝 */
    setup_game(&room, 2);
    assert(gl_mark_auto_play(&room, 1) == 1);
    assert(gl_check_winner(&room) == GL_GAME_CONTINUES);
    assert(gl_player_leave(&room, 0, PLAYER_DISCONNECTED) == 1);
    assert(room.phase == ROOM_FINISHED && room.winner == 1);
}

static void test_bust_after_leave_gives_winner(void)
{
    Room room;
    PlayResult res;

    /* 回報的 bug：三人局 seat2 已 LEFT，seat0 自爆 → seat1 應獲勝（不是 GAMEOVER 0 NONE） */
    setup_game(&room, 3);
    assert(gl_player_leave(&room, 2, PLAYER_LEFT) == 1);
    set_hand(&room, 0, "9H 7H 7S 7C 7D");
    room.total = 95;
    assert(play(&room, 0, "1", &res) == GL_OK);
    assert(res.busted && res.game_over);
    assert(res.winner == 1 && room.winner == 1);
}

static void test_all_auto_play_no_winner(void)
{
    Room room;
    PlayResult res;

    /* seat0 CONNECTED、seat1/seat2 AUTO_PLAY；seat0 自爆 → 剩兩名託管者 → 無勝者 */
    setup_game(&room, 3);
    assert(gl_mark_auto_play(&room, 1) == 1);
    assert(gl_mark_auto_play(&room, 2) == 1);
    assert(gl_check_winner(&room) == GL_GAME_CONTINUES);

    set_hand(&room, 0, "9H 7H 7S 7C 7D");
    room.total = 95;
    assert(play(&room, 0, "1", &res) == GL_OK);
    assert(res.busted && room.alive_count == 2);
    assert(gl_count_connected_alive(&room) == 0);
    assert(res.game_over == 1 && res.next_seat == -1);
    assert(res.winner == GL_NO_WINNER && room.winner == GL_NO_WINNER);
    assert(room.phase == ROOM_FINISHED);
    /* 結算時非 CONNECTED 者標記不參與下一局 */
    assert(room.players[1].sit_out_next == 1 && room.players[2].sit_out_next == 1);
    assert(room.players[0].sit_out_next == 0);

    /* 最後一位 CONNECTED 逾時轉託管（另一人也託管）→ 無勝者 */
    setup_game(&room, 2);
    assert(gl_mark_auto_play(&room, 1) == 1);
    assert(gl_mark_auto_play(&room, 0) == 1);
    assert(gl_check_winner(&room) == GL_NO_WINNER);
}

/* ------------------------------------------------------------------ */
/* 隨機整局模擬                                                        */
/* ------------------------------------------------------------------ */

static void test_random_full_games(void)
{
    int seed;

    for (seed = 1; seed <= 300; seed++) {
        Room room;
        int n = 2 + seed % 3, turns = 0, i;

        srand((unsigned)seed);
        gl_room_init(&room);
        for (i = 0; i < n; i++) {
            char name[8];
            sprintf(name, "p%d", i);
            assert(gl_room_add_player(&room, name, i, NULL) == GL_OK);
        }
        assert(gl_start_game(&room, 0) == 0);

        while (room.phase == ROOM_PLAYING) {
            PlayAction a;
            PlayResult res;
            int cur = room.current;

            assert(cur >= 0 && cur < n && room.players[cur].alive);
            /* 存活者一定仍連線：離線者都已被淘汰 */
            for (i = 0; i < n; i++)
                if (room.players[i].alive)
                    assert(gl_is_online(room.players[i].status));
            /* 偶爾讓非 seat0 的玩家逾時託管 / 斷線，seat0 永遠 CONNECTED */
            if (cur != 0 && rand() % 20 == 0) {
                if (rand() % 2) {
                    gl_mark_auto_play(&room, cur);
                    /* Server 在狀態變更後先檢查結束條件，再代打 */
                    if (gl_check_winner(&room) != GL_GAME_CONTINUES) {
                        assert(room.winner == GL_NO_WINNER);
                        assert(gl_count_connected_alive(&room) == 0);
                        break;
                    }
                } else {
                    /* 斷線 = 淘汰，回合順移；只剩 1 人時當場分出勝負 */
                    assert(gl_player_leave(&room, cur, PLAYER_DISCONNECTED) == 1);
                    assert(!room.players[cur].alive);
                    assert_card_conservation(&room);
                    if (room.phase == ROOM_FINISHED) {
                        assert(room.alive_count == 1 && room.winner >= 0 &&
                               room.players[room.winner].alive);
                        break;
                    }
                    assert(room.current != cur && room.players[room.current].alive);
                    continue;
                }
            }
            if (gl_should_auto_play_now(&room)) {
                assert(gl_auto_play(&room, gl_auto_reason_for(room.players[cur].status),
                                    &res) == GL_OK);
            } else {
                gl_choose_auto_play(&room, cur, &a);
                assert(gl_validate_play(&room, cur, &a) == GL_OK);
                assert(gl_play_card(&room, cur, &a, &res) == GL_OK);
            }
            assert(room.total >= 0 && room.total <= GL_BUST_LIMIT);
            assert_card_conservation(&room);
            if (!res.game_over) {
                assert(room.players[room.current].alive);
                assert(room.alive_count >= 2);
            } else {
                assert(room.phase == ROOM_FINISHED);
                if (res.winner >= 0)
                    assert(room.alive_count == 1 && room.players[res.winner].alive);
                else
                    assert(res.winner == GL_NO_WINNER &&
                           gl_count_connected_alive(&room) == 0);
            }
            assert(++turns < 100000);
        }
    }
}

int main(void)
{
    printf("Running game_logic tests...\n");

    RUN(test_deck_init_and_shuffle);
    RUN(test_start_game);
    RUN(test_lobby);
    RUN(test_card_strings);
    RUN(test_parse_play);
    RUN(test_validate_errors);

    RUN(test_number_cards);
    RUN(test_card_4_reverse);
    RUN(test_card_5_target);
    RUN(test_card_J_pass);
    RUN(test_card_10_and_Q);
    RUN(test_card_K);

    RUN(test_bust_elimination);
    RUN(test_winner_last_alive);
    RUN(test_reshuffle);
    RUN(test_reshuffle_conservation);

    RUN(test_choose_auto_play);
    RUN(test_timeout_to_auto_play);
    RUN(test_resume);
    RUN(test_player_leave);

    RUN(test_three_players_two_leave_last_wins);
    RUN(test_leave_survivor_wins_even_if_auto_play);
    RUN(test_bust_after_leave_gives_winner);
    RUN(test_all_auto_play_no_winner);

    RUN(test_random_full_games);

    printf("ALL TESTS PASSED (%d tests)\n", tests_run);
    return 0;
}
