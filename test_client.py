#!/usr/bin/env python3
"""
test_client.py -- Online 99 client 端對端測試（Group 24）

以 Python pty 驅動真正的 ./client（在虛擬終端機中執行，Ctrl+C / Ctrl+D 會經由
終端機的 line discipline 轉成 SIGINT / EOF，與真人操作相同），連上 ./server。

測試項目：
  1. normal_game   兩人正常對戰到 GAMEOVER；非自己回合的 PLAY 在本地被攔截
  2. ctrl_c        大廳 Ctrl+C 離開；牌局中 Ctrl+C 送出 LEAVE（對手看到 LEFT、淘汰）並正常結束，
                   2 人局的對手立即獲勝
  2b. three_players_two_leave  三人局兩人先後 Ctrl+C（含當前出牌者）→ 第三人立即獲勝
  3. ctrl_d        牌局中 Ctrl+D：進入純觀戰、30 秒後被代打、仍看到結算畫面後才結束
  4. resume        逾時轉託管後，非自己回合也能輸入 RESUME 解除託管（約 30 秒）

用法：python3 test_client.py [測試名稱 ...]     （需先 make）
"""
import os
import pty
import re
import select
import signal
import socket
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SERVER = os.path.join(HERE, "server")
CLIENT = os.path.join(HERE, "client")


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Server:
    def __init__(self):
        self.port = free_port()
        self.proc = subprocess.Popen([SERVER, str(self.port)],
                                     stdout=subprocess.DEVNULL,
                                     stderr=subprocess.DEVNULL)
        deadline = time.time() + 5
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", self.port), 0.2).close()
                return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("server did not start")

    def stop(self):
        self.proc.kill()
        self.proc.wait()


class Term:
    """在 pty 中執行 ./client，提供 send / expect / wait_exit。"""

    def __init__(self, name, port):
        self.name = name
        self.raw = b""
        self.pos = 0
        self.status = None
        pid, fd = pty.fork()
        if pid == 0:
            os.execv(CLIENT, [CLIENT, "127.0.0.1", str(port)])
        self.pid, self.fd = pid, fd

    @property
    def text(self):
        return self.raw.decode("utf-8", "replace")

    def pump(self, timeout=0.0):
        """讀取目前可讀的輸出；回傳是否讀到東西。"""
        got = False
        while True:
            r, _, _ = select.select([self.fd], [], [], timeout)
            if not r:
                return got
            try:
                data = os.read(self.fd, 65536)
            except OSError:       # 子行程已結束（EIO）
                return got
            if not data:
                return got
            self.raw += data
            got = True
            timeout = 0.0

    def send(self, s):
        os.write(self.fd, s.encode())

    def expect(self, pattern, timeout=10.0, others=()):
        """在 pos 之後等待 pattern 出現；others 的輸出也會順便讀掉。"""
        rx = re.compile(pattern, re.S)
        deadline = time.time() + timeout
        while True:
            m = rx.search(self.text, self.pos)
            if m:
                self.pos = m.end()
                return m
            if time.time() > deadline:
                raise AssertionError("[%s] 等不到 %r；輸出尾端：\n%s"
                                     % (self.name, pattern, self.text[-1500:]))
            self.pump(0.05)
            for o in others:
                o.pump(0)

    def alive(self):
        if self.status is not None:
            return False
        pid, st = os.waitpid(self.pid, os.WNOHANG)
        if pid == 0:
            return True
        self.status = st
        return False

    def wait_exit(self, timeout=10.0):
        deadline = time.time() + timeout
        while self.alive():
            if time.time() > deadline:
                raise AssertionError("[%s] 未在 %.0f 秒內結束；輸出尾端：\n%s"
                                     % (self.name, timeout, self.text[-1500:]))
            self.pump(0.05)
        self.pump(0)
        return os.waitstatus_to_exitcode(self.status)

    def kill(self):
        if self.alive():
            os.kill(self.pid, signal.SIGKILL)
            os.waitpid(self.pid, 0)
            self.status = 0
        try:
            os.close(self.fd)
        except OSError:
            pass


def join(term, nick, others=()):
    term.expect(r"請輸入暱稱", others=others)
    term.send(nick + "\n")
    term.expect(r"已以暱稱 %s 加入大廳" % nick, others=others)


def start_game(terms):
    """terms[0] 為房主；回傳各自的座位。"""
    host = terms[0]
    host.send("START\n")
    seats = []
    for t in terms:
        m = t.expect(r"你是座位 \[(\d)\]", others=[x for x in terms if x is not t])
        seats.append(int(m.group(1)))
    return seats


HAND_RX = re.compile(r"你的手牌：(.*?)\n")
CARD_RX = re.compile(r"(\d)\) (\w+)\(")
TURN_RX = re.compile(r"你的手牌：([^\n]*)\n(?:(?!你的手牌：).)*?>>> 輪到你了", re.S)


def choose_move(hand_line, my_seat, n):
    """挑第 1 張牌，依牌面補上必要參數（10/Q 用 +，讓牌局快點結束）。"""
    idx, card = CARD_RX.findall(hand_line)[0]
    rank = card[:-1]
    if rank in ("10", "Q"):
        return "PLAY %s +" % idx
    if rank == "5":
        target = my_seat % n + 1
        return "PLAY %s %d" % (idx, target)
    return "PLAY %s" % idx


def play_until_over(players, seats, watchers=(), limit=120.0):
    """players 中輪到誰就幫誰出牌，直到所有 players+watchers 都看到牌局結束。"""
    everyone = list(players) + list(watchers)
    n = len(seats) if seats else 2
    deadline = time.time() + limit
    moves = 0
    while time.time() < deadline:
        for t in everyone:
            t.pump(0.02)
        for t, seat in zip(players, seats):
            # 取與「輪到你了」同一個畫面的手牌（client 會整頁重畫，不可配到較舊畫面的手牌）
            m = TURN_RX.search(t.text, t.pos)
            if m:
                t.pos = m.end()
                t.send(choose_move(m.group(1), seat, n) + "\n")
                moves += 1
        if all("牌局結束" in t.text for t in everyone):
            return moves
    raise AssertionError("牌局未在時限內結束")


# ---------------------------------------------------------------------------
# 測試
# ---------------------------------------------------------------------------

def test_normal_game():
    srv = Server()
    a = Term("alice", srv.port)
    b = Term("bob", srv.port)
    try:
        join(a, "alice")
        join(b, "bob", others=[a])
        seats = start_game([a, b])
        assert seats == [1, 2], seats

        # 開局盤面：總點數、方向、輪到誰、上一張、玩家狀態、帶編號的手牌、指令提示
        a.expect(r"總點數： 0 / 99.*方向：CCW.*上一張：NONE.*輪到：\[1\] alice", others=[b])
        a.expect(r"\[2\] bob\s+存活\s+連線", others=[b])
        b.expect(r"你的手牌： 1\) \w+\(.*?5\) \w+\(", others=[a])
        b.expect(r"指令：PLAY <編號>", others=[a])
        b.expect(r"等待 \[1\] alice 出牌", others=[a])

        # 非自己回合：本地攔截 PLAY，不送到 Server（不會收到 NOT_YOUR_TURN）
        b.send("PLAY 1\n")
        b.expect(r"現在輪到 \[1\] alice，請等待你的回合（指令已在本地攔截", others=[a])
        b.send("3 +\n")       # 簡寫也一樣攔截
        b.expect(r"本地攔截", others=[a])
        # 非託管時 RESUME 也只在本地提示
        b.send("resume\n")
        b.expect(r"你目前不是託管狀態", others=[a])
        # 自己回合的本地防呆：編號超出範圍
        a.send("PLAY 9\n")
        a.expect(r"手牌編號須為 1~5", others=[b])

        moves = play_until_over([a, b], seats)
        for t in (a, b):
            t.expect(r"牌局結束.*勝利者：\[\d\] (alice|bob)", others=[])
            code = t.wait_exit()
            assert code == 0, (t.name, code)
        both = a.text + b.text
        assert "NOT_YOUR_TURN" not in both, "非自己回合的 PLAY 不應送到 Server"
        assert "! 錯誤" not in both, "正常對戰不應出現 Server ERROR"
        print("  normal_game: %d 手出牌後結束，雙方 exit 0" % moves)
    finally:
        a.kill(); b.kill(); srv.stop()


def test_ctrl_c():
    srv = Server()
    a = Term("alice", srv.port)
    b = Term("bob", srv.port)
    c = Term("carol", srv.port)
    try:
        join(a, "alice")
        join(b, "bob", others=[a])
        join(c, "carol", others=[a, b])
        a.expect(r"大廳 \(3/4\)", others=[b, c])

        # 大廳中 Ctrl+C：送 LEAVE、結束；大廳名單更新為 2 人
        c.send("\x03")
        c.expect(r"收到 Ctrl\+C，已離開遊戲", others=[a, b])
        code = c.wait_exit(); assert code == 0, ("carol exit", code)
        a.expect(r"大廳 \(2/4\).*?1\. alice.*?2\. bob", others=[b])
        assert "carol" not in a.text[a.pos:], "carol 應已移出大廳"

        seats = start_game([a, b])
        b.expect(r"等待 \[1\] alice 出牌", others=[a])

        # 牌局中 Ctrl+C：bob 送出 LEAVE → Server 標記 LEFT（不是 DISCONNECTED）並淘汰
        b.send("\x03")
        b.expect(r"收到 Ctrl\+C，已離開遊戲", others=[a])
        code = b.wait_exit()
        assert code == 0, code
        a.expect(r"\[2\] bob 狀態變更為：離線\(離開\)", others=[])
        a.expect(r"\[2\] bob 已離開牌局，判定淘汰", others=[])
        # 2 人局只剩 alice → 立即獲勝，不經任何代打
        a.expect(r"牌局結束.*勝利者：\[1\] alice", others=[])
        code = a.wait_exit(); assert code == 0, ("alice exit", code, a.text[-800:])
        assert "離線(斷線)" not in a.text, "應為 LEFT（有送 LEAVE），而非 DISCONNECTED"
        assert "由伺服器代打" not in a.text, "離線者不應再被代打"
        print("  ctrl_c: 大廳與牌局中 Ctrl+C 皆送出 LEAVE 並 exit 0；對手立即獲勝")
    finally:
        a.kill(); b.kill(); c.kill(); srv.stop()


def test_three_players_two_leave():
    """三人局：輪到的 alice 與下一位 bob 先後 Ctrl+C → carol 立即獲勝。"""
    srv = Server()
    a = Term("alice", srv.port)
    b = Term("bob", srv.port)
    c = Term("carol", srv.port)
    try:
        join(a, "alice")
        join(b, "bob", others=[a])
        join(c, "carol", others=[a, b])
        start_game([a, b, c])
        a.expect(r">>> 輪到你了", others=[b, c])
        c.expect(r"等待 \[1\] alice 出牌", others=[a, b])

        # 正在輪到的 alice 離開：淘汰、不代打，回合直接順移給 bob（並重新倒數）
        a.send("\x03")
        assert a.wait_exit() == 0
        b.expect(r"\[1\] alice 已離開牌局，判定淘汰", others=[c])
        b.expect(r"輪到：\[2\] bob（你）（剩 30 秒）.*?>>> 輪到你了", others=[c])
        c.expect(r"\[1\] alice\s+淘汰\s+離線\(離開\)", others=[b])

        # bob 也離開 → 只剩 carol，立即 GAMEOVER 3 carol
        b.send("\x03")
        assert b.wait_exit() == 0
        c.expect(r"\[2\] bob 已離開牌局，判定淘汰", others=[])
        c.expect(r"牌局結束.*勝利者：\[3\] carol  —— 恭喜你獲勝！", others=[])
        assert c.wait_exit() == 0
        assert "由伺服器代打" not in c.text, "離線者不應被代打"
        assert "無勝者" not in c.text
        print("  three_players_two_leave: 兩人 Ctrl+C 後第三人立即獲勝")
    finally:
        a.kill(); b.kill(); c.kill(); srv.stop()


def test_ctrl_d():
    srv = Server()
    a = Term("alice", srv.port)
    b = Term("bob", srv.port)
    try:
        join(a, "alice")
        join(b, "bob", others=[a])
        start_game([a, b])
        a.expect(r">>> 輪到你了", others=[b])

        # alice（輪到她）按 Ctrl+D：不送任何訊息、保持連線
        a.send("\x04")
        a.expect(r"已進入純觀戰模式（伺服器將自動代打）", others=[b])
        time.sleep(1)
        a.pump(0); b.pump(0)
        assert a.alive(), "Ctrl+D 後 client 不應結束"
        assert "狀態變更" not in b.text, "Ctrl+D 後 Server 不應看到任何變化"

        # 30 秒逾時 → AUTO_PLAY → 代打；alice 仍持續收到盤面
        a.expect(r"\[1\] alice 狀態變更為：託管", timeout=40, others=[b])
        a.expect(r"\[1\] alice 30 秒逾時，由伺服器代打", others=[b])
        a.expect(r"Online 99.*輪到：\[2\] bob", others=[b])

        play_until_over([b], [2], watchers=[a], limit=60)
        a.expect(r"牌局結束", others=[b])
        code = a.wait_exit(); assert code == 0, ("alice exit", code, a.text[-800:])
        assert b.wait_exit() == 0
        assert "與伺服器的連線中斷" not in a.text
        print("  ctrl_d: 觀戰不中斷、被代打、看到結算後 exit 0")
    finally:
        a.kill(); b.kill(); srv.stop()


def test_resume():
    srv = Server()
    a = Term("alice", srv.port)
    b = Term("bob", srv.port)
    try:
        join(a, "alice")
        join(b, "bob", others=[a])
        start_game([a, b])
        a.expect(r">>> 輪到你了", others=[b])

        # alice 不動作 → 30 秒逾時轉託管，輪到 bob
        a.expect(r"你已轉為託管", timeout=40, others=[b])
        a.expect(r"輸入 RESUME 取回控制權 >", others=[b])
        b.expect(r">>> 輪到你了", others=[a])

        # 託管中打 PLAY：本地提示先 RESUME
        a.send("PLAY 1\n")
        a.expect(r"請先輸入 RESUME", others=[b])
        # 非自己回合仍允許 RESUME
        a.send("RESUME\n")
        a.expect(r"\[1\] alice 狀態變更為：連線", others=[b])
        a.expect(r"已解除託管", others=[b])
        b.expect(r"\[1\] alice 狀態變更為：連線", others=[a])

        b.send("\x03")
        assert b.wait_exit() == 0
        print("  resume: 託管中可於非自己回合 RESUME")
    finally:
        a.kill(); b.kill(); srv.stop()


TESTS = {
    "normal_game": test_normal_game,
    "ctrl_c": test_ctrl_c,
    "three_players_two_leave": test_three_players_two_leave,
    "ctrl_d": test_ctrl_d,
    "resume": test_resume,
}


def main():
    names = sys.argv[1:] or list(TESTS)
    failed = 0
    for name in names:
        print("[RUN ] %s" % name, flush=True)
        try:
            TESTS[name]()
            print("[ OK ] %s" % name, flush=True)
        except AssertionError as e:
            failed += 1
            print("[FAIL] %s\n%s" % (name, e), flush=True)
    print("%d/%d passed" % (len(names) - failed, len(names)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
