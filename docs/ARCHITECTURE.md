# 架构与安全边界

这份文档记录的是**为什么代码长成这样**。每一条铁律背后都有一次真实的冻结或崩溃。

## 一、进程内结构

```text
游戏进程
├─ ArkFramework.dll            宿主：插件加载、生命周期、共享 ImGui 浮层、原生钩子
├─ ArkImGui.dll                共享 ImGui 实现（插件不得自带另一份）
└─ plugins\sanxingLab.dll      本插件
   ├─ on_frame                 每 100 ms 一次：状态重读、循环推进、命令消费
   ├─ on_draw                  仅在浮层可见时：绘制界面
   └─ native hook               detour GlobalInitializerAndUpdater.Update
                               → 所有托管调用都在这条游戏线程上执行
```

**为什么必须挂 `Update` 的 detour**：IL2CPP 托管方法只能在已附加的 GC 线程上调用。
渲染线程直接调会把进程打死。插件的原生线程适配器在这里扮演「正确线程」的角色。

钩子是通过宿主的 `create_native_hook` 创建的，创建时处于禁用状态，
卸载时先移除钩子再销毁状态 —— 顺序反了会让原生代码跳进已释放的 DLL。

## 二、铁律

违反以下任何一条，轻则冻结游戏，重则直接崩进程。

```text
❌ 永不调用 il2cpp_type_get_name
❌ 永不【枚举】AutoChessGameManager / AutoChessDataCenter 的字段
❌ 永不对这两个类调用 get<T>
❌ 永不假设字段 ≤16 字节并用小缓冲区接 field_get
❌ 永不泛型遍历 AutoChessGameManager
❌ 永不访问字符串键字典
❌ 永不解引用值类型字段
```

### 为什么

`Runtime::get<T>` / `set<T>` / `static_value<T>` 内部走的是：

```text
field → field_type → class_from_type → class_is_value → class_value_size → field_get
```

`class_value_size` 是内存安全的（会校验大小），但这条反射链在
`AutoChessGameManager` / `AutoChessDataCenter` 这两个**巨大且字段类型复杂**的类上
会把游戏主线程锁死。实测冻结两次，无法恢复，只能杀进程。

同理，`field_get` 会按字段的真实大小拷贝。字段实际 100 字节而你给了 16 字节栈缓冲区，
就是一次干净的栈溢出。

### 允许的两种读法

```text
① 固定偏移 + 边界检查 + memcpy      ← 主要方式，零反射
② 具名字段的已知简单类型读取        ← 只读、不遍历、类型确定
```

①的完整形态：

```cpp
bool readable(const void* p, size_t bytes);   // VirtualQuery 检查已提交、非 guard、范围够
if (!readable(base + 0x70, 8)) return 0;
int64_t value = 0;
memcpy(&value, static_cast<const char*>(base) + 0x70, 8);
```

`readable()` 是兜底：偏移错了读到的是垃圾值，不会崩。

## 三、三件不可信的东西

```text
DoOperation() 返回值      只代表「本地执行成功」。服务器可能几秒后静默回滚。
_CheckOperationValid()    满编时仍返回 true，等于没有。
InArea(MapAreaType)       会把 0×0 的退化矩形算进区域（(16,3) / (16,17)）。
```

**唯一可信的合法落点判据**：

```cpp
_CheckChessBuildable(inst, cell, out adjusted)
返回值恒为 true —— 不要看返回值，看 adjusted：
  adjusted == cell  → 合法
  adjusted != cell  → 非法（被纠正到 (15,9) 哨兵位）
```

## 四、发送后无法立即知道成败的动作

装备请求是典型：发出去了，服务器接不接受要等下一帧状态。

**必须做防重发**，否则一条永远不生效的规则会独占整个循环：

```text
① 先判前置条件    slots.size() >= 2 就别硬装
② 再判重发间隔    同一「装备X给Y」1200 ms 内不重发
③ 连续 3 次没生效 彻底放弃这一轮，让循环继续
```

这条是被事故 #7 换来的：一条失败的装备规则每 150 ms 重发，连发 109 次，
刷新计数全程为 0。

## 五、事故记录

### #1 `il2cpp_type_get_name` 建类型名 → 冻结

拿反射对象的类型名做日志，调用后主线程不再推进。**从此不调这个函数**，
类型名一律走 `Runtime::type` / `klass_name`。

### #2 泛型遍历 `AutoChessGameManager` 解引用值类型 → 冻结

想「把所有字段都 dump 一遍」，遍历过程中解引用了一个值类型字段。

### #3 `field_static_get` 读枚举字面量 → 冻结

读枚举的静态字面量字段，同一条反射链。

### #4 `value_text` 走 `field_type` 反射链 → 冻结

对 `AutoChessDataCenter.<actId>` 做类型名解析，链：
`field_type → class_from_type → class_is_value → class_value_size → field_get_object → safe_string`。

### #5 timers v1：`field_get` 到 16 字节缓冲区 → 崩进程

想读时间字段，用 `unsigned char buf[16]` 接。字段真实大小更大，直接写穿栈。
**进程当场死亡，没有日志。**

### #6 timers v2：换成 `get<int>` 全字段扫 → 又崩

以为换成类型化读取就安全，实际上还是那条反射链，还是那两个类。

**修法（v3，现在线上跑的就是这个）**：
离线 schema（`diagnostics\stronghold-schema-48204.log`）查固定偏移，
只用 `readable()` + `memcpy`。零反射。

### #7 装备槽满 + 无防重发 → 循环被饿死

魔王两个槽都满了（`slots=[1079 1197]`），第三件装不进去。
`unit_has(魔王, 作战粮)` 永远 false → 每 150 ms 重发 → 连发 109 次 → 刷新 = 0。

修法见上一节「发送后无法立即知道成败的动作」。

### #8 成对规则与「买完就卖」打架 → 永远凑不成对

加了「有精锐 + 普通各一个就卖精锐」的成对规则，但买路径还是「买完立刻把普通卖掉」，
普通根本留不下来，成对永远凑不齐。

**教训**：成对开关和买完就卖开关必须同步。只打开一边等于白加。

### #9 复制 DLL 后热重载不触发

`Copy-Item` 保留源文件时间戳，框架判断「文件没变」。
必须显式刷新：`(Get-Item $path).LastWriteTime = Get-Date`。`scripts\install.ps1` 已封好。

## 六、看门狗

每次危险托管调用之前，把调用写成一行到框架根目录的 `sanxing_step.txt`，
调用完成后写回 `idle`。

```text
idle
ReqBuyChess(3)
ReqSellOrDestroy(10,3)
ReqEquipItem(12,41,-1)
bond:swiftShip
```

冻结时文件会停在最后一句上 —— 不用猜死在哪。排查任何「游戏没反应」的问题，
**第一件事就是看这个文件**。
