#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""hook_player.py — 下钩子抓玩家对象（写 13 字节，抓到即还原）

为什么必须下钩子：
  只读扫描绕了十几轮都失败：11 GB 里满足字段范围的对象几千个，
  空壳对象和噪声混在一起，靠"像不像"永远分不出来。

钩子点：
  exe+0x555B1E  vmovss xmm0,[rcx+0xBB34]     ← 旧文档实测按住防御时 60 次/秒
  exe+0x555B26  vxorps xmm11,xmm11,xmm11
  共 13 字节，正好放下一个 5 字节 jmp + 8 字节 NOP。

流程（来自 CE 开源 autoassembler.pas 4116-4146，这是之前崩溃的根因所在）：
  NtSuspendProcess → VirtualProtectEx(RWX) → WriteProcessMemory
  → 恢复原保护 → FlushInstructionCache → NtResumeProcess
  还原时同样走一遍。全程只改 13 字节，抓到立刻还原。

用法：
  python hook_player.py --wait 20
"""
import ctypes
import ctypes.wintypes as w
import struct
import sys
import time
import argparse

try:
    from pymem import Pymem
except ImportError:
    print('[!] pip install pymem')
    sys.exit(1)

if hasattr(sys.stdout, 'reconfigure'):
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')

k32 = ctypes.WinDLL('kernel32', use_last_error=True)
ntdll = ctypes.WinDLL('ntdll')

# 64 位指针必须显式声明，否则 ctypes 默认按 32 位 int 返回（会变负数）
k32.OpenProcess.restype = ctypes.c_void_p
k32.OpenProcess.argtypes = [w.DWORD, w.BOOL, w.DWORD]
k32.VirtualAllocEx.restype = ctypes.c_void_p
k32.VirtualAllocEx.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
                               w.DWORD, w.DWORD]
k32.VirtualFreeEx.restype = w.BOOL
k32.VirtualFreeEx.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, w.DWORD]
k32.VirtualProtectEx.restype = w.BOOL
k32.VirtualProtectEx.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
                                 w.DWORD, ctypes.POINTER(w.DWORD)]
k32.WriteProcessMemory.restype = w.BOOL
k32.WriteProcessMemory.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_char_p,
                                   ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
k32.FlushInstructionCache.restype = w.BOOL
k32.FlushInstructionCache.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t]
k32.CloseHandle.argtypes = [ctypes.c_void_p]
ntdll.NtSuspendProcess.restype = ctypes.c_long
ntdll.NtSuspendProcess.argtypes = [ctypes.c_void_p]
ntdll.NtResumeProcess.restype = ctypes.c_long
ntdll.NtResumeProcess.argtypes = [ctypes.c_void_p]

PROC_ALL = 0x0008 | 0x0010 | 0x0020 | 0x0400   # VM_OP | VM_READ | VM_WRITE | QUERY
MEM_COMMIT_RESERVE = 0x1000 | 0x2000
PAGE_EXECUTE_READWRITE = 0x40
PAGE_EXECUTE_READ = 0x20

HOOK_RVA = 0x555B1E
ORIG = bytes.fromhex('c5fa1081 34bb0000'.replace(' ', '')) + \
       bytes.fromhex('c44120 57db'.replace(' ', ''))
assert len(ORIG) == 13, len(ORIG)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--wait', type=float, default=20.0)
    ap.add_argument('--target', default='NINJAGAIDEN4-Steam.exe')
    args = ap.parse_args()

    pm = Pymem(args.target)
    pid = pm.process_id
    base = pm.base_address
    hook = base + HOOK_RVA
    print('[+] pid=%d base=0x%X hook=0x%X' % (pid, base, hook), flush=True)

    h = k32.OpenProcess(PROC_ALL, False, pid)
    if not h:
        print('[!] OpenProcess 失败 %d' % ctypes.get_last_error())
        return

    # 校验原始字节
    cur = pm.read_bytes(hook, 13)
    if cur != ORIG:
        print('[!] 原始字节不匹配，拒绝下钩子')
        print('    期望 %s' % ORIG.hex(' '))
        print('    实际 %s' % cur.hex(' '))
        return
    print('[+] 原始字节校验通过', flush=True)

    # 在模块附近分配一页：前 0x10 字节放 slot，后面放 trampoline
    cave = 0
    for delta in (0x4000000, 0x8000000, 0x10000000, 0x20000000,
                  -0x4000000, -0x8000000):
        p = k32.VirtualAllocEx(ctypes.c_void_p(h),
                               ctypes.c_void_p(base + delta), 0x1000,
                               MEM_COMMIT_RESERVE, PAGE_EXECUTE_READWRITE)
        if p:
            cave = p
            break
    if not cave:
        print('[!] VirtualAllocEx 失败 %d' % ctypes.get_last_error())
        return
    code = cave + 0x10
    print('[+] cave=0x%X code=0x%X' % (cave, code), flush=True)

    # trampoline: mov [rip-0x17], rcx ; 原始13字节 ; jmp hook+13
    disp = (cave - (code + 7)) & 0xFFFFFFFF
    back = (hook + 13) - (code + 7 + 8 + 5 + 5)
    tramp = b'\x48\x89\x0d' + struct.pack('<i', disp if disp < 0x80000000 else disp - 0x100000000)
    tramp += ORIG
    tramp += b'\xe9' + struct.pack('<i', back)
    written = ctypes.c_size_t(0)
    ok = k32.WriteProcessMemory(ctypes.c_void_p(h), ctypes.c_void_p(code),
                                tramp, len(tramp), ctypes.byref(written))
    if not ok:
        print('[!] 写 trampoline 失败 %d' % ctypes.get_last_error())
        k32.VirtualFreeEx(ctypes.c_void_p(h), ctypes.c_void_p(cave), 0, 0x8000)
        return
    print('[+] trampoline %d 字节已写入' % len(tramp), flush=True)

    # 原子化打补丁
    jmp = b'\xe9' + struct.pack('<i', code - (hook + 5)) + b'\x90' * 8
    assert len(jmp) == 13

    old_prot = w.DWORD(0)
    orig_prot = w.DWORD(0)
    # 先记下原始页保护属性（后面还原要用）
    k32.VirtualProtectEx(ctypes.c_void_p(h), ctypes.c_void_p(hook), 13,
                         PAGE_EXECUTE_READ, ctypes.byref(orig_prot))
    k32.VirtualProtectEx(ctypes.c_void_p(h), ctypes.c_void_p(hook), 13,
                         orig_prot, ctypes.byref(old_prot))
    print('[+] 原始页保护 = 0x%X' % orig_prot.value, flush=True)
    ntdll.NtSuspendProcess(ctypes.c_void_p(h))
    try:
        k32.VirtualProtectEx(ctypes.c_void_p(h), ctypes.c_void_p(hook), 13,
                             PAGE_EXECUTE_READWRITE, ctypes.byref(old_prot))
        k32.WriteProcessMemory(ctypes.c_void_p(h), ctypes.c_void_p(hook),
                               jmp, 13, ctypes.byref(written))
        k32.VirtualProtectEx(ctypes.c_void_p(h), ctypes.c_void_p(hook), 13,
                             old_prot, ctypes.byref(old_prot))
        k32.FlushInstructionCache(ctypes.c_void_p(h), ctypes.c_void_p(hook), 13)
    finally:
        ntdll.NtResumeProcess(ctypes.c_void_p(h))
    print('[+] 钩子已挂，等待玩家对象（最多 %.0f 秒）…' % args.wait, flush=True)
    print('    >>> 现在去举盾挨打 <<<', flush=True)

    # 统计每个 rcx 出现的次数：同一条指令可能被多个对象调用，
    # 出现最频繁的那个才是每帧都在更新的玩家
    counts = {}
    t0 = time.time()
    while time.time() - t0 < args.wait:
        v = struct.unpack('<Q', pm.read_bytes(cave, 8))[0]
        if v:
            counts[v] = counts.get(v, 0) + 1
        time.sleep(0.01)
    got = 0
    if counts:
        print('    出现过的 rcx：', flush=True)
        for a, c in sorted(counts.items(), key=lambda x: -x[1])[:6]:
            print('      0x%X  %d 次' % (a, c), flush=True)
        got = max(counts, key=counts.get)

    # 还原
    ntdll.NtSuspendProcess(ctypes.c_void_p(h))
    try:
        k32.VirtualProtectEx(ctypes.c_void_p(h), ctypes.c_void_p(hook), 13,
                             PAGE_EXECUTE_READWRITE, ctypes.byref(old_prot))
        k32.WriteProcessMemory(ctypes.c_void_p(h), ctypes.c_void_p(hook),
                               ORIG, 13, ctypes.byref(written))
        k32.VirtualProtectEx(ctypes.c_void_p(h), ctypes.c_void_p(hook), 13,
                             orig_prot, ctypes.byref(old_prot))
        k32.FlushInstructionCache(ctypes.c_void_p(h), ctypes.c_void_p(hook), 13)
    finally:
        ntdll.NtResumeProcess(ctypes.c_void_p(h))
    k32.VirtualFreeEx(ctypes.c_void_p(h), ctypes.c_void_p(cave), 0, 0x8000)
    k32.CloseHandle(ctypes.c_void_p(h))

    chk = pm.read_bytes(hook, 13)
    print('[+] 已还原，字节校验: %s' % ('OK' if chk == ORIG else '!!! 不一致 ' + chk.hex(' ')),
          flush=True)

    if not got:
        print('[-] 没抓到。钩子期间玩家没有触发该指令（可能没举盾）。')
        return

    print('\n[+] 玩家对象 = 0x%X' % got, flush=True)
    print('    （HUD 自己也会做同样的钩子，这个脚本只是独立诊断用）', flush=True)

    blk = pm.read_bytes(got + 0x5F00, 0x2400)
    def i32(o): return struct.unpack_from('<i', blk, o - 0x5F00)[0]
    def f32(o): return struct.unpack_from('<f', blk, o - 0x5F00)[0]
    print('    gv   +0x8190 = %d' % i32(0x8190))
    print('    act  +0x8074 = %d' % i32(0x8074))
    print('    prog +0x5F34 = %.3f' % f32(0x5F34))
    print('    hp   +0x6C28 = %.1f' % f32(0x6C28))
    print('    wst  +0x144  = %d' % i32(0x144))
    b90, b94 = struct.unpack('<ff', pm.read_bytes(got + 0xB90, 8))
    print('    b90  +0xB90  = %.4f   b94 = %.4f' % (b90, b94))


if __name__ == '__main__':
    main()
