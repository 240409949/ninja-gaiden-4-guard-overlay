#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""funcs.py — 用 .pdata (RUNTIME_FUNCTION) 解析精确函数边界。

比"向前找 CC 填充"可靠得多：能给出每个函数的 Begin/End RVA。

用法:
  python funcs.py --at 0x5D1D0F        # 该地址属于哪个函数
  python funcs.py --near 0x8190        # 只列包含某偏移访问点的函数（配合 xref 用）
  python funcs.py --list 0x559000 0x559700
"""
import io
import os
import sys
import struct
import argparse
import bisect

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
            self.sections.append((name, self.u32(b + 12), self.u32(b + 8),
                                  self.u32(b + 20), self.u32(b + 16)))

    def u16(self, o):
        return struct.unpack_from('<H', self.d, o)[0]

    def u32(self, o):
        return struct.unpack_from('<I', self.d, o)[0]

    def u64(self, o):
        return struct.unpack_from('<Q', self.d, o)[0]

    def rva2off(self, rva):
        for name, va, vsize, rawptr, rawsize in self.sections:
            if va <= rva < va + max(vsize, rawsize):
                delta = rva - va
                return rawptr + delta if delta < rawsize else None
        return None

    def sec(self, name):
        for s in self.sections:
            if s[0] == name:
                return s
        return None


def load_funcs(pe):
    s = pe.sec('.pdata')
    if not s:
        raise SystemExit('没有 .pdata')
    name, va, vsize, rawptr, rawsize = s
    out = []
    for i in range(0, rawsize, 12):
        b, e, u = struct.unpack_from('<III', pe.d, rawptr + i)
        if b == 0 and e == 0:
            continue
        out.append((b, e, u))
    out.sort()
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--exe', default=None, help='游戏可执行文件路径')
    ap.add_argument('--at', help='查询该 RVA 所属函数')
    ap.add_argument('--list', nargs=2, metavar=('LO', 'HI'))
    args = ap.parse_args()

    pe = PE(args.exe or pe_path())
    funcs = load_funcs(pe)
    starts = [f[0] for f in funcs]
    print('[+] .pdata 函数条目 %d 个' % len(funcs))

    if args.at:
        rva = int(args.at, 16)
        i = bisect.bisect_right(starts, rva) - 1
        if i < 0:
            print('未找到')
            return
        b, e, u = funcs[i]
        print('  RVA 0x%X 属于函数 0x%X ~ 0x%X （大小 0x%X，距函数头 0x%X）'
              % (rva, b, e, e - b, rva - b))
        return

    if args.list:
        lo, hi = int(args.list[0], 16), int(args.list[1], 16)
        for b, e, u in funcs:
            if lo <= b < hi:
                print('  0x%X ~ 0x%X  (0x%X)' % (b, e, e - b))
        return

    ap.print_help()


if __name__ == '__main__':
    main()
