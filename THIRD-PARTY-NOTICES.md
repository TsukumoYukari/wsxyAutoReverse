# 第三方声明

本仓库包含或链接以下第三方组件。

## Dear ImGui 1.91.9b

- 主页：https://github.com/ocornut/imgui
- 许可：MIT
- 本仓库仅 vendor 两个头文件：`third_party/imgui-1.91.9b/imgui.h` 与 `imconfig.h`。
  运行时由宿主的 `ArkImGui.dll` 提供实现，插件不静态链接另一份 ImGui，
  也不销毁共享的 ImGui 上下文。

许可证全文见 `third_party/imgui-1.91.9b/LICENSE.txt`。

```text
Copyright (c) 2014-2025 Omar Cornut

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## ArkFramework

- 主页：https://github.com/wuyu8512/ArkFramework
- 许可：GNU GPL-3.0（框架本体）

本插件的构建会编入 ArkFramework 的 `plugins\common\il2cpp_runtime.cpp` 及其头文件
（`il2cpp_runtime.h`、`il2cpp_exports.h`），并使用 `include\ark\plugin.h` 的插件 ABI。
这些文件不是本仓库的资产，版权归 ArkFramework 作者所有。

ArkFramework 上游 README 声明「插件本身不受框架 GPL 影响」。本仓库仍选择以
GPL-3.0-or-later 发布，以与宿主生态保持一致，避免授权歧义。

构建时需要一份 ArkFramework 检出（`-ArkSdk`），但本仓库不包含它。

## 游戏数据

本仓库与发布包**不包含任何游戏数据文件**（`chess_names.csv` 等）。

`src\autoreverse.cpp` 内嵌的是一组用于识别的短标签（28 条条目：13 个干员 + 15 件装备，
干员精锐名由 `_a -> _b` 自动展开，最终 41 个 id），仅用于让日志显示「逻各斯」
而不是 `chess_char_6_08_a`。规则判定不依赖它们，改用游戏内的 `_a` / `_b` 编号规律。
