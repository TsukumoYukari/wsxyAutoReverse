# 变更记录

## 0.2.0 — 未发布

### 变更

- **不再需要 `chess_names.csv`。** 显示名改为内嵌表（28 条条目 → 41 个 id），CSV 变为可选覆盖。
  缺失时日志打 `SX: chess_names.csv 不存在，使用内嵌名表（不影响规则判定）`。
- 精锐判定改为纯编号规律 `chess_char_*_a -> _b`（实测 204/204 条升级链接全部符合），
  不再依赖 CSV 的 `upgradeChess` 列。
- `is_elite_id()` 拆分为 `is_char_elite()`，只对干员生效。
  修掉装备金卡（`chess_item_*_e_b`）被误判为「精锐干员」的问题。
- `elite_of()` 加干员前缀保护，不再对装备套用后缀规则
  （装备精锐编号不连续，如 `6_03_e_a -> 6_09_e_b`）。
- 元数据结构精简：移除从未被读取的 `kind` / `price` / `bond` / `elite` 字段。
- 构建脚本改为独立仓库形态：新增 `-ArkSdk` / `-ArkImGuiLib` / `-CompileOnly` 参数，
  移除对 `shop-lab` / `wsxy-sandbox` / `sandbox-probe` 本地构建残留的依赖。
- 源码加 SPDX 头；版本号 0.1.0 → 0.2.0。

### 未变

- 规则逻辑、时序常数、界面与命令集均无行为变更。

## 0.1.0

- 首个可用版本：A / B / AB / ABV 四套循环、三选一处理、精锐部署与对调、
  装备编排、位置表、文件命令通道、`sanxing_step.txt` 看门狗。
