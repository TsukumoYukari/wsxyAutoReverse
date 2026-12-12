# 数据结构与坐标编码

## 一、GridPosition

```text
GridPosition = 两个 int32 = (p0, p1)
```

场上和备战席是**两套完全不同的编码**，混淆过一次：把备战席单位卖到 `(-2, 0)`，
一个不存在的坐标，服务器直接无视。

### 场上单位

```text
packed = p0 * 65536 + p1
```

```cpp
int p1 = packed & 0xFFFF;
if (p1 >= 0x8000) p1 -= 0x10000;
int p0 = (packed - p1) / 65536;   // 不要用 >> 16，负数会被符号扩展
```

### 备战席 / 装备栏

`packed` **是负的槽位下标**，不是坐标。真实坐标要去
`AutoChessMapAreaManager.charHandGrids` / `equipHandGrids` 按这个下标取：

```text
index = -packed              // packed = 0 表示 index 0
坐标  = charHandGrids[index]  (干员)
        equipHandGrids[index] (装备)
```

实测：

```text
charHandGrids   count=10   (15,9) (15,8) ... (15,0)
equipHandGrids  count=5    (16,8) (16,7) (16,6) (16,5) (16,4)
```

所以 `packed=-2` 的单位在 `(15, 7)`，不在 `(-2, 0)`。

### 只读校验

`AutoChessPlayerOpManager.CanSellOrDestroy(GridPosition)` 是纯查询，可用来验证坐标解对没有。
实测：备战席 12 个全部 YES，场上 9 个全部 no（场上单位本来就不可卖）。

## 二、场地布局：运行时读，零坐标常量

插件里没有任何硬编码格子坐标，全部由两个运行时调用推出：

```text
GetPlayerBattleArea(playerIndex)  -> areaType
   31..34 = BOSS 四象限；25..28 = SELF
GetAreaRects(areaType)            -> List<Rect>
   跳过 w == 0 && h == 0 的退化矩形
   Rect.x = p0, Rect.y = p1, w/h = 两个方向的范围
   → 展开成 state.battle_cells
```

实测 `areaType=31` → 32 格；`areaType=25` → 32 格。32 格 = 矩形 `(p0=17, p1=2, w=4, h=8)` 展开。

**左右半边 p0 相同，只有 p1 换带。** 右半边 `flip=YES`，归一化 `p1' = 20 - p1`、`p0' = p0 - 15`。
日常不需要镜像公式 —— 用矩形 + buildable 判据就够。

## 三、合法落点判据

```cpp
_CheckChessBuildable(ChessInst inst, GridPosition cell, out GridPosition adjusted)
```

返回值恒为 true。看 `adjusted`：等于请求格 → 合法；否则被纠正到哨兵 `(15,9)` → 非法。

## 四、部署位上限 = 8

场上满 8 个时，往**空格**发 `MOVE` 会 `DoOperation -> 接受`，然后被服务器**静默回滚**。
`_CheckChessBuildable` 也不知道这个上限。

唯一能上去的姿势是**一步对调**：

```text
MOVE start=备战席格  end=场上被占格
```

op manager 自己会把 `m_endInst` 解析成被占那颗，游戏完成交换。

## 五、移动快照（24 字节裸结构）

```text
+0x00  operationType  int   0=MOVE_ONLY 1=WITHDRAW 2=EQUIP_ITEM 3=REPLACE_EQUIP 4=USE_MAGIC
+0x04  startPosition  (p0, p1)
+0x0C  endPosition    (p0, p1)
+0x14  direction      int   0=下 1=右 2=上 3=左
```

实测调用顺序：

```text
ConstructOperation(snapshotPtr) → ReqMoveChess() → DoOperation()
```

## 六、内存偏移（对应游戏构建 48204）

```text
AutoChessGameManager.<startTime>       DateTime  @0x10
AutoChessGameManager.<serverState>     enum      @0x20
AutoChessDataCenter.<currentRound>     int       @0x3c
AutoChessDataCenter.<forceEndTime>     Int64     @0x70   ← Unix 秒级时间戳
AutoChessDataCenter.<stageRandomSeed>  int       @0x98
AutoChessDataCenter.<stageId>          String    @0xa0
AutoChessDataCenter.m_gameStateChecker object    @0xc8
```

读取方式：`readable()` 校验后 `memcpy`。偏移失效时读到 0 或垃圾值，不会崩。

**换游戏版本必须重新核对这张表。** 核对方法：抓一份新的离线 schema，
按类名 + 字段名查偏移，再逐项与运行时读数比对。

### 回合剩余时间

```text
剩余毫秒 = forceEndTime * 1000 - now_unix_ms()
forceEndTime 是 Unix 秒
阶段切换时会重置（实测 serverState 3→4 时跳到 +60 s）
```

## 七、时序常数

```cpp
kTickIntervalMs = 100;   // on_frame 节拍
kStateRefreshMs = 150;   // 状态重读
kLoopActionMs   = 150;   // 循环动作最小间隔
// watch 结算窗口 80 ms
// 买入等回包 3000 / 刷新 2500 / 买完就卖 4000（超时上限）
// 部署位上限 8
// 刷新上限默认 999
```

实测「买 → 落地 → 卖掉」稳定在 190~280 ms。

**再往下压没有意义**：真正的地板是服务器回包（200~400 ms）。比回包更快时，
决策建立在旧快照上，等于瞎猜。

## 八、ID 编号规律

```text
干员   chess_char_<章>_<号>_a        普通
       chess_char_<章>_<号>_b        精锐      ← 与 _a 严格配对
装备   chess_item_<章>_<号>_e_a      普通
       chess_item_..._e_b            精锐      ← 编号不连续，不能靠后缀推
```

实测 `chess_names.csv` 的 449 行里，204 条升级链接**全部**符合 `X_a → X_b`，零例外。

但装备例外，例如：

```text
chess_item_6_03_e_a  →  chess_item_6_09_e_b   （6 → 9）
chess_item_5_03_e_a  →  chess_item_5_05_e_b
```

所以代码里：

- `elite_of()` / `is_char_elite()` **只对 `chess_char_*` 生效**；
- 装备一律用显式 id 列表（变形同构体、不融冰、作战粮、奥术法阵、拟态物质、通讯机、身份牌）。

## 九、三选一的判据

```text
ShopDataModel.goodsType == 1
3 个格子，price 全是 0，刷新和冻结都是灰的
```

发送用 `ReqBuyChess(slot, true)` —— 第二个参数 true 表示「这是三选一的选择」，
和普通买棋不同。
