# 多人模式首跑清单

拿去多人模式测试时照着走。**先只读，确认读的是自己，再开循环。**

## 0. 开跑前

```text
[ ] plugins\AutoReverse.dll = 776,704 B  (1.0.1)
    SHA256 66A4628C566DFB42FD990EBE9F6588F011033D424E7DAEFB6828B4D3DC478602
[ ] 启动游戏 → 进卫戍协议多人模式 → 进准备阶段（能看到商店）
[ ] 插件默认：真实执行 OFF、允许卖棋 OFF —— 先别勾
```

## 1. 只读核对（不动手）

框架根目录放 `ar_cmd.txt`，一次写一个 token。一行发命令：

```powershell
Set-Content -Path '<框架目录>\ar_cmd.txt' -Value 'state' -Encoding ASCII -NoNewline
```

| 写什么 | 看什么 |

| 写什么 | 看什么 |
|---|---|
| `state` | `in_mode=yes`；`player=%d`（座位号）；`areaType=%d`；羁绊 / 剩余时间 |
| `dump_shop` | 5 格 id + price 与屏幕上自己商店一致 |
| `dump_owned` | 只有自己的干员 / 装备，槽位对得上 |
| `dump_positions` | 每个单位解出坐标；备战席在 `(15,0..9)` |
| `bonds` | 迅捷 / 灵巧 / 谢拉格 层数与游戏里一致 |
| `time` | 剩余时间与界面倒计时对得上（误差 < 2 s） |

**任何一条不对就别开循环**，把日志发我：

| 现象 | 说明 |
|---|---|
| `player=-1` | `get_selfPlayerIndex` 没解析出来，多人别开循环 |
| 商店 5 格和屏幕不一样 | `shopDataModel` 指到了别人 | 
| `dump_owned` 出现别人的牌 | 同上，玩家取错了 |
| 时间是负数 / 乱跳 | `forceEndTime` 不是本阶段，成对规则会误判 |

## 2. 干跑（DRY）

```text
[ ] 真实执行 OFF，界面按「一键 AB组循环」
    → 只打日志（[DRY] ...），自己停，买=卖=装=刷新=0
[ ] 日志中文名正常（没有「?」、没有裸 chess_ id）
```

## 3. 真跑（小步走）

```text
1) ar_cmd.txt 写 live_on         （或界面勾「真实执行」）
2) 界面 max 刷新 = 5 → 按「一键 A组循环」
3) 看 A 组动作：诗怀雅买 → 卖 → 挂盟约之币，逻各斯 / 黍
4) ar_cmd.txt 写 loop_stop
5) ar_cmd.txt 写 sell_on          （打开「允许卖棋」）
6) ar_cmd.txt 写 loop_ab          （A 组优先，落空转 B 组）
   出问题马上：loop_stop，再 live_off
```

紧急刹车（任一条立刻生效）：

```text
ar_cmd.txt 写 loop_stop    → 下一 tick 停循环
ar_cmd.txt 写 live_off     → 所有动作退化成日志，不再发任何请求
界面上取消「真实执行」勾选 → 同上
ar_cmd.txt 写 sell_off     → 只禁止卖棋
```

## 4. 这局要重点看的新逻辑

```text
诗怀雅    AR: A循环 买 诗怀雅 slot=2 price=3 coin=19  (诗怀雅：拿盟约之币，买完就卖)
          AR: WATCH +equip inst=469 盟约之币 (chess_item_1_03_e_a)
          AR: [A循环] 卖掉 inst=466 诗怀雅 at (15,7)
          AR: A循环 装 盟约之币 inst=469 -> X inst=270

远见 999  AR: AB循环 远见=999 已满 999 -> A 组不买也不卖 逻各斯 / 黍

薇薇安娜  B 组 2. 最多买到界面「薇薇安娜上限」（默认 1 个），有精锐就不买

6b        AR: AB循环 6b 多余不融冰 inst=374 挂到 逻各斯 inst=437
11.       AR: AB循环 11. 变形同构体空闲 2 颗（总 3），把 inst=400 临时挂到 黍 inst=391

7.        AR: B循环 7. 魔王 inst=383 缺可靠怀表（进阶）1/2
```

## 5. 收尾

把这一局相关日志给我（最近 300 行 `AutoReverse: AR:` 就够）：

```powershell
Select-String -Path 'logs\ArkFramework.log' -Pattern 'AutoReverse: AR:' -Encoding UTF8 |
    Select-Object -Last 300 | ForEach-Object { $_.Line }
```

## 6. 多人模式结论（1.0.0，2026-12-15）

已经跑通：整套循环在多人对局里跑完，`get_selfPlayerIndex` 返回的座位号、
`forceEndTime` 倒计时、服务器拒包都与单人一致。这份清单保留作回归用。

仍未跑到：远见 999、ABV 远见 ≥ 150、装备栏满后的新拦截分支 —— 见
[docs/LIMITS.md](../docs/LIMITS.md) 第三节。
