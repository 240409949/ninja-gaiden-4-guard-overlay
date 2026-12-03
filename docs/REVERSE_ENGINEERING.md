# 逆向笔记：忍龙 4 的隐藏格挡槽

这篇记录「格挡槽到底存在哪、按什么规则变化」的完整过程。目的是让后来者不用重复踩坑 —— 前面半个月的失败基本都是**方向错了**，不是工具不行。

---

## 0. 结论速查

| 偏移（玩家对象） | 类型 | 含义 |
|---|---|---|
| `+0x8190` | `int32` | 格挡值 GV。`0` 满，`900` 耗尽 |
| `+0x8194` | `float` | 距下次 GV 变化的倒计时（帧） |
| `+0x5F34` | `float` | 崩防恢复进度 `0..1` |
| `+0x5F38` | `float` | 崩防恢复前剩余等待帧 |
| `+0x5F3C` | `float` | 崩防填充速率 |
| `+0x6C98` | `float` | 崩防判定冷却计时器 |

```
还能挡几次 = (900 − GV) / 100
```

---

## 1. 为什么前两周的扫描全失败

早期思路是教科书式的：

1. 站着不动，扫「从 0 慢慢涨到某个上限」的字段
2. 或者崩防后扫「清零，再慢慢回满」

两次都扫出一堆候选，全部是噪声。**因为假设本身就反了。**

真实字段的方向是：

```
满格 = 0        ← 初始值，也是恢复目标
耗尽 = 900      ← 越打越大
```

所以「崩防见底 → 站桩 30 秒 → 满」这个实验里，GV 全程贴在 `0` 附近几乎不动，正好被「值必须明显变化」的过滤器当成静态噪声扔掉。而「从 0 涨到上限」的实验里，GV 确实在涨，但它涨的方向是「消耗」，与「恢复」正好相反，于是又被当成干扰项。

> **教训**：内存扫描的成败取决于「你猜的语义方向」。语义错了，扫得再细也没用。

---

## 2. 换个切入点：从参数名反推字段

游戏用一堆命名参数驱动战斗数值，这些名字以字符串形式躺在 `.rdata` 里。字符串 → `rip` 引用 → 紧跟其后的字段写入，这条链比内存盲扫快一个数量级。

### 2.1 先建字符串索引

```bat
python tools\strmap.py --build
python tools\strmap.py --grep GUARD
```

命中两条关键参数名：

```
0x21561D8  GUARD_VALUE_RECOVERY_START_WAIT
0x2156B08  GUARD_VALUE_RECOVERY_WAIT
```

光看名字就能确定三件事：格挡值有个「值」（value）、会「恢复」（recovery）、恢复前有个「起始等待」（start wait）。

### 2.2 找谁引用了这两个字符串

```bat
python tools\xref.py --to 0x21561D8
```

各只有 1 处引用：

```
exe+0x559379   lea rdx, [rip+...]        ; GUARD_VALUE_RECOVERY_START_WAIT
exe+0x5629B0   lea rdx, [rip+...]        ; GUARD_VALUE_RECOVERY_WAIT
```

两处都在「读参数 → 算帧数 → 写字段」的模式里，于是顺着往下看几条指令就撞上了目标。

### 2.3 定位函数边界

不要用「向前找 `CC CC` 填充」这种土办法 —— 编译器会在函数中间塞对齐填充。正确做法是读 `.pdata` 的 `RUNTIME_FUNCTION` 表（每项 12 字节：`BeginAddress / EndAddress / UnwindInfoAddress`），它给出精确的函数边界。

```bat
python tools\funcs.py --at 0x559379
#   RVA 0x55935E 属于函数 0x55935E ~ 0x559511 （大小 0x1B3）
```

---

## 3. 字段定案

### 3.1 格挡消耗（函数 `0x55935E`）

```asm
exe+55935E  ...                              ; 函数头
exe+559379  lea  rdx, "GUARD_VALUE_RECOVERY_START_WAIT"
...
exe+559392  call 0x625df0                    ; 取参数值（秒）
exe+5593A0  vmulss xmm0, xmm0, 60.0          ; 秒 → 帧
...
            ; 计算本次消耗 ebx
exe+55944x  cmp  dword [r14+0x164], 0
            je   weak
            cmp  dword [r14+0x164], 0x11
            je   weak
            mov  ebx, 100
            jmp  add
weak:       mov  ebx, 50
add:        test dword [r14+0x198], 0x200000
            jz   out
            add  ebx, ebx / 2                ; 强攻击 ×1.5 → 150
out:
exe+559463  add  dword [rsi+0x8190], ebx     ; ← 唯一的"消耗"写入点
exe+559469  cmp  dword [rsi+0x8190], r15d    ; 与阈值比较
```

`[r14+0x164]` 是攻击类型枚举：`0` 和 `0x11` 走 50，其余 100。`[r14+0x198]` 的 `0x200000` 位是「强攻击」标记。

所以 GV 不是恒定步进的 —— 会停在 `850`、`750` 这种非整百值上。

### 3.2 上限 900 的反证

函数 `0x5D1323` 里：

```asm
exe+5D1DE9  lea  eax, [rdi-0x64]             ; 上限 - 100
exe+5D1DEx  cmp  [rsi+0x8190], eax
exe+5D1DFx  jl   normal_hit
            lea  rax, "wp20_guard_hit_large" ; ← 满格受击专用音效/特效
```

`rdi` 就是 900（上限）。即：**当 GV ≥ 800 时再吃一次格挡，走 `guard_hit_large` 分支** —— 这也解释了武器上出现的裂痕特效。

### 3.3 自动恢复（函数 `0x561F80`）

```asm
exe+562970  ...
exe+562988  mov  edx, 0x15
exe+56298D  call 0xa1e60                     ; 查询状态 ID 21（防御姿态）
exe+562994  jne  5629E3                      ; ← 是防御姿态 → 直接返回
exe+562996  vsubss xmm0, [rsi+0xB90]         ; 只有松手才递减倒计时
...
exe+5629B0  lea  rdx, "GUARD_VALUE_RECOVERY_WAIT"
exe+5629BC  mov  eax, [rsi+0x8190]
exe+5629Cx  add  eax, -0x64                  ; −100
exe+5629Cx  mov  [rsi+0x8190], eax
exe+5629Cx  test eax, eax
exe+5629Cx  jg   done
exe+5629Cx  mov  [rsi+0x8190], r12d          ; r12d = 0，钳到满
exe+5629Cx  vmulss xmm1, xmm0, xmm9
exe+5629Cx  vmovss [rsi+0x8194], xmm1        ; 重置倒计时
```

**这就是「按住防御不回升」的根因**：`call 0xa1e60(rsi, 0x15)` 返回真时直接 `jne` 跳过整个递减逻辑，倒计时被彻底冻结。

### 3.4 崩防（函数 `0x559511`）

```asm
exe+55961F  cmp  byte ptr [rbp-0x40], 0      ; GV 已达阈值的标志
exe+55962E  je   55992E                      ; 0 → 普通格挡
exe+559648  add  dword [rsi+0x8190], -200    ; ← 崩防代价 −200
exe+559657  mov  dword [rsi+0x8190], 0       ; 不足 200 才钳到 0
```

不是「挡满 9 次必崩」。是 **GV 到阈值后再挨一下**，代价 −200（不是清零）。`+0x6C98` 是防连锁冷却：崩防抬到 5 秒、普通格挡抬到 10 秒。

### 3.5 崩防硬直（`exe+0x1BDBC0` 附近）

```asm
exe+1BDF54  lea  rdx, "EXCEPTIONAL_GUARD_DOWN_RECOVERY_WAIT"
exe+1BDF68  call 0x625df0
exe+1BDF70  vmulss xmm0, xmm0, 60.0          ; 秒 → 帧
exe+1BDF8C  mov  [rdi+0x5F38], xmm0          ; 等待帧数
exe+1BDF7F  mov  [rdi+0x5F3C], 1.0
exe+1BDF94  lea  rdx, "EXCEPTIONAL_GUARD_DOWN_RECOVERY_TIMER"
exe+1BDF99  vmulss xmm1, xmm0, 60.0
exe+1BDFAD  cmp  xmm1, 1.0
            jbe  skip
            mov  eax, 1.0
            divss eax, xmm1
            mov  [rdi+0x5F3C], eax           ; 速率 = 1 / (TIMER × 60)
exe+1BDF5B  mov  [rdi+0x5F34], 0             ; 进度清零
```

每帧推进（`exe+0x136C36`）：

```asm
exe+136C36  vmovss xmm2, [rdi+0xD68]         ; 帧步长 dt
exe+136C3E  vmovss xmm0, [rdi+0x5F38]
exe+136C4A  vsubss xmm0, xmm0, xmm2
            vmovss [rdi+0x5F38], xmm0
exe+136C5E  ja   skip                        ; 还在等待 → 跳过
exe+136C67  vmovss xmm1, [rdi+0x5F34]        ; 进度 0..1
exe+136C76  vmulss xmm0, xmm2, [rdi+0x5F3C]
exe+136C82  vaddss xmm1, xmm1, xmm0
            vmovss [rdi+0x5F34], xmm1
exe+136C91  ; 钳制到 1.0
```

**这是最划算的一组字段**：不用知道 `EXCEPTIONAL_GUARD_DOWN_RECOVERY_WAIT` 具体是几秒，直接读 `+0x5F38` 和 `+0x5F34` 就能算出「还剩几秒能操作」：

```
剩余秒数 = 0x5F38 / 60 + (1 − 0x5F34) / (0x5F3C × 60)
```

---

## 4. 全部 6 个写入点

全 `.text` 里 `[reg+0x8190]` 只有 **21 处引用、6 处写入**。穷举完就不会再有「神秘回满」的疑问：

| # | 地址 | 指令 | 语义 |
|---|---|---|---|
| 1 | `0x559463` | `add [rsi+0x8190], ebx` | 格挡消耗 +50/+100/+150 |
| 2 | `0x559648` | `add dword [rsi+0x8190], -200` | 崩防代价 |
| 3 | `0x559657` | `mov dword [rsi+0x8190], 0` | 崩防钳零（仅当不足 200） |
| 4 | `0x5629BC` | `mov [rsi+0x8190], eax` | 自动恢复 −100 |
| 5 | `0x5629DC` | `mov [rsi+0x8190], r12d` | 自动恢复钳零 |
| 6 | `0x5566F5` | `mov [rbx+0x8190], r13d` | 整块重置（重生 / 换武器 / 切区域） |

**受击路径不写 GV。** 所以「挨打后好像直接回满」不是受击改的，更可能是挨打打断防御姿态让回充跑起来，或者触发了第 6 点。

精防 / 精闪 / 相击走 `JUST_GUARD_*` 分支，**不经过**这 6 处任何一处，完全不消耗格挡值。

---

## 5. 时间参数

| 参数名 | 作用 | 换算 |
|---|---|---|
| `GUARD_VALUE_RECOVERY_START_WAIT` | 松手后首次回充等待 | 180 帧 = 3 s |
| `GUARD_VALUE_RECOVERY_WAIT` | 之后每次回充间隔 | 120 帧 = 2 s |
| `EXCEPTIONAL_GUARD_DOWN_RECOVERY_WAIT` | 崩防后开始恢复的等待 | 读 `+0x5F38` |
| `EXCEPTIONAL_GUARD_DOWN_RECOVERY_TIMER` | 崩防恢复总时长 | 读 `+0x5F3C` |

每格恢复速率**完全一致**：恒定 `−100 / 120 帧`。满 → 空 → 满约 21 秒。

---

## 6. 踩过的坑

**1. 别用 `+0xB90` 做健康检查。**
它是**帧步长**，不是常量。8 秒 154 万次采样，取值范围 `0.0093 ~ 1.0891`，约 3.8% 的采样落在 `0.5~1.5` 之外（顿帧、暂停恢复、加载）。拿它做「基址是否有效」的判据会疯狂误报。

**2. NaN 会毁掉所有范围校验。**
`NaN` 参与任何比较都返回 `False`，所以 `if (!(x >= -60 && x <= 600)) reject;` 这种写法遇到 NaN 会**永久**判为越界。读到 float 先做 `isfinite` 清洗。

**3. 反汇编起点必须落在指令边界上。**
从一个指令中间开始 dump 会得到 `add al, 0xe6` 这种垃圾。先 `funcs.py --at` 拿精确函数起点。

**4. `--callers` 查不到不代表没人调。**
战斗函数大量走 vtable / 状态机间接分发，`E8/E9 rel32` 扫不到。这时从**写入点自身的上下文**切入更有效。

**5. `.exe` 是加密的，`.org` 才是明文。**
Steam 版 `.exe` 加了壳，静态反汇编全是垃圾。用 Steamless 之类的工具解出来的 `.org` 明文 PE，RVA 与运行时**逐字节一致**，可以直接按 RVA 反汇编。（本项目不提供任何游戏文件。）

---

## 7. 复现步骤

```bat
:: 1) 指向你的游戏 exe
set NG4_EXE=D:\Steam\steamapps\common\NINJAGAIDEN4\NINJAGAIDEN4-Steam.exe

:: 2) 建字符串索引，找参数名
python tools\strmap.py --build
python tools\strmap.py --grep GUARD

:: 3) 查引用
python tools\xref.py --to 0x21561D8

:: 4) 定位函数并反汇编
python tools\funcs.py --at 0x559379
python tools\disasm_static.py --dump 0x55935E 0x1B3

:: 5) 穷举字段读写点
python tools\xref.py --field 0x8190 --write
```

运行时验证用 `tools\peek.py`（读一眼）或 `tools\gv_trace.py`（高频差分，GV 一变就整块比对，找同帧联动的字段）。

---

## 8. 仍未解

- `ebx = 50` 分支里 `[r14+0x164] == 0x11` 具体对应哪种攻击（推测是远程弹）
- `+0x6C6C` 与 `+0x8194` 的关系：实测两者取值不同步，`0x6C6C` 可能是更底层的恢复计时
- 第 6 个写入点（`0x5566F5`）的完整触发条件，只确认它紧邻 `[+0x6D08] = 90.0` 的初始化，推测是重生流程
