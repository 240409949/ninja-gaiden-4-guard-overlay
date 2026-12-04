#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""disasm_static.py — static disassembly of a PE file (read-only, no process).

Features:
  1. Works without the game running (file + PE parsing only)
  2. Resolves rip-relative constants: `vsubss xmm0,xmm0,[rip+X]` also prints
     the float stored at X
  3. Finds function starts by scanning backwards for CC padding

用法：
  python disasm_static.py --func 0x5D1D00          # 反汇编整个函数
  python disasm_static.py --dump 0x5D1D00 0x200    # 反汇编指定区间
  python disasm_static.py --field 0x1180           # 全 .text 搜所有引用该偏移的指令
  python disasm_static.py --field 0x1180 --base rsi # 只搜 [rsi+0x1180]
"""
import io
import os
import re
import sys
import struct
import argparse

try:
    from capstone import Cs, CS_ARCH_X86, CS_MODE_64
except ImportError:
    print('[!] 需要 capstone: pip install capstone')
    sys.exit(1)

if hasattr(sys.stdout, 'reconfigure'):
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')

# ---- 游戏可执行文件路径解析（不含任何硬编码本机路径） ----
def pe_path(cli=None):
    """优先级：--exe 参数 > 环境变量 NG4_EXE > tools/game_path.txt"""
    p = cli or os.environ.get('NG4_EXE')
    if not p:
        for cand in (os.path.join(os.path.dirname(os.path.abspath(__file__)), 'game_path.txt'),):
            if os.path.isfile(cand):
                try:
                    v = io.open(cand, encoding='utf-8').read().strip()
                except Exception:
                    v = ''
                if v:
                    p = v
                    break
    if not p or not os.path.isfile(p):
        sys.exit('[!] 找不到游戏可执行文件。\n'
                 '    请任选一种方式指定：\n'
                 '      1) 命令行加 --exe "D:\\...\\NINJAGAIDEN4-Steam.exe"\n'
                 '      2) 设置环境变量 NG4_EXE\n'
                 '      3) 在 tools/game_path.txt 里写一行完整路径')
    return p

EXE = None


# ---------------- PE 解析 ----------------
class PE:
    def __init__(self, path):
        with open(path, 'rb') as f:
            self.d = f.read()
        d = self.d
        if d[:2] != b'MZ':
            raise ValueError('不是 PE 文件')
        e_lfanew = self.u32(0x3C)
        if d[e_lfanew:e_lfanew + 4] != b'PE\0\0':
            raise ValueError('PE 签名不对')
        coff = e_lfanew + 4
        self.nsec = self.u16(coff + 2)
        size_opt = self.u16(coff + 16)
        opt = coff + 20
        magic = self.u16(opt)
        if magic == 0x20B:
            self.image_base = self.u64(opt + 24)
        elif magic == 0x10B:
            self.image_base = self.u32(opt + 28)
        else:
            raise ValueError('未知 PE magic 0x%X' % magic)
        self.entry = self.u32(opt + 16)
        sec = opt + size_opt
        self.sections = []
        for i in range(self.nsec):
            b = sec + i * 40
            name = d[b:b + 8].rstrip(b'\0').decode('ascii', 'replace')
            vsize = self.u32(b + 8)
            va = self.u32(b + 12)
            rawsize = self.u32(b + 16)
            rawptr = self.u32(b + 20)
            chars = self.u32(b + 36)
            self.sections.append((name, va, vsize, rawptr, rawsize, chars))

    def u16(self, o):
        return struct.unpack_from('<H', self.d, o)[0]

    def u32(self, o):
        return struct.unpack_from('<I', self.d, o)[0]

    def u64(self, o):
        return struct.unpack_from('<Q', self.d, o)[0]

    def rva2off(self, rva):
        for name, va, vsize, rawptr, rawsize, _ in self.sections:
            if va <= rva < va + max(vsize, rawsize):
                delta = rva - va
                if delta < rawsize:
                    return rawptr + delta
                return None
        return None

    def read(self, rva, n):
        o = self.rva2off(rva)
        if o is None or o + n > len(self.d):
            return None
        return self.d[o:o + n]

    def f32(self, rva):
        b = self.read(rva, 4)
        return None if b is None else struct.unpack('<f', b)[0]

    def i32(self, rva):
        b = self.read(rva, 4)
        return None if b is None else struct.unpack('<i', b)[0]

    def u8(self, rva):
        b = self.read(rva, 1)
        return None if b is None else b[0]

    def text(self):
        for name, va, vsize, rawptr, rawsize, chars in self.sections:
            if name == '.text':
                return va, max(vsize, rawsize)
        # 退路：用 entry 所在段
        for name, va, vsize, rawptr, rawsize, chars in self.sections:
            if va <= self.entry < va + max(vsize, rawsize):
                return va, max(vsize, rawsize)
        raise ValueError('找不到 .text')


RIP_RE = re.compile(r'\[rip ([+-]) (0x[0-9A-Fa-f]+)\]')


def annotate(pe, ins):
    """把 rip 相对操作数解析成实际常量值。"""
    notes = []
    for sign, hx in RIP_RE.findall(ins.op_str):
        disp = int(hx, 16) * (1 if sign == '+' else -1)
        target_rva = (ins.address + ins.size + disp)
        f = pe.f32(target_rva)
        i = pe.i32(target_rva)
        if f is None:
            notes.append('rip->0x%X = <不可读>' % target_rva)
            continue
        tag = ''
        if f != 0 and abs(f) > 1e-9 and (abs(f) < 1e6):
            tag = 'f32=%.6g' % f
        else:
            tag = 'f32=%g' % f
        notes.append('rip->0x%X  %s  i32=%d' % (target_rva, tag, i))
    return notes


def find_func_start(pe, rva, max_back=0x1000):
    """向前找 CC 填充的末尾，作为函数起点。找不到就返回 None。"""
    j = rva - 1
    steps = 0
    while j > rva - max_back and steps < max_back:
        b = pe.u8(j)
        if b is None:
            break
        if b != 0xCC:
            return j + 1
        j -= 1
        steps += 1
    return None


def dump(pe, start_rva, length, stop_at_pad=True, label=''):
    code = pe.read(start_rva, length)
    if code is None:
        print('[!] 读取失败 exe+0x%X' % start_rva)
        return
    md = Cs(CS_ARCH_X86, CS_MODE_64)
    md.detail = False
    if label:
        print('\n### %s  exe+0x%X (%d 字节)' % (label, start_rva, length))
    pad = 0
    for ins in md.disasm(code, start_rva):
        if ins.mnemonic == 'int3':
            pad += 1
            if stop_at_pad and pad >= 2:
                print('  ... (函数结束: int3 填充)')
                break
            continue
        pad = 0
        notes = annotate(pe, ins)
        line = '  exe+%06X  %-22s %-8s %s' % (
            ins.address, ins.bytes.hex(' '), ins.mnemonic, ins.op_str)
        print(line)
        for n in notes:
            print('  %-10s   ^ %s' % ('', n))


def search_field(pe, off, base_reg=None, limit=400):
    """在 .text 里搜所有引用 [reg+off] 的指令。"""
    tva, tsize = pe.text()
    code = pe.read(tva, tsize)
    md = Cs(CS_ARCH_X86, CS_MODE_64)
    needle = '0x%x' % off
    hits = []
    for ins in md.disasm(code, tva):
        o = ins.op_str
        if needle not in o.replace(' ', ''):
            continue
        if base_reg and ('[%s +' % base_reg) not in o and ('[%s -' % base_reg) not in o:
            continue
        hits.append(ins)
        if len(hits) >= limit:
            break
    print('\n=== .text 中引用 +0x%X 的指令: %d 条%s ==='
          % (off, len(hits), '' if not base_reg else '（仅 [%s+..]）' % base_reg))
    for ins in hits:
        notes = annotate(pe, ins)
        print('  exe+%06X  %-22s %-8s %s'
              % (ins.address, ins.bytes.hex(' '), ins.mnemonic, ins.op_str))
        for n in notes:
            print('  %-10s   ^ %s' % ('', n))
    return hits


def main():
    ap = argparse.ArgumentParser(description='NG4 静态反汇编（只读 exe）')
    ap.add_argument('--exe', default=None)
    ap.add_argument('--func', help='函数内某地址 RVA，自动找函数起点并全 dump')
    ap.add_argument('--dump', nargs=2, metavar=('RVA', 'LEN'), help='指定区间 dump')
    ap.add_argument('--field', help='搜索引用该偏移的指令，如 0x1180')
    ap.add_argument('--base', help='配合 --field，只搜某个基址寄存器，如 rsi')
    ap.add_argument('--len', default='0x600', help='--func 最大长度，默认 0x600')
    args = ap.parse_args()

    args.exe = args.exe or pe_path()
    pe = PE(args.exe)
    print('[+] %s' % args.exe)
    print('[+] ImageBase 0x%X  .text RVA 0x%X (%d 字节)'
          % (pe.image_base, pe.text()[0], pe.text()[1]))

    if args.field:
        search_field(pe, int(args.field, 16), args.base)
    elif args.dump:
        dump(pe, int(args.dump[0], 16), int(args.dump[1], 16), label='--dump')
    elif args.func:
        rva = int(args.func, 16)
        start = find_func_start(pe, rva)
        if start is None:
            print('[!] 找不到函数起点，退化为从 0x%X 前 0x100 开始线性反汇编' % rva)
            start = rva - 0x100
        else:
            print('[+] 函数起点 exe+0x%X（距给定地址 %d 字节）' % (start, rva - start))
        dump(pe, start, int(args.len, 16), label='--func')
    else:
        ap.print_help()


if __name__ == '__main__':
    main()
