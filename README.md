# Ninja Gaiden 4 — Guard Counter HUD

叠在游戏窗口上的半透明面板，实时显示还能挡几下。

> Win32 overlay for *Ninja Gaiden 4* that shows the hidden guard gauge as remaining blocks.

[![build](https://github.com/240409949/ninja-gaiden-4-guard-overlay/actions/workflows/build.yml/badge.svg)](https://github.com/240409949/ninja-gaiden-4-guard-overlay/actions/workflows/build.yml)

![预览](assets/preview.png)

## 下载

到 [Releases](../../releases) 下载 `NG4GuardHUD.exe`。单文件，无需安装任何依赖。

## 用法

1. 启动游戏，**加载进关卡**（标题界面没有玩家对象）
2. 双击 `NG4GuardHUD.exe`

首次启动会自己定位玩家对象，通常 1～3 秒。

**如果一直显示「未找到玩家」**（签名扫描在某些内存布局下会撞到空壳对象），用钩子工具直接抓一次地址：

```bat
python tools\hook_player.py --wait 20
```

运行后**举盾挨一下**，它会打印玩家对象地址并写入 `guard_addr.txt`。之后 HUD 启动会优先读这个文件，不再扫描。

| 操作 | 说明 |
|---|---|
| 左键拖动 | 移动面板 |
| `F7` | 鼠标穿透开关 |
| `F8` | 重新扫描玩家对象（读档 / 换关卡后） |
| `F10` | 置顶开关 |
| `F4` | 在日志里打标记（配合 `--log`） |
| `F5` | 冻结 / 解冻格挡值（需 `--debug`） |
| `F6` | 格挡值归零（需 `--debug`） |
| `F9` | 退出 |

## 界面

- **大数字**：还能完整挡几下
- **9 个格子**：每格 100 点，最后一格随恢复连续填充
- **崩防时**：标题变红，格子清空，下方红条从右往左退，右上角显示剩余秒数
- 绿 = 充足，橙 = 吃紧，红 = 濒临崩防

## 构建

```bat
build.bat
```

需要 MSVC x64（VS2015~2022）和 Windows 10/11 SDK。

运行时参数：`--demo`（合成数据看界面）、`--log`（写 CSV）、`--addr 0x...`（指定玩家地址，跳过扫描）、`--debug`（开启内存写入，用于调试）、`--target xx.exe`（换目标进程）。

`tools/` 下是分析用的工具：静态反汇编、函数边界、差分扫描，以及 `hook_player.py`（下钩子抓玩家地址，抓到即还原）。

## 说明

只读游戏内存，不写入、不注入 DLL、不修改游戏文件。仅供单人离线游玩使用。游戏更新后偏移可能失效，需要重新定位。

## License

[MIT](LICENSE)
