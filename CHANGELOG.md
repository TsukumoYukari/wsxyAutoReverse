# 变更记录

## 1.0.6 — 2026-12-17

- **修正：艾雅法拉归 B 组，不是 A 组。** 规则挪进 `b_rules` 2b.（薇薇安娜后面）：
  吃 `coin > 8` 门槛，走 B 组 `buy` lambda（装备栏满拦截 / 备战席腾位同 B 组）；
  1.0.4 里错放在 A 组（无 coin>8 门槛、排在诗怀雅和云迹之间）。
- 界面：勾选框改名「艾雅法拉」；「艾雅法拉精锐上限」提示改成 B 组 2b.；
  单步按钮从 A 组面板挪到 B 组面板（「2b. 买 艾雅法拉」）；
  三选一优先级表加一条（薇薇安娜后面）；干跑体检行改成 `2b. 艾雅法拉`。

## 1.0.5 — 2026-12-17

- 把「买卖策略」栏从 C 组分支解耦后并回主分支：表驱动 `kSellPolicies`（6 张卡：
  逻各斯 / 锏 / 黍 / 诗怀雅 / 忍冬 / 仇白），四档策略 1 立即卖 / 2 卖精锐 /
  3 卖普通 / 4 三合一卖精锐。界面新增「买卖策略（买入后怎么卖）」折叠栏，
  受开关控制的卡（忍冬 / 仇白）在开关 OFF 时下拉置灰。
- 逻辑接线：`a_try_targets` / `swire_coin_step` / `b_rules`（锏 / 忍冬 / 仇白）改吃策略；
  `a_decide` 与 `b_rules` 的「成对卖精锐」只在策略 2 时走；策略 4 在买入回包后
  由 `sell_merged_elite` 卖掉三合一出的精锐（受「允许卖棋」拦）。
- 默认值：逻各斯 2 / 锏 2 / 黍 2 / 诗怀雅 1（保持买完就卖换盟约之币）/ 忍冬 1 / 仇白 1。
- 没有并 C 组循环本身（C 组 / 雪猎 / 角峰仍只在 c-group 分支）。

## 1.0.4 — 2026-12-17

- A 组诗怀雅去掉 `coin > 8` 门槛：A 组本来就无金币门槛，买得起（`coin >= price`）
  就买完立刻卖，拿盟约之币。
- A 组新增 **艾雅法拉**（`chess_char_4_02_a`）：购入逻辑完全套用薇薇安娜 ——
  精锐数 < 上限 且 普通+精锐 < 上限 × 3 就买普通（3 份同名三合一出精锐），
  `coin > 8` 门槛一并照抄。界面新增「艾雅法拉精锐上限」下拉（1~3，默认 1）
  + A 组单步按钮「买 艾雅法拉」。
- 薇薇安娜 / 艾雅法拉变成可选购买项：新增「2. 薇薇安娜」「A 艾雅法拉」两个勾选框
  （默认 ON），不勾选就永远不买（薇薇安娜没勾时拟态物质喂她那条也停）。
- 干跑体检表多一行「A 艾雅法拉」，薇薇安娜那行带上开关状态。

## 1.0.3 — 2026-12-17

- 降低常驻写盘（「带着插件打会卡」的根源）：
  - `ar_step.txt` 改成 **内存映射 512 字节**，每次标记只 memcpy；
    以前每个标记一次 `fopen("wb")` 截断重建 + fwrite + fclose，
    状态刷新 5 次/秒 × 20 个标记 = **100 次文件开写关/秒**，全在游戏主线程。
    内容不变时直接跳过（`g_step_last` 去重），映射失败时回退到旧写法。
  - `poll_flag_commands`：先 `GetFileAttributesA` 探测，文件不存在就不 CreateFile（10 次/秒 → 只剩属性查询）。
  - `shutdown` 时 UnmapViewOfFile + 关映射句柄。
- 修 A 组「随身身份牌 → 云迹」的死循环：云迹装备槽满（2/2）时 `mira_idol_step`
  仍每 tick 重发 `ReqEquipItem` 并 return true，把整个循环卡死；现在槽满就跳过，并套上防重发。
- `mira_idol_step` 整步按「奇迹 < 328」门控：奇迹到了 328（实测 376）连装备判定都不进，
  身份牌留给 C 组（雪猎）。

## 1.0.2 — 2026-12-16

- 修「薇薇安娜上限」语义：界面下拉 = 想要的**精锐个数**（1~3），普通版按合成需要自动攒到
  `上限 × 3` 份（3 份同名三合一，2 份 + 拟态物质也算第三份）。
  之前把上限当成「普通+精锐持有总数」：设 1 时只买 1 个普通，三合一要 3 份、拟态物质要 2 份，
  两条路都够不着 → **一个精锐薇薇安娜都合不出来**（1.0.0 实跑日志已证实）。
- 拟态物质（10.）对薇薇安娜的「已有精锐就跳过」也改成按精锐上限判断。
- 单步按钮「2. 买 薇薇安娜」的持有上限跟着改成 `精锐上限 × 3`。

## 1.0.1 — 2026-12-15

- **补上原生输入保护。** 纯净框架（只装本插件）里，框架 overlay 会一直顶着一行红字
  `NATIVE POLLING INPUT IS NOT PROTECTED` —— 那个适配器（`ArkInputAdapterV1`）以前是
  别的插件（Damage Meter / Stronghold Protocol ACT）注册的，没有它们就没人注册。
  现在本插件自己用框架的 `ark::UnityInput` 挂了一个输入适配器：
  编入 `plugins\common\unity_input.cpp`，`initialize` 里注册，`tick` 里每 250 ms 重试
  直到 IL2CPP 的 Unity 输入层就绪，日志打 `AR: native input adapter ready`。
- 新增 `ark_plugin_can_unload`：循环运行中、或输入钩子还有未释放的按键时拒绝热重载
  （带原因文案）。`docs/LIMITS.md` 的「未实现」去掉这一条。
- 日志：`AR: input adapter registered` / `AR: native input adapter ready — overlay input protected`。

## 1.0.0 — 2026-12-15

首个正式版。相对未发布的 0.2.0：项目更名 + 版本号 0.2.0 → 1.0.0。

### 更名（SanxingLab → AutoReverse / 自动倒转）

```text
项目名      SanxingLab         → AutoReverse（中文名「自动倒转」）
插件 DLL    sanxingLab.dll     → AutoReverse.dll
源码        src\sanxing.cpp    → src\autoreverse.cpp
日志前缀    SanxingLab:   → AutoReverse:   （框架前缀跟着插件名走）
日志行前缀  SX:           → AR:
文件命令    sx_cmd.txt         → ar_cmd.txt
看门狗      sanxing_step.txt   → ar_step.txt
Release 包  AutoReverse-1.0.0-win-x64.zip
```

### 功能

- **A 组新增诗怀雅**（`chess_char_3_27_a`，1202 更新后加入）：买下来立刻卖掉，赚「获得时」
  给的盟约之币；装备栏里空闲的盟约之币全部挂到任意还有装备槽的干员身上。
  新增开关 `A诗怀雅`（默认 ON）与两个单步按钮（买诗怀雅 / 装盟约之币）。
  三选一优先级里诗怀雅排在黍之后，档位 2（拿完就卖）。
- 内嵌名表补 `chess_char_3_27_a = 诗怀雅`。
- 修掉装备栏满导致循环中断的问题（两次实机中断：拟态物质、奥术法阵买入超时）：
  买装备前先看装备栏占用（`buy_blocked_by_equip_hand`），满了就跳过不发请求；
  11. 同构体管理在「总数 > 7」之外，装备栏满且空闲 > 1 时也销毁一颗腾格子；
  6b 不融冰挂不下且栏满时同样只留 1 件；临时挂载的目标顺序改成先挂不会被卖掉的
  （黍 → 逻各斯 → 锏 / 薇薇安娜），挂到马上会被卖的干员身上装备会弹回手里。
- 源码整理：删掉未使用的 `g_switch_food` 开关（第 7 条规则换成可靠怀表后它就没人读了）、
  `class_of()`、`hex_bytes()`；文档里的规则表与新规则对齐。
- 新增 `scripts/multiplayer-test.md`：多人模式首跑清单（只读核对 → 干跑 → 小步真跑 → 刹车）。
- 新增 `scripts/package.ps1`（打 Release zip，拒收 csv/cpp）与
  `scripts/refresh-chess-names.py`（从公开 gamedata 重拉可选 `chess_names.csv`）。
- 薇薇安娜持有上限改为界面下拉（1~3，默认 1）：普通 + 精锐合计达到上限就不再买，
  B 组规则 2 与单步按钮共用同一个值；「切换点」输入框加宽到 110 px。
- **不再需要 `chess_names.csv`。** 显示名改为内嵌表（28 条条目 → 43 个 id），CSV 变为可选覆盖。
  缺失时日志打 `AR: chess_names.csv 不存在，使用内嵌名表（不影响规则判定）`。
- 精锐判定改为纯编号规律 `chess_char_*_a -> _b`（实测 204/204 条升级链接全部符合），
  不再依赖 CSV 的 `upgradeChess` 列。
- `is_elite_id()` 拆分为 `is_char_elite()`，只对干员生效。
  修掉装备金卡（`chess_item_*_e_b`）被误判为「精锐干员」的问题。
- `elite_of()` 加干员前缀保护，不再对装备套用后缀规则
  （装备精锐编号不连续，如 `6_03_e_a -> 6_09_e_b`）。
- 元数据结构精简：移除从未被读取的 `kind` / `price` / `bond` / `elite` 字段。
- 构建脚本改为独立仓库形态：新增 `-ArkSdk` / `-ArkImGuiLib` / `-CompileOnly` 参数，
  移除对 `shop-lab` / `wsxy-sandbox` / `sandbox-probe` 本地构建残留的依赖。
- 源码加 SPDX 头。

## 0.1.0

- 首个可用版本：A / B / AB / ABV 四套循环、三选一处理、精锐部署与对调、
  装备编排、位置表、文件命令通道、`ar_step.txt` 看门狗。
