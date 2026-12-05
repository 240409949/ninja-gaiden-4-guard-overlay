/* ============================================================================
 * guard_hud.c — Ninja Gaiden 4 guard counter HUD
 *
 * Reads the player object (read-only) and renders "how many blocks left"
 * in a layered, always-on-top window.
 *
 *   player+0x8190  int32   guard value   0 = full (9 blocks), 900 = empty
 *   player+0x8194  float   frames until the value next changes
 *   player+0x5F34  float   guard-down recovery progress, 0..1
 *   player+0x5F38  float   frames left before recovery starts
 *   player+0x5F3C  float   guard-down fill rate per frame
 *   player+0x6C98  float   guard-down cooldown timer
 *
 *   blocks left = (900 - gv) / 100
 *
 * build : build.bat (MSVC x64)
 * usage : NG4GuardHUD.exe [--demo] [--log] [--target <exe>]
 * keys  : drag to move / F7 click-through / F8 rescan / F9 quit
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

static const uint32_t O_PROG = 0x5F34 - BASE_OFF;   /* 0x034 */
static const uint32_t O_GDW  = 0x5F38 - BASE_OFF;   /* 0x038 */
static const uint32_t O_GDR  = 0x5F3C - BASE_OFF;   /* 0x03C */
static const uint32_t O_T98  = 0x6C98 - BASE_OFF;   /* 0xD98 */
static const uint32_t O_GV   = 0x8190 - BASE_OFF;   /* 0x290 */
static const uint32_t O_WAIT = 0x8194 - BASE_OFF;   /* 0x294 */

static const int   DEF_MAX  = 900;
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
static uint64_t g_imageBase = 0;   /* 目标 exe 的模块基址，用于校验对象方法表 */
static uint64_t g_readAddr = 0;
static unsigned char g_blk[SPAN];

/* 扫描线程 */
static volatile LONG64 g_scan_base = 0;
static volatile LONG   g_scan_state = 0;   /* 0 空闲 1 运行 2 成功 3 失败 */
static volatile LONG   g_scan_pct = 0;
static volatile LONG   g_scan_stop = 0;
static HANDLE          g_scanThread = NULL;
static DWORD           g_lastScanStart = 0;
static DWORD           g_baseLostSince = 0;

/* 状态机 */
typedef struct {
    int   max, unit;
    int   gv, have;
    float wait, prog, gdw, gdr, t98;
    float interval;          /* 上次观察到的 WAIT 峰值 */
    wchar_t ev[40];
    DWORD evUntil;
    DWORD lastChange;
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
                DWORD rights = PROCESS_QUERY_INFORMATION | PROCESS_VM_READ;
                if (g_debug) rights |= PROCESS_VM_WRITE | PROCESS_VM_OPERATION;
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

/* 签名扫描线程：找 +0xB90 == +0xB94 ∈[0.5,1.5] 的玩家对象 */
static unsigned __stdcall scan_thread(void *arg) {
    HANDLE h = (HANDLE)arg;
    const uint64_t MINA = 0x10000ULL;
    const uint64_t MAXA = 0x00007FFFFFFFFFFFULL;
    const SIZE_T   CH   = 0x200000;   /* 2MB，减少 ReadProcessMemory 次数 */

    BYTE *buf = (BYTE *)VirtualAlloc(NULL, CH, MEM_COMMIT, PAGE_READWRITE);
    BYTE *buf2 = (BYTE *)VirtualAlloc(NULL, SPAN, MEM_COMMIT, PAGE_READWRITE);
    if (!buf || !buf2) {
        if (buf) VirtualFree(buf, 0, MEM_RELEASE);
        if (buf2) VirtualFree(buf2, 0, MEM_RELEASE);
        g_scan_state = 3;
        return 0;
    }

    uint64_t addr = MINA;
    int found = 0;
    MEMORY_BASIC_INFORMATION mbi;

    while (addr < MAXA) {
        if (InterlockedCompareExchange(&g_scan_stop, 0, 0)) break;
        if (!VirtualQueryEx(h, (LPCVOID)(uintptr_t)addr, &mbi, sizeof(mbi))) break;

        uint64_t b  = (uint64_t)(uintptr_t)mbi.BaseAddress;
        uint64_t sz = (uint64_t)mbi.RegionSize;
        if (sz == 0) break;
        uint64_t nxt = b + sz;

        /* 只扫私有内存（堆）：玩家对象在堆上。跳过 DLL 镜像与映射文件，
           否则要白读几个 GB，扫描要拖到两分钟以上 */
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE
            && prot_readable(mbi.Protect)) {
            uint64_t off = 0;
            while (off < sz) {
                if (InterlockedCompareExchange(&g_scan_stop, 0, 0)) goto done;
                SIZE_T n = (SIZE_T)((sz - off) < CH ? (sz - off) : CH);
                SIZE_T got = 0;
                if (ReadProcessMemory(h, (LPCVOID)(uintptr_t)(b + off),
                                      buf, n, &got) && got >= 8) {
                    SIZE_T m   = got & ~(SIZE_T)3;
                    float *f   = (float *)buf;
                    SIZE_T cnt = m / 4;
                    for (SIZE_T i = 0; i + 1 < cnt; ++i) {
                        float a = f[i];
                        if (!(a >= 0.5f && a <= 1.5f)) continue;  /* NaN 也会被挡掉 */
                        if (f[i + 1] != a) continue;

                        uint64_t cand = b + off + (uint64_t)i * 4 - 0xB90;
                        if (cand < MINA) continue;
                        /* 堆对象按 16 字节对齐 —— 挡掉数据段里偶然相等的 float 对 */
                        if (cand & 0xF) continue;

                        int32_t gv = 0, act = 0, wst = 0;
                        float   rw = 0, cd = 0, gb = 0;

                        /* 1) 格挡值：必须是 0..900 的 50 的倍数 */
                        if (!rpm(h, cand + 0x8190, &gv, 4)) continue;
                        if (gv < 0 || gv > 900 || (gv % 50) != 0) continue;

                        /* 2) 排除全零页 / 非对象内存：真对象偏移 0 是方法表指针，
                              指向目标 exe 的映像内。全零页是 0，浮点噪声也很少命中。
                              这条比任何字段范围都硬，且不依赖 prog（prog 在满槽时可能是 0）。 */
                        if (g_imageBase) {
                            uint64_t vt = 0;
                            if (!rpm(h, cand, &vt, 8)) continue;
                            if (vt < g_imageBase + 0x1000ULL ||
                                vt >= g_imageBase + 0x2BE0000ULL) continue;
                        }

                        /* 3) 整块读一次，剩下几个字段从缓冲里取，省 5 次系统调用 */
                        if (!rpm(h, cand + BASE_OFF, buf2, SPAN)) continue;
                        act = *(int32_t *)(buf2 + (0x8074 - BASE_OFF));
                        rw  = *(float   *)(buf2 + (0x6C6C - BASE_OFF));
                        cd  = *(float   *)(buf2 + (0x6C98 - BASE_OFF));
                        if (act < -1 || act > 0x400) continue;
                        if (!(rw >= -1000.0f && rw <= 10000.0f)) continue;
                        if (!(cd >= -10.0f && cd <= 100.0f)) continue;

                        /* 4) 格挡槽浮点 */
                        if (!rpm(h, cand + 0x1180, &gb, 4)) continue;
                        if (!(gb >= -1.0f && gb <= 1000.0f)) continue;
                        /* 5) 武器状态 */
                        if (!rpm(h, cand + 0x144, &wst, 4)) continue;
                        if (wst < -1 || wst > 64) continue;

                        found = 1;
                        InterlockedExchange64(&g_scan_base, (LONG64)cand);
                        goto done;
                    }
                }
                off += n;
                /* 进度按块更新：原来只在换区域时更新，
                   遇到一个几 GB 的区域会长时间冻在同一个百分比，看起来像卡死 */
                g_scan_pct = (LONG)(((b + off) - MINA) * 100 / (MAXA - MINA));
            }
        }

        if (nxt <= addr) break;
        addr = nxt;
        g_scan_pct = (LONG)((addr - MINA) * 100 / (MAXA - MINA));
    }

done:
    VirtualFree(buf, 0, MEM_RELEASE);
    VirtualFree(buf2, 0, MEM_RELEASE);
    g_scan_state = found ? 2 : 3;
    return 0;
}

static void start_scan(void) {
    if (g_scanThread) return;
    if (!g_hProc) return;
    DWORD now = GetTickCount();
    if (g_lastScanStart && (now - g_lastScanStart) < 800) return;  /* 防抖 */
    g_lastScanStart = now;

    InterlockedExchange(&g_scan_stop, 0);
    InterlockedExchange64(&g_scan_base, 0);
    g_scan_pct = 0;
    g_scan_state = 1;
    g_scanThread = (HANDLE)_beginthreadex(NULL, 0, scan_thread, (void *)g_hProc, 0, NULL);
    if (!g_scanThread) g_scan_state = 3;
}

static void join_scan(void) {
    if (g_scanThread) {
        InterlockedExchange(&g_scan_stop, 1);
        WaitForSingleObject(g_scanThread, 3000);
        CloseHandle(g_scanThread);
        g_scanThread = NULL;
        InterlockedExchange(&g_scan_stop, 0);
    }
}

/* ------------------------------------------------------------- 状态机 */

static void st_fire(const wchar_t *s, DWORD now, DWORD dur) {
    wcsncpy(g_st.ev, s, 39);
    g_st.ev[39] = 0;
    g_st.evUntil = now + dur;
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
    if (!g_st.have) return 0;   /* 无数据时不能判崩防 */
    /* 真玩家常态下 prog 就是 0.0（实测 gv=0 wait=120 prog=0.0000），
       所以不能写 prog < 0.999 —— 那会把"正常"也判成"恢复中"。
       只有 prog 落在 (0,1) 中间，或者有恢复倒计时，才算崩防恢复。 */
    if (g_st.gdw > 0.5f) return 1;
    return (g_st.prog > 0.01f && g_st.prog < 0.999f);
}

/* 崩防剩余秒数：等待帧/60 + 填充剩余帧/60 */
static float st_gd_seconds(void) {
    float s = 0.0f;
    if (g_st.gdw > 0.0f) s += g_st.gdw / 60.0f;
    float rate = g_st.gdr;
    if (rate > 0.0001f) {
        float left = 1.0f - g_st.prog;
        if (left < 0.0f) left = 0.0f;
        s += left / (rate * 60.0f);
    }
    return s < 0.0f ? 0.0f : s;
}

static void st_update(int gv, float wait, float prog, float gdw,
                      float gdr, float t98, DWORD now) {
    int prev = g_st.gv, had = g_st.have;

    g_st.wait = wait;
    g_st.prog = prog;
    g_st.gdw  = gdw;
    g_st.gdr  = gdr;
    g_st.t98  = t98;
    g_st.gv   = gv;
    g_st.have = 1;

    if (!had) return;
    if (gv == prev) return;

    int d = gv - prev;
    g_st.lastChange = now;
    if (wait > 1.0f) g_st.interval = wait;

    if (gv == 0 && prev >= g_st.unit * 3) {
        st_fire(L"崩防", now, 1800);
    } else if (d >= g_st.unit) {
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

    int r      = st_remaining();
    int n      = st_cells();
    int gd     = st_guard_down();
    int online = g_st.have;

    Color col = C_DIM;
    if (online) {
        if (r <= 1)      col = C_DANGER;
        else if (r <= 3) col = C_WARN;
        else             col = C_OK;
    }
    Color barCol = gd ? C_DIM : col;

    /* ---- 标题行 ---- */
    {
        const wchar_t *title = !online ? L"非战斗"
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
        } else if (g_st.wait > 0.5f) {
            _snwprintf(s, 40, L"%.1fs", g_st.wait / 60.0f);
            s[39] = 0;
        }
        draw_str(g, s, f_small, RectF(W - PAD - 80.0f, 6.0f, 80.0f, 16.0f),
                 c, StringAlignmentFar, StringAlignmentCenter);
    }

    /* ---- 大数字 ---- */
    {
        wchar_t s[16];
        if (online) { _snwprintf(s, 16, L"%d", r); s[15] = 0; }
        else        { wcscpy(s, L"--"); }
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

    /* ---- 9 格连续填充条 ---- */
    {
        float bw  = W - PAD * 2.0f;
        float gap = 3.0f;
        float cw  = (bw - gap * (n - 1)) / (float)n;
        float y0  = 80.0f, y1 = y0 + 18.0f;
        float part = online ? st_partial() : 0.0f;

        SolidBrush bt(C_TRACK);
        SolidBrush bf(barCol);

        for (int i = 0; i < n; ++i) {
            float x0 = PAD + i * (cw + gap);
            fill_round(g, &bt, RectF(x0, y0, cw, y1 - y0), 3.0f);
            if (!online || gd) continue;   /* 崩防中格挡槽不可用，只留空轨 */
            float f = (i < r) ? 1.0f : ((i == r) ? part : 0.0f);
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

        float left = 1.0f - g_st.prog;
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
            txt = g_hint;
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
        fprintf(g_log, "t_ms,gv,wait,prog,gdwait,gdr,remaining\n");
    }
}

/* 校验一个候选地址是不是玩家对象：GV 合法 + 帧步长双字段相等 */
static int addr_looks_valid(uint64_t a) {
    if (!g_hProc || a < 0x10000) return 0;
    if (!rpm(g_hProc, a + BASE_OFF, g_blk, SPAN)) return 0;
    int32_t gv = *(int32_t *)(g_blk + (0x8190 - BASE_OFF));
    if (gv < 0 || gv > 900 || (gv % 50) != 0) return 0;
    /* +0xB90 不在 9KB 块里（块从 0x5F00 开始），必须单独读 */
    float b[2] = {0, 0};
    if (!rpm(g_hProc, a + 0xB90, b, 8)) return 0;
    if (!(b[0] >= 0.5f && b[0] <= 1.5f) || b[0] != b[1]) return 0;
    return 1;
}

/* 读 guard_addr.txt（hook_player.py 写的），验证通过就用 */
static int try_saved_addr(void) {
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    exe_dir(dir, MAX_PATH);
    _snwprintf(path, MAX_PATH, L"%s\\guard_addr.txt", dir);
    path[MAX_PATH - 1] = 0;
    FILE *f = _wfopen(path, L"r");
    if (!f) return 0;
    char line[64] = {0};
    if (!fgets(line, sizeof(line), f)) { fclose(f); return 0; }
    fclose(f);
    uint64_t a = (uint64_t)_strtoui64(line, NULL, 0);
    if (!a || !addr_looks_valid(a)) return 0;
    g_base = a;
    g_readAddr = a + BASE_OFF;
    wcscpy(g_hint, L"使用已保存地址");
    open_log_if_needed();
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
        wcscpy(g_hint, L"已连接游戏，正在定位玩家…");
        if (try_saved_addr()) return;
        start_scan();
    }
}

static void drop_process(void) {
    join_scan();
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
        int gv; float wait, prog, gdw, gdr, t98;
        demo_read(&gv, &wait, &prog, &gdw, &gdr, &t98);
        g_st.have = 1;
        st_update(gv, wait, prog, gdw, gdr, t98, now);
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

    /* 扫描结果回收 */
    if (g_scan_state == 2) {
        int64_t b = InterlockedExchange64(&g_scan_base, 0);
        if (b > 0) {
            g_base = (uint64_t)b;
            g_readAddr = g_base + BASE_OFF;
            g_baseLostSince = 0;
            wcscpy(g_hint, L"");
            open_log_if_needed();
        }
        g_scan_state = 0;
        if (g_scanThread) { CloseHandle(g_scanThread); g_scanThread = NULL; }
    } else if (g_scan_state == 3) {
        g_scan_state = 0;
        if (g_scanThread) { CloseHandle(g_scanThread); g_scanThread = NULL; }
        wcscpy(g_hint, L"未找到玩家 · 按 F8 重试");
    }

    if (g_base == 0) {
        if (g_scan_state == 0 && (now - g_lastScanStart) > 3000) start_scan();
        if (g_scan_state == 1) {
            _snwprintf(g_hint, 96, L"正在定位玩家…  %d%%", (int)g_scan_pct);
            g_hint[95] = 0;
        }
        render();
        return;
    }

    /* 读字段 */
    if (!rpm(g_hProc, g_readAddr, g_blk, SPAN)) {
        if (g_baseLostSince == 0) g_baseLostSince = now;
        if (now - g_baseLostSince > 1500) {
            /* 游戏可能已重启 / 对象已释放 → 自动重抓 */
            drop_process();
        }
        wcscpy(g_hint, L"读取失败，正在重连…");
        render();
        return;
    }

    int   gv   = *(int32_t *)(g_blk + O_GV);
    float wait = *(float *)(g_blk + O_WAIT);
    float prog = *(float *)(g_blk + O_PROG);
    float gdw  = *(float *)(g_blk + O_GDW);
    float gdr  = *(float *)(g_blk + O_GDR);
    float t98  = *(float *)(g_blk + O_T98);

    wait = fin(wait, 0.0f);
    prog = fin(prog, 1.0f);
    gdw  = fin(gdw, 0.0f);
    gdr  = fin(gdr, 0.0f);
    t98  = fin(t98, 0.0f);

    if (gv >= -100 && gv <= g_st.max + g_st.unit) {
        g_baseLostSince = 0;
        wcscpy(g_hint, L"");
        if (g_freeze && g_debug) {
            int32_t f = g_freezeGv;
            wpm(g_hProc, g_readAddr + O_GV, &f, 4);
            gv = g_freezeGv;
        }
        st_update(gv, wait, prog, gdw, gdr, t98, now);
        if (g_log) {
            fprintf(g_log, "%lu,%d,%.2f,%.4f,%.2f,%.6f,%d\n",
                    (unsigned long)now, gv, wait, prog, gdw, gdr, st_remaining());
            fflush(g_log);
        }
    } else {
        if (g_baseLostSince == 0) g_baseLostSince = now;
        if (now - g_baseLostSince > 2000) {
            g_base = 0;
            g_readAddr = 0;
            g_st.have = 0;
            g_lastScanStart = 0;
            start_scan();
            wcscpy(g_hint, L"基址已失效，正在重抓…");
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
            g_lastScanStart = 0;
            join_scan();
            start_scan();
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
                fprintf(g_log, "#MARK,%lu,%d\n",
                        (unsigned long)GetTickCount(), g_st.have ? g_st.gv : -1);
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
        else if (wp == VK_F7) SendMessageW(h, WM_HOTKEY, HOTKEY_CT, 0);
        else if (wp == VK_F8) SendMessageW(h, WM_HOTKEY, HOTKEY_REGRAB, 0);
        else if (wp == VK_F5) SendMessageW(h, WM_HOTKEY, HOTKEY_FREEZE, 0);
        else if (wp == VK_F6) SendMessageW(h, WM_HOTKEY, HOTKEY_RESET, 0);
        else if (wp == VK_F10) SendMessageW(h, WM_HOTKEY, HOTKEY_TOP, 0);
        else if (wp == VK_F4) SendMessageW(h, WM_HOTKEY, HOTKEY_MARK, 0);
        return 0;

    case WM_DESTROY:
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
    g_st.max      = DEF_MAX;
    g_st.unit     = DEF_UNIT;
    g_st.prog     = 1.0f;
    g_st.interval = 120.0f;
    g_st.have     = 0;

    parse_args();
    load_cfg();

    if (!init_gdi()) return 1;
    init_fonts();
    if (!create_window()) return 1;

    RegisterHotKey(g_hwnd, HOTKEY_CT,     MOD_NOREPEAT, VK_F7);
    RegisterHotKey(g_hwnd, HOTKEY_REGRAB, MOD_NOREPEAT, VK_F8);
    RegisterHotKey(g_hwnd, HOTKEY_QUIT,   MOD_NOREPEAT, VK_F9);
    RegisterHotKey(g_hwnd, HOTKEY_FREEZE, MOD_NOREPEAT, VK_F5);
    RegisterHotKey(g_hwnd, HOTKEY_RESET,  MOD_NOREPEAT, VK_F6);
    RegisterHotKey(g_hwnd, HOTKEY_TOP,    MOD_NOREPEAT, VK_F10);
    RegisterHotKey(g_hwnd, HOTKEY_MARK,   MOD_NOREPEAT, VK_F4);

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
