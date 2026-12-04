#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""guard_hud.py — Ninja Gaiden 4 guard counter HUD (tkinter reference build)

Reads the player object (read-only):

  +0x8190  int32   guard value, 0 = full (9 blocks), 900 = empty
  +0x8194  float   frames until the value next changes
  +0x5F34  float   guard-down recovery progress, 0..1
  +0x5F38  float   frames left before recovery starts
  +0x5F3C  float   guard-down fill rate per frame
  +0x6C98  float   guard-down cooldown timer

  blocks left = (900 - gv) / 100

usage:
  python guard_hud.py                 # overlay
  python guard_hud.py --console       # terminal output only
  python guard_hud.py --demo          # synthetic data, no game needed
  python guard_hud.py --max 900       # override the cap

keys: drag to move, F7 click-through, ESC quit
"""
import os
import sys
import json
import math
import time
import struct
import ctypes
import ctypes.wintypes as wintypes
import argparse

try:
    from pymem import Pymem
    from pymem.process import module_from_name
except ImportError:
    print('[!] 需要 pymem: pip install pymem')
    sys.exit(1)

PROC = 'NINJAGAIDEN4-Steam.exe'
VERSION = '2.0'
HERE = os.path.dirname(os.path.abspath(__file__))
ADDR_FILE = os.path.join(HERE, 'guard_addr.txt')
CFG_FILE = os.path.join(HERE, 'hud_config.json')
LOG_DIR = os.path.join(HERE, 'logs')

# 一次读 0x5F00 ~ 0x8290（9KB），覆盖全部需要的字段，只花一个系统调用
BASE_OFF = 0x5F00
SPAN = 0x2400

O_PROG = 0x5F34 - BASE_OFF      # 0x34   崩防进度 0..1
O_GDWAIT = 0x5F38 - BASE_OFF    # 0x38   崩防等待剩余帧
O_GDRATE = 0x5F3C - BASE_OFF    # 0x3C   崩防填充速率
O_T98 = 0x6C98 - BASE_OFF       # 0xD98  格挡事件计时器
O_GV = 0x8190 - BASE_OFF        # 0x2290 格挡值
O_WAIT = 0x8194 - BASE_OFF      # 0x2294 下次变化倒计时

DEFAULT_CFG = {
    'max_value': 900,
    'unit': 100,
    'poll_ms': 16,
    'x': 60, 'y': 120,
    'opacity': 0.9,
    'click_through': False,     # 默认不穿透，方便拖动；F7 再开
    'log': True,
}

if hasattr(sys.stdout, 'reconfigure'):
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')


# ────────────────────────────── 扫描器 ──────────────────────────────
class _MBI(ctypes.Structure):
    _fields_ = [('BaseAddress', ctypes.c_void_p),
                ('AllocationBase', ctypes.c_void_p),
                ('AllocationProtect', wintypes.DWORD),
                ('_a1', wintypes.DWORD),
                ('RegionSize', ctypes.c_size_t),
                ('State', wintypes.DWORD),
                ('Protect', wintypes.DWORD),
                ('Type', wintypes.DWORD),
                ('_a2', wintypes.DWORD)]


_MEM_COMMIT, _MEM_PRIVATE = 0x1000, 0x20000
_PAGE_GUARD = 0x100
_READABLE = {0x02, 0x04, 0x08, 0x20, 0x40, 0x80}


def _readable(prot):
    return not (prot & _PAGE_GUARD) and (prot & 0xFF) in _READABLE


def _rpm(h, addr, size):
    buf = ctypes.create_string_buffer(size)
    got = ctypes.c_size_t(0)
    ok = ctypes.windll.kernel32.ReadProcessMemory(
        ctypes.c_void_p(h), ctypes.c_void_p(addr), buf, size, ctypes.byref(got))
    return buf.raw[:got.value] if ok and got.value == size else None


def scan_player_base(h):
    """找玩家对象：`+0xB90 == +0xB94` 且落在 [0.5,1.5] 的 float 对，再过 8 重校验。

    和 guard_hud.c 的 scan_thread() 同一套判据，只是限定了 MEM_PRIVATE
    （玩家对象是堆分配）来把 Python 的扫描时间压到可接受范围。
    """
    k32 = ctypes.windll.kernel32
    k32.VirtualQueryEx.argtypes = [ctypes.c_void_p, ctypes.c_void_p,
                                   ctypes.POINTER(_MBI), ctypes.c_size_t]
    k32.VirtualQueryEx.restype = ctypes.c_size_t

    MINA, MAXA, CH = 0x10000, 0x00007FFFFFFFFFFF, 0x100000
    addr, mbi = MINA, _MBI()

    while addr < MAXA:
        if not k32.VirtualQueryEx(ctypes.c_void_p(h), ctypes.c_void_p(addr),
                                  ctypes.byref(mbi), ctypes.sizeof(mbi)):
            break
        b = mbi.BaseAddress or 0
        sz = mbi.RegionSize
        if sz == 0:
            break
        nxt = b + sz

        if mbi.State == _MEM_COMMIT and mbi.Type == _MEM_PRIVATE and _readable(mbi.Protect):
            off = 0
            while off < sz:
                n = min(sz - off, CH)
                raw = _rpm(h, b + off, n)
                if raw:
                    cnt = (len(raw) & ~3) // 4
                    if cnt > 1:
                        f = struct.unpack_from('<%df' % cnt, raw)
                        for i in range(cnt - 1):
                            a = f[i]
                            if not (0.5 <= a <= 1.5):      # NaN 也会被挡掉
                                continue
                            if f[i + 1] != a:
                                continue
                            cand = b + off + i * 4 - 0xB90
                            if cand < MINA or (cand & 0xF):   # 堆对象 16 字节对齐
                                continue
                            if _verify(h, cand):
                                return cand
                off += CH

        if nxt <= addr:
            break
        addr = nxt
    return 0


def _verify(h, cand):
    gv = _rpm(h, cand + 0x8190, 4)
    if not gv:
        return False
    gv = struct.unpack('<i', gv)[0]
    if gv < 0 or gv > 900 or gv % 50:
        return False
    hp = _rpm(h, cand + 0x6C28, 4)
    if not hp or not (1.0 <= struct.unpack('<f', hp)[0] <= 1e6):
        return False
    gb = _rpm(h, cand + 0x1180, 4)
    if not gb or not (-1.0 <= struct.unpack('<f', gb)[0] <= 1000.0):
        return False
    act = _rpm(h, cand + 0x8074, 4)
    if not act or not (-1 <= struct.unpack('<i', act)[0] <= 0x400):
        return False
    rw = _rpm(h, cand + 0x6C6C, 4)
    if not rw or not (-1000.0 <= struct.unpack('<f', rw)[0] <= 10000.0):
        return False
    cd = _rpm(h, cand + 0x6C98, 4)
    if not cd or not (-10.0 <= struct.unpack('<f', cd)[0] <= 100.0):
        return False
    wst = _rpm(h, cand + 0x144, 4)
    if not wst or not (-1 <= struct.unpack('<i', wst)[0] <= 64):
        return False
    return _rpm(h, cand + BASE_OFF, SPAN) is not None


# ────────────────────────────── 数据层 ──────────────────────────────
class GuardReader:
    def __init__(self):
        self.pm = Pymem(PROC)
        self.module = module_from_name(self.pm.process_handle, PROC)
        self.base = self._read_base()
        self.addr = self.base + BASE_OFF

    def _read_base(self):
        env = os.environ.get('NG4_BASE')
        if env:
            return int(env, 16)
        if os.path.exists(ADDR_FILE):
            with open(ADDR_FILE, 'r', encoding='utf-8', errors='replace') as f:
                s = f.read().strip()
            if s.startswith('0x'):
                return int(s, 16)
        print('[*] 正在扫描玩家对象…')
        base = scan_player_base(self.pm.process_handle)
        if base:
            with open(ADDR_FILE, 'w', encoding='utf-8') as f:
                f.write('0x%X\n' % base)
            print('[+] 玩家对象 0x%X' % base)
            return base
        raise SystemExit('[!] 未找到玩家对象。\n'
                         '    请先加载进关卡（标题界面没有玩家对象），再重新运行。')

    def read(self):
        blk = self.pm.read_bytes(self.addr, SPAN)
        gv = struct.unpack_from('<i', blk, O_GV)[0]
        wait = struct.unpack_from('<f', blk, O_WAIT)[0]
        prog = struct.unpack_from('<f', blk, O_PROG)[0]
        gdw = struct.unpack_from('<f', blk, O_GDWAIT)[0]
        t98 = struct.unpack_from('<f', blk, O_T98)[0]
        return gv, wait, prog, gdw, t98


def fin(x, d=0.0):
    """NaN / inf → 默认值"""
    return x if math.isfinite(x) else d


class DemoReader:
    """--demo：不连游戏，用合成数据演示 UI（循环：满 → 挨打 → 崩防 → 恢复）"""
    def __init__(self):
        self.t0 = time.time()
        self.base = 0x0
        class _P:
            process_id = 0
        self.pm = _P()

    def read(self):
        t = (time.time() - self.t0) % 16.0
        if t < 6.0:                     # 逐步挨打
            gv = min(800, int(t / 0.75) * 100)
            wait = 180.0
            prog, gdw = 1.0, 0.0
        elif t < 6.6:                   # 崩防
            gv, wait, prog, gdw = 0, 160.0, 0.0, 160.0
        elif t < 10.6:                  # 恢复
            gv, wait = 0, 120.0
            gdw = 0.0
            prog = (t - 6.6) / 4.0
        else:                           # 回满
            gv, wait, prog, gdw = 0, 0.0, 1.0, 0.0
        return gv, wait, prog, gdw, 9.0


# ────────────────────────────── 状态机 ──────────────────────────────
class State:
    def __init__(self, cfg):
        self.max = int(cfg['max_value'])
        self.unit = int(cfg['unit'])
        self.gv = None
        self.wait = 0.0
        self.prog = 1.0
        self.gdw = 0.0
        self.t98 = 0.0
        self.event = ''
        self.event_until = 0.0
        self.interval = 120.0       # 上次 GV 变化后观察到的 WAIT 峰值
        self.last_change = 0.0

    def update(self, gv, wait, prog, gdw, t98, now):
        prev = self.gv
        self.wait, self.prog, self.gdw, self.t98 = wait, prog, gdw, t98
        self.gv = gv
        if prev is None:
            return
        if gv != prev:
            d = gv - prev
            self.last_change = now
            if wait > 1.0:
                self.interval = wait      # 记录这次的间隔（180 或 120）
            if gv == 0 and prev >= self.unit * 3:
                self.fire('崩防', now, 1.8)
            elif d >= self.unit:
                self.fire('格挡 +%d' % d, now, 0.45)
            elif d <= -self.unit:
                self.fire('恢复 %d' % d, now, 0.3)

    def fire(self, text, now, dur):
        self.event = text
        self.event_until = now + dur

    def remaining(self):
        if self.gv is None:
            return 0
        return max(0, (self.max - self.gv) // self.unit)

    def cell_count(self):
        return self.max // self.unit

    def partial(self):
        """下一格的填充比例 0..1 —— 用 0x8194 倒计时换算，让条子连续增长。"""
        r = self.remaining()
        if r >= self.cell_count():
            return 1.0
        if self.wait <= 0:
            return 1.0
        iv = max(self.interval, 1.0)
        p = 1.0 - self.wait / iv
        return min(max(p, 0.0), 1.0)

    def in_guard_down(self):
        """崩防恢复中：进度没满，或等待倒计时还没走完。"""
        return self.gdw > 0.5 or self.prog < 0.999


# ────────────────────────────── 界面 ──────────────────────────────
def run_gui(cfg):
    import tkinter as tk
    import ctypes

    user32 = ctypes.WinDLL('user32', use_last_error=True)
    WS_EX_LAYERED, WS_EX_TRANSPARENT, WS_EX_TOOLWINDOW = 0x80000, 0x20, 0x80
    GWL_EXSTYLE = -20

    BG = '#0b0d10'
    FG = '#e8edf2'
    DIM = '#66707d'
    OK = '#39d353'
    WARN = '#f0a020'
    DANGER = '#e5484d'
    ACCENT = '#4c9aff'
    TRACK = '#1a2028'

    try:
        reader = DemoReader() if cfg.get('demo') else GuardReader()
    except SystemExit as e:
        print(e)
        return
    except Exception as e:
        print('[!] 连接游戏失败: %s' % e)
        print('    请先启动游戏并加载进关卡，然后重新运行')
        return

    st = State(cfg)
    print('[+] NG4 Guard HUD v%s' % VERSION)
    print('[+] player=0x%X  pid=%d  上限 %d / 单位 %d'
          % (reader.base, reader.pm.process_id, st.max, st.unit))
    print('[+] 左键拖动  F7 鼠标穿透  ESC 退出')

    log = None
    if cfg.get('log'):
        os.makedirs(LOG_DIR, exist_ok=True)
        log = open(os.path.join(LOG_DIR, 'hud_%s.csv' % time.strftime('%Y%m%d_%H%M%S')),
                   'w', encoding='utf-8')
        log.write('t,gv,wait,prog,gdwait,remaining\n')

    root = tk.Tk()
    root.overrideredirect(True)
    root.attributes('-topmost', True)
    root.attributes('-alpha', cfg.get('opacity', 0.9))
    root.configure(bg=BG)
    W, H = 252, 158
    root.geometry('%dx%d+%d+%d' % (W, H, cfg.get('x', 60), cfg.get('y', 120)))

    top = tk.Frame(root, bg=BG)
    top.pack(fill='x', padx=12, pady=(9, 0))
    lbl_title = tk.Label(top, text='格挡剩余', bg=BG, fg=DIM,
                         font=('Microsoft YaHei UI', 8))
    lbl_title.pack(side='left')
    lbl_wait = tk.Label(top, text='', bg=BG, fg=DIM, font=('Consolas', 8))
    lbl_wait.pack(side='right')

    mid = tk.Frame(root, bg=BG)
    mid.pack(fill='x', padx=12)
    lbl_big = tk.Label(mid, text='--', bg=BG, fg=FG, font=('Consolas', 33, 'bold'))
    lbl_big.pack(side='left')
    lbl_unit = tk.Label(mid, text='次', bg=BG, fg=DIM,
                        font=('Microsoft YaHei UI', 10))
    lbl_unit.pack(side='left', padx=(5, 0), pady=(15, 0))

    # 9 格连续填充条
    bar = tk.Canvas(root, height=16, bg=BG, highlightthickness=0, bd=0)
    bar.pack(fill='x', padx=12, pady=(3, 0))

    # 崩防恢复细条
    gd_frame = tk.Frame(root, bg=BG)
    gd_frame.pack(fill='x', padx=12, pady=(5, 0))
    lbl_gd = tk.Label(gd_frame, text='', bg=BG, fg=DIM, width=14, anchor='w',
                      font=('Microsoft YaHei UI', 8))
    lbl_gd.pack(side='left')
    gdbar = tk.Canvas(gd_frame, height=5, bg=BG, highlightthickness=0, bd=0)
    gdbar.pack(side='left', fill='x', expand=True, padx=(6, 0))

    bot = tk.Frame(root, bg=BG)
    bot.pack(fill='x', padx=12, pady=(6, 0))
    lbl_ev = tk.Label(bot, text='', bg=BG, fg=ACCENT,
                      font=('Microsoft YaHei UI', 9, 'bold'), anchor='w')
    lbl_ev.pack(side='left')
    lbl_ver = tk.Label(bot, text='v' + VERSION, bg=BG, fg=DIM,
                       font=('Consolas', 7), anchor='e')
    lbl_ver.pack(side='right')

    # 拖动
    def start_drag(e):
        root._dx, root._dy = e.x_root - root.winfo_x(), e.y_root - root.winfo_y()

    def on_drag(e):
        root.geometry('+%d+%d' % (e.x_root - root._dx, e.y_root - root._dy))

    for w in (root, top, mid, lbl_big, lbl_unit, lbl_wait, lbl_ev, bar):
        w.bind('<Button-1>', start_drag)
        w.bind('<B1-Motion>', on_drag)

    def set_ct(on):
        hwnd = int(root.frame(), 16)
        ex = user32.GetWindowLongW(hwnd, GWL_EXSTYLE)
        if on:
            ex |= WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW
        else:
            ex = (ex & ~WS_EX_TRANSPARENT) | WS_EX_LAYERED | WS_EX_TOOLWINDOW
        user32.SetWindowLongW(hwnd, GWL_EXSTYLE, ex)

    root._ct = bool(cfg.get('click_through', False))
    root.after(80, lambda: set_ct(root._ct))

    def toggle_ct(e=None):
        root._ct = not root._ct
        set_ct(root._ct)
        st.fire('穿透%s' % ('开' if root._ct else '关'), time.time(), 1.0)

    root.bind('<F7>', toggle_ct)
    root.bind('<Escape>', lambda e: root.destroy())

    def save_cfg():
        cfg['x'], cfg['y'] = root.winfo_x(), root.winfo_y()
        try:
            with open(CFG_FILE, 'w', encoding='utf-8') as f:
                json.dump(cfg, f, ensure_ascii=False, indent=2)
        except Exception:
            pass

    root.protocol('WM_DELETE_WINDOW', lambda: (save_cfg(), root.destroy()))

    _bad_since = 0.0
    _err_count = 0

    def tick():
        nonlocal _bad_since, _err_count
        now = time.time()
        try:
            gv, wait, prog, gdw, t98 = reader.read()
            _err_count = 0
        except Exception:
            _err_count += 1
            if _err_count >= 3:
                lbl_big.config(text='--', fg=DANGER)
                lbl_ev.config(text='读取失败：游戏可能已退出', fg=DANGER)
                lbl_wait.config(text='', fg=DIM)
                bar.delete('all')
                gdbar.delete('all')
            root.after(300, tick)
            return

        wait = fin(wait)
        prog = fin(prog, 1.0)
        gdw = fin(gdw)
        t98 = fin(t98)

        if -100 <= gv <= st.max + st.unit:
            _bad_since = 0.0
            st.update(gv, wait, prog, gdw, t98, now)
            if log:
                log.write('%.3f,%d,%.2f,%.3f,%.2f,%d\n'
                          % (now, gv, wait, prog, gdw, st.remaining()))
                log.flush()
            lbl_ver.config(fg=DIM)
        else:
            if _bad_since == 0.0:
                _bad_since = now
            if now - _bad_since > 2.0:
                lbl_big.config(text='--', fg=DANGER)
                lbl_ev.config(text='基址已变，请重跑 get_player_base.py', fg=DANGER)
                lbl_wait.config(text='', fg=DIM)
                bar.delete('all')
                gdbar.delete('all')
                root.after(300, tick)
                return
            lbl_ver.config(fg=WARN)

        r = st.remaining()
        n = st.cell_count()
        gd = st.in_guard_down()
        color = DANGER if r <= 1 else (WARN if r <= 3 else OK)
        lbl_big.config(text=str(r), fg=DIM if gd else color)
        lbl_title.config(text='崩防中' if gd else '格挡剩余',
                         fg=DANGER if gd else DIM)

        # ── 9 格连续填充条 ──
        bar.delete('all')
        bw = bar.winfo_width() or 228
        gap = 3
        cw = (bw - gap * (n - 1)) / n
        part = st.partial()
        bar_color = DIM if gd else color
        for i in range(n):
            x0 = i * (cw + gap)
            x1 = x0 + cw
            bar.create_rectangle(x0, 2, x1, 14, fill=TRACK, outline='')
            f = 1.0 if i < r else (part if i == r else 0.0)
            if f > 0.01:
                bar.create_rectangle(x0, 2, x0 + cw * f, 14, fill=bar_color, outline='')

        # ── 崩防恢复细条（从右往左缩短）──
        gdbar.delete('all')
        if st.in_guard_down():
            gw = gdbar.winfo_width() or 180
            lbl_gd.config(text='崩防恢复', fg=DANGER)
            gdbar.create_rectangle(0, 1, gw, 4, fill=TRACK, outline='')
            left = 1.0 - min(max(st.prog, 0.0), 1.0)
            gdbar.create_rectangle(0, 1, gw * left, 4, fill=DANGER, outline='')
        else:
            lbl_gd.config(text='', fg=DIM)

        # ── 回充倒计时 ──
        lbl_wait.config(text='%.1fs' % (st.wait / 60.0) if st.wait > 0 else '', fg=DIM)

        if now < st.event_until:
            lbl_ev.config(text=st.event,
                          fg=DANGER if '崩防' in st.event else ACCENT)
        else:
            lbl_ev.config(text='GV %d / %d' % (st.gv or 0, st.max), fg=DIM)

        root.after(cfg.get('poll_ms', 16), tick)

    tick()
    root.mainloop()
    if log:
        log.close()
    save_cfg()


# ────────────────────────────── 控制台 ──────────────────────────────
def run_console(cfg):
    reader = DemoReader() if cfg.get('demo') else GuardReader()
    st = State(cfg)
    print('[+] NG4 Guard HUD v%s  player=0x%X  上限 %d' %
          (VERSION, reader.base, st.max))
    print('    时间    GV  还能挡  下次变化  崩防进度  事件')
    try:
        while True:
            gv, wait, prog, gdw, t98 = reader.read()
            now = time.time()
            before = st.gv
            st.update(gv, fin(wait), fin(prog, 1.0), fin(gdw), fin(t98), now)
            if before is None or gv != before or st.in_guard_down():
                print('%8.2f  %4d   %2d 次   %5.1fs   %5.1f%%   %s'
                      % (now % 1000, gv, st.remaining(),
                         max(wait, 0) / 60.0, max(prog, 0) * 100, st.event))
            time.sleep(0.02)
    except KeyboardInterrupt:
        print('\n[+] 退出')


def load_cfg():
    cfg = dict(DEFAULT_CFG)
    if os.path.exists(CFG_FILE):
        try:
            with open(CFG_FILE, 'r', encoding='utf-8') as f:
                cfg.update(json.load(f))
        except Exception:
            pass
    return cfg


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--max', type=int, help='上限值（默认 900 = 9 次）')
    ap.add_argument('--unit', type=int, help='每次格挡的步长（默认 100）')
    ap.add_argument('--console', action='store_true')
    ap.add_argument('--demo', action='store_true', help='不连游戏，用合成数据看界面')
    args = ap.parse_args()

    cfg = load_cfg()
    if args.demo:
        cfg['demo'] = True
    if args.max:
        cfg['max_value'] = args.max
    if args.unit:
        cfg['unit'] = args.unit

    if args.console:
        run_console(cfg)
    else:
        run_gui(cfg)


if __name__ == '__main__':
    main()
