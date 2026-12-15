# 发版前实机验收单

打 tag 之前逐条勾完。任何一条不过，不发正式版（可以发 alpha 并在
[LIMITS.md](../docs/LIMITS.md) 标注）。

环境记录（填完再开始）：

```text
游戏客户端版本 / 内部构建：
Windows 版本：
ArkFramework commit：
Zig 版本：
DLL SHA256：
测试账号：小号 / 主号
```

## 一、加载

```text
[ ] 干净环境：把 AutoReverse.dll 放进 plugins\，无 chess_names.csv
[ ] 日志出现 AR: initialize (abi=1 imgui=19191)
[ ] 日志出现 AR: builtin names 43 ids
[ ] 日志出现 AR: chess_names.csv 不存在，使用内嵌名表（不影响规则判定）
[ ] 日志出现 AR: binding ok ... sell=yes
[ ] 日志出现 AR: hook installed
[ ] 界面上能看到 AutoReverse 页面，标题版本号是 1.0.0
[ ] 界面里显示的是中文名（逻各斯 / 黍 / 锏），不是裸 ID
```

## 二、只读

```text
[ ] ar_cmd.txt 写 state    → 摘要里 in_mode / areaType / 羁绊 / 剩余时间 都有值
[ ] ar_cmd.txt 写 dump_shop    → 5 格商店，id 与 price 正常
[ ] ar_cmd.txt 写 dump_owned   → 持有列表与游戏内一致
[ ] ar_cmd.txt 写 dump_positions → 每个单位解出坐标，备战席坐标在 (15,0..9)
[ ] ar_cmd.txt 写 bonds        → 迅捷 / 灵巧 层数与游戏内数值一致
[ ] ar_cmd.txt 写 time         → 剩余时间与界面倒计时对得上（误差 < 2 s）
```

## 三、干跑（DRY）

```text
[ ] 不勾「真实执行」，点任意买/卖/装备按钮 → 只有 [DRY] 日志，游戏无变化
[ ] DRY 下按「一键 A组循环」→ 完整演一遍决策链后自己停，买=卖=装=刷新=0
[ ] DRY 下按「一键 B组循环」→ 同上，输出 1. 到 11. 的判定表
[ ] 日志里出现的中文名与规则表一致（没有「?」或裸 ID）
```

## 四、真跑（小规模）

```text
[ ] 勾「真实执行」，max 刷新 = 3，只跑 A 组
[ ] 买棋成功，日志有 inst 落地
[ ] 刷新计数正确增长，到上限自动停
[ ] 勾「允许卖棋」，验证一次精锐成对卖出
[ ] 循环中点「停止循环」→ 立即停，不再发任何请求
[ ] ar_step.txt 在动作结束后回到 idle
```

## 五、移动与部署

```text
[ ] 场上未满时 deploy=<inst> 能把单位放上场
[ ] 场上满 8 个时 deploy 走对调路径，原单位回到备战席
[ ] 对调后 10 秒内单位没有被服务器回滚
[ ] move=<inst>,<p0>,<p1> 移到非法格 → 之后被回滚（预期行为，确认能识别）
```

## 六、三选一

```text
[ ] 触发一次三选一，日志打出 3 格与各自档位
[ ] 「只看不选」不动手
[ ] 「处理三选一」选中预期那张，并按档位决定留着还是卖掉
```

## 七、稳定性

```text
[ ] 连续跑 A 组 10 分钟，无冻结、无崩溃
[ ] 热重载一次（重跑 install.ps1）→ 日志出现 Reloaded
[ ] 热重载后内嵌名表仍在（builtin names 43 ids 再次出现）
[ ] 游戏重启后重新勾热重载仍能加载
[ ] 退出游戏，进程干净退出（无挂起线程阻塞卸载）
```

## 八、发布包

```text
[ ] .\scripts\package.ps1 跑通，产出 dist\AutoReverse-<版本>-win-x64.zip
[ ] zip 只含：AutoReverse.dll / README.md / LICENSE / THIRD-PARTY-NOTICES.md /
    CHANGELOG.md / docs\LIMITS.md / docs\RULES.md
[ ] zip 内无任何 *.csv / *.cpp / *.o
[ ] 仓库 git ls-files 无 *.csv / *.dll / *.o
[ ] 版本号三处一致：界面 / ArkPluginInfoV1.version / CHANGELOG 顶条
[ ] README 里的命令表与实际命令一致
```

## 九、1.0.0 实机记录（2026-12-15）

已通过：加载 / 只读 / 干跑 / A 组真跑 / 诗怀雅 → 盟约之币 / 三选一（含缪尔赛思给同构体）/
装备编排（6b、9.、10.、11.）/ 谢拉格 8. / 可靠怀表 7. / ABV 远见 < 150 门控 /
多人模式整套循环 / 干员装备槽 2 格。

仍待验证（见 [docs/LIMITS.md](../docs/LIMITS.md) 第三节）：远见 999、ABV 远见 ≥ 150、
装备栏满后的新拦截分支。
