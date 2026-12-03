# Ninja Gaiden 4 — Guard Counter HUD

叠在游戏窗口上的半透明小面板，实时显示**「这一套防御还能挡几下」**。

游戏里格挡槽是隐藏的，只能靠手感猜。这个工具直接读进程内存里的格挡值，换算成剩余次数画出来。

> A lightweight Win32 overlay for *Ninja Gaiden 4* that shows the hidden guard gauge as "how many hits you can still block". No Cheat Engine, no DLL injection, no file patching.

![预览](docs/preview.png)

## 快速开始

1. 到 [Releases](../../releases) 下载 `NG4GuardHUD.exe`
2. 启动游戏并**加载进关卡**（标题界面没有玩家对象）
3. 双击 exe

首次启动自己扫描玩家对象，通常 1～3 秒。单文件、`/MT` 静态链接，只依赖系统 DLL，不需要 Python / .NET / 运行库。

| 操作 | 说明 |
|---|---|
| 左键拖动 | 移动面板 |
| `F7` | 鼠标穿透开关（全局热键，穿透时也能按） |
| `F8` | 重新扫描玩家对象（读档 / 换关卡后） |
| `F9` | 退出 |

## 界面

- **大数字**：还能完整挡几下
- **9 个格子**：每格 100 点。最后一格连续填充，随恢复从左往右慢慢长出来
- **崩防时**：标题变红「崩防中」，格子只留空轨，下方红色细条从右往左退，右上角显示还有几秒能操作
- 绿 = 充足，橙 = 吃紧，红 = 濒临崩防

## 原理

只读玩家对象的 6 个字段，一次 `ReadProcessMemory` 读 9 KB：

| 偏移 | 类型 | 含义 |
|---|---|---|
| `+0x8190` | `int32` | 格挡值 GV。`0` = 满，`900` = 耗尽 |
| `+0x8194` | `float` | 距下次变化的倒计时（帧） |
| `+0x5F34` | `float` | 崩防恢复进度 `0..1` |
| `+0x5F38` | `float` | 崩防恢复前剩余等待帧 |
| `+0x5F3C` | `float` | 崩防填充速率 |
| `+0x6C98` | `float` | 崩防判定冷却 |

```
还能挡几次 = (900 − GV) / 100
```

每次格挡扣 50 / 100 / 150（弱攻击 / 普通 / 强攻击），崩防扣 200；按住防御时回充倒计时被游戏冻结。完整反汇编证据、全部 6 个写入点、以及踩过的坑都在 **[docs/REVERSE_ENGINEERING.md](docs/REVERSE_ENGINEERING.md)**。

## 构建

```bat
build.bat
```

需要 MSVC x64（VS2015~2022）+ Windows 10/11 SDK，脚本自己找路径，不需要 `vcvarsall.bat`。

运行时参数：`--demo`（合成数据看界面）、`--log`（写 CSV）、`--target xx.exe`（换目标进程）。

`tools/` 下是逆向用的静态分析脚本（反汇编、交叉引用、字符串索引、函数边界），用法见 docs。仓库**不包含任何游戏文件**。

## 常见问题

**要装 Cheat Engine 吗？** 不用，全部走 `ReadProcessMemory`。

**重启游戏基址变了？** 会自己重扫，失效持续 2 秒后自动重新定位，也可以按 `F8`。

**会不会内存泄漏？** 不会。热路径零分配，扫描线程一次性 `VirtualAlloc` / `VirtualFree`，句柄退出时全关。

**游戏更新后还能用吗？** 偏移大概率失效，需要重新逆向。

## 免责声明

仅供**单人离线**游玩时查看自己看不到的数值。不写游戏内存、不注入 DLL、不改游戏文件、不绕过任何反作弊、不联机使用。不包含也不分发任何游戏资源。使用风险自负。

## License

[MIT](LICENSE)
