/* ============================================================================
 * guard_hud.c — Ninja Gaiden 4 guard counter HUD
 *
 * Reads the player object (read-only) and renders "how many blocks left"
 * in a layered, always-on-top window.
 *
 *   player+0x8190  int32   guard value   0 = full (9 blocks), 900 = empty
 *   player+0x8194  float   frames until the value next changes (180 after a block)
 *   player+0x6C98  float   guard cooldown timer (10 after a block, >=5 after a break)
 *   player+0x6C6C  float   hit-recovery timer (~600 on damage, idle cycle 120)
 *   player+0x5F34/5F38/5F3C  unreliable (0, 1.0 or garbage) - not used
 *
 *   blocks left = (900 - gv) / 100
 *   guard break = gv drops while 0x8194 is reset back to ~180
 *   (block function exe+0x55935E..0x559663: gv += cost, then if gv crossed the
 *    threshold gv = max(gv - 200, 0) and wait = 180)
 *
 * build : build.bat (MSVC x64)
 * usage : NG4GuardHUD.exe [--demo] [--log] [--max <blocks>] [--target <exe>]
 * keys  : F4 marker / F5 click-through / F6 topmost / F7 relocate / F8 quit
 * ==========================================================================*/

#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#define _USE_MATH_DEFINES

#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <process.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include <objidl.h>
#include <gdiplus.h>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "shell32.lib")

using namespace Gdiplus;

/* ------------------------------------------------------------------ 常量 */

#define APP_VER      L"3.0"
#define WND_CLASS    L"NG4GuardHudWnd"
#define HOTKEY_CT    1
#define HOTKEY_REGRAB 2
#define HOTKEY_QUIT  3
#define HOTKEY_FREEZE 4
#define HOTKEY_RESET  5
#define HOTKEY_TOP    6
#define HOTKEY_MARK   7
#define TIMER_TICK   1
#define TIMER_SLOW   2

static const wchar_t *PROC_NAME = L"NINJAGAIDEN4-Steam.exe";
static wchar_t g_target[80] = L"NINJAGAIDEN4-Steam.exe";

/* 一次读 0x5F00 ~ 0x8290（9KB），一个系统调用拿全部字段 */
static const uint32_t BASE_OFF = 0x5F00;
static const uint32_t SPAN     = 0x2400;

/* 崩防窗口上限（秒）：视频逐帧 + 游戏内计时器实测硬直约 1.6s（0:54:74 → 0:53:11 = 1.63s） */
#define GD_WINDOW_MAX 1.6f

static const uint32_t O_PROG = 0x5F34 - BASE_OFF;   /* 0x034 */
static const uint32_t O_GDW  = 0x5F38 - BASE_OFF;   /* 0x038 */
static const uint32_t O_GDR  = 0x5F3C - BASE_OFF;   /* 0x03C */
static const uint32_t O_T98  = 0x6C98 - BASE_OFF;   /* 0xD98 */
static const uint32_t O_ACT  = 0x8074 - BASE_OFF;   /* 0x174 动作状态 */
static const uint32_t O_RECOV = 0x6C6C - BASE_OFF;  /* 0xD6C 恢复/硬直倒计时（帧） */
static const uint32_t O_CD98  = 0x6C98 - BASE_OFF;  /* 0xD98 格挡判定冷却（float） */
static const uint32_t O_GV   = 0x8190 - BASE_OFF;   /* 0x290 */
static const uint32_t O_WAIT = 0x8194 - BASE_OFF;   /* 0x294 */

static const int   DEF_MAX  = 900;   /* 默认 9 次，实际由 st_learn_max 自适应 */
static const int   GV_HARD_MAX = 4000;  /* 40 次，远超任何技能/模式的上限 */
static const int   DEF_UNIT = 100;

/* 颜色（ARGB） */
static const Color C_BG    (232, 11, 13, 16);
static const Color C_BORDER(110, 44, 56, 70);
static const Color C_FG    (255, 232, 237, 242);
static const Color C_DIM   (255, 102, 112, 125);
static const Color C_OK    (255, 57, 211, 83);
static const Color C_WARN  (255, 240, 160, 32);
static const Color C_DANGER(255, 229, 72, 77);
static const Color C_ACCENT(255, 76, 154, 255);
static const Color C_TRACK (255, 26, 32, 40);
static const Color C_DISABLED(255, 52, 58, 68);   /* 超出上限的格：灰掉 */
static const Color C_SHADOW(70, 0, 0, 0);

/* 布局 */
static const int PAD = 12;
static int g_W = 252;
static int g_H = 150;

/* ------------------------------------------------------------------ 全局 */

static HWND      g_hwnd = NULL;
static HINSTANCE g_inst = NULL;
static ULONG_PTR g_gdiToken = 0;

/* 窗口 */
static int  g_x = 60, g_y = 120;
static int  g_dragging = 0;
static int  g_grabDX = 0, g_grabDY = 0;
static int  g_click_through = 0;
static int  g_demo = 0;
static int  g_want_log = 0;
static int  g_hkOk[8];          /* RegisterHotKey 结果，写进日志排查热键被抢 */

/* 绘制 */
static HDC     g_memDC = NULL;
static HBITMAP g_hDib  = NULL;
static void   *g_bits  = NULL;
static Bitmap *g_bmp   = NULL;
static Graphics *g_g   = NULL;

static Font *f_title = NULL, *f_big = NULL, *f_unit = NULL;
static Font *f_small = NULL, *f_ev = NULL, *f_ver = NULL;
static FontFamily *ff_ui = NULL, *ff_mono = NULL;

/* 进程 / 读取 */
static HANDLE   g_hProc = NULL;
static DWORD    g_pid = 0;
static uint64_t g_base = 0;
static int      g_forceMax = 0;    /* --max N：手工指定格挡上限（格），0 = 用默认 9 */
static uint64_t g_imageBase = 0;   /* 目标 exe 的模块基址，用于校验对象方法表 */
static uint64_t g_readAddr = 0;
static unsigned char g_blk[SPAN];

/* 扫描线程 */
static DWORD           g_baseLostSince = 0;

/* 状态机 */
typedef struct {
    int   max, unit;
    int   gv, have;
    float wait, recov, cd, prog, gdw, gdr, t98;
    int   c60, c64;          /* +0x6C60/0x6C64：挨打时被改写的计数（闪避/格挡不动） */
    int   dmgPend;
    DWORD dmgPendAt;
    float interval;          /* 上次观察到的 WAIT 峰值 */
    wchar_t ev[40];
    DWORD evUntil;
    DWORD lastChange;
    DWORD gdUntil;           /* 崩防展示截止 */
    DWORD gdStart;           /* 崩防起点 */
    float gdTotal;           /* 崩防总时长（秒），画恢复条用 */
    int   gdFromGame;        /* 1 = 截止时间来自 +0x8194 倒计时 */
    int   brkPend;           /* 挂起的崩防候选（等下一帧看 recov 动不动） */
    float brkPendRecov;
    DWORD brkPendAt;
} State;

static State g_st;

/* 日志 */
static FILE *g_log = NULL;

/* 调试写入（--debug） */
static int      g_debug    = 0;
static int      g_freeze   = 0;
static int      g_freezeGv = 0;
static int      g_topmost  = 1;
static uint64_t g_lastTopmost = 0;
static uint64_t g_forceAddr = 0;   /* --addr：跳过扫描，直接用这个地址 */

/* 提示行 */
static wchar_t g_hint[96] = L"";

/* --------------------------------------------------------------- 工具函数 */

static void cfg_path(wchar_t *buf, int n) {
    wchar_t dir[MAX_PATH];
    GetModuleFileNameW(NULL, dir, MAX_PATH);
    wchar_t *p = wcsrchr(dir, L'\\');
    if (p) *p = 0;
    _snwprintf(buf, n, L"%s\\hud_config.json", dir);
    buf[n - 1] = 0;
}

static void exe_dir(wchar_t *buf, int n) {
    GetModuleFileNameW(NULL, buf, n);
    wchar_t *p = wcsrchr(buf, L'\\');
    if (p) *p = 0;
    buf[n - 1] = 0;
}

static void save_cfg(void) {
    wchar_t path[MAX_PATH];
    cfg_path(path, MAX_PATH);
    FILE *f = _wfopen(path, L"w");
    if (!f) return;
    fprintf(f,
            "{\n"
            "  \"max_value\": %d,\n"
            "  \"unit\": %d,\n"
            "  \"poll_ms\": 16,\n"
            "  \"x\": %d,\n"
            "  \"y\": %d,\n"
            "  \"opacity\": 0.91,\n"
            "  \"click_through\": %s,\n"
            "  \"log\": %s\n"
            "}\n",
            g_st.max, g_st.unit, g_x, g_y,
            g_click_through ? "true" : "false",
            g_want_log ? "true" : "false");
    fclose(f);
}

/* 极简解析：只取 "x" 和 "y" */
static void load_cfg(void) {
    wchar_t path[MAX_PATH];
    cfg_path(path, MAX_PATH);
    FILE *f = _wfopen(path, L"r");
    if (!f) return;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    const char *kx = strstr(buf, "\"x\"");
    const char *ky = strstr(buf, "\"y\"");
    if (kx) { kx = strchr(kx, ':'); if (kx) g_x = atoi(kx + 1); }
    if (ky) { ky = strchr(ky, ':'); if (ky) g_y = atoi(ky + 1); }
    if (g_x < -3000 || g_x > 20000) g_x = 60;
    if (g_y < -3000 || g_y > 20000) g_y = 120;
}

static int rpm(HANDLE h, uint64_t addr, void *out, SIZE_T n) {
    SIZE_T got = 0;
    if (!ReadProcessMemory(h, (LPCVOID)(uintptr_t)addr, out, n, &got)) return 0;
    return got == n;
}

/* 只在 --debug 下用；默认构建不申请写权限 */
static int wpm(HANDLE h, uint64_t addr, const void *in, SIZE_T n) {
    SIZE_T put = 0;
    return WriteProcessMemory(h, (LPVOID)(uintptr_t)addr, in, n, &put) && put == n;
}

static float fin(float v, float d) {
    if (!(v == v)) return d;                 /* NaN */
    if (v > 1e30f || v < -1e30f) return d;   /* inf */
    return v;
}

/* ----------------------------------------------------------- 进程与基址 */

static HANDLE find_proc(DWORD *out_pid) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return NULL;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    HANDLE h = NULL;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, g_target) == 0) {
                *out_pid = pe.th32ProcessID;
                DWORD rights = PROCESS_QUERY_INFORMATION | PROCESS_VM_READ |
                               PROCESS_VM_WRITE | PROCESS_VM_OPERATION;
                h = OpenProcess(rights, FALSE, *out_pid);
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return h;
}

static int prot_readable(DWORD prot) {
    if (prot & PAGE_GUARD) return 0;
    switch (prot & 0xFF) {
    case PAGE_READONLY:
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------- 钩子定位玩家
 *
 * 为什么不用内存扫描：
 *   b90==b94 这个锚点在 11 GB 里命中 97 万，加"偏移 0 指向映像"过滤后仍有
 *   1500~3500 个空壳对象能通过全部字段检查，取第一个必错。只有钩子能确定。
 *
 * 钩子点 exe+0x555B1E：vmovss xmm0,[rcx+0xBB34]，按住防御时 60 次/秒，
 * rcx 就是玩家对象。原始 13 字节 = 该指令(8) + vxorps(5)，正好放
 * jmp rel32 + 8 个 NOP。
 *
 * 挂/还原都走：NtSuspendProcess → VirtualProtectEx → WriteProcessMemory
 *             → 恢复保护 → FlushInstructionCache → NtResumeProcess
 * 最多等 5 秒就还原，不长期占用代码段。
 */

#define HOOK_RVA      0x559463
/* 只覆盖 add 那 6 字节。不能连后面的 cmp 一起盖：
   exe+0x559404 有一条 jcc 直接跳到 0x559469（cmp 的起点，精防走这条路），
   把 cmp 盖成 NOP 会让 cmovge 读到错误的标志位，精防就被判成崩防。 */
#define HOOK_LEN      6
#define HOOK_RETRY_MS 2000
#define HOOK_MAXC     16

static const BYTE HOOK_ORIG[HOOK_LEN] = {
    0x01,0x9E,0x90,0x81,0x00,0x00            /* add [rsi+0x8190], ebx */
};

static void *g_cave        = NULL;
static uint64_t g_lastAtk  = 0;   /* 上次记录的 [r14+0x16c] qword */
static int      g_hookCost = 0;   /* 最近一次玩家格挡的消耗（rbx） */
static int      g_hookA194 = 0;   /* 最近一次玩家格挡的 attack[0x194] */
static int      g_lastA194 = 0, g_lastCost = 0;
static DWORD g_hookRetryAt  = 0;
static int   g_hookArmed    = 0;

/* 同一条指令可能被多个对象调用，瞬时读到的可能是过路对象。
   在窗口期内统计每个 rcx 出现次数，取最频繁的那个。 */
static uint64_t g_candA[HOOK_MAXC];
static int      g_candN[HOOK_MAXC];
static int      g_candCnt = 0;

/* 切场景 / 回主菜单后旧玩家对象还在内存里但字段全部冻结，
   HUD 会一直显示最后一帧的值（看起来像"固定 9 次"）。
   用「字段签名长时间不变」判定对象已失效，再等钩子报来新对象时自动切过去。 */
static int      g_baseStale  = 0;
static uint32_t g_sigLast    = 0;
static DWORD    g_sigAt      = 0;
/* 暂停菜单里所有字段都会冻结（和"残留旧对象"同一个现象）。暂停时崩防窗口的
   倒计时不能走墙钟，否则暂停 0.85 秒窗口就自己过期了。 */
static int      g_paused     = 0;
static DWORD    g_prevTick   = 0;
static uint64_t g_switchCand = 0;
static int      g_switchN    = 0;

/* ---- 崩防硬直实验：崩防 / 普通格挡后按延迟拍玩家对象整块快照 ----
   用来离线对比，找只在崩防窗口内变化的字段（硬直计时器/输入锁定） */
static DWORD g_brkDumpAt = 0; static int g_brkDumpN = 0;
static DWORD g_blkDumpAt = 0; static int g_blkDumpN = 0;

static void dump_snap(const char *tag, DWORD t0, int ms) {
    if (!g_hProc || !g_base) return;
    static BYTE buf[0x40000];
    if (!rpm(g_hProc, g_base, buf, sizeof(buf))) return;
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    exe_dir(dir, MAX_PATH);
    _snwprintf(path, MAX_PATH, L"%s\\logs\\snap_%S_%lu_%d.bin",
               dir, tag, (unsigned long)t0, ms);
    path[MAX_PATH - 1] = 0;
    FILE *f = _wfopen(path, L"wb");
    if (f) { fwrite(buf, 1, sizeof(buf), f); fclose(f); }
}

static int  addr_looks_valid(uint64_t a);
static void open_log_if_needed(void);

typedef LONG (NTAPI *PFN_NtProc)(HANDLE);

static PFN_NtProc nt_proc_fn(const char *name) {
    HMODULE m = GetModuleHandleW(L"ntdll.dll");
    return m ? (PFN_NtProc)GetProcAddress(m, name) : NULL;
}

static void hook_install(void) {
    g_hookArmed = 0;
    if (!g_hProc || !g_imageBase) return;
    uint64_t hook = g_imageBase + HOOK_RVA;

    BYTE cur[HOOK_LEN];
    if (!rpm(g_hProc, hook, cur, HOOK_LEN) ||
        (memcmp(cur, HOOK_ORIG, HOOK_LEN) != 0 && cur[0] != 0xE9)) {
        /* e9 开头 = 上一个 HUD 被强杀时留下的钩子，直接覆盖即可；
           其余情况才是真正的版本不匹配。 */
        wcscpy(g_hint, L"游戏版本不匹配，无法定位");
        g_hookRetryAt = GetTickCount() + 60000;
        return;
    }

    /* cave 必须在 ±2GB 内，jmp rel32 才够得着 */
    static const int64_t deltas[] = { 0x4000000, 0x8000000, 0x10000000,
                                      0x20000000, -0x4000000, -0x8000000 };
    void *cave = NULL;
    for (int i = 0; i < (int)(sizeof(deltas) / sizeof(deltas[0])) && !cave; ++i) {
        cave = VirtualAllocEx(g_hProc, (void *)(uintptr_t)(g_imageBase + deltas[i]),
                              0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    }
    if (!cave) {
        wcscpy(g_hint, L"分配 trampoline 失败");
        g_hookRetryAt = GetTickCount() + 5000;
        return;
    }

    /* cave 布局：+0x00 rsi(玩家对象)  +0x08 [r14+0x16c] qword(受击数据两字段)
                  +0x10 r14(受击数据对象指针) +0x18 rbx(本次格挡消耗)
                  +0x20 [r14+0x194] dword(强攻击标志，负=强攻)
                  +0x28 r15d(格挡上限，400+100×守护之极意等级)  +0x40 起是 trampoline 代码 */
    uint64_t slot = (uint64_t)(uintptr_t)cave;
    uint64_t code = slot + 0x40;
    BYTE tramp[80];
    int n = 0;
    tramp[n++] = 0x48; tramp[n++] = 0x89; tramp[n++] = 0x35;   /* mov [rip+d], rsi */
    int32_t d = (int32_t)(slot - (code + n + 4));
    memcpy(tramp + n, &d, 4); n += 4;
    tramp[n++] = 0x50;                                          /* push rax */
    {   static const BYTE m[] = {0x49,0x8B,0x86,0x6C,0x01,0x00,0x00}; /* mov rax,[r14+0x16c] */
        memcpy(tramp + n, m, 7); n += 7; }
    tramp[n++] = 0x48; tramp[n++] = 0x89; tramp[n++] = 0x05;   /* mov [rip+d], rax -> slot+8 */
    d = (int32_t)((slot + 8) - (code + n + 4));
    memcpy(tramp + n, &d, 4); n += 4;
    {   static const BYTE m[] = {0x41,0x8B,0x86,0x94,0x01,0x00,0x00}; /* mov eax,[r14+0x194] */
        memcpy(tramp + n, m, 7); n += 7; }
    tramp[n++] = 0x48; tramp[n++] = 0x89; tramp[n++] = 0x05;   /* mov [rip+d], rax -> slot+0x20 */
    d = (int32_t)((slot + 0x20) - (code + n + 4));
    memcpy(tramp + n, &d, 4); n += 4;
    tramp[n++] = 0x58;                                          /* pop rax */
    tramp[n++] = 0x4C; tramp[n++] = 0x89; tramp[n++] = 0x35;   /* mov [rip+d], r14 -> slot+0x10 */
    d = (int32_t)((slot + 0x10) - (code + n + 4));
    memcpy(tramp + n, &d, 4); n += 4;
    tramp[n++] = 0x48; tramp[n++] = 0x89; tramp[n++] = 0x1D;   /* mov [rip+d], rbx -> slot+0x18 */
    d = (int32_t)((slot + 0x18) - (code + n + 4));
    memcpy(tramp + n, &d, 4); n += 4;
    tramp[n++] = 0x4C; tramp[n++] = 0x89; tramp[n++] = 0x3D;   /* mov [rip+d], r15 -> slot+0x28 */
    d = (int32_t)((slot + 0x28) - (code + n + 4));
    memcpy(tramp + n, &d, 4); n += 4;
    memcpy(tramp + n, HOOK_ORIG, HOOK_LEN); n += HOOK_LEN;
    tramp[n++] = 0xE9;                                          /* jmp hook+13 */
    int32_t back = (int32_t)((hook + HOOK_LEN) - (code + n + 4));
    memcpy(tramp + n, &back, 4); n += 4;

    SIZE_T put = 0;
    if (!WriteProcessMemory(g_hProc, (void *)(uintptr_t)code, tramp, n, &put) ||
        put != (SIZE_T)n) {
        VirtualFreeEx(g_hProc, cave, 0, MEM_RELEASE);
        wcscpy(g_hint, L"写 trampoline 失败");
        g_hookRetryAt = GetTickCount() + 5000;
        return;
    }

    BYTE patch[HOOK_LEN];
    memset(patch, 0x90, HOOK_LEN);
    patch[0] = 0xE9;
    int32_t rel = (int32_t)(code - (hook + 5));
    memcpy(patch + 1, &rel, 4);

    /* 取原始页保护：VirtualProtectEx 会把旧值写回第二个参数 */
    DWORD origp = 0, oldp = 0;
    VirtualProtectEx(g_hProc, (void *)(uintptr_t)hook, HOOK_LEN, PAGE_EXECUTE_READ, &origp);
    VirtualProtectEx(g_hProc, (void *)(uintptr_t)hook, HOOK_LEN, origp, &oldp);

    PFN_NtProc susp = nt_proc_fn("NtSuspendProcess");
    PFN_NtProc resu = nt_proc_fn("NtResumeProcess");

    if (susp) susp(g_hProc);
    VirtualProtectEx(g_hProc, (void *)(uintptr_t)hook, HOOK_LEN, PAGE_EXECUTE_READWRITE, &oldp);
    BOOL ok = WriteProcessMemory(g_hProc, (void *)(uintptr_t)hook, patch, HOOK_LEN, &put);
    VirtualProtectEx(g_hProc, (void *)(uintptr_t)hook, HOOK_LEN, origp, &oldp);
    FlushInstructionCache(g_hProc, (void *)(uintptr_t)hook, HOOK_LEN);
    if (resu) resu(g_hProc);

    if (!ok) {
        VirtualFreeEx(g_hProc, cave, 0, MEM_RELEASE);
        wcscpy(g_hint, L"打补丁失败");
        g_hookRetryAt = GetTickCount() + 5000;
        return;
    }
    g_cave = cave;
    g_hookArmed = 1;
    g_candCnt = 0;              /* 重新统计 */
    wcscpy(g_hint, L"格挡几次以定位…");
}

static void hook_remove(void) {
    if (!g_hookArmed) return;
    g_hookArmed = 0;
    if (!g_hProc || !g_imageBase) return;
    uint64_t hook = g_imageBase + HOOK_RVA;

    DWORD origp = 0, oldp = 0;
    VirtualProtectEx(g_hProc, (void *)(uintptr_t)hook, HOOK_LEN, PAGE_EXECUTE_READ, &origp);
    VirtualProtectEx(g_hProc, (void *)(uintptr_t)hook, HOOK_LEN, origp, &oldp);

    PFN_NtProc susp = nt_proc_fn("NtSuspendProcess");
    PFN_NtProc resu = nt_proc_fn("NtResumeProcess");

    if (susp) susp(g_hProc);
    VirtualProtectEx(g_hProc, (void *)(uintptr_t)hook, HOOK_LEN, PAGE_EXECUTE_READWRITE, &oldp);
    SIZE_T put = 0;
    WriteProcessMemory(g_hProc, (void *)(uintptr_t)hook, HOOK_ORIG, HOOK_LEN, &put);
    VirtualProtectEx(g_hProc, (void *)(uintptr_t)hook, HOOK_LEN, origp, &oldp);
    FlushInstructionCache(g_hProc, (void *)(uintptr_t)hook, HOOK_LEN);
    if (resu) resu(g_hProc);

    if (g_cave) { VirtualFreeEx(g_hProc, g_cave, 0, MEM_RELEASE); g_cave = NULL; }
}

/* 每帧调用。钩子常驻：每帧都能拿到当前 rcx，
   换场景 / 换关卡后新对象会自动顶上来，不需要 F8。
   cave 用的是 VirtualAllocEx 分配的内存，实测本进程退出后仍保留，
   所以即使 HUD 被强杀，游戏里那条跳转依然指向有效代码，不会崩。 */
static void hook_poll(void) {
    if (!g_hProc) return;
    DWORD now = GetTickCount();
    if (!g_hookArmed) {
        if ((int32_t)(now - g_hookRetryAt) < 0) return;
        hook_install();
        return;
    }
    uint64_t v = 0;
    if (!g_cave || !rpm(g_hProc, (uint64_t)(uintptr_t)g_cave, &v, 8) || !v) return;

    /* 已锁定就不再切换：敌人格挡时这条指令同样会执行，
       跟着切过去会读到敌人的格挡值，敌人一死对象释放就断线。
       唯一例外：当前对象已经冻结（切场景后的残留对象），且钩子报来的
       新对象签名合法、有格挡值（刚格挡过）——才切换。 */
    if (g_base) {
        if (!g_baseStale || v == g_base) { g_switchCand = 0; g_switchN = 0; return; }
        if (!addr_looks_valid(v)) return;
        if (*(int32_t *)(g_blk + (0x8190 - BASE_OFF)) <= 0) return;
        if (g_switchCand != v) { g_switchCand = v; g_switchN = 0; }
        if (++g_switchN < 2) return;
        g_switchCand = 0;
        g_switchN = 0;
        g_base = v;
        g_readAddr = v + BASE_OFF;
        g_baseStale = 0;
        g_sigAt = now;
        g_st.have = 0;
        if (!g_forceMax) g_st.max = DEF_MAX;   /* 换场景/换模式后上限重新识别 */
        if (g_log) {
            fprintf(g_log, "#BASE 0x%llX image 0x%llX\n",
                    (unsigned long long)g_base,
                    (unsigned long long)g_imageBase);
            fflush(g_log);
        }
        return;
    }

    /* 统计每个地址出现次数：玩家格挡远比单个敌人频繁，
       攒够 3 次再确认，避免开局锁到敌人身上 */
    int i;
    for (i = 0; i < g_candCnt; ++i) if (g_candA[i] == v) break;
    if (i == g_candCnt) {
        if (g_candCnt >= HOOK_MAXC) return;
        /* 第一次见到这个对象：写一行画像，方便事后判断谁是玩家 */
        if (g_log) {
            uint64_t vt = 0;
            rpm(g_hProc, v, &vt, 8);
            int ok = addr_looks_valid(v);
            int nz = 0;
            for (int k = 0; k < (int)SPAN; ++k) if (g_blk[k]) nz++;
            fprintf(g_log, "#CAND 0x%llX vt=0x%llX ok=%d gv=%d act=%d prog=%.3f gdw=%.2f nz=%d\n",
                    (unsigned long long)v, (unsigned long long)vt, ok,
                    *(int32_t *)(g_blk + (0x8190 - BASE_OFF)),
                    *(int32_t *)(g_blk + (0x8074 - BASE_OFF)),
                    *(float *)(g_blk + (0x5F34 - BASE_OFF)),
                    *(float *)(g_blk + (0x5F38 - BASE_OFF)), nz);
            fflush(g_log);
        }
        g_candA[g_candCnt] = v;
        g_candN[g_candCnt] = 0;
        g_candCnt++;
    }
    if (g_candN[i] < 1000000) g_candN[i]++;

    int best = -1, bestN = 0;
    for (i = 0; i < g_candCnt; ++i) {
        if (g_candN[i] <= bestN) continue;
        if (!addr_looks_valid(g_candA[i])) continue;
        if (*(int32_t *)(g_blk + (0x8190 - BASE_OFF)) <= 0) continue;
        bestN = g_candN[i];
        best = i;
    }
    if (best < 0 || bestN < 3) return;
    v = g_candA[best];
    g_candCnt = 0;              /* 锁定后清空，下次重定位重新统计 */

    g_base = v;
    g_readAddr = v + BASE_OFF;
    g_baseLostSince = 0;
    g_baseStale = 0;
    g_sigAt = now;
    wcscpy(g_hint, L"");
    open_log_if_needed();
    /* 重新定位后把新基址再写一行，外部采样脚本才能跟上（切场景/重开后基址会变） */
    if (g_log) {
        fprintf(g_log, "#BASE 0x%llX image 0x%llX\n",
                (unsigned long long)g_base,
                (unsigned long long)g_imageBase);
        fflush(g_log);
    }
}

/* ------------------------------------------------------------- 状态机 */

/* 最近 8 条状态事件（tick + 英文标签），F4 打标时一起写进日志：
   按键晚了一两秒也能看出当时最近发生的是崩防还是受伤 */
static DWORD       g_evT[8];
static const char *g_evTag[8];
static int         g_evHead = 0, g_evCnt = 0;

static void st_fire(const wchar_t *s, DWORD now, DWORD dur) {
    wcsncpy(g_st.ev, s, 39);
    g_st.ev[39] = 0;
    g_st.evUntil = now + dur;
    const char *tag = NULL;
    if      (s[0] == L'崩') tag = "BRK";   /* 崩防 */
    else if (s[0] == L'受') tag = "HIT";   /* 受伤 */
    else if (s[0] == L'格') tag = "BLK";   /* 格挡 */
    else if (s[0] == L'恢') tag = "REC";   /* 恢复 */
    if (tag) {
        g_evT[g_evHead]   = now;
        g_evTag[g_evHead] = tag;
        g_evHead = (g_evHead + 1) % 8;
        if (g_evCnt < 8) g_evCnt++;
    }
}

static int st_remaining(void) {
    if (!g_st.have) return 0;
    int r = (g_st.max - g_st.gv) / g_st.unit;
    return r < 0 ? 0 : r;
}

static int st_cells(void) { return g_st.max / g_st.unit; }

/* 下一格的填充比例 0..1，用 0x8194 倒计时换算，让条子连续增长 */
static float st_partial(void) {
    int r = st_remaining();
    int n = st_cells();
    if (r >= n) return 1.0f;
    if (g_st.wait <= 0.0f) return 1.0f;
    float iv = g_st.interval > 1.0f ? g_st.interval : 1.0f;
    float p = 1.0f - g_st.wait / iv;
    if (p < 0.0f) p = 0.0f;
    if (p > 1.0f) p = 1.0f;
    return p;
}

static int st_guard_down(void) {
    if (!g_st.have) return 0;
    /* 只看状态机自己维护的窗口。+0x5F34/5F38/5F3C 实测全程为 0 或 1 或垃圾值
       （2026-12-16 日志里 gdw 连续 3 分钟恒为 1.00），拿它们当判据会让面板
       卡在"崩防中"。 */
    return g_st.gdUntil && (int32_t)(g_st.gdUntil - GetTickCount()) > 0;
}

/* 崩防剩余秒数：等待帧/60 + 填充剩余帧/60 */
/* 游戏当前帧率估计。倒计时字段单位是"帧"，慢动作/暂停时帧率不是 60，
   固定除 60 会显示成错误的秒数。用倒计时的实际下降速度反推。 */
static float g_fps = 60.0f;

static float st_gd_seconds(void) {
    if (g_st.gdUntil) {
        int32_t left = (int32_t)(g_st.gdUntil - GetTickCount());
        if (left > 0) return left / 1000.0f;
    }
    float s = 0.0f;
    if (g_st.gdw > 0.0f) s += g_st.gdw / g_fps;
    float rate = g_st.gdr;
    if (rate > 0.0001f) {
        float left = 1.0f - g_st.prog;
        if (left < 0.0f) left = 0.0f;
        s += left / (rate * g_fps);
    }
    return s < 0.0f ? 0.0f : s;
}

static void st_update(int gv, float wait, float recov, float cd, int c60, int c64,
                      float prog, float gdw, float gdr, float t98, DWORD now) {
    int prev = g_st.gv, had = g_st.have;

    /* 上限自适应：默认按 9 次（900）显示，一旦读到更大的格挡值，
       说明这一局的上限更高（GuardLv 技能 / 死狂模式），按格向上取整。
       只会抬高，不会降低，避免数值抖动。 */
    if (!g_forceMax && gv > g_st.max) {
        int m = ((gv + g_st.unit - 1) / g_st.unit) * g_st.unit;
        if (m > GV_HARD_MAX) m = GV_HARD_MAX;
        g_st.max = m;
    }

    /* 用倒计时的下降速度估计帧率：180 帧 3 秒 → 60；慢动作时下降变慢 → 帧率变小 */
    {
        static float s_prevWait = 0.0f;
        static DWORD s_prevNow  = 0;
        if (had && s_prevNow && now > s_prevNow) {
            float dw = s_prevWait - wait;
            DWORD dt = now - s_prevNow;
            if (dw > 0.0f && dw < 600.0f && dt > 4 && dt < 400) {
                float inst = dw * 1000.0f / (float)dt;
                if (inst > 10.0f && inst < 400.0f) {
                    g_fps = g_fps * 0.9f + inst * 0.1f;
                    if (g_fps < 10.0f)  g_fps = 10.0f;
                    if (g_fps > 240.0f) g_fps = 240.0f;
                }
            }
        }
        s_prevWait = wait;
        s_prevNow  = now;
    }

    float prevWait = g_st.wait;
    float prevRecov = g_st.recov;
    float prevCd = g_st.cd;
    int prevC60 = g_st.c60, prevC64 = g_st.c64;

    g_st.wait = wait;
    g_st.recov = recov;
    g_st.cd = cd;
    g_st.c60 = c60;
    g_st.c64 = c64;
    g_st.prog = prog;
    g_st.gdw  = gdw;
    g_st.gdr  = gdr;
    g_st.t98  = t98;
    g_st.gv   = gv;

    /* 崩防判定（按格挡函数 exe+0x55935E..0x559663 重写）：
       格挡成功时游戏先 gv += 100（低耗攻击 50 / 带标记 150，见 0x559411/0x559463）；
       若加完 gv 越过阈值（[rbp+0xF0] != 0）就走打穿分支 0x559626：
         gv = max(gv - 200, 0)   -> 净变化 -100 / -50 / -150 或归零
         wait(+0x8194) = 180
         cd98(+0x6C98) = max(cd98, 5)
       所以 HUD 看到的崩防是：gv 下降，且 wait 被重置回 180。
       两种不是崩防的 gv 下降：
         - 正常回充：wait 数到 0 后 gv -= 100，wait 回到 120 空闲循环（<=150）
         - 受伤：gv 被游戏清零，wait 继续往下数（不被重置），+0x6C6C 跳到 ~600 */
    int dropped   = had && gv < prev;
    int gvUp      = had && gv > prev;
    float waitUp  = wait - prevWait;
    int waitReset = waitUp > 20.0f && wait > 150.0f;   /* 被重置回 ~180 */
    int recovJump = (recov - prevRecov) > 100.0f;      /* 受击恢复计时器起跳 */
    int recovMoved = (recov - prevRecov) > 0.01f || (prevRecov - recov) > 0.01f;

    /* 崩防的三种形态（2026-12-17 训练场实测补）：
       1) wait 被重置回 ~179/180 且 recov 开始走（训练场：recov 12 -> 11）
       2) wait 本来就是 180（连续格挡后被打穿）：recov 落在 599.x 而不是 600.0
       3) waitReset 但这一帧 recov 还没动 —— 精防长这样（recov 12.0 纹丝不动、wait 钉在 180.0），
          挂起一帧：下一帧 recov 动了才算崩防，没动就是精防，忽略 */
    int recovDown = (prevRecov - recov) > 0.01f;
    /* wait 被重置后是 179.0（崩防，立刻开始倒数）还是钉在 180.0（精防，防御保持住） */
    int waitPinned = wait >= 179.5f;
    int brk = 0;
    if (had && !gvUp) {
        if (waitReset && !waitPinned) brk = 1;
        /* wait 本来就是 180（连续格挡后被打穿）：recov 跳到 ~599 且 wait 仍在 170 以上。
           注意 recov 空闲循环是 0→120（recovJump 也会成立），必须限定 recov>=590，
           否则走路/蓄力/防御时每 2 秒闪一次崩防。 */
        else if (recovJump && recov >= 590.0f && recov < 599.5f && wait > 170.0f) brk = 1;
        /* 训练场形态：gv 降 + wait 仍 >170 + recov 往下走 */
        else if (dropped && recovDown && recov < 400.0f && wait > 170.0f && !waitPinned) brk = 1;
    }
    if (had && !gvUp && waitReset && waitPinned) {
        /* 重置回 180.0：可能是采样刚好落在崩防那一帧，也可能是精防。挂起看下一帧：
           wait 开始走了（<179.5）才是崩防，仍钉在 180.0 就是精防，忽略 */
        if (!g_st.brkPend) {
            g_st.brkPend = 1;
            g_st.brkPendAt = now;
        }
    } else if (g_st.brkPend) {
        if (!gvUp && wait < 179.5f && (now - g_st.brkPendAt) < 120) brk = 1;
        g_st.brkPend = 0;
    }

    /* 受伤（训练场形态）：被打时 cd98 从 <=0 跳到 ~9、gv 被清零、wait 不重置、
       recov 不跳 600（只走 12->0->12 的空闲循环）。精防的 wait 钉在 180.0，所以排除 wait>=179.5。
       闪避成功 / 挡手里剑 也长这样，区别在 +0x6C60/+0x6C64：挨打时这两个计数被改写
       （02:22 日志 4 次挨打全变、2 次闪避 + 1 次挡手里剑全不动；02:15 日志 3 次挨打全变、
       2 次闪避 + 1 次挡手里剑全不动）。所以要求 c64 变了（或 c60 掉了）才算受伤。 */
    int cMoved = (c64 != prevC64) || (c60 < prevC60 - 10);
    int cdJump = (cd - prevCd) > 3.0f && cd >= 7.0f && cd <= 12.0f;
    int dmg = 0;
    if (had && !gvUp && !brk && !waitReset && wait < 179.5f) {
        if (cdJump) {
            if (cMoved) dmg = 1;
            else { g_st.dmgPend = 1; g_st.dmgPendAt = now; }
        } else if (g_st.dmgPend) {
            if ((now - g_st.dmgPendAt) <= 100 && cMoved) dmg = 1;
            g_st.dmgPend = 0;
        }
    } else {
        g_st.dmgPend = 0;
    }

    /* 受伤并重置次数（gv 被清零、recov 跳到 600）：立刻结束崩防显示，
       不显示崩防字样也不画崩防进度条 */
    if (had && gv == 0 && prev > 0 && recovJump && recov >= 599.5f) {
        brk = 0;
        g_st.gdUntil = 0;
        g_st.gdFromGame = 0;
    }
    if (brk) {
        g_brkDumpAt = now; g_brkDumpN = 0;      /* 开始拍崩防快照 */
        /* 自动识别格挡上限（不用 --max）：非强攻的崩防一定是 gv+消耗 越了上限。
           上限 = 400 + 100×已学守护之极意等级数（恒为 100 的倍数），
           所以 上限 = gv_before + cost。强攻打穿（attack[0x194]<0）和精防路径
           （没加消耗，gv 直接 -200）不算。 */
        int cost = g_hookCost;
        int cand = prev + cost;
        int exp = prev + cost - 200;
        if (exp < 0) exp = 0;
        if (g_hookA194 >= 0 && cost > 0 && cost <= 200 && gv == exp &&
            cand >= 400 && cand <= GV_HARD_MAX && (cand % 100) == 0) {
            g_st.max = cand;
        }
        /* 崩防窗口：wait 被写成 180 帧（3 秒），但 3 秒是回充倒计时不是硬直。
           36 次崩防样本里最早再次成功格挡出现在 859ms 之后，所以封顶 0.85 秒。
           慢动作/暂停时帧率不是 60，所以按 wait/g_fps 换算。 */
        float secs = wait / g_fps;
        if (secs < 0.2f) secs = 0.2f;
        if (secs > GD_WINDOW_MAX) secs = GD_WINDOW_MAX;
        g_st.gdStart = now;
        g_st.gdUntil = now + (DWORD)(secs * 1000.0f);
        g_st.gdTotal = secs;
        g_st.gdFromGame = 1;
    } else if (dmg || (dropped && recovJump && recov >= 599.5f)) {
        /* 受伤：不是崩防（挑战模式受伤的 recov 是 600.0，崩防是 599.x） */
        g_st.gdUntil = 0;
        g_st.gdFromGame = 0;
    }
    /* 崩防期间跟着 wait 倒计时走（按住防御时 wait 会被游戏冻住，所以有封顶）；
       成功挡下下一击（gv 上升）就提前结束 */
    if (g_st.gdUntil) {
        if (!g_st.gdFromGame || (int32_t)(g_st.gdUntil - now) <= 0) {
            g_st.gdUntil = 0;
            g_st.gdFromGame = 0;
        } else if (gvUp) {
            g_st.gdUntil = 0;                  /* 又能格挡了，崩防结束 */
            g_st.gdFromGame = 0;
        } else {
            DWORD cap = g_st.gdStart + (DWORD)(g_st.gdTotal * 1000.0f);
            if ((int32_t)(g_st.gdUntil - cap) > 0) g_st.gdUntil = cap;
            if (wait > 0.5f && wait <= 181.0f) {
                float secs = wait / g_fps;
                if (secs < 0.05f) secs = 0.05f;
                DWORD u = now + (DWORD)(secs * 1000.0f);
                if ((int32_t)(u - g_st.gdUntil) < 0) g_st.gdUntil = u;
            }
            if ((int32_t)(g_st.gdUntil - now) <= 0) {
                g_st.gdUntil = 0;
                g_st.gdFromGame = 0;
            }
        }
    }
    g_st.have = 1;

    if (!had) { g_st.brkPend = 0; return; }

    int d = gv - prev;
    if (d != 0) {
        g_st.lastChange = now;
        if (wait > 1.0f) g_st.interval = wait;
    }

    if (brk) {
        st_fire(L"崩防", now, 1800);
    } else if (dmg || (recovJump && recov >= 599.5f)) {
        st_fire(L"受伤", now, 1500);
    } else if (d >= g_st.unit) {
        g_blkDumpAt = now; g_blkDumpN = 0;      /* 普通格挡也拍一组做对照 */
        wchar_t s[40];
        _snwprintf(s, 40, L"格挡 +%d", d);
        s[39] = 0;
        st_fire(s, now, 450);
    } else if (d <= -g_st.unit) {
        wchar_t s[40];
        _snwprintf(s, 40, L"恢复 %d", d);
        s[39] = 0;
        st_fire(s, now, 320);
    }
}

/* ------------------------------------------------------------- 数据采集 */

static int g_demo_on = 0;
static DWORD g_demoT0 = 0;

static void demo_read(int *gv, float *wait, float *prog, float *gdw,
                      float *gdr, float *t98) {
    DWORD ms = GetTickCount() - g_demoT0;
    float t = (float)((ms % 16000) / 1000.0);
    if (t < 6.0f) {
        *gv   = (int)(t / 0.75f) * 100;
        if (*gv > 800) *gv = 800;
        *wait = 180.0f - (t - (int)(t / 0.75f) * 0.75f) * 240.0f;
        *prog = 1.0f; *gdw = 0.0f;
    } else if (t < 6.6f) {
        *gv = 0; *wait = 160.0f; *prog = 0.0f; *gdw = 160.0f;
    } else if (t < 10.6f) {
        *gv = 0; *wait = 120.0f; *gdw = 0.0f;
        *prog = (t - 6.6f) / 4.0f;
    } else {
        *gv = 0; *wait = 0.0f; *prog = 1.0f; *gdw = 0.0f;
    }
    *gdr = 1.0f / 240.0f;
    *t98 = 9.0f;
}

/* --------------------------------------------------------------- 绘制 */

static void fill_round(Graphics &g, Brush *b, RectF r, float rad) {
    if (rad <= 0.0f || r.Width <= 0.0f || r.Height <= 0.0f) {
        g.FillRectangle(b, r);
        return;
    }
    float d = rad * 2.0f;
    if (d > r.Width)  d = r.Width;
    if (d > r.Height) d = r.Height;
    GraphicsPath p;
    p.AddArc(r.X, r.Y, d, d, 180.0f, 90.0f);
    p.AddArc(r.X + r.Width - d, r.Y, d, d, 270.0f, 90.0f);
    p.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0.0f, 90.0f);
    p.AddArc(r.X, r.Y + r.Height - d, d, d, 90.0f, 90.0f);
    p.CloseFigure();
    g.FillPath(b, &p);
}

static void draw_str(Graphics &g, const wchar_t *s, Font *f, RectF r,
                     Color c, StringAlignment ha, StringAlignment va) {
    if (!s || !s[0]) return;
    SolidBrush b(c);
    StringFormat sf;
    sf.SetAlignment(ha);
    sf.SetLineAlignment(va);
    sf.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
    g.DrawString(s, -1, f, r, &sf, &b);
}

static void draw_frame(void) {
    if (!g_g) return;
    Graphics &g = *g_g;
    g.Clear(Color(0, 0, 0, 0));

    const float W = (float)g_W, H = (float)g_H;

    /* 面板 */
    {
        SolidBrush bg(C_BG);
        fill_round(g, &bg, RectF(0.0f, 0.0f, W, H), 10.0f);
    }
    /* 边框 */
    {
        Pen pen(C_BORDER, 1.0f);
        float d = 20.0f;
        GraphicsPath p;
        p.AddArc(0.5f, 0.5f, d, d, 180.0f, 90.0f);
        p.AddArc(W - 0.5f - d, 0.5f, d, d, 270.0f, 90.0f);
        p.AddArc(W - 0.5f - d, H - 0.5f - d, d, d, 0.0f, 90.0f);
        p.AddArc(0.5f, H - 0.5f - d, d, d, 90.0f, 90.0f);
        p.CloseFigure();
        g.DrawPath(&pen, &p);
    }

    int n      = st_cells();
    /* 对象冻结 >2.5s（切回菜单/换场景/换角色后残留的旧对象）不算在线：
       旧战斗的数据不能当有效次数显示（否则死狂换角后还挂着上一局的绿色 9）。
       新战斗的第一次格挡钩子报来新对象，上限 r15d 同时到手，面板立刻恢复正确。 */
    int online = g_st.have && !g_baseStale;
    int r      = online ? st_remaining() : n;
    int gd     = st_guard_down() && online;

    Color col = C_DIM;
    if (online) {
        if (r <= 1)      col = C_DANGER;
        else if (r <= 3) col = C_WARN;
        else             col = C_OK;
    }
    Color barCol = gd ? C_DIM : col;

    /* ---- 标题行 ---- */
    {
        const wchar_t *title = !online ? (g_baseStale ? L"等待战斗" : L"非战斗")
                              : (gd ? L"崩防中" : L"格挡剩余");
        Color tc = (!online) ? C_DIM : (gd ? C_DANGER : C_DIM);
        draw_str(g, title, f_title,
                 RectF((float)PAD, 6.0f, 110.0f, 16.0f),
                 tc, StringAlignmentNear, StringAlignmentCenter);
    }

    /* 右上角：崩防倒计时 / 回充倒计时 */
    {
        wchar_t s[40] = L"";
        Color c = C_DIM;
        if (!online) {
            s[0] = 0;
        } else if (gd) {
            _snwprintf(s, 40, L"%.1fs", st_gd_seconds());
            s[39] = 0;
            c = C_DANGER;
        } else if (g_st.gv > 0 && g_st.wait > 0.5f) {
            _snwprintf(s, 40, L"%.1fs", g_st.wait / g_fps);
            s[39] = 0;
        }
        draw_str(g, s, f_small, RectF(W - PAD - 80.0f, 6.0f, 80.0f, 16.0f),
                 c, StringAlignmentFar, StringAlignmentCenter);
    }

    /* ---- 大数字 ---- */
    {
        wchar_t s[16];
        /* 崩防时格挡值已被游戏重置为满，但角色在硬直里一次也挡不了，
           所以显示 0 而不是 9 —— 否则数字和全灭的格子互相矛盾。 */
        if (!online)        { wcscpy(s, L"—"); }
        else if (gd)        { wcscpy(s, L"0"); }
        else                { _snwprintf(s, 16, L"%d", r); s[15] = 0; }
        Color c = online ? (gd ? C_DIM : col) : C_DIM;

        RectF nb;
        StringFormat sf;
        sf.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
        g.MeasureString(s, -1, f_big, RectF(0.0f, 0.0f, 200.0f, 80.0f), &sf, &nb);

        draw_str(g, s, f_big, RectF((float)PAD - 2.0f, 20.0f, 130.0f, 54.0f),
                 c, StringAlignmentNear, StringAlignmentCenter);

        float ux = (float)PAD + 2.0f + nb.Width;
        if (ux > W - PAD - 30.0f) ux = W - PAD - 30.0f;
        draw_str(g, L"次", f_unit, RectF(ux, 42.0f, 34.0f, 18.0f),
                 C_DIM, StringAlignmentNear, StringAlignmentCenter);
    }

    /* ---- 连续填充条：固定至少 9 格，超过上限的格灰掉、只填前 n 格 ---- */
    {
        int total = n;
        if (total < DEF_MAX / DEF_UNIT) total = DEF_MAX / DEF_UNIT;
        float bw  = W - PAD * 2.0f;
        float gap = 3.0f;
        float cw  = (bw - gap * (total - 1)) / (float)total;
        float y0  = 80.0f, y1 = y0 + 18.0f;
        float part = online ? st_partial() : 0.0f;

        SolidBrush bt(C_TRACK);
        SolidBrush bf(barCol);
        SolidBrush bd(C_DISABLED);

        for (int i = 0; i < total; ++i) {
            float x0 = PAD + i * (cw + gap);
            if (i >= n) {                  /* 超过上限：灰色、不参与填充 */
                fill_round(g, &bd, RectF(x0, y0, cw, y1 - y0), 3.0f);
                continue;
            }
            fill_round(g, &bt, RectF(x0, y0, cw, y1 - y0), 3.0f);
            if (gd) continue;              /* 崩防中格挡槽不可用，只留空轨 */
            float f;
            if (!online) f = 0.0f;         /* 未锁定/旧对象已失效：只留空轨，不显示满槽 */
            else f = (i < r) ? 1.0f : ((i == r) ? part : 0.0f);
            if (f > 0.02f) {
                fill_round(g, &bf, RectF(x0, y0, cw * f, y1 - y0), 3.0f);
            }
        }
    }

    /* ---- 崩防恢复细条（从右往左递减）---- */
    if (gd && online) {
        draw_str(g, L"崩防恢复", f_small, RectF((float)PAD, 103.0f, 72.0f, 14.0f),
                 C_DANGER, StringAlignmentNear, StringAlignmentCenter);

        float bx  = (float)PAD + 76.0f;
        float bw2 = W - PAD - bx;
        float by  = 108.0f, bh = 4.0f;

        SolidBrush bt(C_TRACK);
        fill_round(g, &bt, RectF(bx, by, bw2, bh), 2.0f);

        float left = g_st.gdTotal > 0.05f ? st_gd_seconds() / g_st.gdTotal : 0.0f;
        if (left < 0.0f) left = 0.0f;
        if (left > 1.0f) left = 1.0f;
        if (left > 0.005f) {
            SolidBrush bd(C_DANGER);
            fill_round(g, &bd, RectF(bx, by, bw2 * left, bh), 2.0f);
        }
    }

    /* ---- 事件 / 提示 ---- */
    {
        const wchar_t *txt;
        Color c = C_DIM;
        DWORD now = GetTickCount();
        if (!online) {
            txt = g_hint[0] ? g_hint : (g_baseStale ? L"等待格挡…" : L"");
            c = C_ACCENT;
        } else if (now < g_st.evUntil) {
            txt = g_st.ev;
            c = (wcsstr(g_st.ev, L"崩防") != NULL) ? C_DANGER : C_ACCENT;
        } else {
            static wchar_t gvs[48];
            _snwprintf(gvs, 48, L"GV %d / %d", g_st.gv, g_st.max);
            gvs[47] = 0;
            txt = gvs;
            c = C_DIM;
        }
        draw_str(g, txt, f_ev, RectF((float)PAD, 123.0f, W - PAD * 2.0f - 40.0f, 16.0f),
                 c, StringAlignmentNear, StringAlignmentCenter);
    }

    /* ---- 版本 / 状态标记 ---- */
    {
        wchar_t s[24];
        if (g_freeze)          _snwprintf(s, 24, L"冻结 v%s", APP_VER);
        else if (g_click_through) _snwprintf(s, 24, L"v%s *", APP_VER);
        else                   _snwprintf(s, 24, L"v%s", APP_VER);
        s[23] = 0;
        draw_str(g, s, f_ver, RectF(W - PAD - 76.0f, 123.0f, 76.0f, 16.0f),
                 g_freeze ? C_DANGER : C_DIM, StringAlignmentFar, StringAlignmentCenter);
    }
}

static void push_window(void) {
    if (!g_hwnd || !g_memDC) return;
    POINT ptDst = { g_x, g_y };
    POINT ptSrc = { 0, 0 };
    SIZE  sz    = { g_W, g_H };
    BLENDFUNCTION bf;
    bf.BlendOp             = AC_SRC_OVER;
    bf.BlendFlags          = 0;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat         = AC_SRC_ALPHA;
    UpdateLayeredWindow(g_hwnd, NULL, &ptDst, &sz, g_memDC, &ptSrc, 0, &bf, ULW_ALPHA);
}

static void render(void) {
    draw_frame();
    push_window();
}

/* --------------------------------------------------------------- 定时 */

/* 拿到基址后开日志。扫描成功和 --addr 两条路径都要调 */
static void open_log_if_needed(void) {
    if (!g_want_log || g_log) return;
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    exe_dir(dir, MAX_PATH);
    _snwprintf(path, MAX_PATH, L"%s\\logs", dir);
    path[MAX_PATH - 1] = 0;
    CreateDirectoryW(path, NULL);
    SYSTEMTIME stt; GetLocalTime(&stt);
    _snwprintf(path, MAX_PATH,
               L"%s\\logs\\hud_%04d%02d%02d_%02d%02d%02d.csv",
               dir, stt.wYear, stt.wMonth, stt.wDay,
               stt.wHour, stt.wMinute, stt.wSecond);
    path[MAX_PATH - 1] = 0;
    g_log = _wfopen(path, L"w");
    if (g_log) {
        fprintf(g_log, "#BASE 0x%llX image 0x%llX\n",
                (unsigned long long)g_base,
                (unsigned long long)g_imageBase);
        fprintf(g_log, "t_ms,gv,act,wait,recov,cd98,prog,gdwait,gdr,remaining,bac,cd9c,c60,c64,c164,hp,m24d4,m1188,m7f0,m6d4c,m6d54,m148,m14c,m150,m9848,m98d4\n");
        fprintf(g_log, "#HK mark=%d ct=%d top=%d regrab=%d quit=%d freeze=%d reset=%d\n",
                g_hkOk[HOTKEY_MARK], g_hkOk[HOTKEY_CT], g_hkOk[HOTKEY_TOP],
                g_hkOk[HOTKEY_REGRAB], g_hkOk[HOTKEY_QUIT],
                g_hkOk[HOTKEY_FREEZE], g_hkOk[HOTKEY_RESET]);
    }
}

/* 校验一个候选地址是不是玩家对象：GV 合法 + 帧步长双字段相等 */
static int addr_looks_valid(uint64_t a) {
    if (!g_hProc || a < 0x10000) return 0;
    if (!rpm(g_hProc, a + BASE_OFF, g_blk, SPAN)) return 0;
    int32_t gv = *(int32_t *)(g_blk + (0x8190 - BASE_OFF));
    /* 上限不是固定的 9 次：GuardLv 技能与死狂模式会改。
       这里只排除明显不可能的值，不拿 900 当硬边界。 */
    if (gv < 0 || gv > GV_HARD_MAX || (gv % 50) != 0) return 0;
    /* +0xB90 不在 9KB 块里（块从 0x5F00 开始），必须单独读 */
    float b[2] = {0, 0};
    if (!rpm(g_hProc, a + 0xB90, b, 8)) return 0;
    if (!(b[0] >= 0.5f && b[0] <= 1.5f) || b[0] != b[1]) return 0;
    /* 非全零：主菜单里那个空转对象 9KB 全是 0，真玩家总有一堆计时器/标志 */
    int nz = 0;
    for (int i = 0; i < (int)SPAN; ++i) if (g_blk[i]) { if (++nz >= 8) break; }
    if (nz < 8) return 0;
    return 1;
}

static void ensure_process(void) {
    if (g_hProc) return;
    DWORD pid = 0;
    HANDLE h = find_proc(&pid);
    if (h) {
        g_hProc = h;
        g_pid   = pid;
        g_imageBase = 0;
        {
            /* 目标 exe 的模块基址：对象偏移 0 的方法表必须在它的 .rdata 里 */
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
            if (snap != INVALID_HANDLE_VALUE) {
                MODULEENTRY32W me;
                me.dwSize = sizeof(me);
                if (Module32FirstW(snap, &me)) {
                    g_imageBase = (uint64_t)(uintptr_t)me.modBaseAddr;
                }
                CloseHandle(snap);
            }
        }
        g_base  = 0;
        g_readAddr = 0;
        g_st.have = 0;
        g_baseLostSince = 0;
        if (g_forceAddr) {
            g_base = g_forceAddr;
            g_readAddr = g_base + BASE_OFF;
            wcscpy(g_hint, L"使用指定地址");
            open_log_if_needed();
            return;
        }
        wcscpy(g_hint, L"格挡几次以定位…");
        g_hookRetryAt = GetTickCount();
    }
}

static void drop_process(void) {
    hook_remove();
    if (g_hProc) { CloseHandle(g_hProc); g_hProc = NULL; }
    g_pid = 0;
    g_base = 0;
    g_readAddr = 0;
    g_st.have = 0;
    wcscpy(g_hint, L"等待游戏启动…");
}

static void tick(void) {
    DWORD now = GetTickCount();

    /* 有些游戏（尤其无边框全屏）会把自己的窗口重新抬到最上层，定期重申一次 */
    if (g_topmost && now - g_lastTopmost > 2000) {
        g_lastTopmost = now;
        SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }

    if (g_demo) {
        int gv; float wait, prog, gdw, gdr, t98, recov = 0.0f;
        demo_read(&gv, &wait, &prog, &gdw, &gdr, &t98);
        g_st.have = 1;
        st_update(gv, wait, recov, 0.0f, 0, 0, prog, gdw, gdr, t98, now);
        render();
        return;
    }

    if (!g_hProc) {
        ensure_process();
        if (!g_hProc) {
            wcscpy(g_hint, L"等待游戏启动…");
            render();
            return;
        }
    }

    /* 常驻钩子：每帧都读一次 slot，换场景后新对象会自动顶上来 */
    hook_poll();

    if (g_base == 0) {
        render();
        return;
    }

    /* 读字段 */
    if (!rpm(g_hProc, g_readAddr, g_blk, SPAN)) {
        /* 进程真退出了才重连；否则只是这个对象没了，让钩子去找新的 */
        if (WaitForSingleObject(g_hProc, 0) == WAIT_OBJECT_0) {
            drop_process();
            wcscpy(g_hint, L"等待游戏启动…");
            render();
            return;
        }
        if (g_baseLostSince == 0) g_baseLostSince = now;
        if (now - g_baseLostSince > 1500) {
            g_base = 0;
            g_readAddr = 0;
            g_st.have = 0;
            g_hookRetryAt = GetTickCount();
            wcscpy(g_hint, L"重新定位中…");
        }
        render();
        return;
    }

    int   gv   = *(int32_t *)(g_blk + O_GV);
    int   act  = *(int32_t *)(g_blk + O_ACT);
    float recov = *(float *)(g_blk + O_RECOV);
    float cd98  = *(float *)(g_blk + O_CD98);
    float wait = *(float *)(g_blk + O_WAIT);
    float prog = *(float *)(g_blk + O_PROG);
    float gdw  = *(float *)(g_blk + O_GDW);
    float gdr  = *(float *)(g_blk + O_GDR);
    float t98  = *(float *)(g_blk + O_T98);

    wait = fin(wait, 0.0f);
    recov = fin(recov, 0.0f);
    cd98  = fin(cd98, 0.0f);
    prog = fin(prog, 1.0f);
    gdw  = fin(gdw, 0.0f);
    gdr  = fin(gdr, 0.0f);
    t98  = fin(t98, 0.0f);

    /* 对象冻结检测：字段签名 2.5 秒纹丝不动 → 锁到的是切场景后残留的旧对象，
       让 hook_poll 在钩子报来新对象时自动切过去（暂停时也会冻结，但暂停期间
       没人格挡，钩子不会报新地址，所以不会误切） */
    {
        uint32_t h = 2166136261u;
        uint32_t u;
        #define MIX32(x) (h = (h ^ (uint32_t)(x)) * 16777619u)
        MIX32(gv); MIX32(act);
        memcpy(&u, &wait, 4);  MIX32(u);
        memcpy(&u, &recov, 4); MIX32(u);
        memcpy(&u, &cd98, 4);  MIX32(u);
        memcpy(&u, &prog, 4);  MIX32(u);
        memcpy(&u, &gdw, 4);   MIX32(u);
        #undef MIX32
        if (h != g_sigLast) {
            g_sigLast = h;
            g_sigAt = now;
            g_baseStale = 0;
            g_paused = 0;
        } else if (g_sigAt && (now - g_sigAt) > 2500) {
            g_baseStale = 1;
        } else if (g_sigAt && (now - g_sigAt) > 150) {
            g_paused = 1;
        }
    }
    /* 暂停期间把崩防窗口的截止时间往后顺延，恢复后接着倒数 */
    {
        DWORD dt = g_prevTick ? (now - g_prevTick) : 0;
        g_prevTick = now;
        if (g_paused && g_st.gdUntil && dt > 0 && dt < 500) {
            g_st.gdUntil += dt;
            g_st.gdStart += dt;          /* 封顶用的是 gdStart + gdTotal，一起顺延 */
        }
    }

    if (gv >= -100 && gv <= GV_HARD_MAX) {
        g_baseLostSince = 0;
        wcscpy(g_hint, L"");
        if (g_freeze && g_debug) {
            int32_t f = g_freezeGv;
            wpm(g_hProc, g_readAddr + O_GV, &f, 4);
            gv = g_freezeGv;
        }
        /* 调试：钩子里存下的受击数据两字段（仅玩家自己格挡时记，变了才写一行） */
        {
            uint64_t cv[6] = {0, 0, 0, 0, 0, 0};
            if (g_cave && rpm(g_hProc, (uint64_t)(uintptr_t)g_cave, cv, sizeof(cv)) &&
                cv[0] == g_base) {
                g_hookCost = (int)(uint32_t)cv[3];
                g_hookA194 = (int)(uint32_t)cv[4];
                /* 格挡上限直接读 r15d（格挡函数每次调用都会按技能重算） */
                int cap = (int)(uint32_t)cv[5];
                if (!g_forceMax && cap >= 400 && cap <= GV_HARD_MAX && (cap % 100) == 0)
                    g_st.max = cap;
                if (g_log && (cv[1] != g_lastAtk || g_hookCost != g_lastCost || g_hookA194 != g_lastA194)) {
                    g_lastAtk = cv[1];
                    g_lastCost = g_hookCost;
                    g_lastA194 = g_hookA194;
                    fprintf(g_log, "#ATK,%lu,%d,%d,%llX,cost=%d,a194=%d\n",
                            (unsigned long)now,
                            (int32_t)(uint32_t)(cv[1] & 0xffffffffu),
                            (int32_t)(uint32_t)(cv[1] >> 32),
                            (unsigned long long)cv[2],
                            g_hookCost, g_hookA194);
                    fflush(g_log);
                }
            }
        }
        st_update(gv, wait, recov, cd98,
                  *(int32_t *)(g_blk + (0x6C60 - BASE_OFF)),
                  *(int32_t *)(g_blk + (0x6C64 - BASE_OFF)),
                  prog, gdw, gdr, t98, now);
        if (g_log && g_base) {
            static const int brkOffs[] = { 0, 200, 500, 1000, 1500, 2500 };
            static const int blkOffs[] = { 0, 200, 500 };
            if (g_brkDumpAt && g_brkDumpN < (int)(sizeof(brkOffs)/sizeof(brkOffs[0])) &&
                (int)(now - g_brkDumpAt) >= brkOffs[g_brkDumpN]) {
                dump_snap("BRK", g_brkDumpAt, brkOffs[g_brkDumpN]);
                if (++g_brkDumpN >= (int)(sizeof(brkOffs)/sizeof(brkOffs[0]))) g_brkDumpAt = 0;
            }
            if (g_blkDumpAt && g_blkDumpN < (int)(sizeof(blkOffs)/sizeof(blkOffs[0])) &&
                (int)(now - g_blkDumpAt) >= blkOffs[g_blkDumpN]) {
                dump_snap("BLK", g_blkDumpAt, blkOffs[g_blkDumpN]);
                if (++g_blkDumpN >= (int)(sizeof(blkOffs)/sizeof(blkOffs[0]))) g_blkDumpAt = 0;
            }
        }
        if (g_log) {
            /* 附加列：受伤/闪避/精防在原来的列上长得一样，多记几个可疑字段用来区分；
               末尾 m24d4/m1188/m7f0 是崩防硬直候选（在 9KB 块外，单独读） */
            int32_t bac = 0, m7f0 = 0;
            float m24d4 = 0.0f, m1188 = 0.0f;
            rpm(g_hProc, g_base + 0xBAC,  &bac,  4);
            rpm(g_hProc, g_base + 0x24D4, &m24d4, 4);
            rpm(g_hProc, g_base + 0x1188, &m1188, 4);
            rpm(g_hProc, g_base + 0x7F0,  &m7f0,  4);
            int32_t v6d4c=0,v6d54=0,v148=0,v14c=0,v150=0,v9848=0,v98d4=0;
            rpm(g_hProc, g_base + 0x6D4C, &v6d4c, 4);
            rpm(g_hProc, g_base + 0x6D54, &v6d54, 4);
            rpm(g_hProc, g_base + 0x148,  &v148,  4);
            rpm(g_hProc, g_base + 0x14C,  &v14c,  4);
            rpm(g_hProc, g_base + 0x150,  &v150,  4);
            rpm(g_hProc, g_base + 0x9848, &v9848, 4);
            rpm(g_hProc, g_base + 0x98D4, &v98d4, 4);
            fprintf(g_log, "%lu,%d,%d,%.2f,%.2f,%.2f,%.4f,%.2f,%.6f,%d,%d,%.2f,%d,%d,%d,%.2f,%.3f,%.3f,%d,%d,%d,%d,%d,%d,%d,%d\n",
                    (unsigned long)now, gv, act, wait, recov, cd98, prog, gdw, gdr,
                    st_remaining(), bac,
                    *(float *)(g_blk + (0x6C9C - BASE_OFF)),
                    *(int32_t *)(g_blk + (0x6C60 - BASE_OFF)),
                    *(int32_t *)(g_blk + (0x6C64 - BASE_OFF)),
                    *(int32_t *)(g_blk + (0x8164 - BASE_OFF)),
                    *(float *)(g_blk + (0x6C28 - BASE_OFF)),    /* HP */
                    m24d4, m1188, m7f0,
                    v6d4c, v6d54, v148, v14c, v150, v9848, v98d4);
            fflush(g_log);
        }
    } else {
        if (g_baseLostSince == 0) g_baseLostSince = now;
        if (now - g_baseLostSince > 2000) {
            /* 只是这个对象不能用了，钩子继续挂着，等下一次格挡自动换新的 */
            g_base = 0;
            g_readAddr = 0;
            g_st.have = 0;
            g_hookRetryAt = GetTickCount();
            wcscpy(g_hint, L"重新定位中…");
        }
        render();
        return;
    }

    render();
}

/* --------------------------------------------------------------- 窗口 */

static void apply_click_through(void) {
    LONG_PTR ex = GetWindowLongPtrW(g_hwnd, GWL_EXSTYLE);
    if (g_click_through) ex |= WS_EX_TRANSPARENT;
    else                 ex &= ~WS_EX_TRANSPARENT;
    SetWindowLongPtrW(g_hwnd, GWL_EXSTYLE, ex);
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_TIMER:
        if (wp == TIMER_TICK) tick();
        return 0;

    case WM_HOTKEY:
        if (wp == HOTKEY_CT) {
            g_click_through = !g_click_through;
            apply_click_through();
            st_fire(g_click_through ? L"穿透开" : L"穿透关", GetTickCount(), 900);
            render();
        } else if (wp == HOTKEY_REGRAB) {
            g_base = 0;
            g_readAddr = 0;
            g_st.have = 0;
            g_candCnt = 0;          /* 钩子不卸，重新统计候选 */
            wcscpy(g_hint, L"正在重新定位玩家…");
            render();
        } else if (wp == HOTKEY_QUIT) {
            DestroyWindow(h);
        } else if (wp == HOTKEY_FREEZE) {
            if (!g_debug) {
                st_fire(L"冻结需要 --debug 启动", GetTickCount(), 1400);
            } else if (g_freeze) {
                g_freeze = 0;
                st_fire(L"解除冻结", GetTickCount(), 1200);
            } else if (g_st.have) {
                g_freeze   = 1;
                g_freezeGv = g_st.gv;
                _snwprintf(g_hint, 96, L"GV 冻结在 %d", g_freezeGv);
                g_hint[95] = 0;
            }
            render();
        } else if (wp == HOTKEY_RESET) {
            if (!g_debug) {
                st_fire(L"写入需要 --debug 启动", GetTickCount(), 1400);
            } else if (g_readAddr) {
                int32_t zero = 0;
                wpm(g_hProc, g_readAddr + O_GV, &zero, 4);
                st_fire(L"GV 已归零", GetTickCount(), 1200);
            }
            render();
        } else if (wp == HOTKEY_TOP) {
            g_topmost = !g_topmost;
            SetWindowPos(h, g_topmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            st_fire(g_topmost ? L"置顶开" : L"置顶关", GetTickCount(), 900);
            render();
        } else if (wp == HOTKEY_MARK) {
            if (g_log) {
                DWORD mk = GetTickCount();
                fprintf(g_log, "#MARK,%lu,%d,hist=",
                        (unsigned long)mk, g_st.have ? g_st.gv : -1);
                for (int k = 0; k < g_evCnt; ++k) {
                    int idx = (g_evHead - g_evCnt + k + 8) % 8;
                    fprintf(g_log, "%s%lu:%s", k ? ";" : "",
                            (unsigned long)g_evT[idx], g_evTag[idx]);
                }
                fprintf(g_log, "\n");
                fflush(g_log);
                st_fire(L"已打标记", GetTickCount(), 900);
            } else {
                st_fire(L"标记需要 --log", GetTickCount(), 1200);
            }
            render();
        }
        return 0;

    case WM_LBUTTONDOWN:
        if (!g_click_through) {
            POINT pt; GetCursorPos(&pt);
            g_grabDX = pt.x - g_x;
            g_grabDY = pt.y - g_y;
            g_dragging = 1;
            SetCapture(h);
        }
        return 0;

    case WM_MOUSEMOVE:
        if (g_dragging) {
            POINT pt; GetCursorPos(&pt);
            g_x = pt.x - g_grabDX;
            g_y = pt.y - g_grabDY;
            push_window();
        }
        return 0;

    case WM_LBUTTONUP:
        if (g_dragging) {
            g_dragging = 0;
            ReleaseCapture();
            save_cfg();
        }
        return 0;

    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) DestroyWindow(h);
        else if (wp == VK_F4) SendMessageW(h, WM_HOTKEY, HOTKEY_MARK, 0);
        else if (wp == VK_F5) SendMessageW(h, WM_HOTKEY, HOTKEY_CT, 0);
        else if (wp == VK_F6) SendMessageW(h, WM_HOTKEY, HOTKEY_TOP, 0);
        else if (wp == VK_F7) SendMessageW(h, WM_HOTKEY, HOTKEY_REGRAB, 0);
        else if (wp == VK_F8) SendMessageW(h, WM_HOTKEY, HOTKEY_QUIT, 0);
        else if (wp == VK_F9) SendMessageW(h, WM_HOTKEY, HOTKEY_FREEZE, 0);
        else if (wp == VK_F10) SendMessageW(h, WM_HOTKEY, HOTKEY_RESET, 0);
        return 0;

    case WM_DESTROY:
        /* 必须在退出前还原：cave 是本进程分配的，进程一死内存就没了，
           游戏里那条 jmp 会跳到未映射地址直接崩 */
        hook_remove();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static int create_window(void) {
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = g_inst;
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = WND_CLASS;
    if (!RegisterClassExW(&wc)) return 0;

    g_hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        WND_CLASS, L"NG4 Guard HUD",
        WS_POPUP,
        g_x, g_y, g_W, g_H,
        NULL, NULL, g_inst, NULL);
    if (!g_hwnd) return 0;

    ShowWindow(g_hwnd, SW_SHOWNA);
    return 1;
}

static int init_gdi(void) {
    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = g_W;
    bi.bmiHeader.biHeight      = -g_H;         /* top-down */
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    HDC screen = GetDC(NULL);
    g_hDib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &g_bits, NULL, 0);
    ReleaseDC(NULL, screen);
    if (!g_hDib) return 0;

    g_memDC = CreateCompatibleDC(NULL);
    if (!g_memDC) return 0;
    SelectObject(g_memDC, g_hDib);

    g_bmp = new Bitmap(g_W, g_H, g_W * 4, PixelFormat32bppPARGB, (BYTE *)g_bits);
    g_g   = new Graphics(g_bmp);
    if (!g_g || g_g->GetLastStatus() != Ok) return 0;
    g_g->SetSmoothingMode(SmoothingModeAntiAlias);
    g_g->SetTextRenderingHint(TextRenderingHintAntiAlias);
    g_g->SetPixelOffsetMode(PixelOffsetModeHalf);
    return 1;
}

static void init_fonts(void) {
    ff_ui   = new FontFamily(L"Microsoft YaHei UI");
    ff_mono = new FontFamily(L"Consolas");
    if (!ff_ui->IsAvailable()) { delete ff_ui; ff_ui = new FontFamily(L"Microsoft YaHei"); }
    if (!ff_ui->IsAvailable()) { delete ff_ui; ff_ui = new FontFamily(L"SimHei"); }

    f_title = new Font(ff_ui, 12.0f, FontStyleRegular, UnitPixel);
    f_big   = new Font(ff_mono, 42.0f, FontStyleBold, UnitPixel);
    f_unit  = new Font(ff_ui, 13.0f, FontStyleRegular, UnitPixel);
    f_small = new Font(ff_ui, 11.0f, FontStyleRegular, UnitPixel);
    f_ev    = new Font(ff_ui, 12.0f, FontStyleBold, UnitPixel);
    f_ver   = new Font(ff_mono, 9.0f, FontStyleRegular, UnitPixel);
}

/* --------------------------------------------------------------- 入口 */

static void parse_args(void) {
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return;
    for (int i = 1; i < argc; ++i) {
        if (_wcsicmp(argv[i], L"--demo") == 0) g_demo = 1;
        else if (_wcsicmp(argv[i], L"--log") == 0) g_want_log = 1;
        else if (_wcsicmp(argv[i], L"--debug") == 0) g_debug = 1;
        else if (_wcsicmp(argv[i], L"--target") == 0 && i + 1 < argc) {
            wcsncpy(g_target, argv[++i], 79);
            g_target[79] = 0;
        }
        else if (_wcsicmp(argv[i], L"--max") == 0 && i + 1 < argc) {
            /* 格挡上限不是固定 9：不学技能 / 死狂模式会降到 3 或 5 次。
               游戏没把这个值放在玩家对象里，只能手工指定。 */
            int n = _wtoi(argv[++i]);
            if (n >= 1 && n <= 40) g_forceMax = n;
        }
        else if (_wcsicmp(argv[i], L"--addr") == 0 && i + 1 < argc) {
            /* 直接指定玩家对象地址，跳过扫描（调试/救急用） */
            g_forceAddr = (uint64_t)_wcstoui64(argv[++i], NULL, 0);
        }
    }
    LocalFree(argv);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, LPWSTR cmd, int show) {
    (void)prev; (void)cmd; (void)show;
    g_inst = inst;

    SetProcessDPIAware();

    GdiplusStartupInput gsi;
    if (GdiplusStartup(&g_gdiToken, &gsi, NULL) != Ok) return 1;

    memset(&g_st, 0, sizeof(g_st));
    g_st.unit     = DEF_UNIT;
    g_st.max      = DEF_MAX;
    g_st.prog     = 1.0f;
    g_st.interval = 120.0f;
    g_st.have     = 0;

    parse_args();
    /* --max 在 parse_args 里才解析出来，所以上限要在它之后确定 */
    if (g_forceMax > 0) g_st.max = g_forceMax * DEF_UNIT;
    load_cfg();

    if (!init_gdi()) return 1;
    init_fonts();
    if (!create_window()) return 1;

    /* 键位按用途连续编号：F4 标记 / F5 穿透 / F6 置顶 / F7 重定位 / F8 退出
       F9 冻结、F10 清零（仅 --debug） */
    g_hkOk[HOTKEY_MARK]   = RegisterHotKey(g_hwnd, HOTKEY_MARK,   MOD_NOREPEAT, VK_F4) ? 1 : 0;
    g_hkOk[HOTKEY_CT]     = RegisterHotKey(g_hwnd, HOTKEY_CT,     MOD_NOREPEAT, VK_F5) ? 1 : 0;
    g_hkOk[HOTKEY_TOP]    = RegisterHotKey(g_hwnd, HOTKEY_TOP,    MOD_NOREPEAT, VK_F6) ? 1 : 0;
    g_hkOk[HOTKEY_REGRAB] = RegisterHotKey(g_hwnd, HOTKEY_REGRAB, MOD_NOREPEAT, VK_F7) ? 1 : 0;
    g_hkOk[HOTKEY_QUIT]   = RegisterHotKey(g_hwnd, HOTKEY_QUIT,   MOD_NOREPEAT, VK_F8) ? 1 : 0;
    g_hkOk[HOTKEY_FREEZE] = RegisterHotKey(g_hwnd, HOTKEY_FREEZE, MOD_NOREPEAT, VK_F9) ? 1 : 0;
    g_hkOk[HOTKEY_RESET]  = RegisterHotKey(g_hwnd, HOTKEY_RESET,  MOD_NOREPEAT, VK_F10) ? 1 : 0;

    if (g_demo) {
        g_demoT0 = GetTickCount();
        g_st.have = 1;
        wcscpy(g_hint, L"");
    } else {
        wcscpy(g_hint, L"等待游戏启动…");
    }

    render();
    SetTimer(g_hwnd, TIMER_TICK, 16, NULL);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    KillTimer(g_hwnd, TIMER_TICK);
    UnregisterHotKey(g_hwnd, HOTKEY_CT);
    UnregisterHotKey(g_hwnd, HOTKEY_REGRAB);
    UnregisterHotKey(g_hwnd, HOTKEY_QUIT);
    UnregisterHotKey(g_hwnd, HOTKEY_FREEZE);
    UnregisterHotKey(g_hwnd, HOTKEY_RESET);
    UnregisterHotKey(g_hwnd, HOTKEY_TOP);
    UnregisterHotKey(g_hwnd, HOTKEY_MARK);

    save_cfg();
    if (g_log) fclose(g_log);
    drop_process();

    delete f_title; delete f_big; delete f_unit;
    delete f_small; delete f_ev;  delete f_ver;
    delete ff_ui;   delete ff_mono;
    delete g_g;     delete g_bmp;
    if (g_memDC) DeleteDC(g_memDC);
    if (g_hDib)  DeleteObject(g_hDib);

    GdiplusShutdown(g_gdiToken);
    return 0;
}
