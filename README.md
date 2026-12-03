# Ninja Gaiden 4 — Guard Counter HUD

一个叠在游戏窗口上的半透明小面板，实时显示**「这一套防御还能挡几下」**。

游戏里没有这个 UI —— 格挡槽是隐藏的，你只能靠手感猜。这个工具直接读游戏进程内存里的格挡值，换算成剩余次数画出来。

> A lightweight Win32 overlay for *Ninja Gaiden 4* that shows the hidden guard gauge as "how many hits you can still block", read straight from process memory. No Cheat Engine, no DLL injection, no game file modification.

![预览](docs/preview.png)

---

## 快速开始

1. 到 [Releases](../../releases) 下载 `NG4GuardHUD.exe`
2. 启动游戏，进入存档（**必须已经加载进关卡**，标题界面没有玩家对象）
3. 双击 `NG4GuardHUD.exe`

第一次启动会自己扫描玩家对象，正常 1～3 秒内从「正在定位玩家…」变成数字。找不到就按 `F8` 重试。

单文件、`/MT` 静态链接，只依赖系统自带的 `USER32 / GDI32 / GDI+ / SHELL32`。不需要装 Python、不需要 .NET、不需要运行库。

## 操作

| 操作 | 说明 |
|---|---|
| 左键拖动 | 移动面板 |
| `F7` | 鼠标穿透开关（开着时点不到面板，也不会挡游戏点击） |
| `F8` | 重新扫描玩家对象（换关卡 / 读档后基址变了就用这个） |
| `F9` | 退出 |
| `ESC` | 退出（面板有焦点时） |

热键走 `RegisterHotKey` 全局注册，**开着鼠标穿透也照样能按**。

## 界面怎么读

- **大数字**：还能完整挡几下
- **9 个格子**：每格 100 点格挡值。最后一格是**连续填充**的 —— 下一格会随着恢复从左往右慢慢长出来，不是突然跳一格
- **右上角倒计时**：距离下一次变化还有多久（秒）
- **崩防时**：标题变红「崩防中」，大数字转灰，格子只留空轨，下方出现红色细条**从右往左退**，右上是「还有几秒能操作」
- 左下角平时显示 `GV 当前值 / 900`，有事件时短暂显示 `格挡 +100`、`崩防` 等

颜色：绿 = 充足，橙 = 吃紧，红 = 濒临崩防。

---

## 原理

### 字段

玩家对象偏移（本工具只读，不写）：

| 偏移 | 类型 | 含义 |
|---|---|---|
| `+0x8190` | `int32` | **格挡值 GV**。`0` = 满（9 次），`900` = 耗尽 |
| `+0x8194` | `float` | 距下次 GV 变化的倒计时（帧，60 fps） |
| `+0x5F34` | `float` | 崩防恢复进度 `0..1` |
| `+0x5F38` | `float` | 崩防恢复前的剩余等待帧 |
| `+0x5F3C` | `float` | 崩防填充速率（每帧增量） |
| `+0x6C98` | `float` | 崩防判定冷却计时器 |

```
还能挡几次 = (900 − GV) / 100
```

一次 `ReadProcessMemory` 读 `player+0x5F00` 起 `0x2400` 字节，所有字段一次拿全，1000 Hz 都毫无压力。

### 行为规则（反汇编 + 实测确认）

**每次格挡扣多少**（`exe+0x55935E`）

```
[r14+0x164] == 0 或 0x11   → ebx = 50      ← 弱攻击 / 远程弹
其它                        → ebx = 100
[r14+0x198] & 0x200000      → ebx += ebx/2 → 150   ← 强攻击
add [rsi+0x8190], ebx
```

不是固定 100。所以会出现 `850` 这种非整百的 GV。

**崩防怎么触发**（`exe+0x559511`）

```
55961F  cmp  byte ptr [rbp-0x40], 0     ; GV 已达阈值
55962E  je   55992E                     ; 0 → 普通格挡，只把 +0x6C98 抬到 10.0
559648  add  dword [rsi+0x8190], -200   ; 崩防代价 GV −200
559657  mov  [rsi+0x8190], 0            ; 只有不足 200 才钳到 0
```

不是「第 10 次必崩」，而是**GV 到阈值后再挨一下**。`+0x6C98` 是防连锁的冷却（崩防 5 秒、普通格挡 10 秒）。

**按住防御为什么不回升**（`exe+0x561F80`）

```
562988  mov  edx, 0x15
56298D  call 0xa1e60          ; 查询是否处于防御姿态（状态 ID 21）
562994  jne  5629E3           ; 是 → 直接返回，倒计时完全不递减
562996  vsubss ... [rsi+0xB90] ; 只有松开防御才递减
```

按住防御时回充倒计时被**彻底冻结**。松手后 3 秒开始，每 2 秒回 100。

**恢复速率**：每格都是恒定 `−100 / 120 帧`，首次等待 180 帧。满 → 空 → 满约 21 秒。

**精防 / 精闪 / 相击**：走 `JUST_GUARD_*` 分支，**不经过** `add [rsi+0x8190]`，完全不消耗格挡值。整个 `.text` 里写 `+0x8190` 只有 6 处，已全部定位。

更完整的逆向过程（含为什么早期所有内存扫描都失败）见 [docs/REVERSE_ENGINEERING.md](docs/REVERSE_ENGINEERING.md)。

---

## 从源码构建

```bat
build.bat
```

需要 MSVC x64（VS2015 / 2017 / 2019 / 2022 任选）+ Windows 10/11 SDK。脚本会自己在常见安装路径里找 `cl.exe` 和最新的 SDK，不需要 `vcvarsall.bat`，不需要管理员权限。

```bat
cl /nologo /O2 /MT /EHsc /DUNICODE /D_UNICODE /W3 /utf-8 src\guard_hud.c /TP ^
   /link /SUBSYSTEM:WINDOWS /OUT:NG4GuardHUD.exe ^
   user32.lib gdi32.lib gdiplus.lib shell32.lib
```

运行时参数：

```
NG4GuardHUD.exe                 正常启动
NG4GuardHUD.exe --demo          不连游戏，用合成数据看界面
NG4GuardHUD.exe --log           额外把采样写成 CSV 到 logs\
NG4GuardHUD.exe --target xx.exe 换目标进程（调试用）
```

Python 参考实现在 `src/guard_hud.py`（tkinter 版，功能一致，方便改逻辑）。

## 逆向工具链

`tools/` 下是分析这个游戏用的脚本，都只读本地 PE 文件，不碰进程：

| 脚本 | 用途 |
|---|---|
| `disasm_static.py` | PE 解析 + 反汇编，自动还原 `[rip+X]` 常量 |
| `xref.py` | 全 `.text` 交叉引用索引：谁引用某字符串 / 谁写某偏移 / 谁调用某函数 |
| `strmap.py` | 从 exe 抽字符串建 RVA 索引（`--grep GUARD_VALUE`） |
| `funcs.py` | 用 `.pdata` 查任意 RVA 所属函数边界 |
| `peek.py` | 读几个字段看一眼 |
| `gv_trace.py` | 高频追踪，GV 一变就整块差分，找同帧联动字段 |

都需要 `pip install capstone`（`peek` / `gv_trace` 还要 `pymem`）。游戏路径用环境变量指定：

```bat
set NG4_EXE=D:\Steam\steamapps\common\NINJAGAIDEN4\NINJAGAIDEN4-Steam.exe
python tools\disasm_static.py --dump 0x55935E 0x180
```

或把路径写进 `tools/game_path.txt`（一行，完整路径）。

> 仓库**不包含**任何游戏文件。工具需要你自己指向本机的那一份。

---

## 常见问题

**要装 Cheat Engine 吗？**
不用。读写全部走 `ReadProcessMemory`，CE 一次都没用到。

**重启游戏后基址变了怎么办？**
exe 会自己重新扫。扫描条件是「存在一对相邻 float 且都落在 `0.5~1.5`」→ 再过 8 重校验：GV 是 50 的倍数、HP > 0、`+0x1180` 浮点合法、`+0x8074` 枚举合法、`+0x6C6C` / `+0x6C98` 在范围内、`+0x144` 武器状态合法、整块 9 KB 可读、对象 16 字节对齐。基址失效持续 2 秒后自动重扫。

**会不会内存泄漏？**
不会。热路径用固定 9 KB 静态缓冲，零分配；扫描线程 `VirtualAlloc` 一次、结束 `VirtualFree`；分层窗口的 DIB 和 GDI+ 对象只在启动时建一次；句柄退出时全关。

**会不会提示「基址失效」但其实没失效？**
旧版有过，原因是拿 `+0xB90`（帧步长）当健康判据 —— 它实测在 `0.0093 ~ 1.0891` 之间跳（8 秒 154 万次采样里 3.8% 越界）。现在只看 GV，并且要求异常**持续 2 秒**才判定，瞬时抖动不会清屏。

**为什么按住防御数字不涨？**
游戏机制。见上面「按住防御为什么不回升」。

**被打之后数字突然回满？**
受击路径不写 GV（6 个写入点里没有受击）。实际是挨打打断了防御姿态、回充重新跑起来，或者触发了重生/换武器/切区域时的整块重置。

**能用在别的游戏吗？**
不能。偏移和判定全是这一版 exe 的。游戏更新后偏移大概率失效。

---

## 免责声明

- 仅供**单人离线**游玩时查看自己看不到的数值，属于客户端侧只读可视化。
- 不修改游戏内存、不注入 DLL、不绕过任何反作弊、不联机使用。
- 不包含、不分发任何游戏文件或资源。
- 使用风险自负。游戏更新、存档损坏、账号问题等与本项目无关。

## License

[MIT](LICENSE)
