# 开发交接

给接手代码的人（包括几个月后的自己）。

## 一、文件

```text
src\autoreverse.cpp        全部逻辑，单 TU，约 5200 行
build.ps1              Zig/Clang 构建
```

单文件是有意的：所有状态都是文件级 `static`，拆多文件要先想清楚边界，
否则会掉进「谁在什么时候改了 state」的坑。

## 二、代码分区（按行号大致顺序）

```text
1.    文件头：设计前提 + 安全规则 + 传参约定
~45   常量：kName / kVersion / 时序
~70   log()
~95   step marker（看门狗）
~125  readable() / safe_string()
~210  元数据：内嵌名表 + 可选 CSV
~380  binding：方法解析
~460  State 结构 + 状态读取
~1300 规则闸门（buy_gate）
~1360 dump_*
~1480 三选一
~1700 位置表 / 坐标解析
~2400 部署（选格 / 对调）
~3300 循环引擎（A / B / AB / ABV）
~4600 文件命令通道
~4900 界面
~5220 导出函数
```

## 三、加一条新规则的标准流程

1. **先干跑。** 在 `b_rules` 里加分支，只写 `log("AR: [DRY] ...")`，不调任何 `send_*`。
2. 用 `ar_cmd.txt` 写 `dump_shop` / `dump_owned` 确认读取到的数据是对的。
3. 上实机跑 `loop_b`，看干跑日志的判定是否和你手算的一致。
4. 勾「真实执行」，`max 刷新` 设成 3~5，跑一小段。
5. 验证通过后再写进 [RULES.md](RULES.md)，并在 [LIMITS.md](LIMITS.md) 标明验证状态。

**任何新的「发送后无法立即知道成败」的动作，必须配防重发**（见 ARCHITECTURE 第四节）。

## 四、调试手段

| 手段 | 用途 |
|---|---|
| `ar_step.txt` | 游戏卡死时，停在哪句就是哪句出问题 |
| `ar_cmd.txt` 写 `dump_owned` | 持有 + 装备 + 槽位 |
| `dump_positions` | 每个单位的 packed 与解出的坐标 |
| `maps` / `right` | 场地矩形与逐格归属 |
| `legal=<inst>` | 用 `out` 判据扫合法落点 |
| `instpos` | 坐标 → ChessInst 反向校验 |
| `enumop` / `enumvals` | 历史存档，证明哪些 API 不可信 |
| `time` | 偏移读时间字段，三次采样 |
| `track=<inst>` | 追踪某个单位的移动轨迹 |

## 五、改代码前必须知道的

```text
· 不要给 AutoChessGameManager / AutoChessDataCenter 加「通用 dump」
· 不要新增反射调用「只是为了看看」
· 新增偏移必须先用 readable() 包住
· 新增发送动作必须有 dry 分支
· 状态重读永远是「重新读一遍」而不是增量更新 —— 增量会漂
```

## 六、不变量

```text
kDeployCap = 8              场上满了必须对调，不能放空格
kTickIntervalMs = 100       on_frame 节拍
kStateRefreshMs = 150       状态重读
kLoopActionMs = 150         循环动作最小间隔
equip 防重发 1200 ms        同一条装备规则的重发间隔
```

## 七、待办

```text
□ 装备槽满时用 ReqReplaceEquip 替换（现在只是跳过）
□ 挂 _OnServerDataChanged 做事件驱动，替代 150 ms 轮询
□ 加 ark_plugin_can_unload：循环运行中拒绝卸载
□ 多人模式下核对 get_selfPlayerIndex 的座位号（scripts\multiplayer-test.md）
□ 跑到远见 999 / ABV 远见 ≥ 150 之后那一段
□ 确认装备槽是 2 格还是 3 格
□ 游戏新版本发布后重做偏移表（docs/DATA.md 第六节）
```

## 八、发版检查

见 `scripts\smoke-test.md`。那份清单没全勾完，不要打 tag。

发版流程：

```powershell
.\build.ps1 -ArkSdk <sdk>        # dist\plugins\AutoReverse.dll
.\scripts\package.ps1           # dist\AutoReverse-1.0.0-win-x64.zip
git tag -a v1.0.0 -m "..."      # 打 tag → 推 tag → Release 挂 zip
```

zip 里只该有 DLL + 文档；`scripts\package.ps1` 会自己拦住混进来的 `*.csv` / `*.cpp`。
