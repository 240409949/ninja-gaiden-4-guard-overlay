# Ninja Gaiden 4 — Guard Counter HUD

叠在游戏窗口上的半透明面板，实时显示还能挡几下。

> Win32 overlay for *Ninja Gaiden 4* that shows the hidden guard gauge as remaining blocks.

[![build](https://github.com/240409949/ninja-gaiden-4-guard-overlay/actions/workflows/build.yml/badge.svg)](https://github.com/240409949/ninja-gaiden-4-guard-overlay/actions/workflows/build.yml)

![预览](assets/preview.png)

## 下载

到 [Releases](../../releases) 下载 `NG4GuardHUD.exe`。单文件，无需安装任何依赖。

## 用法

1. 启动游戏，**加载进关卡**
2. 双击 `NG4GuardHUD.exe`
3. 面板提示「格挡一次以定位」时，**格挡一次**——之后一直有效，换关卡会自动跟上

不需要配置文件，也不会生成日志（除非加 `--log`）。

运行期间在游戏代码里保持一个 13 字节的跳转（用来读取当前玩家指针），退出时自动还原。这个跳转只是把寄存器多存一份，再执行原来的指令，不改变游戏逻辑。

| 操作 | 说明 |
|---|---|
| 左键拖动 | 移动面板 |
| `F4` | 在日志里打标记（配合 `--log`） |
| `F5` | 冻结 / 解冻格挡值（需 `--debug`） |
| `F6` | 格挡值归零（需 `--debug`） |
| `F7` | 鼠标穿透开关 |
| `F8` | 重新扫描玩家对象（读档 / 换关卡后） |
| `F9` | 退出 |
| `F10` | 置顶开关 |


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

运行时参数：`--demo`（合成数据看界面）、`--log`（写 CSV）、`--addr 0x...`（指定玩家地址，跳过定位）、`--debug`（额外开启冻结/归零热键）、`--target xx.exe`（换目标进程）。

`tools/` 下是分析用的工具：静态反汇编、函数边界、差分扫描，以及 `hook_player.py`（下钩子抓玩家地址，抓到即还原）。

## 说明

读游戏内存；定位玩家时在代码段写入 13 字节的跳转，运行期间保持，退出时还原（不改游戏文件，不注入 DLL）。仅供单人离线游玩使用。游戏更新后指令可能变化，此时会提示「游戏版本不匹配」而不是乱写。

## License

[MIT](LICENSE)
