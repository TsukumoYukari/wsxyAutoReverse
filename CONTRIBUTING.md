# 贡献

## 改代码之前

先读 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)。里面的铁律不是风格偏好，
每一条都对应一次游戏冻结或进程崩溃。

## 提交前自检

```text
[ ] .\build.ps1 -ArkSdk <sdk> 编译通过，无新增警告
[ ] 新增的发送动作有 DRY 分支（不勾真实执行时不发请求）
[ ] 新增的「发送后无法立即知道成败」的动作配了防重发
[ ] 新增偏移用 readable() 包住
[ ] 没有新增对 AutoChessGameManager / AutoChessDataCenter 的反射枚举
[ ] 文档同步：改规则 → docs/RULES.md；改偏移 → docs/DATA.md；
              改验证状态 → docs/LIMITS.md
```

## 规则改动的验证要求

新规则不要直接进正式版。按以下顺序：

1. DRY 日志跑通，判定与手算一致
2. 实机小规模真跑（max 刷新 3~5）
3. 在 [docs/LIMITS.md](docs/LIMITS.md) 里如实登记验证状态

**没验证过的规则要标注出来。** 这份文档的诚实度比功能数量重要。

## 不要提交

```text
× 游戏数据文件（chess_names.csv 等）
× 构建产物（.build\ / dist\ / *.dll / *.o）
× 运行日志与本地调试文件（sanxing_step.txt / sx_cmd.txt / logs\）
```

`.gitignore` 已经覆盖，但提交前还是看一眼 `git status`。

## 许可证

提交即表示同意以本仓库的 GPL-3.0-or-later 授权你的贡献。
