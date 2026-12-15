# AutoReverse（自动倒转）

《明日方舟》PC 客户端**卫戍协议（AutoChess）**模式的原生插件。在游戏内提供一个调试台：
读取商店 / 持有 / 场上位置 / 羁绊 / 剩余时间，执行买、卖、装备、移动，并可选地按预设规则循环跑。

宿主是 [ArkFramework](https://github.com/wuyu8512/ArkFramework)，插件以 DLL 形式放进它的 `plugins\` 目录。

> **它不是外挂级自动化。** 默认是干跑（DRY）：所有操作只写日志、一个请求都不发。
> 必须手动勾「真实执行」才会真的动游戏。

> ⚠️ 第三方工具可能违反游戏的用户协议。账号风险由使用者自行承担。

---

## 它做什么 / 不做什么

**会做的四件事**（全部走游戏自身的 UI 请求方法）：

```text
ReqBuyChess(slot, isChoice)        买棋 / 处理三选一
ReqSellOrDestroy(GridPosition)     卖棋 / 销毁装备
ReqEquipItem(equip, target, -1)    装备
ReqShopRefresh() / ReqShopUpgrade() 刷新 / 升商店等级
```

另外会：

- 用宿主提供的 `create_native_hook` 挂 **4 个原生钩子**，并 detour `GlobalInitializerAndUpdater.Update` 把工作放到游戏线程上跑；
- 按**固定内存偏移**读取游戏内部结构（见下方「内存读取」）；
- 在框架根目录写 `ar_step.txt`（崩溃时用于定位卡在哪一句）和读取 `ar_cmd.txt`（文件命令通道）。

**不做的**：不注入代码到新进程、不改网络包、不解密通信、不写游戏文件、不修改账号数据。

### 内存读取

读取方式只有两种，都是被历史崩溃逼出来的：

```text
① 按离线 schema 的固定偏移 + VirtualQuery 边界检查 + memcpy   ← 主要方式
② 按具名字段读取已知简单类型的值                                ← 只读，不遍历
```

**不会**遍历 `AutoChessGameManager` / `AutoChessDataCenter` 的字段（会冻结游戏），
**不会**调用 `il2cpp_type_get_name`。偏移随游戏版本变化，见 [docs/LIMITS.md](docs/LIMITS.md)。

---

## 环境要求

| 项目 | 要求 |
|---|---|
| 系统 | Windows x64 |
| 宿主 | ArkFramework（ABI v1，ImGui 1.91.9b） |
| 游戏 | 明日方舟 PC 客户端，**当前偏移表对应内部构建 48204** |
| 编译 | Zig 0.15.2（推荐）；0.17.1 实测可构建，其余版本未验证 |

游戏版本变化后，偏移可能失效。失效表现为「读到 0 / 读到垃圾」，不会崩溃（有边界检查兜底），但规则会全部判错。

---

## 安装

### 方式一：用 Release 里的 DLL

```text
1. 装好 ArkFramework，确认 ArkFrameworkLoader.exe 能正常加载
2. 把 AutoReverse.dll 复制到框架目录的 plugins\ 下
3. 启动游戏 → 加载框架 → 界面里出现 AutoReverse 页面
```

### 方式二：自己编

```powershell
git clone https://github.com/wuyu8512/ArkFramework.git sdk
cd sdk; .\build.ps1            # 先构建框架，产出 dist\libArkImGui.dll.a

cd ..\AutoReverse
.\build.ps1 -ArkSdk ..\sdk     # 产出 dist\plugins\AutoReverse.dll
```

编译需要 Zig（`winget install zig.zig`）。如果已经有 `libArkImGui.dll.a`，可以跳过框架全量构建：

```powershell
.\build.ps1 -ArkSdk ..\sdk -ArkImGuiLib <path\to\libArkImGui.dll.a>
```

只要编译不要链接（CI 用）：

```powershell
.\build.ps1 -ArkSdk ..\sdk -CompileOnly
```

### 部署

```powershell
.\scripts\install.ps1 -FrameworkDir '<框架目录>'
```

脚本会复制 DLL 并刷新 `LastWriteTime` —— **这是热重载的触发条件**，Windows 复制文件会保留原时间戳，不刷新的话框架认为文件没变。

> 界面里的「文件变化时热重载」是**会话级**勾选。**游戏重启后会重置成关闭**，每次重启都要重新勾。

---

## 第一次使用

1. 进一局卫戍协议。
2. 框架根目录写 `ar_cmd.txt`，内容 `state`，下一 tick 会被消费掉。
3. 日志里应出现：

```text
AR: initialize (abi=1 imgui=19191)
AR: builtin names 43 ids
AR: binding ok manager=... center=... sell=yes
AR: hook installed
```

`binding ... sell=yes` 是关键：卖棋通道找到了。

4. 窗口顶部是绿色 `DRY` —— 此时点任何按钮都只打日志。核对无误后再勾「真实执行」，变红 `LIVE`。

### 数据文件：不需要

**插件自带内嵌名字表，装好就能用，不需要任何外部 CSV。**

历史版本依赖框架根目录的 `chess_names.csv`。现在它变成**可选覆盖**：放了这个文件就用它（可以覆盖成你自己维护的全量表），没放就用内嵌表。两种情况下规则判定完全一致 —— 名字只影响日志和界面里显示中文还是裸 ID。

---

## 功能

### 循环（可选，需显式启动）

| 按钮 | 行为 |
|---|---|
| 一键 A组循环 | 逻各斯 / 黍 的成对买卖 + 精锐部署 |
| 一键 B组循环 | 锏 / 薇薇安娜 / 魔王 / 忍冬 / 仇白 / 装备编排等 11 条规则，需 `coin > 8` |
| 一键 AB组循环 | 先 A 后 B |
| 一键 ABV循环 | AB，但远见（`visiShip`）< 150 时跳过整个 B 组 |
| 停止循环 | 立即停 |

规则细节见 [docs/RULES.md](docs/RULES.md)。

A 组 / B 组的**单步按钮**，以及**商店**、**位置表**、**持有**、**日志**，都默认折叠。
点折叠头展开 —— 平时只留循环按钮、门槛开关和状态行。

### 三选一

买满 3 个同名普通干员后触发。插件按优先级挑一个，并按每张牌的档位决定留着还是卖：

```text
档位 1  有精锐则卖 ：逻各斯 黍 锏 魔王 薇薇安娜
档位 2  拿完就卖   ：忍冬 仇白 缪尔赛思 耶拉 卡涅利安
档位 0  留着       ：装备
```

拿到精锐版永远留着。都不命中就选第一个然后卖掉。

### 手动

默认折叠在「手动操作」里。卖坐标 / 卖 instId / 清多余普通 / 指定装备 —— 每个都是一次点击一个动作，日志写明看到什么、判定成什么、发了什么。

---

## 文件命令

框架根目录放 `ar_cmd.txt`，内容是一个裸 token，下一 tick 被消费并删除。

```text
state            一行摘要（含场地 / 羁绊 / 剩余时间）
choice           三选一状态
dump_shop        商店
dump_owned       持有 + 装备
dump_positions   位置表
bonds            羁绊层数
maps             全部区域矩形 + 逐格归属 + 镜像归一化
right            p0 16..21 × p1 0..20 的区域归属图
tiles            GetTileByPosition（此路不通，参数是线性下标，留档）
instpos          坐标 -> ChessInst 校验
enumop           IsOperationValid 真值表（已证明不可用，留档）
enumvals         读枚举真实 int
buildable=<inst> 定点测 _CheckChessBuildable
need             必要干员判定：各盟约种数 + 每个单位 必要/可卖
legal=<inst>     用 out 判据扫合法落点
deploy=<inst>    部署（自动选格 / 满编自动对调）
move=<inst>,<p0>,<p1>
movesweep=<inst> 逐落点试（判据不可靠，别用）
move_stop
track=<inst> / track_off
sweep            清掉多余普通牌
time             偏移读时间字段
live_on / live_off
sell_on / sell_off  允许 / 禁止真的发卖棋请求（同界面「允许卖棋」）
coin_equip       把装备栏里所有空闲的盟约之币挂到有空槽的干员
loop_a / loop_b / loop_ab / loop_abv / loop_stop
```

---

## 故障排查

| 现象 | 原因 / 处理 |
|---|---|
| 换了 DLL 没生效 | 没勾「文件变化时热重载」；或时间戳没刷新（用 `scripts\install.ps1`） |
| 日志 `create_native_hook failed` | 同一目标被别的插件先占了，关掉其他钩同样回调的插件 |
| 日志 `binding ... sell=no` | 游戏版本变了，方法名没找到，见 docs/LIMITS.md |
| 读到全 0 / 规则全判错 | 游戏构建不是 48204，偏移失效 |
| 游戏卡死 | 看框架根目录 `ar_step.txt`，停在哪个调用就是哪句出问题 |
| 循环不动 | 检查是否 DRY、`coin` 是否满足门槛、`max 刷新` 是否耗尽 |

日志两处：`logs\ArkFramework.log`（带 `AutoReverse:` 前缀，持久）和窗口底部滚动区（最近 240 行）。

---

## 已知限制

见 [docs/LIMITS.md](docs/LIMITS.md)。包含已实机验证与仍未验证的功能清单 —— **发版前请先看这份**。

---

## 构建与文档

```text
src\autoreverse.cpp                唯一编译单元
build.ps1                      Zig/Clang x64 构建
third_party\imgui-1.91.9b\     只 vendor 了 imgui.h / imconfig.h（MIT）
docs\ARCHITECTURE.md           安全边界与历史事故（为什么有这些铁律）
docs\DATA.md                   坐标编码 / 场地布局 / 结构偏移
docs\RULES.md                  A/B 组规则总表
docs\LIMITS.md                 兼容性与未验证清单
docs\DEVELOPMENT.md            后续开发交接
scripts\install.ps1            部署到框架目录
scripts\package.ps1            打 Release zip（DLL + 文档，不含任何 csv）
scripts\refresh-chess-names.py 从公开 gamedata 重拉可选 chess_names.csv
scripts\smoke-test.md          发版前实机验收单
scripts\multiplayer-test.md    多人模式首跑清单（只读核对 → 干跑 → 小步真跑）
```

发版三步：

```powershell
.\build.ps1 -ArkSdk <sdk>      # 1. 产出 dist\plugins\AutoReverse.dll
.\scripts\package.ps1         # 2. 产出 dist\AutoReverse-<版本>-win-x64.zip
git tag -a v1.0.0 -m "..."    # 3. 打 tag，把 zip 挂到 Release
```

---

## 许可

- 本插件：GPL-3.0-or-later（见 [LICENSE](LICENSE)）。
- 编入了 ArkFramework 的 `plugins\common`（`il2cpp_runtime.*`），版权归其作者。ArkFramework 上游声明「插件本身不受框架 GPL 影响」，本仓库仍选择 GPL-3.0 以保持一致。
- Dear ImGui 1.91.9b — MIT。见 [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md)。

**本仓库不包含任何游戏数据文件。** 干员名称仅以识别用短标签形式内嵌，用于日志可读性。

## 致谢

- [ArkFramework](https://github.com/wuyu8512/ArkFramework) —— 插件宿主、IL2CPP 运行时辅助、共享 ImGui
- [Dear ImGui](https://github.com/ocornut/imgui) —— 界面
