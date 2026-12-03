#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""strmap.py — 从 .org（明文 exe）抽取字符串并映射到 RVA，建立可 grep 的索引。

用法:
  python strmap.py --build                    # 生成 strmap.txt（RVA<TAB>字符串）
  python strmap.py --grep guard               # 在索引里搜（不区分大小写）
  python strmap.py --grep guard --rva          # 同时打印 RVA
  python strmap.py --at 0x21EA380             # 打印某 RVA 附近的字符串
"""
import io
import os
import re
import sys
import struct
import argparse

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

ORG = None
HERE = os.path.dirname(os.path.abspath(__file__))
IDX = os.path.join(HERE, 'strmap.txt')

if hasattr(sys.stdout, 'reconfigure'):
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')


class PE:
    def __init__(self, path):
        with open(path, 'rb') as f:
            self.d = f.read()
        d = self.d
        e = self.u32(0x3C)
        coff = e + 4
        nsec = self.u16(coff + 2)
        size_opt = self.u16(coff + 16)
        opt = coff + 20
        magic = self.u16(opt)
        self.image_base = self.u64(opt + 24) if magic == 0x20B else self.u32(opt + 28)
        sec = opt + size_opt
        self.sections = []
        for i in range(nsec):
            b = sec + i * 40
            name = d[b:b + 8].rstrip(b'\0').decode('ascii', 'replace')
            vsize = self.u32(b + 8)
            va = self.u32(b + 12)
            rawsize = self.u32(b + 16)
            rawptr = self.u32(b + 20)
            self.sections.append((name, va, vsize, rawptr, rawsize))

    def u16(self, o):
        return struct.unpack_from('<H', self.d, o)[0]

    def u32(self, o):
        return struct.unpack_from('<I', self.d, o)[0]

    def u64(self, o):
        return struct.unpack_from('<Q', self.d, o)[0]

    def off2rva(self, off):
        for name, va, vsize, rawptr, rawsize in self.sections:
            if rawptr <= off < rawptr + rawsize:
                return va + (off - rawptr)
        return None

    def rva2off(self, rva):
        for name, va, vsize, rawptr, rawsize in self.sections:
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


STR_RE = re.compile(rb'[\x20-\x7e]{4,}')


def build(pe):
    rows = []
    d = pe.d
    for m in STR_RE.finditer(d):
        off = m.start()
        rva = pe.off2rva(off)
        if rva is None:
            continue
        rows.append('%X\t%s' % (rva, m.group().decode('ascii', 'replace')))
    with open(IDX, 'w', encoding='utf-8') as f:
        f.write('\n'.join(rows))
    print('[+] 索引完成: %d 条 -> %s' % (len(rows), IDX))


def load():
    if not os.path.exists(IDX):
        pe = PE(ORG)
        build(pe)
    with open(IDX, 'r', encoding='utf-8') as f:
        return [ln.split('\t', 1) for ln in f.read().splitlines() if '\t' in ln]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--build', action='store_true')
    ap.add_argument('--grep', help='子串（不区分大小写）')
    ap.add_argument('--rva', action='store_true', help='打印 RVA')
    ap.add_argument('--at', help='打印该 RVA 附近 ±0x400 的字符串')
    ap.add_argument('--exe', default=None)
    ap.add_argument('--limit', type=int, default=200)
    args = ap.parse_args()

    if args.build:
        build(PE(args.exe or pe_path()))
        return

    rows = load()

    if args.at:
        center = int(args.at, 16)
        print('=== RVA 0x%X ±0x400 ===' % center)
        for r, s in rows:
            rv = int(r, 16)
            if abs(rv - center) <= 0x400:
                print('  0x%-9X %+7d  %s' % (rv, rv - center, s))
        return

    if args.grep:
        pat = args.grep.lower()
        hits = [(r, s) for r, s in rows if pat in s.lower()]
        print('=== 命中 "%s": %d 条 ===' % (args.grep, len(hits)))
        for r, s in hits[:args.limit]:
            if args.rva:
                print('  0x%-9X %s' % (int(r, 16), s))
            else:
                print('  0x%-9X %s' % (int(r, 16), s))
        if len(hits) > args.limit:
            print('  ... 还有 %d 条（用 --limit 调大）' % (len(hits) - args.limit))
        return

    ap.print_help()


if __name__ == '__main__':
    main()
