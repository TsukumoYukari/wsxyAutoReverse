// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ratman4080
//
// AutoReverse — 卫戍协议（AutoChess）步进台 + 可选预设循环。
//
// 设计前提：
//   * 每个子操作 = 一个按钮，点了才动；循环由按钮显式启动，随时可停
//   * 默认「干跑」：只打日志，不发任何请求。必须手动勾「真实执行」才会真的动游戏
//   * 每步都有日志：看到了什么 / 判定成什么 / 发了什么 / 结果如何
//
// 安全规则（全部是被冻出来的）：
//   * AutoChessGameManager 只读具名字段，绝不泛型遍历
//   * il2cpp_type_get_name 永不调用；类型名一律走 Runtime::type / klass_name
//   * 值类型字段不解引用，只通过 get<T> / field_get 读
//   * 所有托管调用都在 GlobalInitializerAndUpdater.Update 的 detour 里，外面套 try/catch
//   * 每个危险调用前写一行 step marker 到 ar_step.txt，卡住时能看出死在哪一句
//
// 传参约定（来自 il2cpp_runtime.cpp 的注释，别改）：
//   runtime_invoke 对引用类型直接从 params 取对象指针，
//   对值类型从指向的值缓冲区读。所以：
//     引用类型参数 → 直接传对象指针        {text}
//     值类型参数   → 传指向值的指针        {&value}
//
// 干员 ID 直接硬编码在规则里；显示名来自内嵌表，可被 chess_names.csv 覆盖。
// 干员精锐判定走 chess_char_*_a -> _b 后缀（实测 204/204 条升级链接全部符合）。
// 装备精锐编号不连续（6_03_e_a -> 6_09_e_b），一律用显式列表，不套后缀规则。
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <imgui.h>

#include "ark/plugin.h"
#include "il2cpp_exports.h"
#include "il2cpp_runtime.h"
#include "unity_input.h"

namespace {

constexpr const char* kName = "AutoReverse";
constexpr const char* kVersion = "1.1.1";
constexpr DWORD kTickIntervalMs = 100;
constexpr DWORD kInitRetryMs = 1000;
constexpr DWORD kStateRefreshMs = 150;
// A 组循环：一次只做一个动作，动作之间至少隔这么久。
constexpr DWORD kLoopActionMs = 150;

const ArkPluginApiV1* g_host = nullptr;
ark::il2cpp::Runtime g_runtime;
bool g_runtime_ready = false;
ULONGLONG g_last_init = 0;
ULONGLONG g_last_tick = 0;
ULONGLONG g_last_state = 0;

using InstanceUpdate = void (*)(void* self, void* method);
InstanceUpdate g_original_update = nullptr;
std::uint64_t g_hook = 0;

// ---------------------------------------------------------------------------
// logging

std::mutex g_log_mutex;
std::deque<std::string> g_log_lines;

void log(const char* format, ...) {
    char buffer[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);

    if (g_host && g_host->log) g_host->log(g_host->owner, 1, buffer);

    std::string line = buffer;
    std::lock_guard lock(g_log_mutex);
    g_log_lines.push_back(std::move(line));
    while (g_log_lines.size() > 240) g_log_lines.pop_front();
}

// ---------------------------------------------------------------------------
// step marker: written before every risky managed call, cleared after.
// if the game freezes, ar_step.txt names the exact call that was running.
//
// 写盘方式：内存映射 512 字节，之后每次只 memcpy —— 没有 fopen/fwrite/fclose。
// 以前每次标记都是一次 fopen("wb") 截断重建 + fwrite + fclose，
// 状态刷新 5 次/秒 × 20 次标记 = 100 次文件开写关/秒，全在游戏主线程上。
// 映射之后外部照样能实时读到内容（崩溃定位不受影响）。

std::mutex g_step_mutex;

constexpr size_t kStepViewBytes = 512;
HANDLE g_step_map = nullptr;
char* g_step_view = nullptr;
std::string g_step_last;

std::string root_path() {
    if (!g_host || !g_host->root_directory) return {};
    std::string path = g_host->root_directory;
    if (path.empty()) return {};
    if (path.back() != '\\' && path.back() != '/') path += '\\';
    return path;
}

void step_map_open() {
    if (g_step_view) return;
    const std::string path = root_path() + "ar_step.txt";
    if (path.size() <= 2) return;
    HANDLE file = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    HANDLE mapping = CreateFileMappingA(file, nullptr, PAGE_READWRITE, 0,
                                       static_cast<DWORD>(kStepViewBytes), nullptr);
    if (mapping) {
        void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, kStepViewBytes);
        if (view) {
            g_step_view = static_cast<char*>(view);
            g_step_map = mapping;
        } else {
            CloseHandle(mapping);
        }
    }
    CloseHandle(file);
}

void step_map_close() {
    if (g_step_view) UnmapViewOfFile(g_step_view);
    if (g_step_map) CloseHandle(g_step_map);
    g_step_view = nullptr;
    g_step_map = nullptr;
    g_step_last.clear();
}

void step_write(const std::string& text) {
    if (!g_step_view) step_map_open();
    if (g_step_view) {
        if (text == g_step_last) return;   // 内容没变就不动
        g_step_last = text;
        const size_t size =
            text.size() < kStepViewBytes - 1 ? text.size() : kStepViewBytes - 1;
        memcpy(g_step_view, text.data(), size);
        memset(g_step_view + size, 0, kStepViewBytes - size);
        return;
    }
    // 映射失败（目录不可写等）时的旧路径
    const std::string path = root_path() + "ar_step.txt";
    if (path.size() <= 2) return;
    FILE* file = nullptr;
    if (fopen_s(&file, path.c_str(), "wb") != 0 || !file) return;
    fwrite(text.data(), 1, text.size(), file);
    fclose(file);
}

void stepf(const char* format, ...) {
    char buffer[512];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    std::lock_guard lock(g_step_mutex);
    step_write(buffer);
}

void step_idle() {
    std::lock_guard lock(g_step_mutex);
    step_write("idle");
}

// ---------------------------------------------------------------------------
// guards

bool readable(const void* p, size_t bytes) {
    if (!p) return false;
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(p, &info, sizeof(info))) return false;
    if (info.State != MEM_COMMIT) return false;
    if (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    if (bytes == 0) return true;
    const auto start = reinterpret_cast<std::uintptr_t>(p);
    const auto base = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
    return start + bytes >= start && start + bytes <= base + info.RegionSize;
}

std::string safe_string(void* value) {
    if (!readable(value, 0x18)) return {};
    try {
        const int length = g_runtime.string_length(value);
        if (length < 0 || length > 128) return {};
        if (!readable(value, 0x18 + 2 * static_cast<size_t>(length))) return {};
        return g_runtime.string(value);
    } catch (...) {
        return {};
    }
}

void* try_field(void* object, const char* name) {
    if (!readable(object, sizeof(void*))) return nullptr;
    try {
        return g_runtime.get_object(object, name);
    } catch (...) {
        return nullptr;
    }
}

int try_int(void* object, const char* name, int fallback) {
    if (!readable(object, sizeof(void*))) return fallback;
    try {
        return g_runtime.get<int>(object, name);
    } catch (...) {
        return fallback;
    }
}

bool try_bool(void* object, const char* name, bool fallback) {
    if (!readable(object, sizeof(void*))) return fallback;
    try {
        return g_runtime.get<bool>(object, name);
    } catch (...) {
        return fallback;
    }
}

void* entry_point(void* method) { return *static_cast<void**>(method); }

void* find_in(const char* name, std::initializer_list<const char*> spaces) {
    for (const char* space : spaces) {
        try {
            return g_runtime.find(space, name);
        } catch (...) {
        }
    }
    return nullptr;
}

// 按离线 schema 的固定偏移读内存（定义在后面，这里先声明给 read_state 用）
bool raw_read(void* base, int offset, int bytes, long long* out);

constexpr int kOffMgrStartTime = 0x10;
constexpr int kOffMgrServerState = 0x20;
constexpr int kOffCenterCurrentRound = 0x3c;
constexpr int kOffCenterForceEndTime = 0x70;

long long now_unix_ms();

// 按名字 + 参数个数找方法（定义在后面，这里先声明给前置的读取逻辑用）
void* find_method_by_name(void* klass, const char* name, int arity);

// ---------------------------------------------------------------------------
// chess metadata from chess_names.csv
//   chessId,kind,name,charId,price,itemType,giveBondId,upgradeChess,identifier

struct Meta {
    std::string id;
    std::string name;
};

std::unordered_map<std::string, Meta> g_meta;
std::unordered_map<std::string, std::string> g_elite_of;   // 普通 -> 精锐（CSV 覆盖时才有）
std::unordered_set<std::string> g_elite_ids;               // CSV 声明的精锐 id

struct BuiltinName {
    const char* id;
    const char* name;
};

// 内嵌显示名：只收录规则真正用到的牌。逻辑不依赖它，改错只影响日志可读性。
// 干员的精锐名由 "_a" 自动展开成 "_b" + "·精锐"；装备编号不连续，必须逐条列。
constexpr BuiltinName kBuiltinNames[] = {
    {"chess_char_6_08_a", "逻各斯"},         {"chess_char_5_05_a", "黍"},
    {"chess_char_6_14_a", "锏"},             {"chess_char_5_11_a", "薇薇安娜"},
    {"chess_char_6_12_a", "魔王"},           {"chess_char_3_13_a", "忍冬"},
    {"chess_char_4_23_a", "仇白"},           {"chess_char_6_19_a", "缪尔赛思"},
    {"chess_char_3_08_a", "耶拉"},           {"chess_char_3_02_a", "卡涅利安"},
    {"chess_char_2_11_a", "云迹"},           {"chess_char_2_10_a", "哈洛德"},
    {"chess_char_2_14_a", "承曦格雷伊"},
    {"chess_char_3_27_a", "诗怀雅"},         // 1202 更新后加入（3_27 从青枳换成她）
    {"chess_char_4_02_a", "艾雅法拉"},
    {"chess_char_6_06_a", "荒芜拉普兰德"},
    {"chess_char_2_05_a", "雪猎"},           {"chess_char_1_06_a", "角峰"},
    {"chess_item_6_03_e_a", "变形同构体"},    {"chess_item_6_09_e_b", "变形同构体·精锐"},
    {"chess_item_4_10_e_a", "谢拉格不融冰"},   {"chess_item_4_10_e_b", "谢拉格不融冰·精锐"},
    {"chess_item_5_02_e_b", "谢拉格不融冰·精锐"},
    {"chess_item_3_04_e_a", "迅捷作战粮"},    {"chess_item_3_04_e_b", "迅捷作战粮·精锐"},
    {"chess_item_3_07_e_a", "奥术法阵"},      {"chess_item_3_07_e_b", "奥术法阵·精锐"},
    {"chess_item_5_03_e_a", "拟态物质"},      {"chess_item_5_05_e_b", "拟态物质·精锐"},
    {"chess_item_2_06_e_a", "简易通讯机"},    {"chess_item_2_06_e_b", "简易通讯机·精锐"},
    {"chess_item_1_04_e_a", "随身身份牌"},    {"chess_item_1_04_e_b", "随身身份牌·精锐"},
};

bool has_suffix(const std::string& text, const char* suffix) {
    const size_t length = strlen(suffix);
    return text.size() >= length && text.compare(text.size() - length, length, suffix) == 0;
}

bool is_char_id(const std::string& id) { return id.rfind("chess_char_", 0) == 0; }
// 自编干员（DIY）：chess_char_{5,6}_diy{1..6}{_a,_b}。
// D 组里 12 个槽位（普通 / 精锐各 12 个 id）全当同一只「赤刃明霄陈」。
bool is_diy_id(const std::string& id) { return id.find("_diy") != std::string::npos; }
std::vector<std::string> split_csv(const std::string& line) {
    std::vector<std::string> out;
    std::string cell;
    bool quoted = false;
    for (size_t index = 0; index < line.size(); ++index) {
        const char ch = line[index];
        if (quoted) {
            if (ch == '"') {
                if (index + 1 < line.size() && line[index + 1] == '"') {
                    cell += '"';
                    ++index;
                } else {
                    quoted = false;
                }
            } else {
                cell += ch;
            }
        } else if (ch == '"') {
            quoted = true;
        } else if (ch == ',') {
            out.push_back(cell);
            cell.clear();
        } else if (ch != '\r') {
            cell += ch;
        }
    }
    out.push_back(cell);
    return out;
}

void load_meta() {
    g_meta.clear();
    g_elite_of.clear();
    g_elite_ids.clear();

    // 1) 内嵌表：没有外部文件也能显示中文名
    for (const BuiltinName& entry : kBuiltinNames) {
        const std::string id = entry.id;
        g_meta[id] = Meta{id, entry.name};
        if (is_char_id(id) && has_suffix(id, "_a")) {
            const std::string elite = id.substr(0, id.size() - 2) + "_b";
            g_meta[elite] = Meta{elite, std::string(entry.name) + "·精锐"};
        }
    }
    log("AR: builtin names %zu ids", g_meta.size());

    // 2) 可选覆盖：框架根目录有 chess_names.csv 就用它（全量表 / 自定义）
    const std::string path = root_path() + "chess_names.csv";
    FILE* file = nullptr;
    if (path.size() <= 2 || fopen_s(&file, path.c_str(), "rb") != 0 || !file) {
        log("AR: chess_names.csv 不存在，使用内嵌名表（不影响规则判定）");
        return;
    }
    std::string data;
    char buffer[8192];
    size_t got = 0;
    while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0) data.append(buffer, got);
    fclose(file);
    if (data.size() >= 3 && static_cast<unsigned char>(data[0]) == 0xEF) data.erase(0, 3);

    size_t pos = 0;
    int row = 0;
    while (pos < data.size()) {
        size_t eol = data.find('\n', pos);
        if (eol == std::string::npos) eol = data.size();
        std::string line = data.substr(pos, eol - pos);
        pos = eol + 1;
        if (line.empty()) continue;
        if (row++ == 0) continue;
        const std::vector<std::string> fields = split_csv(line);
        if (fields.size() < 8 || fields[0].empty()) continue;
        const std::string& id = fields[0];
        if (!fields[2].empty()) {
            g_meta[id] = Meta{id, fields[2]};
        } else if (!g_meta.count(id)) {
            g_meta[id] = Meta{id, ""};
        }
        if (!fields[7].empty()) {
            g_elite_of[id] = fields[7];
            g_elite_ids.insert(fields[7]);
        }
    }
    log("AR: chess_names.csv loaded: %zu ids, %zu upgrade links", g_meta.size(),
        g_elite_of.size());
}

std::string display_name(const std::string& id) {
    if (is_diy_id(id)) return has_suffix(id, "_b") ? "赤刃明霄陈·精锐" : "赤刃明霄陈";
    const auto it = g_meta.find(id);
    if (it != g_meta.end() && !it->second.name.empty()) return it->second.name;
    // CSV 里精锐行没有名字，回查它的普通版
    for (const auto& entry : g_elite_of) {
        if (entry.second != id) continue;
        const auto base = g_meta.find(entry.first);
        if (base != g_meta.end() && !base->second.name.empty()) {
            return base->second.name + "·精锐";
        }
    }
    return id;
}

std::string display_full(const std::string& id) {
    const std::string name = display_name(id);
    if (name == id) return id;
    return name + " (" + id + ")";
}

std::string elite_of(const std::string& id) {
    const auto it = g_elite_of.find(id);
    if (it != g_elite_of.end()) return it->second;
    // 只有干员编号是连续的 a/b。装备精锐编号不连续
    //（chess_item_6_03_e_a -> chess_item_6_09_e_b），一律走显式列表。
    if (is_char_id(id) && has_suffix(id, "_a")) {
        return id.substr(0, id.size() - 2) + "_b";
    }
    return {};
}
// 只对干员生效：装备金卡（..._e_b）不是「精锐干员」，装备由显式 id 列表处理。
bool is_char_elite(const std::string& id) {
    if (!is_char_id(id)) return false;
    if (g_elite_ids.count(id)) return true;
    return has_suffix(id, "_b");
}
// ---------------------------------------------------------------------------
// binding

struct Binding {
    bool resolved = false;
    void* manager_class = nullptr;
    void* manager_get_instance = nullptr;
    void* center_class = nullptr;
    void* player_model_class = nullptr;
    void* player_get_data = nullptr;
    void* sell_or_destroy = nullptr;
};

Binding g_binding;

bool resolve_binding() {
    if (g_binding.resolved) return true;
    try {
        g_binding.manager_class = find_in("AutoChessGameManager",
                                          {"Torappu.Battle.AutoChess", "Torappu.Battle.DataCenter"});
        g_binding.center_class = find_in("AutoChessDataCenter",
                                         {"Torappu.Battle.DataCenter", "Torappu.Battle.AutoChess"});
        if (!g_binding.manager_class || !g_binding.center_class) return false;
        g_binding.manager_get_instance =
            g_runtime.method(g_binding.manager_class, "get_instanceOrNull", 0);
        g_binding.player_model_class = find_in("AutoChessPlayerDataModel",
                                               {"Torappu.Battle.AutoChess", "Torappu.Battle.DataCenter"});
        if (g_binding.player_model_class) {
            try {
                g_binding.player_get_data = g_runtime.method(g_binding.player_model_class,
                                                             "GetPlayerData", 1, {"System.Int32"});
            } catch (...) {
                g_binding.player_get_data = nullptr;
            }
        }
        try {
            g_binding.sell_or_destroy = g_runtime.method(g_binding.manager_class,
                                                         "ReqSellOrDestroy", 1,
                                                         {"Torappu.GridPosition"});
        } catch (...) {
            g_binding.sell_or_destroy = nullptr;
        }
        g_binding.resolved = true;
        log("AR: binding ok manager=%s center=%s sell=%s",
            g_runtime.klass_name(g_binding.manager_class).c_str(),
            g_runtime.klass_name(g_binding.center_class).c_str(),
            g_binding.sell_or_destroy ? "yes" : "NO");
        return true;
    } catch (const std::exception& error) {
        log("AR: binding failed: %s", error.what());
        return false;
    }
}

void* live_manager() {
    if (!g_binding.manager_get_instance) return nullptr;
    try {
        void* manager = g_runtime.invoke(g_binding.manager_get_instance, nullptr);
        return readable(manager, sizeof(void*)) ? manager : nullptr;
    } catch (...) {
        return nullptr;
    }
}

void* live_center(void* manager) { return try_field(manager, "dataCenter"); }

void* live_shop(void* center) { return try_field(center, "shopDataModel"); }

int self_player_index(void* center) {
    try {
        void* method = g_runtime.method(g_binding.center_class, "get_selfPlayerIndex", 0);
        return g_runtime.unbox<int>(g_runtime.invoke(method, center));
    } catch (...) {
        return -1;
    }
}

void* live_player(void* center, int* self_out) {
    if (!center || !g_binding.player_get_data) return nullptr;
    void* model = try_field(center, "playerDataModel");
    if (!model) return nullptr;
    const int self = self_player_index(center);
    if (self_out) *self_out = self;
    if (self < 0) return nullptr;
    int key = self;
    try {
        void* player = g_runtime.invoke(g_binding.player_get_data, model, {&key});
        return readable(player, sizeof(void*)) ? player : nullptr;
    } catch (...) {
        return nullptr;
    }
}

// ---------------------------------------------------------------------------
// live state

struct ItemInfo {
    int inst = -1;
    std::string id;
    std::vector<int> slots;
};

struct SlotInfo {
    int slot = -1;
    int price = 0;
    bool frozen = false;
    std::string id;
};

struct PosInfo {
    int inst = -1;
    int packed = 0;
    int type = -1;
    int dir = -1;
    std::string id;
};

struct Grid {
    int x = 0;
    int y = 0;
};

struct State {
    bool in_mode = false;
    bool ok = false;
    int goods_type = -1;   // 1 = 三选一（商店只剩 3 格，刷新/冻结不可用）
    bool choice = false;
    int coin = 0;
    int level = -1;
    int refresh_price = 0;
    int free_refresh = 0;
    int refresh_seq = 0;
    int round = -1;
    int swift = -1;
    int skillful = -1;
    int kjerag = -1;
    int mira = -1;
    int visi = -1;   // 远见层数
    bool kjerag_active = false;
    int player_index = -1;
    int battle_area_type = -1;
    long long force_end_ms = 0;   // 当前阶段结束时刻（Unix 毫秒），0 = 未知
    int server_state = -1;
    std::vector<Grid> battle_cells;   // 我方战斗区全部格子（含被占用），来自 GetAreaRects
    std::vector<SlotInfo> slots;
    std::vector<ItemInfo> chars;
    std::vector<ItemInfo> equips;
    std::vector<PosInfo> positions;
    std::vector<Grid> char_hand_grids;
    std::vector<Grid> equip_hand_grids;
    std::string pos_source;
};

std::mutex g_state_mutex;
State g_state;

void read_items(void* list, std::vector<ItemInfo>& out, bool with_slots) {
    int count = -1;
    try {
        count = list ? g_runtime.count(list) : -1;
    } catch (...) {
        return;
    }
    if (count <= 0) return;
    const int limit = count < 64 ? count : 64;
    for (int index = 0; index < limit; ++index) {
        void* item = nullptr;
        try {
            item = g_runtime.at(list, index);
        } catch (...) {
        }
        if (!readable(item, sizeof(void*))) continue;
        ItemInfo entry;
        entry.inst = try_int(item, "instId", -1);
        entry.id = safe_string(try_field(item, "chessId"));
        if (entry.id.empty()) entry.id = safe_string(try_field(item, "charId"));
        if (with_slots) {
            void* slots = try_field(item, "equipSlots");
            int slot_count = -1;
            try {
                slot_count = slots ? g_runtime.count(slots) : -1;
            } catch (...) {
            }
            if (slot_count > 0 && slot_count < 12) {
                for (int slot = 0; slot < slot_count; ++slot) {
                    try {
                        entry.slots.push_back(g_runtime.unbox<int>(g_runtime.at(slots, slot)));
                    } catch (...) {
                        entry.slots.push_back(-1);
                    }
                }
            }
        }
        out.push_back(std::move(entry));
    }
}

void read_shop(void* shop, State& out) {
    out.coin = try_int(shop, "currentCoin", 0);
    out.level = try_int(shop, "level", -1);
    out.refresh_price = try_int(shop, "refreshPrice", 0);
    out.free_refresh = try_int(shop, "freeRefreshCnt", 0);
    out.refresh_seq = try_int(shop, "refreshSeq", 0);
    out.goods_type = try_int(shop, "goodsType", -1);
    out.choice = (out.goods_type == 1);

    static const char* kGoods[] = {"chessGoods", "equipGoods", "itemGoods", "goods"};
    void* list = nullptr;
    for (const char* name : kGoods) {
        void* value = try_field(shop, name);
        if (!value) continue;
        int count = -1;
        try {
            count = g_runtime.count(value);
        } catch (...) {
            continue;
        }
        if (count > 0) {
            list = value;
            break;
        }
    }
    if (!list) return;
    int count = 0;
    try {
        count = g_runtime.count(list);
    } catch (...) {
        return;
    }
    const int limit = count < 12 ? count : 12;
    for (int index = 0; index < limit; ++index) {
        void* item = nullptr;
        try {
            item = g_runtime.at(list, index);
        } catch (...) {
        }
        if (!readable(item, sizeof(void*))) continue;
        SlotInfo slot;
        slot.slot = try_int(item, "slotId", -1);
        slot.price = try_int(item, "price", 0);
        slot.frozen = try_bool(item, "isFrozen", false);
        slot.id = safe_string(try_field(item, "chessId"));
        if (slot.id.empty()) slot.id = safe_string(try_field(item, "itemId"));
        if (slot.id.empty()) slot.id = safe_string(try_field(item, "equipId"));
        out.slots.push_back(std::move(slot));
    }
}

void read_positions(void* player, State& out) {
    void* holders[2] = {player, try_field(player, "playerBattleData")};
    const char* labels[2] = {"player", "playerBattleData"};
    for (int which = 0; which < 2; ++which) {
        void* holder = holders[which];
        if (!holder) continue;
        void* list = try_field(holder, "chessPositionInfos");
        if (!list) continue;
        int count = -1;
        try {
            count = g_runtime.count(list);
        } catch (...) {
            continue;
        }
        if (count <= 0 || count > 96) continue;
        for (int index = 0; index < count; ++index) {
            void* item = nullptr;
            try {
                item = g_runtime.at(list, index);
            } catch (...) {
            }
            if (!readable(item, sizeof(void*))) continue;
            PosInfo info;
            info.inst = try_int(item, "instId", -1);
            if (info.inst < 0) continue;
            info.packed = try_int(item, "position", 0);
            info.type = try_int(item, "chessType", -1);
            info.dir = try_int(item, "direction", -1);
            out.positions.push_back(std::move(info));
        }
        out.pos_source = labels[which];
        return;
    }
}

// 读 List<GridPosition>（值类型装箱，用 object_unbox 拿 8 字节）
std::vector<Grid> read_grid_vec(void* holder, const char* getter) {
    std::vector<Grid> out;
    if (!holder) return out;
    void* list = nullptr;
    try {
        stepf("maparea:%s", getter);
        list = g_runtime.call(holder, getter, {});
        step_idle();
    } catch (...) {
        step_idle();
        return out;
    }
    if (!list) return out;
    int count = -1;
    try {
        count = g_runtime.count(list);
    } catch (...) {
        return out;
    }
    if (count <= 0 || count > 64) return out;
    for (int index = 0; index < count; ++index) {
        void* item = nullptr;
        try {
            item = g_runtime.at(list, index);
        } catch (...) {
        }
        if (!item) continue;
        void* data = nullptr;
        try {
            data = g_runtime.object_unbox(item);
        } catch (...) {
        }
        if (!data) continue;
        Grid grid;
        memcpy(&grid.x, static_cast<const char*>(data), 4);
        memcpy(&grid.y, static_cast<const char*>(data) + 4, 4);
        out.push_back(grid);
    }
    return out;
}

// 我方战斗区：GetPlayerBattleArea -> GetAreaRects -> 展开成格子。
// 退化矩形（w==0 && h==0）是 (16,3)/(16,17) 那种假格子，必须跳过。
void read_battle_layout(void* area, State& out) {
    void* area_class = nullptr;
    try {
        area_class = g_runtime.checked_class(area);
    } catch (...) {
        return;
    }
    void* get_player_area = find_method_by_name(area_class, "GetPlayerBattleArea", 1);
    void* get_rects = find_method_by_name(area_class, "GetAreaRects", 1);
    if (!get_player_area || !get_rects) return;

    int player = out.player_index;
    int area_type = -1;
    try {
        stepf("GetPlayerBattleArea(%d)", player);
        area_type = g_runtime.unbox<int>(g_runtime.invoke(get_player_area, area, {&player}));
        step_idle();
    } catch (...) {
        step_idle();
        return;
    }
    if (area_type < 0) return;
    out.battle_area_type = area_type;

    int key = area_type;
    void* rects = nullptr;
    try {
        stepf("GetAreaRects(%d)", area_type);
        rects = g_runtime.invoke(get_rects, area, {&key});
        step_idle();
    } catch (...) {
        step_idle();
        return;
    }
    if (!rects) return;
    int count = -1;
    try {
        count = g_runtime.count(rects);
    } catch (...) {
        return;
    }
    if (count <= 0 || count > 8) return;
    for (int index = 0; index < count; ++index) {
        void* item = nullptr;
        try {
            item = g_runtime.at(rects, index);
        } catch (...) {
        }
        if (!item) continue;
        void* data = nullptr;
        try {
            data = g_runtime.object_unbox(item);
        } catch (...) {
        }
        if (!data) continue;
        float r[4] = {0, 0, 0, 0};
        memcpy(r, data, sizeof(r));
        const int w = static_cast<int>(r[2] + 0.5f);
        const int h = static_cast<int>(r[3] + 0.5f);
        if (w <= 0 || h <= 0) continue;   // 退化矩形，跳过
        const int x0 = static_cast<int>(r[0] + 0.5f);
        const int y0 = static_cast<int>(r[1] + 0.5f);
        for (int p0 = x0; p0 < x0 + w; ++p0) {
            for (int p1 = y0; p1 < y0 + h; ++p1) {
                Grid grid;
                grid.x = p0;
                grid.y = p1;
                out.battle_cells.push_back(grid);
            }
        }
    }
}

bool bond_active(void* player, const char* bond) {
    if (!player) return false;
    void* key = nullptr;
    try {
        key = g_runtime.string_new(bond);
    } catch (...) {
        return false;
    }
    try {
        void* method = g_runtime.method(g_runtime.checked_class(player), "BondIsActive", 1,
                                        {"System.String"});
        stepf("BondIsActive(%s)", bond);
        const bool result = g_runtime.unbox<bool>(g_runtime.invoke(method, player, {key}));
        step_idle();
        return result;
    } catch (...) {
        step_idle();
        return false;
    }
}

int bond_stack(void* player, const char* bond) {
    if (!player) return -1;
    void* key = nullptr;
    try {
        key = g_runtime.string_new(bond);
    } catch (...) {
        return -1;
    }
    try {
        void* method = g_runtime.method(g_runtime.checked_class(player), "GetBondStackCount", 1,
                                        {"System.String"});
        stepf("bond:%s", bond);
        void* boxed = g_runtime.invoke(method, player, {key});
        step_idle();
        return g_runtime.unbox<int>(boxed);
    } catch (const std::exception& error) {
        step_idle();
        log("AR: GetBondStackCount(%s) failed: %s", bond, error.what());
        return -1;
    }
}

// Reads the whole state. Game thread only, caller holds an Attachment.
void read_state() {
    State next;
    void* manager = live_manager();
    if (!manager) {
        std::lock_guard lock(g_state_mutex);
        g_state = std::move(next);
        return;
    }
    next.in_mode = true;
    ark::il2cpp::Runtime::Root manager_root(g_runtime, manager);
    {
        long long value = 0;
        if (raw_read(manager, kOffMgrServerState, 4, &value)) next.server_state = static_cast<int>(value);
    }
    void* center = live_center(manager);
    if (!center) {
        std::lock_guard lock(g_state_mutex);
        g_state = std::move(next);
        return;
    }
    ark::il2cpp::Runtime::Root center_root(g_runtime, center);
    {
        long long value = 0;
        if (raw_read(center, kOffCenterForceEndTime, 8, &value)) {
            // 实测是 Unix 秒级时间戳
            if (value > 1000000000LL && value < 4000000000LL) {
                next.force_end_ms = value * 1000LL;
            } else if (value > 1000000000000LL && value < 4000000000000LL) {
                next.force_end_ms = value;
            }
        }
    }

    try {
        void* round_method = g_runtime.method(g_binding.center_class, "get_currentRound", 0);
        next.round = g_runtime.unbox<int>(g_runtime.invoke(round_method, center));
    } catch (...) {
    }

    void* shop = live_shop(center);
    if (shop) {
        ark::il2cpp::Runtime::Root shop_root(g_runtime, shop);
        read_shop(shop, next);
    }

    void* area = try_field(manager, "mapAreaManager");
    if (area) {
        ark::il2cpp::Runtime::Root area_root(g_runtime, area);
        next.char_hand_grids = read_grid_vec(area, "get_charHandGrids");
        next.equip_hand_grids = read_grid_vec(area, "get_equipHandGrids");
        next.player_index = self_player_index(center);
        read_battle_layout(area, next);
    }

    int self = -1;
    void* player = live_player(center, &self);
    if (player) {
        ark::il2cpp::Runtime::Root player_root(g_runtime, player);
        void* battle = try_field(player, "playerBattleData");
        void* chars = try_field(player, "charChesses");
        if (!chars && battle) chars = try_field(battle, "charChesses");
        if (chars) read_items(chars, next.chars, true);
        void* equips = try_field(player, "equipChesses");
        if (!equips && battle) equips = try_field(battle, "equipChesses");
        if (equips) read_items(equips, next.equips, false);
        read_positions(player, next);
        next.swift = bond_stack(player, "swiftShip");
        next.skillful = bond_stack(player, "skillfulShip");
        next.kjerag = bond_stack(player, "kjeragShip");
        next.kjerag_active = bond_active(player, "kjeragShip");
        next.mira = bond_stack(player, "miraShip");
        next.visi = bond_stack(player, "visiShip");
    }

    for (PosInfo& entry : next.positions) {
        for (const ItemInfo& unit : next.chars) {
            if (unit.inst == entry.inst) {
                entry.id = unit.id;
                break;
            }
        }
    }

    next.ok = true;
    std::lock_guard lock(g_state_mutex);
    g_state = std::move(next);
}

State state_copy() {
    std::lock_guard lock(g_state_mutex);
    return g_state;
}

// ---------------------------------------------------------------------------
// state queries

int count_id(const State& state, const std::string& id) {
    int total = 0;
    for (const ItemInfo& unit : state.chars) {
        if (unit.id == id) ++total;
    }
    return total;
}

std::vector<const ItemInfo*> find_id(const State& state, const std::string& id) {
    std::vector<const ItemInfo*> out;
    for (const ItemInfo& unit : state.chars) {
        if (unit.id == id) out.push_back(&unit);
    }
    return out;
}

// 赤刃明霄陈（所有 diy 槽位都算同一只）
int count_diy(const State& state, bool elite_only) {
    int total = 0;
    for (const ItemInfo& unit : state.chars) {
        if (!is_diy_id(unit.id)) continue;
        if (elite_only && !has_suffix(unit.id, "_b")) continue;
        ++total;
    }
    return total;
}

std::vector<const ItemInfo*> find_diy(const State& state, bool elite_only) {
    std::vector<const ItemInfo*> out;
    for (const ItemInfo& unit : state.chars) {
        if (!is_diy_id(unit.id)) continue;
        if (elite_only && !has_suffix(unit.id, "_b")) continue;
        out.push_back(&unit);
    }
    return out;
}

bool is_worn(const State& state, int equip_inst) {
    for (const ItemInfo& unit : state.chars) {
        for (int slot : unit.slots) {
            if (slot == equip_inst) return true;
        }
    }
    return false;
}

// 装备栏网格里有没有这个装备（能发 ReqEquipItem 的前提）。
// 三合一把装备退回来时，装备栏满 5 格的话会有一件掉在网格外——
// 它还在 equips 列表里、也不「已装」，但按坐标找不到，ReqEquipItem 必然失败。
bool in_equip_hand(const State& state, int equip_inst) {
    for (const PosInfo& entry : state.positions) {
        if (entry.inst == equip_inst && entry.type == 1) return true;
    }
    return false;
}

// 装备栏（5 格手牌区）占用情况。占满时再买装备，服务器直接拒 —— 3 秒后变成
// 「买入回包超时」把整个循环停掉。所以任何会往装备栏塞东西的购买都要先看这个。
int equip_hand_used(const State& state) {
    int used = 0;
    for (const PosInfo& entry : state.positions) {
        if (entry.type == 1) ++used;
    }
    return used;
}

int equip_hand_capacity(const State& state) {
    return static_cast<int>(state.equip_hand_grids.size());
}

bool equip_hand_full(const State& state) {
    const int cap = equip_hand_capacity(state);
    if (cap <= 0) return false;   // 容量没读到就别拦
    return equip_hand_used(state) >= cap;
}

// 会往装备栏塞东西的购买：装备本身，以及「获得时给装备」的干员（诗怀雅给盟约之币）。
bool buy_needs_equip_slot(const std::string& id) {
    return !is_char_id(id) || id == "chess_char_3_27_a" || id == "chess_char_3_27_b";
}

bool buy_blocked_by_equip_hand(const State& state, const std::string& id, const char* tag) {
    if (!buy_needs_equip_slot(id)) return false;
    if (!equip_hand_full(state)) return false;
    log("AR: %s 装备栏满 %d/%d —— 跳过买 %s（发了也是被拒，会把循环停掉）", tag,
        equip_hand_used(state), equip_hand_capacity(state), display_name(id).c_str());
    return true;
}

int free_equip(const State& state, const std::string& id) {
    for (const ItemInfo& item : state.equips) {
        if (item.id == id && !is_worn(state, item.inst) && in_equip_hand(state, item.inst)) {
            return item.inst;
        }
    }
    return -1;
}

// 多 id 版本
bool unit_wears(const State& state, const ItemInfo& unit,
                const std::vector<std::string>& ids) {
    for (int slot : unit.slots) {
        for (const ItemInfo& item : state.equips) {
            if (item.inst != slot) continue;
            for (const std::string& id : ids) {
                if (item.id == id) return true;
            }
        }
    }
    return false;
}

int free_item_of(const State& state, const std::vector<std::string>& ids) {
    for (const ItemInfo& item : state.equips) {
        bool wanted = false;
        for (const std::string& id : ids) {
            if (item.id == id) wanted = true;
        }
        if (!wanted) continue;
        if (is_worn(state, item.inst)) continue;
        if (!in_equip_hand(state, item.inst)) continue;   // 掉在网格外的不算可用
        return item.inst;
    }
    return -1;
}

// 手里有没有（装备栏里的任意实例，不管是否已被装）
bool owns_item(const State& state, const std::vector<std::string>& ids) {
    for (const ItemInfo& item : state.equips) {
        for (const std::string& id : ids) {
            if (item.id == id) return true;
        }
    }
    return false;
}

bool has_item_on(const State& state, const ItemInfo& unit, const std::string& id) {
    for (int slot : unit.slots) {
        for (const ItemInfo& item : state.equips) {
            if (item.inst == slot && item.id == id) return true;
        }
    }
    return false;
}

int slot_of(const State& state, const std::string& id) {
    for (const SlotInfo& slot : state.slots) {
        if (slot.id == id) return slot.slot;
    }
    return -1;
}

int slot_price_of(const State& state, int slot) {
    for (const SlotInfo& item : state.slots) {
        if (item.slot == slot) return item.price;
    }
    return 0;
}

// ChessPositionInfo.position 的打包格式（PID 26316 两次实拖反解确认）：
//     packed = p0 * 65536 + p1      p0 = GridPosition 第一个 int，p1 = 第二个
// 证据：锏 (p0=18,p1=4) -> (p0=17,p1=8) 的移动，快照里
//       start=(18,4) end=(17,8)，恰好对应 packed 1179652 与 1114120。
void decode_position(int packed, int* p0, int* p1) {
    int low = packed & 0xFFFF;
    if (low >= 0x8000) low -= 0x10000;        // 低 16 位按有符号解释
    const int high = (packed - low) / 65536;  // 精确除法，别用右移（符号扩展会骗你）
    if (p0) *p0 = high;
    if (p1) *p1 = low;
}

const char* op_name(int op) {
    switch (op) {
        case 0: return "MOVE_ONLY";
        case 1: return "WITHDRAW";
        case 2: return "EQUIP_ITEM";
        case 3: return "REPLACE_EQUIP";
        case 4: return "USE_MAGIC";
        default: return "?";
    }
}

// 0=下 1=右 2=上 3=左（由两次实拖推出：下→右 时 0→1，右→左 时 1→3）
const char* dir_name(int dir) {
    switch (dir) {
        case 0: return "下";
        case 1: return "右";
        case 2: return "上";
        case 3: return "左";
        default: return "?";
    }
}

// 备战席不是网格坐标：packed 是负的槽位下标，真实坐标要去 charHandGrids /
// equipHandGrids 里按这个下标取。场上单位才是 packed = y*65536 + x。
bool resolve_pos(const State& state, const PosInfo& entry, int* x, int* y,
                 const char** how) {
    if (entry.packed <= 0) {
        const int index = -entry.packed;
        const std::vector<Grid>& list =
            (entry.type == 1) ? state.equip_hand_grids : state.char_hand_grids;
        if (index >= 0 && index < static_cast<int>(list.size())) {
            const Grid& grid = list[static_cast<size_t>(index)];
            if (x) *x = grid.x;
            if (y) *y = grid.y;
            if (how) *how = (entry.type == 1) ? "equipHand" : "charHand";
            return true;
        }
    }
    if (entry.packed != 0) {
        decode_position(entry.packed, x, y);
        if (how) *how = "board";
        return true;
    }
    return false;
}

int pos_of_inst(const State& state, int inst, int* x, int* y) {
    // 同一 instId 可能同时有 CHAR 与 TOKEN 两条位置记录（召唤物沿用了干员的 instId）——优先 CHAR/EQUIP
    const PosInfo* best = nullptr;
    for (const PosInfo& entry : state.positions) {
        if (entry.inst != inst) continue;
        if (!best || (entry.type == 0 && best->type != 0)) best = &entry;
    }
    if (!best) return 0;
    return resolve_pos(state, *best, x, y, nullptr) ? 1 : 0;
}

// ---- 场地相关的纯查询（全部基于 State，零坐标常量） ----

bool on_field(const State& state, int p0, int p1) {
    for (const Grid& cell : state.battle_cells) {
        if (cell.x == p0 && cell.y == p1) return true;
    }
    return false;
}

bool cell_taken(const State& state, int p0, int p1, int except_inst) {
    for (const PosInfo& entry : state.positions) {
        if (entry.inst == except_inst) continue;
        int q0 = 0;
        int q1 = 0;
        if (!resolve_pos(state, entry, &q0, &q1, nullptr)) continue;
        if (q0 == p0 && q1 == p1) return true;
    }
    return false;
}

// 备战席空位
bool free_hand_cell(const State& state, Grid* out) {
    for (const Grid& cell : state.char_hand_grids) {
        if (cell_taken(state, cell.x, cell.y, -1)) continue;
        if (out) *out = cell;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// command queue (render thread queues, game thread executes)

enum class Op {
    Buy,
    Refresh,
    Upgrade,
    SellXy,
    SellInst,
    SellElite,
    SellNewest,
    Equip,
    EquipRoutine,
    Choice,
    Sweep,
    Probe,
};

struct Cmd {
    Op op = Op::Probe;
    std::string arg;
    std::string arg2;
    int a = 0;
    int b = 0;
    int c = 0;
    int d = -1;                // move=inst,p0,p1,dir: explicit facing override (-1 = keep current)
    int limit = 0;            // >0: 持有(普通+精英)达到这个数就不买
    bool skip_if_elite = false;  // true: 已有精英版就不买
    bool sell_after = false;     // true: 买完立刻把刚买的这颗卖掉（忍冬/缪尔赛思/耶拉/卡涅利安/仇白）
    bool sell_if_elite = false;  // true: 已持有精锐时，买完立刻把刚买的这颗普通卖掉（逻各斯/黍/锏）
};

std::mutex g_cmd_mutex;
std::deque<Cmd> g_cmds;
std::atomic<bool> g_live{false};      // false = 干跑，只打日志
std::atomic<bool> g_gate_rules{true}; // 按规格书门槛拦截（迅捷/灵巧/上限/魔王）
std::atomic<bool> g_gate_coin{true};  // B 组要求 coin > 8
// 是否允许真的发卖棋请求。位置编码已经实测解出（packed = y*65536 + x），
// 但仍然默认关，确认过一次手动卖之后再勾。
// 「买完就卖」的四位（忍冬/缪尔赛思/耶拉/卡涅利安）也走这个开关。
std::atomic<bool> g_allow_sell{false};
// 三个买卖开关：关掉就完全跳过对应的买卖操作
std::atomic<bool> g_switch_rendong{true};   // 4. 忍冬
std::atomic<bool> g_switch_qiubai{true};    // 5. 仇白
std::atomic<bool> g_switch_swire{true};     // A 组 诗怀雅（买完就卖，拿盟约之币）
std::atomic<bool> g_switch_viv{true};       // B 组 2. 薇薇安娜（不勾选就永远不买）
std::atomic<bool> g_switch_eyja{true};      // B 组 2b. 艾雅法拉（不勾选就永远不买）
std::atomic<bool> g_switch_lapp{true};      // B 组 2c. 荒芜拉普兰德（不勾选就永远不买）
// 买卖策略（每张卡独立，界面「买卖策略」栏调）：
//   1 = 买入后立即出售（买到的普通立刻卖）
//   2 = 买入后若有精锐形态则出售精锐形态（普通留着，凑成对后卖精锐）
//   3 = 买入后若有精锐形态则出售普通形态（买到的普通，有精锐才卖，没有就攒着）
//   4 = 三合一后立即出售那张精锐（普通一直攒着，三合一成了精锐就卖掉它）
// 逻各斯 / 锏 只在「切换前」（剩余 > 切换点）吃这里的设置；切换后一律按 3 的老规矩。
std::atomic<int> g_policy_logos{2};    // 逻各斯
std::atomic<int> g_policy_jian{4};     // 锏（D 组默认 4 = 三合一卖精锐）
std::atomic<int> g_policy_shu{2};      // 黍
std::atomic<int> g_policy_swire{1};    // 诗怀雅（默认 1 = 买完就卖，换盟约之币）
std::atomic<int> g_policy_rendong{1};  // 忍冬
std::atomic<int> g_policy_qiubai{4};   // 仇白（D 组默认 4）
std::atomic<int> g_policy_xuelie{4};   // 雪猎（D 组）
std::atomic<int> g_policy_jiaofeng{4}; // 角峰（D 组）
// 赤刃明霄陈（diy）精锐上限，跟薇薇安娜同一套语义：普通版按三合一攒到 上限 × 3 份
std::atomic<int> g_diy_limit{1};

// 策略卡表：base 是 _a 基础 id；sw 非空表示这张卡受某个开关控制（关掉就永远不买）
struct SellPolicyCard {
    const char* base;
    const char* label;
    std::atomic<int>* value;
    std::atomic<bool>* sw;
    bool time_gated;
};
const SellPolicyCard kSellPolicies[] = {
    {"chess_char_6_08_a", "逻各斯", &g_policy_logos, nullptr, true},
    {"chess_char_6_14_a", "锏", &g_policy_jian, nullptr, true},
    {"chess_char_5_05_a", "黍", &g_policy_shu, nullptr, false},
    {"chess_char_3_27_a", "诗怀雅", &g_policy_swire, nullptr, false},
    {"chess_char_3_13_a", "忍冬", &g_policy_rendong, &g_switch_rendong, false},
    {"chess_char_4_23_a", "仇白", &g_policy_qiubai, &g_switch_qiubai, false},
    {"chess_char_2_05_a", "雪猎", &g_policy_xuelie, nullptr, false},
    {"chess_char_1_06_a", "角峰", &g_policy_jiaofeng, nullptr, false},
};
// 锏 / 逻各斯 的买卖策略切换点（秒）：
//   剩余 > 这个值  -> 凑「精锐+普通」对，然后卖精锐
//   剩余 <= 这个值 -> 维持「买完就卖普通」
std::atomic<int> g_pair_switch_sec{60};
// 薇薇安娜 / 艾雅法拉 / 荒芜拉普兰德 想要的「精锐」个数（0~3 下拉可选）；
// 0 = 跳过这个干员，永远不买；普通版按三合一自动攒，普通+精锐合计上限 = 上限 × 3
std::atomic<int> g_viv_limit{1};
std::atomic<int> g_eyja_limit{1};
std::atomic<int> g_lapp_limit{1};

// 「精锐上限 + 开关」三张卡共用一张表：b_rules 的 2 / 2b / 2c、拟态物质、三选一都查它
struct EliteLimitCard {
    const char* base;
    const char* label;
    std::atomic<bool>* sw;
    std::atomic<int>* limit;
};
const EliteLimitCard kEliteLimitCards[] = {
    {"chess_char_5_11_a", "薇薇安娜", &g_switch_viv, &g_viv_limit},
    {"chess_char_4_02_a", "艾雅法拉", &g_switch_eyja, &g_eyja_limit},
    {"chess_char_6_06_a", "荒芜拉普兰德", &g_switch_lapp, &g_lapp_limit},
};

const EliteLimitCard* elite_limit_card(const char* base) {
    for (const EliteLimitCard& card : kEliteLimitCards) {
        if (strcmp(card.base, base) == 0) return &card;
    }
    return nullptr;
}

void push(Cmd cmd) {
    std::lock_guard lock(g_cmd_mutex);
    if (g_cmds.size() > 24) g_cmds.pop_front();
    g_cmds.push_back(std::move(cmd));
}

// buy watcher: diff the owned lists so "newest unit" and "对应装备" are found by
// observation instead of by guessing ids.
struct BuyWatch {
    bool active = false;
    std::string bought;
    std::set<int> chars_before;
    std::set<int> equips_before;
    ULONGLONG started = 0;
    ULONGLONG last_change = 0;
    std::vector<int> new_chars;
    std::vector<int> new_equips;
};
BuyWatch g_watch;

void watch_start(const State& state, const std::string& bought) {
    g_watch = BuyWatch{};
    g_watch.active = true;
    g_watch.bought = bought;
    g_watch.started = GetTickCount64();
    g_watch.last_change = g_watch.started;
    for (const ItemInfo& unit : state.chars) g_watch.chars_before.insert(unit.inst);
    for (const ItemInfo& item : state.equips) g_watch.equips_before.insert(item.inst);
    log("AR: WATCH start for %s (chars=%zu equips=%zu)", display_full(bought).c_str(),
        state.chars.size(), state.equips.size());
}

void watch_update(const State& state) {
    if (!g_watch.active) return;
    const ULONGLONG now = GetTickCount64();
    for (const ItemInfo& unit : state.chars) {
        if (g_watch.chars_before.count(unit.inst)) continue;
        if (std::find(g_watch.new_chars.begin(), g_watch.new_chars.end(), unit.inst) !=
            g_watch.new_chars.end()) {
            continue;
        }
        g_watch.new_chars.push_back(unit.inst);
        g_watch.last_change = now;
        log("AR: WATCH +char inst=%d %s", unit.inst, display_full(unit.id).c_str());
    }
    for (const ItemInfo& item : state.equips) {
        if (g_watch.equips_before.count(item.inst)) continue;
        if (std::find(g_watch.new_equips.begin(), g_watch.new_equips.end(), item.inst) !=
            g_watch.new_equips.end()) {
            continue;
        }
        g_watch.new_equips.push_back(item.inst);
        g_watch.last_change = now;
        log("AR: WATCH +equip inst=%d %s", item.inst, display_full(item.id).c_str());
    }
    // settle as soon as we have something and 120 ms passed with no new arrivals.
    // 缪尔赛思那 3 颗变形同构体实测只差 2 ms 到达，120 ms 足够；
    // 卖只看干员那颗，装备漏记也不影响（后面靠 free_equip 扫全表）。
    const bool found_something = !g_watch.new_chars.empty() || !g_watch.new_equips.empty();
    if (found_something && now - g_watch.last_change >= 80) {
        g_watch.active = false;
        log("AR: WATCH settled chars=%zu equips=%zu", g_watch.new_chars.size(),
            g_watch.new_equips.size());
    } else if (now - g_watch.started > 5000) {
        g_watch.active = false;
        log("AR: WATCH settled (timeout) chars=%zu equips=%zu", g_watch.new_chars.size(),
            g_watch.new_equips.size());
    }
}

// ---------------------------------------------------------------------------
// request senders (game thread only)

bool send_buy_special(int slot, bool special) {
    void* manager = live_manager();
    if (!manager) {
        log("AR: buy %d -> no manager", slot);
        return false;
    }
    ark::il2cpp::Runtime::Root root(g_runtime, manager);
    try {
        void* method = g_runtime.method(g_binding.manager_class, "ReqBuyChess", 2,
                                        {"System.Int32", "System.Boolean"});
        int value = slot;
        bool flag = special;
        stepf("ReqBuyChess(%d,%s)", slot, special ? "true" : "false");
        g_runtime.invoke(method, manager, {&value, &flag});
        step_idle();
        log("AR: ReqBuyChess(%d, %s) sent", slot, special ? "true" : "false");
        return true;
    } catch (const std::exception& error) {
        step_idle();
        log("AR: ReqBuyChess(%d) failed: %s", slot, error.what());
        return false;
    }
}

bool send_buy(int slot) { return send_buy_special(slot, false); }

bool send_refresh() {
    void* manager = live_manager();
    if (!manager) return false;
    ark::il2cpp::Runtime::Root root(g_runtime, manager);
    try {
        void* method = g_runtime.method(g_binding.manager_class, "ReqShopRefresh", 0);
        stepf("ReqShopRefresh()");
        g_runtime.invoke(method, manager, {});
        step_idle();
        log("AR: ReqShopRefresh() sent");
        return true;
    } catch (const std::exception& error) {
        step_idle();
        log("AR: ReqShopRefresh failed: %s", error.what());
        return false;
    }
}

bool send_upgrade() {
    void* manager = live_manager();
    if (!manager) return false;
    ark::il2cpp::Runtime::Root root(g_runtime, manager);
    try {
        void* method = g_runtime.method(g_binding.manager_class, "ReqShopUpgrade", 0);
        stepf("ReqShopUpgrade()");
        g_runtime.invoke(method, manager, {});
        step_idle();
        log("AR: ReqShopUpgrade() sent");
        return true;
    } catch (const std::exception& error) {
        step_idle();
        log("AR: ReqShopUpgrade failed: %s", error.what());
        return false;
    }
}

// GridPosition is an 8-byte value type (two int32); the invoke convention wants
// a pointer to the value buffer, which is exactly what &grid is.
bool send_sell_xy(int x, int y) {
    void* manager = live_manager();
    if (!manager) return false;
    if (!g_binding.sell_or_destroy) {
        log("AR: ReqSellOrDestroy method not resolved");
        return false;
    }
    ark::il2cpp::Runtime::Root root(g_runtime, manager);
    struct GridPair {
        int x;
        int y;
    } grid{x, y};
    try {
        stepf("ReqSellOrDestroy(%d,%d)", x, y);
        g_runtime.invoke(g_binding.sell_or_destroy, manager, {&grid});
        step_idle();
        log("AR: ReqSellOrDestroy(%d,%d) sent", x, y);
        return true;
    } catch (const std::exception& error) {
        step_idle();
        log("AR: ReqSellOrDestroy(%d,%d) failed: %s", x, y, error.what());
        return false;
    }
}

bool send_equip(int equip, int target, int replaced) {
    void* manager = live_manager();
    if (!manager) return false;
    ark::il2cpp::Runtime::Root root(g_runtime, manager);
    try {
        void* method = g_runtime.method(g_binding.manager_class, "ReqEquipItem", 3,
                                        {"System.Int32", "System.Int32", "System.Int32"});
        int a = equip;
        int b = target;
        int c = replaced;
        stepf("ReqEquipItem(%d,%d,%d)", a, b, c);
        g_runtime.invoke(method, manager, {&a, &b, &c});
        step_idle();
        log("AR: ReqEquipItem(%d,%d,%d) sent", a, b, c);
        return true;
    } catch (const std::exception& error) {
        step_idle();
        log("AR: ReqEquipItem failed: %s", error.what());
        return false;
    }
}

// 卖掉「刚买进来的那一颗」。用于「已有精锐后，买入普通立刻卖掉普通」。
// 如果刚买的那颗因为三合一变成了精锐，则不卖 —— 规则是卖普通，不卖精锐。
bool sell_newest_unit(const State& state, const char* tag, bool live) {
    if (g_watch.new_chars.empty()) {
        log("AR: [%s] 没抓到刚买的单位，跳过卖", tag);
        return false;
    }
    const int inst = g_watch.new_chars.back();
    std::string id;
    for (const ItemInfo& unit : state.chars) {
        if (unit.inst == inst) {
            id = unit.id;
            break;
        }
    }
    if (is_char_elite(id)) {
        log("AR: [%s] 刚买那颗合成了精锐 (%s)，按规则不卖精锐", tag, display_full(id).c_str());
        return false;
    }
    int x = 0;
    int y = 0;
    if (!pos_of_inst(state, inst, &x, &y)) {
        log("AR: [%s] inst=%d 没有坐标，请手动卖", tag, inst);
        return false;
    }
    log("AR: [%s] 卖掉 inst=%d %s at (%d,%d)", tag, inst, display_full(id).c_str(), x, y);
    if (live) send_sell_xy(x, y);
    return true;
}

// 策略 4：刚买的那颗触发了「三合一」—— 把新合成的那张精锐立刻卖掉。
bool sell_merged_elite(const State& state, const char* tag, bool live) {
    for (int inst : g_watch.new_chars) {
        std::string id;
        for (const ItemInfo& unit : state.chars) {
            if (unit.inst == inst) {
                id = unit.id;
                break;
            }
        }
        if (id.empty() || !is_char_elite(id)) continue;   // 只认精锐（三合一的结果）
        int x = 0;
        int y = 0;
        if (!pos_of_inst(state, inst, &x, &y)) {
            log("AR: [%s] 三合一精锐 inst=%d 没有坐标，请手动卖", tag, inst);
            return false;
        }
        log("AR: [%s] 三合一成精锐 %s inst=%d at (%d,%d) → 策略 4 立刻卖掉", tag,
            display_full(id).c_str(), inst, x, y);
        if (live) send_sell_xy(x, y);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// rule gates (信息公开化：拦下来也说清楚为什么)

bool is_a_group(const std::string& id) {
    return id == "chess_char_6_08_a" || id == "chess_char_5_05_a" ||
           id == "chess_char_3_27_a";
}

const char* buy_gate(const State& state, const Cmd& cmd) {
    const std::string& id = cmd.arg;

    if (cmd.limit > 0) {
        const std::string elite = elite_of(id);
        const int total = count_id(state, id) + (elite.empty() ? 0 : count_id(state, elite));
        if (total >= cmd.limit) return "已达持有上限";
    }
    if (cmd.skip_if_elite) {
        const std::string elite = elite_of(id);
        if (!elite.empty() && count_id(state, elite) >= 1) return "已有精锐版，按设定不买";
    }
    if (!g_gate_rules.load()) return nullptr;

    if (id == "chess_char_3_13_a" && state.swift >= 0 && state.swift >= 230) {
        return "迅捷已 >= 230，不需要再刷忍冬";
    }
    if (id == "chess_char_4_23_a" && state.skillful >= 0 && state.skillful >= 490) {
        return "灵巧已 >= 490，不需要再刷仇白";
    }
    if ((id == "chess_item_3_04_e_a" || id == "chess_char_3_02_a") && state.swift >= 0 &&
        state.swift < 230) {
        return "迅捷还 < 230，作战粮阶段未到";
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// execution

void dump_owned(const State& state) {
    log("AR: ---- owned chars (%zu) ----", state.chars.size());
    for (const ItemInfo& unit : state.chars) {
        std::string slots;
        for (int slot : unit.slots) slots += std::to_string(slot) + " ";
        log("AR:   char inst=%d %s%s slots=[%s]", unit.inst, display_full(unit.id).c_str(),
            is_char_elite(unit.id) ? " [精英]" : "", slots.c_str());
    }
    log("AR: ---- owned equips (%zu) ----", state.equips.size());
    for (const ItemInfo& item : state.equips) {
        log("AR:   equip inst=%d %s%s", item.inst, display_full(item.id).c_str(),
            is_worn(state, item.inst) ? " [已装]" : " [空闲]");
    }
}

void dump_positions(const State& state) {
    log("AR: ---- positions (%zu) from %s  charHand=%zu equipHand=%zu ----", state.positions.size(),
        state.pos_source.c_str(), state.char_hand_grids.size(), state.equip_hand_grids.size());
    for (const PosInfo& entry : state.positions) {
        int px = 0;
        int py = 0;
        const char* how = "?";
        const bool ok = resolve_pos(state, entry, &px, &py, &how);
        log("AR:   inst=%-5d %-30s packed=%-9d type=%d -> %s (%d, %d)", entry.inst,
            display_full(entry.id).c_str(), entry.packed, entry.type,
            ok ? how : "解不出", px, py);
    }
}

void report_elite_rule(const State& state, const std::string& base, int need_normal) {
    (void)need_normal;
    const std::string elite = elite_of(base);
    const int normal = count_id(state, base);
    const int gold = elite.empty() ? 0 : count_id(state, elite);
    log("AR: [rule] %s  普通(%s)=%d  精锐(%s)=%d  -> %s", display_name(base).c_str(),
        base.c_str(), normal, elite.empty() ? "?" : elite.c_str(), gold,
        gold >= 1 ? "已有精锐：以后买到的普通立刻卖掉" : "还没有精锐：继续攒到三合一");
}

// 卖一颗精英。返回 true 表示「做了动作」（干跑也算）。
// 判定照规格书：精英 >= 1 且 普通 >= need_normal。
bool try_sell_elite(const State& state, const std::string& base, int need_normal, bool live,
                    const char* tag) {
    const std::string elite = elite_of(base);
    report_elite_rule(state, base, need_normal);
    if (elite.empty()) {
        log("AR: [%s] %s 没有精英版", tag, base.c_str());
        return false;
    }
    const std::vector<const ItemInfo*> golds = find_id(state, elite);
    if (golds.empty()) {
        log("AR: [%s] 场上没有精英 %s，不卖", tag, display_name(elite).c_str());
        return false;
    }
    if (count_id(state, base) < need_normal) {
        log("AR: [%s] 普通 %s 只有 %d 个，不足 %d，不卖", tag, display_name(base).c_str(),
            count_id(state, base), need_normal);
        return false;
    }
    const ItemInfo* pick = golds.front();
    for (const ItemInfo* candidate : golds) {
        if (candidate->slots.empty()) {
            pick = candidate;
            break;
        }
    }
    int x = 0;
    int y = 0;
    if (!pos_of_inst(state, pick->inst, &x, &y)) {
        log("AR: [%s] 找不到 inst=%d 的坐标，改用「卖坐标」手动指定", tag, pick->inst);
        return false;
    }
    log("AR: [%s] 卖精英 inst=%d %s at (%d,%d)", tag, pick->inst,
        display_full(pick->id).c_str(), x, y);
    if (live) send_sell_xy(x, y);
    return true;
}

// ---------------------------------------------------------------------------
// 定义在下面的拟态合成区，三选一要先判断同构体数量
int iso_total(const State& state);
// 定义在 A 组诗怀雅那一段（exec 的手动按钮要用）
bool wear_coin_step(const State& state, const char* tag, bool live);
// 定义在装备区（mira_idol_step 要先判槽满 / 防重发）
bool equip_repeat_guard(const std::string& key);
bool equip_slot_full(const ItemInfo& unit);

// 三选一（买满 3 个同名普通干员后触发）
//
// 表现：商店只剩 3 格，刷新和冻结都是灰的，必须选一个，选完退回正常商店。
// 判定：ShopDataModel.goodsType == 1。
//
// 策略：有 A/B 组要的就选它；一个都不要就随便选第一个，然后立刻卖掉。

// 当前 / 最近一次循环的种类（loop_start 写，loop_finish 清 0）。
// 三选一优先级、仇白的切换点都要按「跑的是哪一组」切换。
enum LoopKind {
    kLoopNone = 0,
    kLoopA = 1,       // 逻各斯 / 黍 / 刷新
    kLoopB = 2,       // 锏..7. / 刷新
    kLoopAB = 3,      // A 组优先，落空转 B 组，再落空才刷新
    kLoopABVisi = 4,  // 同 AB，但远见层数 < 150 时跳过 B 组
    kLoopD = 5,       // D 组：陈 / 锏 / 雪猎 / 角峰 / 仇白 / 魔王
    kLoopAD = 6,      // A 组优先，落空转 D 组，再落空才刷新
};
std::atomic<int> g_loop_kind{0};

// 跑的是不是 D 组那一套（D 或 AD）：仇白的切换点、三选一优先级都按这个切
bool d_group_active() {
    const int kind = g_loop_kind.load();
    return kind == kLoopD || kind == kLoopAD;
}

// A 组在前，B 组按 1. 到 7. 的顺序。普通版和精英版都认。
// mode: 0 = 留着 / 1 = 已有精锐就把这颗普通卖掉 / 2 = 拿完就卖（燃料干员）
struct ChoiceTarget {
    const char* id;
    int mode;
};

const ChoiceTarget kChoiceTargets[] = {
    {"chess_char_6_08_a", 1},    // A 逻各斯
    {"chess_char_5_05_a", 1},    // A 黍
    {"chess_char_3_27_a", 2},    // A 诗怀雅：拿完就卖（顺手拿盟约之币）
    {"chess_char_6_14_a", 1},    // B1. 锏
    {"chess_char_5_11_a", 1},    // B2. 薇薇安娜：已有精锐就把多余的卖掉
    {"chess_char_4_02_a", 1},    // B2b. 艾雅法拉：同上
    {"chess_char_6_06_a", 1},    // B2c. 荒芜拉普兰德：同上
    {"chess_char_6_12_a", 1},    // B3. 魔王：已有精锐就把多余的卖掉
    {"chess_char_3_13_a", 2},    // B4. 忍冬：拿完就卖
    {"chess_char_4_23_a", 2},    // B5. 仇白：拿完就卖
    {"chess_char_6_19_a", 2},    // B6. 缪尔赛思：拿完就卖
    {"chess_char_3_08_a", 2},    // B6. 耶拉：拿完就卖
    {"chess_char_3_02_a", 2},    // B7. 卡涅利安：拿完就卖
    {"chess_item_4_10_e_a", 0},  // 谢拉格不融冰：留着
    {"chess_item_6_03_e_a", 0},  // 变形同构体：留着
    {"chess_item_3_04_e_a", 0},  // 迅捷作战粮：留着
};

// D 组的三选一优先级（只在 D 循环里生效）：按 ① → ⑤ 的顺序
//   赤刃明霄陈（diy，模式 1：精锐到上限就把普通卖掉）→ 锏 → 雪猎 → 角峰 → 仇白 → 魔王
//   → 缪尔赛思（同 B 组：拿完就卖，出同构体）→ 不融冰 / 变形同构体
const ChoiceTarget kChoiceTargetsD[] = {
    {"diy", 1},                  // 赤刃明霄陈（所有 diy 槽位）
    {"chess_char_6_14_a", 1},    // ② 锏
    {"chess_char_2_05_a", 1},    // ② 雪猎
    {"chess_char_1_06_a", 1},    // ② 角峰
    {"chess_char_4_23_a", 1},    // ③ 仇白
    {"chess_char_6_12_a", 1},    // ⑤ 魔王
    {"chess_char_6_19_a", 2},    // 缪尔赛思：拿完就卖（出同构体）
    {"chess_item_4_10_e_a", 0},  // 谢拉格不融冰：留着
    {"chess_item_6_03_e_a", 0},  // 变形同构体：留着
};

// AD 合并循环：A 组优先，然后 D 组那套（陈 / 锏 / 雪猎 / 角峰 / 仇白 / 魔王）
const ChoiceTarget kChoiceTargetsAD[] = {
    {"chess_char_6_08_a", 1},    // A 逻各斯
    {"chess_char_5_05_a", 1},    // A 黍
    {"chess_char_3_27_a", 2},    // A 诗怀雅：拿完就卖
    {"diy", 1},                  // 赤刃明霄陈（所有 diy 槽位）
    {"chess_char_6_14_a", 1},    // 锏
    {"chess_char_2_05_a", 1},    // 雪猎
    {"chess_char_1_06_a", 1},    // 角峰
    {"chess_char_4_23_a", 1},    // 仇白
    {"chess_char_6_12_a", 1},    // 魔王
    {"chess_char_6_19_a", 2},    // 缪尔赛思：拿完就卖（出同构体）
    {"chess_item_4_10_e_a", 0},  // 谢拉格不融冰：留着
    {"chess_item_6_03_e_a", 0},  // 变形同构体：留着
};

const ChoiceTarget* active_choice_targets(size_t* count) {
    const int kind = g_loop_kind.load();
    if (kind == kLoopD) {
        *count = sizeof(kChoiceTargetsD) / sizeof(kChoiceTargetsD[0]);
        return kChoiceTargetsD;
    }
    if (kind == kLoopAD) {
        *count = sizeof(kChoiceTargetsAD) / sizeof(kChoiceTargetsAD[0]);
        return kChoiceTargetsAD;
    }
    *count = sizeof(kChoiceTargets) / sizeof(kChoiceTargets[0]);
    return kChoiceTargets;
}

struct PostBuyJob {
    bool active = false;
    bool sell_after = false;
    std::string label;     // 日志用：买的是谁
    ULONGLONG deadline = 0;
};
PostBuyJob g_post_buy;

void dump_choice(const State& state, const char* tag) {
    log("AR: [%s] ---- 三选一状态 ----", tag);
    log("AR: [%s]   goodsType=%d  choice=%s  slots=%zu  coin=%d  level=%d  free=%d", tag,
        state.goods_type, state.choice ? "yes" : "no", state.slots.size(), state.coin, state.level,
        state.free_refresh);
    for (const SlotInfo& slot : state.slots) {
        const bool elite = is_char_elite(slot.id);
        std::string in_priority = "-";
        size_t target_count = 0;
        const ChoiceTarget* targets = active_choice_targets(&target_count);
        for (size_t ti = 0; ti < target_count; ++ti) {
            const ChoiceTarget& target = targets[ti];
            const bool is_diy = strcmp(target.id, "diy") == 0;
            const std::string elite_id = is_diy ? std::string() : elite_of(target.id);
            const bool hit = is_diy ? is_diy_id(slot.id)
                                    : (slot.id == target.id ||
                                       (!elite_id.empty() && slot.id == elite_id));
            if (hit) {
                in_priority = (is_diy ? std::string("赤刃明霄陈") : std::string(target.id)) +
                              (target.mode == 2 ? " [拿完就卖]"
                                                : (target.mode == 1 ? " [有精锐则卖]" : " [留着]"));
            }
        }
        log("AR: [%s]   slot=%d %-30s price=%d%s%s  想要=%s", tag, slot.slot,
            display_full(slot.id).c_str(), slot.price, elite ? " [精英]" : "",
            slot.frozen ? " frozen" : "", in_priority.c_str());
    }
}

// 选一个并（可选）卖掉。返回是否发出了请求（干跑返回 false）。
bool do_choice(const State& state, bool live, const char* tag, bool* want_sell_out) {
    if (state.slots.empty()) {
        log("AR: [%s] goodsType=%d 但格子是空的，可能已经选完了", tag, state.goods_type);
        if (want_sell_out) *want_sell_out = false;
        return false;
    }

    const SlotInfo* pick = nullptr;
    std::string reason;
    int mode = -1;
    const bool iso_full = iso_total(state) >= 7;
    size_t target_count = 0;
    const ChoiceTarget* targets = active_choice_targets(&target_count);
    for (size_t ti = 0; ti < target_count; ++ti) {
        const ChoiceTarget& target = targets[ti];
        if (iso_full && strcmp(target.id, "chess_char_6_19_a") == 0) {
            log("AR: 三选一 同构体已经有 %d 颗（>=7），跳过缪尔赛思", iso_total(state));
            continue;
        }
        // 上限卡（薇薇安娜 / 艾雅法拉 / 荒芜拉普兰德）：开关 OFF 或 上限 0 -> 三选一也不拿
        if (const EliteLimitCard* limit_card = elite_limit_card(target.id)) {
            if (!limit_card->sw->load() || limit_card->limit->load() <= 0) continue;
        }
        const bool is_diy = strcmp(target.id, "diy") == 0;
        if (is_diy && g_diy_limit.load() <= 0) continue;   // 陈上限 0 = 跳过，三选一也不拿
        const std::string elite_id = is_diy ? std::string() : elite_of(target.id);
        for (const SlotInfo& slot : state.slots) {
            const bool hit = is_diy ? is_diy_id(slot.id)
                                    : (slot.id == target.id ||
                                       (!elite_id.empty() && slot.id == elite_id));
            if (!hit) continue;
            pick = &slot;
            mode = target.mode;
            reason = std::string("命中 ") +
                     (is_diy ? std::string("赤刃明霄陈") : display_name(target.id)) + " (" +
                     target.id + ")";
            break;
        }
        if (pick) break;
    }
    if (!pick) {
        pick = &state.slots.front();
        mode = 2;
        reason = "三个都不要，选它然后立刻卖掉";
    }

    // mode 0 留着 / 1 已有精锐就卖 / 2 拿完就卖。精英版永远留着。
    bool want_sell = false;
    std::string sell_why;
    if (is_char_elite(pick->id)) {
        want_sell = false;
        sell_why = "拿到的是精锐，留着";
    } else if (mode == 2) {
        want_sell = true;
        sell_why = "这类干员拿完就卖";
    } else if (mode == 1) {
        if (is_diy_id(pick->id)) {
            const int elite_count = count_diy(state, true);
            const int cap = g_diy_limit.load();
            want_sell = elite_count >= cap;
            sell_why = want_sell ? "赤刃明霄陈精锐到上限，卖掉这颗普通"
                                 : "赤刃明霄陈精锐没到上限，攒着";
        } else {
            const std::string elite_id = elite_of(pick->id);
            const int elite_count = elite_id.empty() ? 0 : count_id(state, elite_id);
            want_sell = elite_count >= 1;
            sell_why = want_sell ? "已有精锐，卖掉这颗普通" : "还没有精锐，攒着";
        }
    } else {
        sell_why = "要留着";
    }

    log("AR: [%s] 三选一：%zu 格里选 slot=%d %s -> %s（%s）", tag, state.slots.size(), pick->slot,
        display_full(pick->id).c_str(), reason.c_str(), sell_why.c_str());
    if (want_sell_out) *want_sell_out = want_sell;

    if (!live) {
        log("AR: [%s] 干跑，不发送", tag);
        return false;
    }

    watch_start(state, pick->id);
    if (!send_buy_special(pick->slot, true)) return false;

    g_post_buy = PostBuyJob{};
    g_post_buy.active = true;
    g_post_buy.sell_after = want_sell;
    g_post_buy.label = "三选一 " + display_name(pick->id);
    g_post_buy.deadline = GetTickCount64() + 4000;
    return true;
}

// ---------------------------------------------------------------------------
// 手牌格探测：备战席在 ChessPositionInfo 里不是网格坐标，而是一个负的槽位下标。
// 真实坐标要从 AutoChessMapAreaManager.charHandGrids 里按槽位取。

void* struct_ptr(void* boxed) {
    if (!readable(boxed, sizeof(void*))) return nullptr;
    try {
        return g_runtime.object_unbox(boxed);
    } catch (...) {
        return nullptr;
    }
}

void read_grid_list(void* list, const char* label, const char* tag) {
    if (!list) {
        log("AR: [%s] %s = null", tag, label);
        return;
    }
    int n = -1;
    try {
        n = g_runtime.count(list);
    } catch (...) {
    }
    if (n < 0) {
        log("AR: [%s] %s count 读不出来", tag, label);
        return;
    }
    log("AR: [%s] %s count=%d", tag, label, n);
    const int limit = n > 48 ? 48 : n;
    for (int index = 0; index < limit; ++index) {
        void* item = nullptr;
        try {
            item = g_runtime.at(list, index);
        } catch (...) {
        }
        if (!item) continue;
        void* data = struct_ptr(item);
        if (!data) continue;
        int px = 0;
        int py = 0;
        memcpy(&px, static_cast<const char*>(data), 4);
        memcpy(&py, static_cast<const char*>(data) + 4, 4);
        log("AR: [%s]   %s[%d] = (%d, %d)", tag, label, index, px, py);
    }
}

void dump_hand_grids(const State& state, const char* tag) {
    (void)state;
    void* manager = live_manager();
    if (!manager) {
        log("AR: [%s] 没有 manager", tag);
        return;
    }
    ark::il2cpp::Runtime::Root root(g_runtime, manager);
    void* area = try_field(manager, "mapAreaManager");
    if (!area) {
        log("AR: [%s] mapAreaManager 为空", tag);
        return;
    }
    ark::il2cpp::Runtime::Root area_root(g_runtime, area);
    static const char* kGetters[] = {"get_charHandGrids", "get_equipHandGrids",
                                     "get_currentHandGrids", "get_currentBattleGrids"};
    for (const char* name : kGetters) {
        void* list = nullptr;
        try {
            stepf("maparea:%s", name);
            list = g_runtime.call(area, name, {});
            step_idle();
        } catch (const std::exception& error) {
            step_idle();
            log("AR: [%s] %s 失败: %s", tag, name, error.what());
            continue;
        }
        read_grid_list(list, name, tag);
    }
}

// 只读探针：CanSellOrDestroy(GridPosition) 对当前每个位置返回 true/false，
// 用来判断「卖不出去」到底是坐标不对，还是请求本身没生效。
void probe_can_sell(const State& state, const char* tag) {
    void* manager = live_manager();
    if (!manager) return;
    ark::il2cpp::Runtime::Root root(g_runtime, manager);
    void* op = try_field(manager, "playerOpManager");
    if (!op) {
        log("AR: [%s] playerOpManager 为空", tag);
        return;
    }
    ark::il2cpp::Runtime::Root op_root(g_runtime, op);
    void* method = nullptr;
    try {
        method = g_runtime.method(g_runtime.checked_class(op), "CanSellOrDestroy", 1,
                                  {"Torappu.GridPosition"});
    } catch (const std::exception& error) {
        log("AR: [%s] CanSellOrDestroy 找不到: %s", tag, error.what());
        return;
    }
    for (const PosInfo& entry : state.positions) {
        int px = 0;
        int py = 0;
        if (!resolve_pos(state, entry, &px, &py, nullptr)) {
            log("AR: [%s]   inst=%-5d %-22s 解不出坐标", tag, entry.inst,
                display_name(entry.id).c_str());
            continue;
        }
        struct GridPair {
            int x;
            int y;
        } grid{px, py};
        bool sellable = false;
        try {
            stepf("CanSellOrDestroy(%d,%d)", px, py);
            sellable = g_runtime.unbox<bool>(g_runtime.invoke(method, op, {&grid}));
            step_idle();
        } catch (...) {
            step_idle();
        }
        log("AR: [%s]   inst=%-5d %-22s (%d,%d) canSell=%s", tag, entry.inst,
            display_name(entry.id).c_str(), px, py, sellable ? "YES" : "no");
    }
}

// ---------------------------------------------------------------------------
// 移动探针（全程只读，不发任何 *Up 请求）
//
// 1. instpos : 坐标 -> ChessInst 是否真的能解析，顺带问 IsDragBeginInstValid
// 2. enumop  : 用 IsOperationValid 当只读 oracle，反解 AutoChessOperationType 的 5 个 int 值

bool cell_occupied(const State& state, int x, int y) {
    for (const PosInfo& entry : state.positions) {
        int px = 0;
        int py = 0;
        if (!resolve_pos(state, entry, &px, &py, nullptr)) continue;
        if (px == x && py == y) return true;
    }
    return false;
}

void probe_inst_by_pos(const State& state, const char* tag) {
    void* klass = find_in("AutoChessBattleUtil", {"Torappu.Battle.AutoChess"});
    if (!klass) {
        log("AR: [%s] 找不到 AutoChessBattleUtil", tag);
        return;
    }
    void* get_inst = nullptr;
    try {
        get_inst = g_runtime.method(klass, "GetChessInstByPos", 1, {"Torappu.GridPosition"});
    } catch (const std::exception& error) {
        log("AR: [%s] GetChessInstByPos 找不到: %s", tag, error.what());
        return;
    }
    void* drag_valid = nullptr;
    try {
        drag_valid = g_runtime.method(g_binding.manager_class, "IsDragBeginInstValid", 1,
                                      {"Torappu.Battle.AutoChess.ChessInst"});
    } catch (const std::exception& error) {
        log("AR: [%s] IsDragBeginInstValid 找不到: %s", tag, error.what());
    }

    log("AR: [%s] ---- 坐标 -> ChessInst 解析 (%zu 个位置) ----", tag, state.positions.size());
    for (const PosInfo& entry : state.positions) {
        int px = 0;
        int py = 0;
        const char* how = "?";
        if (!resolve_pos(state, entry, &px, &py, &how)) {
            log("AR: [%s]   inst=%-5d %-20s 解不出坐标", tag, entry.inst,
                display_name(entry.id).c_str());
            continue;
        }
        struct GridPair {
            int x;
            int y;
        } grid{px, py};
        void* inst = nullptr;
        try {
            stepf("GetChessInstByPos(%d,%d)", px, py);
            inst = g_runtime.invoke(get_inst, nullptr, {&grid});
            step_idle();
        } catch (const std::exception& error) {
            step_idle();
            log("AR: [%s]   (%d,%d) GetChessInstByPos 抛异常: %s", tag, px, py, error.what());
            continue;
        }
        if (!readable(inst, sizeof(void*))) {
            log("AR: [%s]   (%d,%d) -> null（%s，表里记的是 inst=%d）", tag, px, py, how,
                entry.inst);
            continue;
        }
        const int got = try_int(inst, "instId", -1);
        bool draggable = false;
        if (drag_valid) {
            try {
                stepf("IsDragBeginInstValid(%d)", got);
                draggable = g_runtime.unbox<bool>(g_runtime.invoke(drag_valid, nullptr, {inst}));
                step_idle();
            } catch (...) {
                step_idle();
            }
        }
        log("AR: [%s]   (%d,%d) -> inst=%d %s  表里=%d %s  canDrag=%s", tag, px, py, got,
            display_name(entry.id).c_str(), entry.inst, got == entry.inst ? "OK" : "**不一致**",
            draggable ? "YES" : "no");
    }
}

void probe_operation_enum(const State& state, const char* tag) {
    void* manager = live_manager();
    if (!manager) {
        log("AR: [%s] 没有 manager", tag);
        return;
    }
    ark::il2cpp::Runtime::Root root(g_runtime, manager);
    void* method = nullptr;
    try {
        method = g_runtime.method(g_binding.manager_class, "IsOperationValid", 5,
                                  {"Torappu.Battle.AutoChess.AutoChessOperationType",
                                   "System.Int32", "System.Int32", "Torappu.GridPosition",
                                   "Torappu.GridPosition"});
    } catch (const std::exception& error) {
        log("AR: [%s] IsOperationValid 找不到（5 参）：%s", tag, error.what());
        return;
    }

    const PosInfo* bench = nullptr;
    const PosInfo* board = nullptr;
    for (const PosInfo& entry : state.positions) {
        if (entry.type != 0) continue;
        if (entry.packed <= 0 && !bench) bench = &entry;
        if (entry.packed > 0 && !board) board = &entry;
    }
    if (!bench || !board) {
        log("AR: [%s] 需要至少一个备战席单位和一个场上单位（bench=%s board=%s）", tag,
            bench ? "有" : "无", board ? "有" : "无");
        return;
    }

    int bx = 0;
    int by = 0;
    int sx = 0;
    int sy = 0;
    resolve_pos(state, *bench, &bx, &by, nullptr);
    resolve_pos(state, *board, &sx, &sy, nullptr);

    // 找一个空场上格
    int ex = -1;
    int ey = -1;
    for (int y = 17; y <= 19 && ex < 0; ++y) {
        for (int x = 3; x <= 6; ++x) {
            if (cell_occupied(state, x, y)) continue;
            ex = x;
            ey = y;
            break;
        }
    }
    if (ex < 0) {
        log("AR: [%s] 场上找不到空格，跳过", tag);
        return;
    }

    log("AR: [%s] 备用单位 inst=%d(%s) @(%d,%d) | 场上单位 inst=%d(%s) @(%d,%d) | 空格 (%d,%d)",
        tag, bench->inst, display_name(bench->id).c_str(), bx, by, board->inst,
        display_name(board->id).c_str(), sx, sy, ex, ey);

    struct Scenario {
        const char* label;
        int start_inst;
        int end_inst;
        int fx;
        int fy;
        int tx;
        int ty;
    } scenarios[5] = {
        {"备战席->场上空位", bench->inst, 0, bx, by, ex, ey},
        {"场上->场上空位", board->inst, 0, sx, sy, ex, ey},
        {"场上->备战席", board->inst, bench->inst, sx, sy, bx, by},
        {"负数对照(99,99)->(98,98)", -1, -1, 99, 99, 98, 98},
        {"负数对照 起止同格", bench->inst, bench->inst, bx, by, bx, by},
    };

    log("AR: [%s] ---- IsOperationValid 真值表（op 0..6） ----", tag);
    for (int op = 0; op < 7; ++op) {
        std::string row;
        for (const Scenario& sc : scenarios) {
            struct GridPair {
                int x;
                int y;
            } from{sc.fx, sc.fy}, to{sc.tx, sc.ty};
            int a = sc.start_inst;
            int b = sc.end_inst;
            bool ok = false;
            try {
                stepf("IsOperationValid(op=%d)", op);
                ok = g_runtime.unbox<bool>(
                    g_runtime.invoke(method, manager, {&op, &a, &b, &from, &to}));
                step_idle();
            } catch (const std::exception& error) {
                step_idle();
                row += "  <err>  ";
                continue;
            }
            row += ok ? "   YES  " : "    no  ";
        }
        log("AR: [%s]   op=%d |%s|", tag, op, row.c_str());
    }
    std::string order;
    for (const Scenario& sc : scenarios) {
        order += sc.label;
        order += " | ";
    }
    log("AR: [%s] 列顺序：%s", tag, order.c_str());
}

// 直接问运行时枚举字面量的 int 值。比暴力试 IsOperationValid 干净。
void probe_enum_values(const char* tag) {
    struct EnumSpec {
        const char* type;
        const char* space;
        const char* members[8];
    };
    static const EnumSpec kSpecs[] = {
        {"AutoChessOperationType", "Torappu.Battle.AutoChess",
         {"MOVE_ONLY", "WITHDRAW", "EQUIP_ITEM", "REPLACE_EQUIP", "USE_MAGIC", nullptr}},
        {"AutoChessItemType", "Torappu",
         {"CHAR", "EQUIP", "MAGIC", "TOKEN", nullptr}},
        {"AutoChessDragUIFunction", "Torappu.Battle.AutoChess",
         {"NONE", "SELL", "RECYCLE", nullptr}},
    };
    for (const EnumSpec& spec : kSpecs) {
        void* klass = find_in(spec.type, {spec.space, "Torappu.Battle.AutoChess"});
        if (!klass) {
            log("AR: [%s] 找不到枚举 %s", tag, spec.type);
            continue;
        }
        log("AR: [%s] ---- %s ----", tag, spec.type);
        for (int index = 0; index < 8; ++index) {
            const char* member = spec.members[index];
            if (!member) break;
            int value = -999;
            try {
                stepf("enum_value(%s.%s)", spec.type, member);
                value = g_runtime.enum_value(klass, member);
                step_idle();
            } catch (const std::exception& error) {
                step_idle();
                log("AR: [%s]   %s -> 抛异常: %s", tag, member, error.what());
                continue;
            }
            log("AR: [%s]   %s = %d", tag, member, value);
        }
    }
}

// ---------------------------------------------------------------------------
// 移动 tap：只在游戏自己调这些方法时抄一份参数下来，然后原样转发。
// 不做任何决策。装上去之后在游戏里拖一次棋子，就能看到真实参数含义。
//
// ABI 约定：
//   this 在 RCX，随后三个 int 用 EDX/R8D/R9D；
//   GridPosition 是 8 字节值类型，占一个 64 位槽；
//   0x28 字节的 AutoChessOperationSnapshot 按指针传；
//   MethodInfo* 永远在最后一个。

// 按名字 + 参数个数找方法（定义在下面的探针区，这里先声明）
void* find_method_by_name(void* klass, const char* name, int arity);

struct MoveTap {
    std::uint64_t hook = 0;
    void* original = nullptr;
    bool installed = false;
};

MoveTap g_tap_isop;
MoveTap g_tap_construct;
MoveTap g_tap_movechess;
MoveTap g_tap_doop;
std::set<std::string> g_tap_seen;
int g_doop_count = 0;

using IsOpFn = bool (*)(void*, int, int, int, unsigned long long, unsigned long long, void*);
using ConstructFn = void (*)(void*, void*, void*);
using MoveFn = void (*)(void*, void*);
using DoOpFn = bool (*)(void*, void*);

bool tap_isop(void* self, int op, int a, int b, unsigned long long from,
              unsigned long long to, void* method) {
    char key[160];
    snprintf(key, sizeof(key), "op=%d a=%d b=%d f=%llx t=%llx", op, a, b, from, to);
    if (g_tap_seen.size() < 80 && g_tap_seen.insert(key).second) {
        log("AR: TAP IsOperationValid %s", key);
    }
    auto fn = reinterpret_cast<IsOpFn>(g_tap_isop.original);
    return fn ? fn(self, op, a, b, from, to, method) : false;
}

int g_construct_count = 0;

void tap_construct(void* self, void* snapshot, void* method) {
    if (g_construct_count < 300 && readable(snapshot, 0x18)) {
        ++g_construct_count;
        int raw[6] = {0};
        memcpy(raw, snapshot, sizeof(raw));
        log("AR: TAP 尝试 #%d op=%d(%s) (%d,%d)->(%d,%d) dir=%d(%s)", g_construct_count, raw[0],
            op_name(raw[0]), raw[1], raw[2], raw[3], raw[4], raw[5], dir_name(raw[5]));
    }

    auto fn = reinterpret_cast<ConstructFn>(g_tap_construct.original);
    if (fn) fn(self, snapshot, method);
}

// DoOperation() -> bool：真正的执行结果。返回 false 就是这一次被拒了。
bool tap_doop(void* self, void* method) {
    auto fn = reinterpret_cast<DoOpFn>(g_tap_doop.original);
    const bool ok = fn ? fn(self, method) : false;
    if (g_doop_count < 300) {
        ++g_doop_count;
        const int player = readable(self, sizeof(void*)) ? try_int(self, "m_playerIndex", -99) : -99;
        void* start = readable(self, sizeof(void*)) ? try_field(self, "m_startInst") : nullptr;
        void* end = readable(self, sizeof(void*)) ? try_field(self, "m_endInst") : nullptr;
        log("AR: TAP 执行 #%d -> %s  player=%d startInst=%d endInst=%d", g_doop_count,
            ok ? "接受" : "拒绝", player, start ? try_int(start, "instId", -1) : -1,
            end ? try_int(end, "instId", -1) : -1);
    }
    return ok;
}

void tap_movechess(void* self, void* method) {
    if (g_tap_seen.size() < 80 && g_tap_seen.insert("ReqMoveChess()").second) {
        log("AR: TAP ReqMoveChess()");
    }
    auto fn = reinterpret_cast<MoveFn>(g_tap_movechess.original);
    if (fn) fn(self, method);
}

bool install_tap(MoveTap& tap, void* method, void* detour, const char* label) {
    if (tap.installed) return true;
    if (!method) {
        log("AR: tap %s -> 方法不存在", label);
        return false;
    }
    void* target = entry_point(method);
    if (!ark::il2cpp::is_executable(target)) {
        log("AR: tap %s -> 目标不可执行", label);
        return false;
    }
    void* original = nullptr;
    const std::uint64_t id = g_host->create_native_hook(g_host->owner, target, detour, &original);
    if (!id) {
        log("AR: tap %s -> create_native_hook 失败", label);
        return false;
    }
    if (!g_host->enable_native_hook(g_host->owner, id, true)) {
        log("AR: tap %s -> enable 失败", label);
        g_host->remove_native_hook(g_host->owner, id);
        return false;
    }
    tap.hook = id;
    tap.original = original;
    tap.installed = true;
    log("AR: tap %s 已安装", label);
    return true;
}

void remove_tap(MoveTap& tap, const char* label) {
    if (!tap.installed) return;
    if (g_host && g_host->remove_native_hook) {
        g_host->remove_native_hook(g_host->owner, tap.hook);
    }
    tap = MoveTap{};
    log("AR: tap %s 已卸载", label);
}

void probe_move_taps(bool on) {
    if (!on) {
        remove_tap(g_tap_isop, "IsOperationValid");
        remove_tap(g_tap_construct, "ConstructOperation");
        remove_tap(g_tap_movechess, "ReqMoveChess");
        remove_tap(g_tap_doop, "DoOperation");
        return;
    }
    g_tap_seen.clear();
    log("AR: 安装移动 tap —— 装好在游戏里拖一次棋子，日志会抄下真实参数");

    // ConstructOperation 一个就够：快照里 op / 起点 / 终点 / 朝向 全在里面。
    // IsOperationValid 是 6 个参数（两个 8 字节值类型走栈），ABI 最脆，单独开。
    void* construct = nullptr;
    try {
        void* op_class = find_in("AutoChessPlayerOpManager", {"Torappu.Battle.AutoChess"});
        if (op_class) {
            construct = g_runtime.method(op_class, "ConstructOperation", 1,
                                         {"Torappu.Battle.AutoChess.AutoChessOperationSnapshot"});
        }
    } catch (const std::exception& error) {
        log("AR: ConstructOperation 定位失败: %s", error.what());
    }
    install_tap(g_tap_construct, construct, reinterpret_cast<void*>(&tap_construct),
                "ConstructOperation");

    void* move = nullptr;
    try {
        move = g_runtime.method(g_binding.manager_class, "ReqMoveChess", 0);
    } catch (const std::exception& error) {
        log("AR: ReqMoveChess 定位失败: %s", error.what());
    }
    install_tap(g_tap_movechess, move, reinterpret_cast<void*>(&tap_movechess), "ReqMoveChess");

    void* doop = nullptr;
    try {
        void* op_class = find_in("AutoChessPlayerOpManager", {"Torappu.Battle.AutoChess"});
        doop = find_method_by_name(op_class, "DoOperation", 0);
    } catch (const std::exception& error) {
        log("AR: DoOperation 定位失败: %s", error.what());
    }
    install_tap(g_tap_doop, doop, reinterpret_cast<void*>(&tap_doop), "DoOperation");
}

void probe_isop_tap() {
    void* isop = nullptr;
    try {
        isop = g_runtime.method(g_binding.manager_class, "IsOperationValid", 5,
                                {"Torappu.Battle.AutoChess.AutoChessOperationType",
                                 "System.Int32", "System.Int32", "Torappu.GridPosition",
                                 "Torappu.GridPosition"});
    } catch (const std::exception& error) {
        log("AR: IsOperationValid 定位失败: %s", error.what());
    }
    log("AR: 单独安装 IsOperationValid tap（6 参数，ABI 最脆，崩了就重启游戏）");
    install_tap(g_tap_isop, isop, reinterpret_cast<void*>(&tap_isop), "IsOperationValid");
}

// 按名字 + 参数个数找方法，绕开签名串匹配（私有方法 / by-ref 参数很容易对不上）
void* find_method_by_name(void* klass, const char* name, int arity) {
    if (!klass) return nullptr;
    void* iterator = nullptr;
    int guard = 0;
    while (guard++ < 600) {
        void* method = nullptr;
        try {
            method = g_runtime.class_methods(klass, &iterator);
        } catch (...) {
            return nullptr;
        }
        if (!method) return nullptr;
        const char* method_name = nullptr;
        try {
            method_name = g_runtime.method_name(method);
        } catch (...) {
        }
        if (!method_name || strcmp(method_name, name) != 0) continue;
        uint32_t params = 0;
        try {
            params = g_runtime.method_count(method);
        } catch (...) {
        }
        if (static_cast<int>(params) == arity) return method;
    }
    return nullptr;
}

// 定义在下面的移动区段，这里先声明
void* op_manager_class();

// ---------------------------------------------------------------------------
// 合法落点（真判据）
//
// _CheckChessBuildable(inst, cell, out adjusted) 的**返回值永远是 true**，
// 但 `adjusted` 才是答案：
//    adjusted == cell  -> 这格合法
//    adjusted != cell  -> 非法，被纠正成 (15,9)（手牌哨兵位）
// 实测：你亲手走通过的 8 格全部 out==cell；(17,5)/(16,3)/(20,5)/(17,1) 全部被改成 (15,9)。

void probe_legal_moves(const State& state, int want_inst, const char* tag) {
    void* manager = live_manager();
    if (!manager) {
        log("AR: [%s] 没有 manager", tag);
        return;
    }
    ark::il2cpp::Runtime::Root root(g_runtime, manager);
    void* op = try_field(manager, "playerOpManager");
    if (!op) {
        log("AR: [%s] playerOpManager 为空", tag);
        return;
    }
    ark::il2cpp::Runtime::Root op_root(g_runtime, op);

    const PosInfo* target = nullptr;
    for (const PosInfo& entry : state.positions) {
        if (entry.type != 0) continue;
        if (want_inst > 0) {
            if (entry.inst == want_inst) {
                target = &entry;
                break;
            }
            continue;
        }
        if (entry.packed <= 0) continue;
        target = &entry;
        break;
    }
    if (!target) {
        log("AR: [%s] 找不到棋子 inst=%d", tag, want_inst);
        return;
    }
    int cur0 = 0;
    int cur1 = 0;
    if (!resolve_pos(state, *target, &cur0, &cur1, nullptr)) {
        log("AR: [%s] inst=%d 解不出坐标", tag, target->inst);
        return;
    }

    void* util = find_in("AutoChessBattleUtil", {"Torappu.Battle.AutoChess"});
    void* get_inst = util ? find_method_by_name(util, "GetChessInstByPos", 1) : nullptr;
    if (!get_inst) {
        log("AR: [%s] GetChessInstByPos 找不到", tag);
        return;
    }
    struct GridPair {
        int x;
        int y;
    } here{cur0, cur1};
    void* inst_obj = nullptr;
    try {
        inst_obj = g_runtime.invoke(get_inst, nullptr, {&here});
    } catch (...) {
    }
    if (!readable(inst_obj, sizeof(void*))) {
        log("AR: [%s] 拿不到 ChessInst", tag);
        return;
    }
    void* buildable = find_method_by_name(op_manager_class(), "_CheckChessBuildable", 3);
    if (!buildable) {
        log("AR: [%s] _CheckChessBuildable 找不到", tag);
        return;
    }

    log("AR: [%s] 棋子 inst=%d %s 当前 (%d,%d)", tag, target->inst,
        display_name(target->id).c_str(), cur0, cur1);
    log("AR: [%s] 判据：out==请求格 才算合法；out 变成 (15,9) 就是非法", tag);
    log("AR: [%s] 候选来自 state.battle_cells（%zu 格，areaType=%d）", tag,
        state.battle_cells.size(), state.battle_area_type);
    log("AR: [%s] 图例  O=合法  X=有单位  .= 非法  C=当前位置", tag);

    std::string legal_list;
    int legal_count = 0;
    if (state.battle_cells.empty()) {
        log("AR: [%s] battle_cells 是空的，说明布局没读到", tag);
        return;
    }
    int min0 = 9999;
    int max0 = -9999;
    int min1 = 9999;
    int max1 = -9999;
    for (const Grid& cell : state.battle_cells) {
        if (cell.x < min0) min0 = cell.x;
        if (cell.x > max0) max0 = cell.x;
        if (cell.y < min1) min1 = cell.y;
        if (cell.y > max1) max1 = cell.y;
    }
    for (int r0 = min0; r0 <= max0; ++r0) {
        std::string line;
        for (int r1 = min1; r1 <= max1; ++r1) {
            if (!on_field(state, r0, r1)) {
                line += "   ";
                continue;
            }
            if (r0 == cur0 && r1 == cur1) {
                line += "C  ";
                continue;
            }
            if (cell_taken(state, r0, r1, target->inst)) {
                line += "X  ";
                continue;
            }
            struct GridPair {
                int x;
                int y;
            } cell{r0, r1}, out{-1, -1};
            bool ok = false;
            try {
                stepf("_CheckChessBuildable(%d,%d)", r0, r1);
                ok = g_runtime.unbox<bool>(g_runtime.invoke(buildable, op, {inst_obj, &cell, &out}));
                step_idle();
            } catch (...) {
                step_idle();
            }
            const bool legal = ok && out.x == r0 && out.y == r1;
            if (legal) {
                line += "O  ";
                ++legal_count;
                legal_list += "(" + std::to_string(r0) + "," + std::to_string(r1) + ") ";
            } else {
                line += ".  ";
            }
        }
        log("AR: [%s] p0=%2d | %s", tag, r0, line.c_str());
    }
    log("AR: [%s] 合法落点 %d 个：%s", tag, legal_count, legal_list.c_str());
}

// 追踪一颗棋子的移动轨迹：每次换格子就打一行。用来跟人工走位对账。
std::atomic<int> g_track_inst{0};
int g_track_last0 = -9999;
int g_track_last1 = -9999;
bool g_track_have = false;

void track_tick(const State& state) {
    const int want = g_track_inst.load();
    if (want <= 0) return;
    for (const PosInfo& entry : state.positions) {
        if (entry.inst != want) continue;
        int p0 = 0;
        int p1 = 0;
        if (!resolve_pos(state, entry, &p0, &p1, nullptr)) return;
        if (g_track_have && p0 == g_track_last0 && p1 == g_track_last1) return;
        g_track_have = true;
        g_track_last0 = p0;
        g_track_last1 = p1;
        log("AR: TRACK inst=%d -> (%d,%d)", want, p0, p1);
        return;
    }
}

// ---------------------------------------------------------------------------
// 真实移动：ConstructOperation -> ReqMoveChess -> DoOperation
// 时序是从 tap 里抄到的（ReqMoveChess 在 DoOperation 之前）。

void* g_m_construct = nullptr;
void* g_m_doop = nullptr;
void* g_op_class = nullptr;

void* op_manager_class() {
    if (!g_op_class) g_op_class = find_in("AutoChessPlayerOpManager", {"Torappu.Battle.AutoChess"});
    return g_op_class;
}

void* lazy_method(void*& slot, const char* name, int arity) {
    if (slot) return slot;
    slot = find_method_by_name(op_manager_class(), name, arity);
    return slot;
}

bool do_move(const State& state, int inst, int to0, int to1, int dir, const char* tag) {
    const PosInfo* src = nullptr;
    for (const PosInfo& entry : state.positions) {
        if (entry.inst != inst) continue;
        if (!src || (entry.type == 0 && src->type != 0)) src = &entry;
    }
    if (!src) {
        log("AR: [%s] 找不到 inst=%d", tag, inst);
        return false;
    }
    int s0 = 0;
    int s1 = 0;
    if (!resolve_pos(state, *src, &s0, &s1, nullptr)) {
        log("AR: [%s] inst=%d 解不出起点坐标", tag, inst);
        return false;
    }
    if (s0 == to0 && s1 == to1 && src->dir == dir) {
        log("AR: [%s] inst=%d 已经在 (%d,%d) dir=%d，跳过", tag, inst, s0, s1, dir);
        return false;
    }

    void* manager = live_manager();
    if (!manager) {
        log("AR: [%s] 没有 manager", tag);
        return false;
    }
    ark::il2cpp::Runtime::Root root(g_runtime, manager);
    void* op = try_field(manager, "playerOpManager");
    if (!op) {
        log("AR: [%s] playerOpManager 为空", tag);
        return false;
    }
    ark::il2cpp::Runtime::Root op_root(g_runtime, op);

    void* construct = lazy_method(g_m_construct, "ConstructOperation", 1);
    void* doop = lazy_method(g_m_doop, "DoOperation", 0);
    void* req_move = nullptr;
    try {
        req_move = g_runtime.method(g_binding.manager_class, "ReqMoveChess", 0);
    } catch (...) {
        req_move = nullptr;
    }
    if (!construct || !doop) {
        log("AR: [%s] 缺方法 construct=%p doop=%p", tag, construct, doop);
        return false;
    }

    struct Snap {
        int opType;
        int s0;
        int s1;
        int e0;
        int e1;
        int dir;
    } snap{0, s0, s1, to0, to1, dir};

    log("AR: [%s] MOVE inst=%d (%d,%d) -> (%d,%d) dir=%d(%s)", tag, inst, s0, s1, to0, to1, dir,
        dir_name(dir));
    bool ok = false;
    try {
        stepf("ConstructOperation(%d,%d)->(%d,%d)", s0, s1, to0, to1);
        g_runtime.invoke(construct, op, {&snap});
        step_idle();

        // 诊断：构造完 op manager 里解析成什么了
        const int player = try_int(op, "m_playerIndex", -99);
        const bool activated = try_bool(op, "m_actived", false);
        void* start_inst_obj = try_field(op, "m_startInst");
        void* end_inst_obj = try_field(op, "m_endInst");
        const int start_id = start_inst_obj ? try_int(start_inst_obj, "instId", -1) : -1;
        const int end_id = end_inst_obj ? try_int(end_inst_obj, "instId", -1) : -1;
        void* in_snap = try_field(op, "m_snapshot");
        log("AR: [%s]   构造后 player=%d actived=%s startInst=%d(要%d) endInst=%d snap=%p", tag,
            player, activated ? "yes" : "NO", start_id, inst, end_id, in_snap);

        bool valid = false;
        static void* s_check_valid = nullptr;
        if (!s_check_valid) s_check_valid = find_method_by_name(g_op_class, "_CheckOperationValid", 0);
        if (s_check_valid) {
            try {
                stepf("_CheckOperationValid()");
                valid = g_runtime.unbox<bool>(g_runtime.invoke(s_check_valid, op));
                step_idle();
            } catch (...) {
                step_idle();
            }
        }
        log("AR: [%s]   _CheckOperationValid = %s", tag, valid ? "true" : "false");

        if (req_move) {
            stepf("ReqMoveChess()");
            g_runtime.invoke(req_move, manager, {});
        } else {
            log("AR: [%s]   ReqMoveChess 未解析到，跳过", tag);
        }
        stepf("DoOperation()");
        void* result = g_runtime.invoke(doop, op);
        step_idle();
        ok = g_runtime.unbox<bool>(result);
    } catch (const std::exception& error) {
        step_idle();
        log("AR: [%s] 移动抛异常: %s", tag, error.what());
        return false;
    }
    log("AR: [%s] DoOperation -> %s", tag, ok ? "接受" : "拒绝");
    return ok;
}

// ---------------------------------------------------------------------------
// 部署：把一颗棋子放到场上。全部依赖 State 里的运行期布局，零坐标常量。

// 部署位上限：实测 8。超过这个数，往空格放的请求会被服务器静默回滚。
constexpr int kDeployCap = 8;

// 长期留在场上的干员。不在名单里的，满编时可以被换下去。
static const char* const kKeepOnField[] = {
    "chess_char_6_14_a",  // 锏
    "chess_char_6_08_a",  // 逻各斯
    "chess_char_5_11_a",  // 薇薇安娜
    "chess_char_6_12_a",  // 魔王
    "chess_char_2_14_a",  // 承曦格雷伊
    "chess_char_2_11_a",  // 云迹
    "chess_char_2_10_a",  // 哈洛德
};

bool is_keep_unit(const std::string& id) {
    for (const char* base : kKeepOnField) {
        if (id == base) return true;
        const std::string elite = elite_of(base);
        if (!elite.empty() && id == elite) return true;
    }
    return false;
}

// mode: 0 = 只找空格，1 = 先空格再对调，2 = 只对调
bool pick_place_cell(const State& state, int inst, int mode, int* out0, int* out1,
                     int* victim_out) {
    void* manager = live_manager();
    if (!manager) return false;
    ark::il2cpp::Runtime::Root root(g_runtime, manager);
    void* op = try_field(manager, "playerOpManager");
    if (!op) return false;
    ark::il2cpp::Runtime::Root op_root(g_runtime, op);

    int cur0 = 0;
    int cur1 = 0;
    if (!pos_of_inst(state, inst, &cur0, &cur1)) return false;
    void* util = find_in("AutoChessBattleUtil", {"Torappu.Battle.AutoChess"});
    void* get_inst = util ? find_method_by_name(util, "GetChessInstByPos", 1) : nullptr;
    void* buildable = find_method_by_name(op_manager_class(), "_CheckChessBuildable", 3);
    if (!get_inst || !buildable) {
        log("AR: pick_place_cell 缺方法 get_inst=%p buildable=%p", get_inst, buildable);
        return false;
    }
    struct GridPair {
        int x;
        int y;
    } here{cur0, cur1};
    void* inst_obj = nullptr;
    try {
        inst_obj = g_runtime.invoke(get_inst, nullptr, {&here});
    } catch (...) {
    }
    if (!readable(inst_obj, sizeof(void*))) {
        log("AR: pick_place_cell 拿不到 ChessInst（inst=%d 在 (%d,%d)）", inst, cur0, cur1);
        return false;
    }

    // pass 0 = 空格，pass 1 = 对调
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 0 && (mode == 2)) continue;
        if (pass == 1 && (mode == 0)) continue;
        for (const Grid& cell : state.battle_cells) {
            if (!on_field(state, cell.x, cell.y)) continue;

            const PosInfo* occupant = nullptr;
            for (const PosInfo& entry : state.positions) {
                if (entry.inst == inst) continue;
                int q0 = 0;
                int q1 = 0;
                if (!resolve_pos(state, entry, &q0, &q1, nullptr)) continue;
                if (q0 == cell.x && q1 == cell.y) {
                    occupant = &entry;
                    break;
                }
            }
            if (pass == 0 && occupant) continue;              // 第一轮跳过被占的
            if (pass == 1) {
                if (!occupant) continue;                      // 第二轮只挑被占的
                if (is_keep_unit(occupant->id)) continue;     // 保留名单里的不换
            }

            struct GridPair {
                int x;
                int y;
            } want{cell.x, cell.y}, adjusted{-1, -1};
            bool ok = false;
            try {
                ok = g_runtime.unbox<bool>(
                    g_runtime.invoke(buildable, op, {inst_obj, &want, &adjusted}));
            } catch (...) {
                continue;
            }
            if (!ok || adjusted.x != cell.x || adjusted.y != cell.y) continue;
            if (out0) *out0 = cell.x;
            if (out1) *out1 = cell.y;
            if (victim_out) *victim_out = occupant ? occupant->inst : -1;
            return true;
        }
    }
    return false;
}

std::string id_of_inst(const State& state, int inst) {
    for (const ItemInfo& unit : state.chars) {
        if (unit.inst == inst) return unit.id;
    }
    return std::to_string(inst);
}

// 放上去。有空位直接放；满了就跟一个非保留单位对调。返回 true = 做了一个动作。
bool try_deploy(const State& state, int inst, const char* tag) {
    int cur0 = 0;
    int cur1 = 0;
    if (!pos_of_inst(state, inst, &cur0, &cur1)) {
        log("AR: [%s] 找不到 inst=%d", tag, inst);
        return false;
    }
    if (on_field(state, cur0, cur1)) return false;   // 已经在场上

    int dir = 1;
    for (const PosInfo& entry : state.positions) {
        if (entry.inst == inst && entry.dir >= 0) dir = entry.dir;
    }

    // 场上人数：满编（8）时服务器会回滚「放到空格」的请求，必须直接对调
    int field_count = 0;
    for (const PosInfo& entry : state.positions) {
        if (entry.type != 0) continue;
        int q0 = 0;
        int q1 = 0;
        if (!resolve_pos(state, entry, &q0, &q1, nullptr)) continue;
        if (on_field(state, q0, q1)) ++field_count;
    }
    const bool full = field_count >= kDeployCap;

    int target0 = 0;
    int target1 = 0;
    int victim = -1;
    const int mode = full ? 2 : 1;
    if (!pick_place_cell(state, inst, mode, &target0, &target1, &victim)) {
        log("AR: [%s] %s 放不上去：场上 %d/%d，候选 %zu 格没有可用的%s", tag,
            display_full(id_of_inst(state, inst)).c_str(), field_count, kDeployCap,
            state.battle_cells.size(), full ? "（保留单位都不能换）" : "");
        return false;
    }
    if (victim >= 0) {
        log("AR: [%s] 对调：%s 换下场上 inst=%d(%s)，站到 (%d,%d)", tag,
            display_full(id_of_inst(state, inst)).c_str(), victim,
            display_name(id_of_inst(state, victim)).c_str(), target0, target1);
    } else {
        log("AR: [%s] 上场：%s 放到 (%d,%d)（场上 %d/%d）", tag,
            display_full(id_of_inst(state, inst)).c_str(), target0, target1, field_count,
            kDeployCap);
    }
    return do_move(state, inst, target0, target1, dir, tag);
}

// ---------------------------------------------------------------------------
// 必要干员判定
//
//   核心      ：逻各斯 / 魔王 / 薇薇安娜 / 锏
//   盟约激活者：投资人（需 3 种）/ 灵巧（需 2 种）/ 奇迹（需 2 种）/ 远见（全部留）
//   超过激活所需「种」数的盟约干员 = 多余，可以卖。
//   「种」按 base id 算：同一种的普通版和精锐版算 1 种。

const char* const kInvestKinds[] = {
    "chess_char_2_15",  // 锡人
    "chess_char_4_19",  // 山
    "chess_char_5_08",  // 凛御银灰
    "chess_char_5_19",  // 老鲤
    "chess_char_5_21",  // 可露希尔
};
const char* const kSkillfulKinds[] = {
    "chess_char_1_13",  // 霜叶
    "chess_char_2_11",  // 云迹
    "chess_char_2_14",  // 承曦格雷伊
    "chess_char_3_15",  // 水灯心
    "chess_char_3_26",  // 奥尔佳
    "chess_char_4_11",  // 水月
    "chess_char_4_23",  // 仇白
    "chess_char_4_26",  // 华法琳
    "chess_char_5_06",  // 佩佩
    "chess_char_5_08",  // 凛御银灰
    "chess_char_5_16",  // 隐德来希
    "chess_char_6_20",  // 帕拉斯
};
const char* const kMiraKinds[] = {
    "chess_char_2_07",  // 复奏
    "chess_char_2_11",  // 云迹
    "chess_char_2_19",  // 星极
    "chess_char_3_08",  // 耶拉
    "chess_char_3_17",  // 吉星
    "chess_char_4_25",  // 安洁莉娜
    "chess_char_5_02",  // 怒潮凛冬
    "chess_char_5_14",  // 维娜·维多利亚
    "chess_char_5_26",  // 阿米娅
    "chess_char_6_11",  // 遥
};
const char* const kVisiKinds[] = {
    "chess_char_2_17",  // 渡桥
    "chess_char_3_16",  // 空弦
    "chess_char_3_21",  // 历阵锐枪芬
    "chess_char_3_22",  // 凯瑟琳
    "chess_char_4_27",  // 寒檀
    "chess_char_5_01",  // 纯烬艾雅法拉
    "chess_char_5_05",  // 黍
    "chess_char_6_08",  // 逻各斯
    "chess_char_6_10",  // 妮芙
};

const char* const kVisiKeep[] = {
    "chess_char_5_05",  // 黍
    "chess_char_6_08",  // 逻各斯
};

struct BondKindRule {
    const char* label;
    int quota;                 // 需要几种干员才激活；0 = 不设多余线，全部保留
    const char* const* kinds;
    size_t count;
    const char* const* keep;   // 配额超了也优先保留的种（可为 nullptr）
    size_t keep_count;
};

const BondKindRule kBondKindRules[] = {
    {"投资人", 3, kInvestKinds, sizeof(kInvestKinds) / sizeof(kInvestKinds[0]), nullptr, 0},
    {"灵巧", 2, kSkillfulKinds, sizeof(kSkillfulKinds) / sizeof(kSkillfulKinds[0]), nullptr, 0},
    {"奇迹", 2, kMiraKinds, sizeof(kMiraKinds) / sizeof(kMiraKinds[0]), nullptr, 0},
    {"远见", 2, kVisiKinds, sizeof(kVisiKinds) / sizeof(kVisiKinds[0]),
     kVisiKeep, sizeof(kVisiKeep) / sizeof(kVisiKeep[0])},
};

std::string base_char_id(const std::string& id) {
    if (has_suffix(id, "_a") || has_suffix(id, "_b")) return id.substr(0, id.size() - 2);
    return id;
}

bool kind_in_rule(const std::string& base, const BondKindRule& rule) {
    for (size_t index = 0; index < rule.count; ++index) {
        if (base == rule.kinds[index]) return true;
    }
    return false;
}

int bond_kinds_owned(const State& state, const BondKindRule& rule) {
    std::set<std::string> seen;
    for (const ItemInfo& unit : state.chars) {
        const std::string base = base_char_id(unit.id);
        if (kind_in_rule(base, rule)) seen.insert(base);
    }
    return static_cast<int>(seen.size());
}

// true = 不可卖（核心，或所在盟约还没攒够种数）；false = 不必要 / 多余，可以卖。
bool unit_is_necessary(const State& state, const std::string& id) {
    const std::string base = base_char_id(id);
    if (base == "chess_char_6_08" || base == "chess_char_6_12" ||
        base == "chess_char_5_11" || base == "chess_char_6_14") {
        return true;   // 逻各斯 / 魔王 / 薇薇安娜 / 锏
    }
    for (const BondKindRule& rule : kBondKindRules) {
        if (!kind_in_rule(base, rule)) continue;
        if (rule.quota <= 0) return true;                              // 不设上限：全部留
        for (size_t index = 0; index < rule.keep_count; ++index) {
            if (base == rule.keep[index]) return true;                 // 配额超了也优先保留
        }
        if (bond_kinds_owned(state, rule) <= rule.quota) return true;  // 还没超过激活线
    }
    return false;
}

// 备战席满时的腾位：
//   场上有空位 -> 放一名备战席单位上场（优先 逻各斯 / 魔王 / 薇薇安娜）
//   场上也满   -> 卖掉一名不必要（多余）的备战席单位
// 返回 true 表示已经发出动作，调用方应放弃本轮买入、等状态刷新。
ULONGLONG g_bench_relief_ms = 0;

bool bench_relief_step(const State& state) {
    if (free_hand_cell(state, nullptr)) return false;   // 还有空位，不用腾
    const ULONGLONG now = GetTickCount64();
    if (g_bench_relief_ms && now - g_bench_relief_ms < 900) return false;  // 刚腾过，等状态刷新

    int field_count = 0;
    for (const PosInfo& entry : state.positions) {
        if (entry.type != 0) continue;
        int q0 = 0;
        int q1 = 0;
        if (!resolve_pos(state, entry, &q0, &q1, nullptr)) continue;
        if (on_field(state, q0, q1)) ++field_count;
    }
    if (field_count >= kDeployCap) {
        // 场上也满 —— 卖一名「不必要 / 多余」的备战席单位腾位
        const PosInfo* victim = nullptr;
        for (const PosInfo& entry : state.positions) {
            if (entry.type != 0 || entry.packed > 0) continue;   // 只要备战席
            if (unit_is_necessary(state, entry.id)) continue;
            victim = &entry;
            break;
        }
        if (!victim) {
            log("AR: 备战席满，场上 %d/%d 也满 —— 没有可卖的多余干员", field_count, kDeployCap);
            return false;
        }
        if (!g_allow_sell.load()) {
            log("AR: 备战席满，需要卖 %s 腾位，但「允许卖棋」没开",
                display_name(victim->id).c_str());
            return false;
        }
        int x = 0;
        int y = 0;
        if (!resolve_pos(state, *victim, &x, &y, nullptr)) return false;
        log("AR: 备战席满，场上 %d/%d 也满 —— 卖掉不必要 %s (inst=%d) at (%d,%d) 腾位",
            field_count, kDeployCap, display_name(victim->id).c_str(), victim->inst, x, y);
        if (send_sell_xy(x, y)) {
            g_bench_relief_ms = now;
            return true;
        }
        return false;
    }

    // 优先名单：逻各斯 / 魔王 / 薇薇安娜
    static const char* const kPrefer[] = {
        "chess_char_6_08_a", "chess_char_6_08_b",   // 逻各斯
        "chess_char_6_12_a", "chess_char_6_12_b",   // 魔王
        "chess_char_5_11_a", "chess_char_5_11_b",   // 薇薇安娜
    };
    const PosInfo* pick = nullptr;
    for (const char* id : kPrefer) {
        for (const PosInfo& entry : state.positions) {
            if (entry.type != 0 || entry.packed > 0) continue;   // 只要备战席
            if (entry.id == id) { pick = &entry; break; }
        }
        if (pick) break;
    }
    if (!pick) {
        for (const PosInfo& entry : state.positions) {
            if (entry.type != 0 || entry.packed > 0) continue;
            pick = &entry;
            break;
        }
    }
    if (!pick) return false;

    log("AR: 备战席满，场上 %d/%d —— 把 %s (inst=%d) 放上场腾位", field_count, kDeployCap,
        display_name(pick->id).c_str(), pick->inst);
    if (try_deploy(state, pick->inst, "腾位")) {
        g_bench_relief_ms = now;
        return true;
    }
    return false;
}

// 四张精锐如果不在场上，放上去
bool deploy_elites_step(const State& state) {
    static const char* const kElites[] = {
        "chess_char_6_14_b",  // 锏·精锐
        "chess_char_6_08_b",  // 逻各斯·精锐
        "chess_char_5_11_b",  // 薇薇安娜·精锐
        "chess_char_6_12_b",  // 魔王·精锐
    };
    for (const char* id : kElites) {
        for (const ItemInfo* unit : find_id(state, id)) {
            if (try_deploy(state, unit->inst, "部署")) return true;
        }
    }
    return false;
}

// 谢拉格 >= 100 且未激活：把 锏 / 魔王 / 哈洛德 放上场，靠羁绊刷不融冰
bool kjerag_step(const State& state) {
    if (state.kjerag < 100) return false;
    if (state.kjerag_active) return false;
    static const char* const kUnits[] = {
        "chess_char_6_14_b", "chess_char_6_14_a",  // 锏
        "chess_char_6_12_b", "chess_char_6_12_a",  // 魔王
        "chess_char_2_10_b", "chess_char_2_10_a",  // 哈洛德
    };
    bool acted = false;
    for (const char* id : kUnits) {
        for (const ItemInfo* unit : find_id(state, id)) {
            if (try_deploy(state, unit->inst, "谢拉格")) {
                acted = true;
                break;
            }
        }
        if (acted) break;
    }
    return acted;
}

// ---------------------------------------------------------------------------
// 移动扫描：把候选格挨个试一遍，用 DoOperation 的返回值当判据。

struct MoveSweep {
    bool active = false;
    int inst = 0;
    int dir = 1;
    std::vector<std::pair<int, int>> targets;
    size_t index = 0;
    ULONGLONG last = 0;
    int accepted = 0;
    int rejected = 0;
    std::string ok_list;
    std::string bad_list;
};
MoveSweep g_sweep;

void move_sweep_finish(const char* reason) {
    log("AR: == 移动扫描结束 (%s) 接受=%d 拒绝=%d ==", reason, g_sweep.accepted, g_sweep.rejected);
    log("AR: 可放 %d 格：%s", g_sweep.accepted, g_sweep.ok_list.c_str());
    if (g_sweep.rejected) log("AR: 被拒 %d 格：%s", g_sweep.rejected, g_sweep.bad_list.c_str());
    g_sweep = MoveSweep{};
}

void move_sweep_tick(const State& state) {
    if (!g_sweep.active) return;
    const ULONGLONG now = GetTickCount64();
    if (now - g_sweep.last < 800) return;
    if (g_sweep.index >= g_sweep.targets.size()) {
        move_sweep_finish("跑完");
        return;
    }
    const auto target = g_sweep.targets[g_sweep.index++];
    g_sweep.last = now;
    const bool ok = do_move(state, g_sweep.inst, target.first, target.second, g_sweep.dir, "扫描");
    char cell[40];
    snprintf(cell, sizeof(cell), "(%d,%d) ", target.first, target.second);
    if (ok) {
        ++g_sweep.accepted;
        g_sweep.ok_list += cell;
    } else {
        ++g_sweep.rejected;
        g_sweep.bad_list += cell;
    }
}

void move_sweep_start(const State& state, int inst, bool include_outside) {
    g_sweep = MoveSweep{};
    g_sweep.inst = inst;
    for (const PosInfo& entry : state.positions) {
        if (entry.inst == inst) g_sweep.dir = entry.dir >= 0 ? entry.dir : 1;
    }
    // 候选：窗口内「不是别人占着」的格子
    for (int p0 = 14; p0 <= 22; ++p0) {
        for (int p1 = 0; p1 <= 12; ++p1) {
            bool occupied_by_other = false;
            for (const PosInfo& entry : state.positions) {
                if (entry.inst == inst) continue;
                int q0 = 0;
                int q1 = 0;
                if (!resolve_pos(state, entry, &q0, &q1, nullptr)) continue;
                if (q0 == p0 && q1 == p1) occupied_by_other = true;
            }
            if (occupied_by_other) continue;
            g_sweep.targets.emplace_back(p0, p1);
        }
    }
    const size_t total = g_sweep.targets.size();
    g_sweep.active = true;
    g_sweep.last = GetTickCount64();
    log("AR: == 移动扫描开始 inst=%d dir=%d 候选 %zu 格 ==", inst, g_sweep.dir, total);
    (void)include_outside;
}

// ---------------------------------------------------------------------------
// 格子类型探针：GetTileByPosition(packed, itemType) -> Tile
//   IsBattleField(tile) / IsHand(tile) 判定这块地属于战场还是手牌
// 顺便把一个 Tile 的字段名和 int 值全打出来，用来找「可部署类型」。

void probe_tiles(const State& state, const char* tag) {
    (void)state;
    void* util = find_in("AutoChessBattleUtil", {"Torappu.Battle.AutoChess"});
    if (!util) {
        log("AR: [%s] 找不到 AutoChessBattleUtil", tag);
        return;
    }
    void* get_tile = find_method_by_name(util, "GetTileByPosition", 2);
    void* is_field = find_method_by_name(util, "IsBattleField", 1);
    void* is_hand = find_method_by_name(util, "IsHand", 1);
    log("AR: [%s] GetTileByPosition=%s IsBattleField=%s IsHand=%s", tag,
        get_tile ? "yes" : "NO", is_field ? "yes" : "NO", is_hand ? "yes" : "NO");
    if (!get_tile) return;

    bool dumped_tile = false;
    int field_count = 0;
    int hand_count = 0;
    log("AR: [%s] 图例  F=战场  H=手牌  t=其他  .=没有 tile  C=棋子位置", tag);

    // 目标棋子位置，用来标 C
    int cx = -9999;
    int cy = -9999;
    for (const PosInfo& entry : state.positions) {
        if (entry.type != 0) continue;
        if (entry.packed <= 0) continue;
        resolve_pos(state, entry, &cx, &cy, nullptr);
        break;
    }

    for (int p0 = 15; p0 <= 22; ++p0) {
        std::string line;
        for (int p1 = 0; p1 <= 12; ++p1) {
            int packed = p0 * 65536 + p1;
            int item_type = 0;
            void* tile = nullptr;
            try {
                stepf("GetTileByPosition(%d,%d)", p0, p1);
                tile = g_runtime.invoke(get_tile, nullptr, {&packed, &item_type});
                step_idle();
            } catch (...) {
                step_idle();
            }
            if (!readable(tile, sizeof(void*))) {
                line += (p0 == cx && p1 == cy) ? " C " : " . ";
                continue;
            }
            bool field = false;
            bool hand = false;
            try {
                field = g_runtime.unbox<bool>(g_runtime.invoke(is_field, nullptr, {tile}));
            } catch (...) {
            }
            try {
                hand = g_runtime.unbox<bool>(g_runtime.invoke(is_hand, nullptr, {tile}));
            } catch (...) {
            }
            if (field) ++field_count;
            if (hand) ++hand_count;
            line += (p0 == cx && p1 == cy) ? " C " : (field ? " F " : (hand ? " H " : " t "));

            if (!dumped_tile) {
                dumped_tile = true;
                log("AR: [%s] 第一个 Tile @%p，字段如下：", tag, tile);
                void* iterator = nullptr;
                int guard = 0;
                while (guard++ < 80) {
                    void* f = nullptr;
                    try {
                        f = g_runtime.class_fields(g_runtime.checked_class(tile), &iterator);
                    } catch (...) {
                        break;
                    }
                    if (!f) break;
                    const char* name = nullptr;
                    try {
                        name = g_runtime.field_name(f);
                    } catch (...) {
                    }
                    if (!name) continue;
                    int value = try_int(tile, name, -12345);
                    log("AR: [%s]   %-28s = %d", tag, name, value);
                }
            }
        }
        log("AR: [%s] p0=%2d |%s", tag, p0, line.c_str());
    }
    log("AR: [%s] 统计：战场格 %d，手牌格 %d", tag, field_count, hand_count);
}

// 定点测试 _CheckChessBuildable：正样本（你亲手走通过的格）+ 负样本（已知非法格）
void probe_buildable(const State& state, int inst_id, const char* tag) {
    const PosInfo* src = nullptr;
    for (const PosInfo& entry : state.positions) {
        if (entry.inst == inst_id) {
            src = &entry;
            break;
        }
    }
    if (!src) {
        log("AR: [%s] 找不到 inst=%d", tag, inst_id);
        return;
    }
    int s0 = 0;
    int s1 = 0;
    if (!resolve_pos(state, *src, &s0, &s1, nullptr)) return;

    void* util = find_in("AutoChessBattleUtil", {"Toroppu.Battle.AutoChess"});
    if (!util) util = find_in("AutoChessBattleUtil", {"Torappu.Battle.AutoChess"});
    void* get_inst = util ? find_method_by_name(util, "GetChessInstByPos", 1) : nullptr;
    if (!get_inst) {
        log("AR: [%s] GetChessInstByPos 找不到", tag);
        return;
    }
    struct GridPair {
        int x;
        int y;
    } here{s0, s1};
    void* inst_obj = nullptr;
    try {
        inst_obj = g_runtime.invoke(get_inst, nullptr, {&here});
    } catch (...) {
    }
    if (!readable(inst_obj, sizeof(void*))) {
        log("AR: [%s] 拿不到 ChessInst", tag);
        return;
    }
    void* op = nullptr;
    void* manager = live_manager();
    if (manager) {
        ark::il2cpp::Runtime::Root root(g_runtime, manager);
        op = try_field(manager, "playerOpManager");
    }
    if (!op) {
        log("AR: [%s] playerOpManager 为空", tag);
        return;
    }
    ark::il2cpp::Runtime::Root op_root(g_runtime, op);
    void* buildable = lazy_method(g_m_construct, "noop", 0);  // 占位，下面重新取
    buildable = find_method_by_name(op_manager_class(), "_CheckChessBuildable", 3);
    if (!buildable) {
        log("AR: [%s] _CheckChessBuildable 找不到", tag);
        return;
    }

    struct Probe {
        int p0;
        int p1;
        const char* note;
    };
    static const Probe kProbes[] = {
        {17, 3, "你走过"},   {17, 4, "你走过"},   {17, 8, "你走过"},
        {18, 3, "你走过"},   {18, 4, "你走过"},   {19, 3, "你走过"},
        {19, 4, "你走过"},   {19, 8, "你走过"},
        {17, 5, "我放过但你说非法"}, {16, 3, "你说非法"},
        {20, 5, "越界"},     {15, 3, "备战席"},   {17, 1, "左外"},
    };
    log("AR: [%s] inst=%d 当前 (%d,%d)，逐格问 _CheckChessBuildable：", tag, inst_id, s0, s1);
    for (const Probe& probe : kProbes) {
        struct GridPair {
            int x;
            int y;
        } cell{probe.p0, probe.p1}, out{-1, -1};
        bool ok = false;
        try {
            stepf("_CheckChessBuildable(%d,%d)", probe.p0, probe.p1);
            ok = g_runtime.unbox<bool>(g_runtime.invoke(buildable, op, {inst_obj, &cell, &out}));
            step_idle();
        } catch (const std::exception& error) {
            step_idle();
            log("AR: [%s]   (%d,%d) 抛异常: %s", tag, probe.p0, probe.p1, error.what());
            continue;
        }
        log("AR: [%s]   (%2d,%2d) -> %-5s  out=(%d,%d)  %s", tag, probe.p0, probe.p1,
            ok ? "true" : "false", out.x, out.y, probe.note);
    }
}

// ---------------------------------------------------------------------------
// 地图布局探查：MapAreaType 全枚举 + 每个区域的矩形 + 是否翻转 + 每个座位的战场区
//
// 目的：左半边打完会去右半边，要搞清楚坐标怎么变。
// 线索：MapAreaType 里有显式的 LEFT/RIGHT 成员，MapAreaManager 还有 _IsAreaNeedFlip /
//       NormalizesdChessPosition / GetRealPosition 这些「镜像归一化」的方法。

static const char* const kMapAreaNames[] = {
    "NONE",
    "BATTLE_SELF_0", "BATTLE_SELF_1", "BATTLE_SELF_2", "BATTLE_SELF_3",
    "BATTLE_HELP_LEFT", "BATTLE_HELP_RIGHT",
    "BATTLE_BOSS_LEFT_0", "BATTLE_BOSS_LEFT_1",
    "BATTLE_BOSS_RIGHT_0", "BATTLE_BOSS_RIGHT_1",
    "CHAR_HAND_0", "CHAR_HAND_1", "CHAR_HAND_2", "CHAR_HAND_3",
    "CHAR_HAND_HELP_0", "CHAR_HAND_HELP_1",
    "CHAR_HAND_BOSS_LEFT_0", "CHAR_HAND_BOSS_LEFT_1",
    "CHAR_HAND_BOSS_RIGHT_0", "CHAR_HAND_BOSS_RIGHT_1",
    "EQUIP_HAND_0", "EQUIP_HAND_1", "EQUIP_HAND_2", "EQUIP_HAND_3",
    "EQUIP_HAND_BOSS_LEFT_0", "EQUIP_HAND_BOSS_LEFT_1",
    "EQUIP_HAND_BOSS_RIGHT_0", "EQUIP_HAND_BOSS_RIGHT_1",
    "ENEMY_PREVIEW_0", "ENEMY_PREVIEW_1", "ENEMY_PREVIEW_2", "ENEMY_PREVIEW_3",
    "ENEMY_PREVIEW_BOSS_0", "ENEMY_PREVIEW_BOSS_1",
    "ALL_NORMAL_0", "ALL_NORMAL_1", "ALL_NORMAL_2", "ALL_NORMAL_3",
    "ALL_BOSS_0", "ALL_BOSS_1", "ALL_HELP",
    nullptr,
};

void read_rect_list(void* list, const char* label, const char* tag) {
    if (!list) {
        log("AR: [%s]     %s = null", tag, label);
        return;
    }
    int count = -1;
    try {
        count = g_runtime.count(list);
    } catch (...) {
    }
    if (count <= 0) {
        log("AR: [%s]     %s count=%d", tag, label, count);
        return;
    }
    log("AR: [%s]     %s count=%d", tag, label, count);
    const int limit = count > 8 ? 8 : count;
    for (int index = 0; index < limit; ++index) {
        void* item = nullptr;
        try {
            item = g_runtime.at(list, index);
        } catch (...) {
        }
        if (!item) continue;
        void* data = nullptr;
        try {
            data = g_runtime.object_unbox(item);
        } catch (...) {
        }
        if (!data) continue;
        float v[4] = {0, 0, 0, 0};
        memcpy(v, data, sizeof(v));
        log("AR: [%s]       [%d] x=%.2f y=%.2f w=%.2f h=%.2f", tag, index, v[0], v[1], v[2], v[3]);
    }
}

void probe_maps(const State& state, const char* tag) {
    (void)state;
    void* manager = live_manager();
    if (!manager) {
        log("AR: [%s] 没有 manager", tag);
        return;
    }
    ark::il2cpp::Runtime::Root root(g_runtime, manager);
    void* area = try_field(manager, "mapAreaManager");
    if (!area) {
        log("AR: [%s] mapAreaManager 为空", tag);
        return;
    }
    ark::il2cpp::Runtime::Root area_root(g_runtime, area);
    void* area_class = g_runtime.checked_class(area);
    void* map_area_enum = find_in("MapAreaType", {"Torappu.Battle.AutoChess"});

    void* get_player_area = find_method_by_name(area_class, "GetPlayerBattleArea", 1);
    void* need_flip = find_method_by_name(area_class, "_IsAreaNeedFlip", 1);
    void* get_rects = find_method_by_name(area_class, "GetAreaRects", 1);

    // 1) 每个座位的战场区
    log("AR: [%s] ==== 每个座位的战场区 ====", tag);
    for (int player = 0; player < 8; ++player) {
        if (!get_player_area) break;
        int key = player;
        int value = -1;
        try {
            stepf("GetPlayerBattleArea(%d)", player);
            value = g_runtime.unbox<int>(g_runtime.invoke(get_player_area, area, {&key}));
            step_idle();
        } catch (...) {
            step_idle();
            continue;
        }
        log("AR: [%s]   player %d -> MapAreaType %d", tag, player, value);
    }

    // 2) 枚举名 -> 值
    log("AR: [%s] ==== MapAreaType 名称 ====", tag);
    int name_count = 0;
    if (map_area_enum) {
        for (int index = 0; kMapAreaNames[index]; ++index) {
            int value = -1;
            try {
                stepf("enum_value(%s)", kMapAreaNames[index]);
                value = g_runtime.enum_value(map_area_enum, kMapAreaNames[index]);
                step_idle();
            } catch (...) {
                step_idle();
                continue;
            }
            ++name_count;
            log("AR: [%s]   %-24s = %d", tag, kMapAreaNames[index], value);
        }
    } else {
        log("AR: [%s]   找不到 MapAreaType 枚举类", tag);
    }

    // 3) 每个区域：是否翻转 + 矩形
    log("AR: [%s] ==== 区域矩形 / 是否翻转（只打有矩形的） ====", tag);
    for (int value = 0; value <= 48; ++value) {
        bool flip = false;
        if (need_flip) {
            int key = value;
            try {
                flip = g_runtime.unbox<bool>(g_runtime.invoke(need_flip, area, {&key}));
            } catch (...) {
            }
        }
        void* rects = nullptr;
        if (get_rects) {
            int key = value;
            try {
                stepf("GetAreaRects(%d)", value);
                rects = g_runtime.invoke(get_rects, area, {&key});
                step_idle();
            } catch (...) {
                step_idle();
            }
        }
        int count = -1;
        try {
            count = rects ? g_runtime.count(rects) : -1;
        } catch (...) {
        }
        if (count <= 0) continue;
        const char* name = "?";
        if (map_area_enum) {
            for (int index = 0; kMapAreaNames[index]; ++index) {
                int v = -1;
                try {
                    v = g_runtime.enum_value(map_area_enum, kMapAreaNames[index]);
                } catch (...) {
                }
                if (v == value) {
                    name = kMapAreaNames[index];
                    break;
                }
            }
        }
        log("AR: [%s]   type %d (%s) flip=%s rects=%d", tag, value, name,
            flip ? "YES" : "no", count);
        read_rect_list(rects, name, tag);
    }
    log("AR: [%s] 完成（枚举名 %d 个）", tag, name_count);
}

// 右半边探查：逐格问 GetMapAreaType，确认右半边的战场区在哪
void probe_right_half(const State& state, const char* tag) {
    (void)state;
    void* manager = live_manager();
    if (!manager) return;
    ark::il2cpp::Runtime::Root root(g_runtime, manager);
    void* area = try_field(manager, "mapAreaManager");
    if (!area) return;
    ark::il2cpp::Runtime::Root area_root(g_runtime, area);
    void* get_type = find_method_by_name(g_runtime.checked_class(area), "GetMapAreaType", 2);
    void* normalize = find_method_by_name(g_runtime.checked_class(area), "NormalizesdChessPosition", 2);
    if (!get_type) {
        log("AR: [%s] GetMapAreaType 找不到", tag);
        return;
    }
    log("AR: [%s] ==== p0 16..21 x p1 0..20 的区域归属（0=无区域） ====", tag);
    for (int p0 = 16; p0 <= 21; ++p0) {
        std::string line;
        for (int p1 = 0; p1 <= 20; ++p1) {
            struct GridPair {
                int x;
                int y;
            } cell{p0, p1};
            bool flag = false;
            int type = -1;
            try {
                stepf("GetMapAreaType(%d,%d)", p0, p1);
                type = g_runtime.unbox<int>(g_runtime.invoke(get_type, area, {&cell, &flag}));
                step_idle();
            } catch (...) {
                step_idle();
            }
            char cell_text[8];
            if (type <= 0) {
                snprintf(cell_text, sizeof(cell_text), "  .");
            } else {
                snprintf(cell_text, sizeof(cell_text), "%3d", type);
            }
            line += cell_text;
        }
        log("AR: [%s] p0=%2d |%s", tag, p0, line.c_str());
    }

    // 归一化坐标：把左右两半统一到一个参考系
    if (normalize) {
        log("AR: [%s] ==== NormalizesdChessPosition 抽样 ====", tag);
        static const int kSamples[][2] = {
            {17, 3}, {17, 9}, {18, 4}, {19, 8},       // 左半边
            {17, 11}, {17, 17}, {18, 12}, {19, 16},   // 右半边
        };
        for (const auto& sample : kSamples) {
            struct GridPair {
                int x;
                int y;
            } cell{sample[0], sample[1]}, out{-1, -1};
            bool flipped = false;
            try {
                stepf("NormalizesdChessPosition(%d,%d)", sample[0], sample[1]);
                void* boxed = g_runtime.invoke(normalize, area, {&cell, &flipped});
                step_idle();
                if (readable(boxed, 8)) {
                    void* data = g_runtime.object_unbox(boxed);
                    if (data) memcpy(&out, data, sizeof(out));
                }
            } catch (...) {
                step_idle();
            }
            log("AR: [%s]   (%2d,%2d) -> 归一化 (%d,%d)  flipped=%s", tag, sample[0], sample[1],
                out.x, out.y, flipped ? "YES" : "no");
        }
    } else {
        log("AR: [%s] NormalizesdChessPosition 没找到", tag);
    }
}

// ---------------------------------------------------------------------------
// 回合时间探针（v3 —— 纯偏移读内存，零反射）
//
// 前两版都死在「在 AutoChessGameManager / AutoChessDataCenter 上枚举字段 + 走类型反射」。
// 这次的读法：
//   * 字段名和偏移全部来自离线 schema（diagnostics/stronghold-schema-48204.log）
//   * 只做 readable() 边界检查 + memcpy，不调 field() / field_type() /
//     class_from_type() / class_is_value() / class_value_size()
//   * 不枚举任何字段
//
// 已知偏移：
//   AutoChessGameManager.<startTime>      System.DateTime  @0x10  (8 字节)
//   AutoChessGameManager.<serverState>    enum            @0x20  (4 字节)
//   AutoChessDataCenter.<currentRound>    int             @0x3c  (4 字节)
//   AutoChessDataCenter.<forceEndTime>    System.Int64    @0x70  (8 字节)

bool raw_read(void* base, int offset, int bytes, long long* out) {
    if (!base || !out) return false;
    const char* address = static_cast<const char*>(base) + offset;
    if (!readable(address, static_cast<size_t>(bytes))) return false;
    long long value = 0;
    memcpy(&value, address, static_cast<size_t>(bytes));
    *out = value;
    return true;
}

// 100 纳秒（FILETIME）-> Unix 毫秒
long long now_unix_ms() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER value{};
    value.LowPart = ft.dwLowDateTime;
    value.HighPart = ft.dwHighDateTime;
    return static_cast<long long>(value.QuadPart / 10000) - 11644473600000LL;
}

// .NET DateTime.Ticks（0001-01-01 起）和 FILETIME 的换算常数
constexpr long long kDotNetTicksToFileTime = 504911232000000000LL;

struct TimeProbe {
    int stage = 0;
    ULONGLONG next_at = 0;
};
TimeProbe g_timeprobe;

void time_probe_stage() {
    void* manager = live_manager();
    if (!manager) {
        log("AR: [time] 不在卫戍协议里（manager 为空）");
        return;
    }
    void* center = live_center(manager);
    ++g_timeprobe.stage;
    log("AR: [time] ==== 采样 #%d ====", g_timeprobe.stage);

    long long start_ticks = 0;
    if (raw_read(manager, kOffMgrStartTime, 8, &start_ticks)) {
        // DateTime 的 _dateData 低 62 位是 ticks
        const long long ticks = start_ticks & 0x3FFFFFFFFFFFFFFFLL;
        const long long now_ticks = (now_unix_ms() + 11644473600000LL) * 10000LL + kDotNetTicksToFileTime;
        const long long elapsed_s = (now_ticks - ticks) / 10000000LL;
        log("AR: [time]   mgr.<startTime>      raw=%lld ticks=%lld -> 已过 %lld 秒", start_ticks,
            ticks, elapsed_s);
    } else {
        log("AR: [time]   mgr.<startTime>      读不出来");
    }

    long long server_state = 0;
    if (raw_read(manager, kOffMgrServerState, 4, &server_state)) {
        log("AR: [time]   mgr.<serverState>    = %lld", server_state);
    }

    long long round = 0;
    if (raw_read(center, kOffCenterCurrentRound, 4, &round)) {
        log("AR: [time]   center.<currentRound>= %lld", round);
    }

    long long end_time = 0;
    if (raw_read(center, kOffCenterForceEndTime, 8, &end_time)) {
        const long long now_ms = now_unix_ms();
        const char* kind = "?";
        long long remaining = 0;
        if (end_time > 1000000000000LL && end_time < 4000000000000LL) {
            kind = "unix-ms";
            remaining = end_time - now_ms;
        } else if (end_time > 1000000000LL && end_time < 4000000000LL) {
            kind = "unix-s";
            remaining = end_time * 1000 - now_ms;
        } else if (end_time > 600000000000000000LL) {
            const long long ticks = end_time & 0x3FFFFFFFFFFFFFFFLL;
            kind = "dotnet-ticks";
            remaining = (ticks - (now_ms * 10000LL + kDotNetTicksToFileTime)) / 10000LL;
        } else {
            kind = "未识别";
            remaining = end_time;
        }
        log("AR: [time]   center.<forceEndTime> = %lld  (%s)  剩余 %lld ms", end_time, kind,
            remaining);
    } else {
        log("AR: [time]   center.<forceEndTime> 读不出来");
    }
    log("AR: [time]   现在 unix_ms = %lld", now_unix_ms());
}

void time_probe_tick() {
    if (g_timeprobe.stage >= 3) return;
    const ULONGLONG now = GetTickCount64();
    if (g_timeprobe.next_at && now < g_timeprobe.next_at) return;
    g_timeprobe.next_at = now + 2000;
    time_probe_stage();
    if (g_timeprobe.stage >= 3) log("AR: [time] 采样结束");
}

void exec(Cmd& cmd) {
    if (!g_runtime_ready) {
        log("AR: runtime not ready, command dropped");
        return;
    }
    State state = state_copy();
    if (!state.in_mode) {
        log("AR: not in AutoChess, command dropped");
        return;
    }
    const bool live = g_live.load();
    const char* mode = live ? "LIVE" : "DRY";

    switch (cmd.op) {
        case Op::Buy: {
            // "diy" = 赤刃明霄陈：商店里任何一个 diy 槽位都算
            std::string buy_id = cmd.arg;
            if (buy_id == "diy") {
                for (const SlotInfo& candidate : state.slots) {
                    if (is_diy_id(candidate.id)) {
                        buy_id = candidate.id;
                        break;
                    }
                }
                if (buy_id == "diy") {
                    log("AR: [%s] 商店里没有赤刃明霄陈（diy 槽位）", mode);
                    return;
                }
            }
            const int slot = slot_of(state, buy_id);
            if (slot < 0) {
                log("AR: [%s] 买 %s -> 商店没有这一格 (coin=%d level=%d)", mode,
                    display_full(buy_id).c_str(), state.coin, state.level);
                return;
            }
            log("AR: [%s] 买 %s slot=%d price=%d coin=%d", mode, display_full(buy_id).c_str(), slot,
                slot_price_of(state, slot), state.coin);
            if (const char* reason = buy_gate(state, cmd)) {
                log("AR: [%s] 拦下：%s", mode, reason);
                return;
            }
            if (!is_a_group(buy_id) && g_gate_coin.load() && state.coin <= 8) {
                log("AR: [%s] 拦下：资金 %d 不大于 8（B 组门槛）", mode, state.coin);
                return;
            }
            const std::string elite_id = elite_of(buy_id);
            const int elite_count = is_diy_id(buy_id)
                                        ? count_diy(state, true)
                                        : (elite_id.empty() ? 0 : count_id(state, elite_id));
            const int elite_target = is_diy_id(buy_id) ? g_diy_limit.load() : 1;
            const bool sell_this = cmd.sell_after || (cmd.sell_if_elite && elite_count >= elite_target);
            if (cmd.sell_if_elite) {
                log("AR: [%s]   已有精锐 %s = %d 个（上限 %d）-> %s", mode,
                    elite_id.empty() ? "?" : display_name(elite_id).c_str(), elite_count,
                    elite_target, sell_this ? "买完把普通卖掉" : "还差精锐，先攒");
            }
            if (sell_this && !g_allow_sell.load()) {
                log("AR: [%s] 拦下：这颗买完要立刻卖掉，但「允许卖棋」没开", mode);
                return;
            }
            if (!live) {
                log("AR: [%s] 干跑，不发送。", mode);
                return;
            }
            watch_start(state, buy_id);
            if (send_buy(slot) && sell_this) {
                g_post_buy = PostBuyJob{};
                g_post_buy.active = true;
                g_post_buy.sell_after = true;
                g_post_buy.label = "买完就卖 " + display_name(buy_id);
                g_post_buy.deadline = GetTickCount64() + 4000;
                log("AR: 买完就卖 已挂起，等 %s 落地后立刻出售", display_name(buy_id).c_str());
            }
            return;
        }
        case Op::Refresh: {
            log("AR: [%s] 刷新 coin=%d price=%d free=%d seq=%d", mode, state.coin,
                state.refresh_price, state.free_refresh, state.refresh_seq);
            if (live) send_refresh();
            return;
        }
        case Op::Upgrade: {
            log("AR: [%s] 升商店等级 level=%d coin=%d", mode, state.level, state.coin);
            if (live) send_upgrade();
            return;
        }
        case Op::SellElite: {
            const int need = (cmd.arg == "chess_char_6_14_a") ? 1 : 2;
            try_sell_elite(state, cmd.arg, need, live, mode);
            return;
        }
        case Op::SellNewest: {
            if (g_watch.new_chars.empty()) {
                log("AR: [%s] 没有记录到刚买的棋子（先点一次「买」）", mode);
                return;
            }
            const int inst = g_watch.new_chars.back();
            int x = 0;
            int y = 0;
            if (!pos_of_inst(state, inst, &x, &y)) {
                log("AR: [%s] inst=%d 没有坐标，请用「卖坐标」按钮", mode, inst);
                return;
            }
            log("AR: [%s] 卖最新 inst=%d at (%d,%d)", mode, inst, x, y);
            if (live) send_sell_xy(x, y);
            return;
        }
        case Op::SellXy: {
            log("AR: [%s] 卖坐标 (%d,%d) coin=%d", mode, cmd.a, cmd.b, state.coin);
            if (live) send_sell_xy(cmd.a, cmd.b);
            return;
        }
        case Op::SellInst: {
            int x = 0;
            int y = 0;
            if (!pos_of_inst(state, cmd.a, &x, &y)) {
                log("AR: [%s] inst=%d 不在位置表里", mode, cmd.a);
                return;
            }
            log("AR: [%s] 卖 inst=%d at (%d,%d)", mode, cmd.a, x, y);
            if (live) send_sell_xy(x, y);
            return;
        }
        case Op::Equip: {
            log("AR: [%s] 装备 equip=%d -> inst=%d (replace=%d)", mode, cmd.a, cmd.b, cmd.c);
            if (live) send_equip(cmd.a, cmd.b, cmd.c);
            return;
        }
        case Op::EquipRoutine: {
            // arg  = 目标棋子 id（优先精英版）
            // arg2 = 逗号分隔的装备 id，只装第一个空闲的
            std::vector<std::string> wanted;
            size_t start = 0;
            while (start <= cmd.arg2.size()) {
                size_t comma = cmd.arg2.find(',', start);
                if (comma == std::string::npos) comma = cmd.arg2.size();
                std::string piece = cmd.arg2.substr(start, comma - start);
                if (!piece.empty()) wanted.push_back(piece);
                start = comma + 1;
            }
            const std::string elite = elite_of(cmd.arg);
            std::vector<const ItemInfo*> targets = find_id(state, elite.empty() ? cmd.arg : elite);
            if (targets.empty()) targets = find_id(state, cmd.arg);
            if (targets.empty()) {
                log("AR: [%s] 找不到棋子 %s（也没有精英版）", mode, display_name(cmd.arg).c_str());
                return;
            }
            log("AR: [%s] 装备流程：目标 %zu 个，需求 %zu 件", mode, targets.size(), wanted.size());
            for (const ItemInfo* unit : targets) {
                for (const std::string& id : wanted) {
                    if (has_item_on(state, *unit, id)) {
                        log("AR:   inst=%d 已有 %s，跳过", unit->inst, display_name(id).c_str());
                        continue;
                    }
                    const int equip = free_equip(state, id);
                    if (equip < 0) {
                        log("AR:   %s 没有空闲实例，先买一个", display_name(id).c_str());
                        continue;
                    }
                    log("AR:   装 equip=%d(%s) -> inst=%d(%s)", equip, display_name(id).c_str(),
                        unit->inst, display_name(unit->id).c_str());
                    if (live) send_equip(equip, unit->inst, -1);
                }
            }
            return;
        }
        case Op::Choice: {
            dump_choice(state, mode);
            if (!state.choice) {
                log("AR: [%s] goodsType=%d，现在不是三选一状态", mode, state.goods_type);
                return;
            }
            do_choice(state, live, mode, nullptr);
            return;
        }
        case Op::Sweep: {
            // 已经有精锐的那几种，普通版就是废牌。一次清一颗。
            static const char* kWatch[] = {"chess_char_6_08_a", "chess_char_5_05_a",
                                           "chess_char_6_14_a", "chess_char_6_12_a"};
            for (const char* base : kWatch) {
                const std::string elite = elite_of(base);
                if (elite.empty() || count_id(state, elite) == 0) continue;
                std::vector<const ItemInfo*> normals = find_id(state, base);
                if (normals.empty()) continue;
                const int inst = normals.front()->inst;
                int x = 0;
                int y = 0;
                if (!pos_of_inst(state, inst, &x, &y)) {
                    log("AR: [%s] 多余普通 %s inst=%d 没有坐标，跳过", mode,
                        display_name(base).c_str(), inst);
                    continue;
                }
                log("AR: [%s] 清掉多余普通 %s inst=%d at (%d,%d)（已有精锐 %d 个）", mode,
                    display_name(base).c_str(), inst, x, y, count_id(state, elite));
                if (live) send_sell_xy(x, y);
                return;
            }
            log("AR: [%s] 没有多余的普通牌要清（逻各斯/黍/锏/魔王 都没有对应精锐）", mode);
            return;
        }
        case Op::Probe: {
            if (cmd.arg == "dump_owned") {
                dump_owned(state);
            } else if (cmd.arg == "dump_positions") {
                dump_positions(state);
            } else if (cmd.arg == "dump_shop") {
                log("AR: ---- shop coin=%d level=%d refresh=%d free=%d seq=%d round=%d goodsType=%d choice=%s ----",
                    state.coin, state.level, state.refresh_price, state.free_refresh,
                    state.refresh_seq, state.round, state.goods_type,
                    state.choice ? "yes" : "no");
                for (const SlotInfo& slot : state.slots) {
                    log("AR:   slot=%d %-32s price=%d%s", slot.slot, display_full(slot.id).c_str(),
                        slot.price, slot.frozen ? " frozen" : "");
                }
            } else if (cmd.arg == "bonds") {
                log("AR: bonds 迅捷(swiftShip)=%d 灵巧(skillfulShip)=%d", state.swift,
                    state.skillful);
            } else if (cmd.arg == "coin_equip") {
                int done = 0;
                for (int index = 0; index < 8; ++index) {
                    if (!wear_coin_step(state, mode, live)) break;
                    ++done;
                    if (!live) break;
                }
                log("AR: [%s] 盟约之币上装：处理 %d 件", mode, done);
            } else if (cmd.arg == "need") {
                log("AR: ---- 必要干员判定（核心 + 盟约激活）----");
                for (const BondKindRule& rule : kBondKindRules) {
                    if (rule.quota <= 0) {
                        log("AR:   盟约 %-6s 不设上限（全部保留）  当前 %d 种", rule.label,
                            bond_kinds_owned(state, rule));
                    } else if (rule.keep_count > 0) {
                        std::string keep;
                        for (size_t k = 0; k < rule.keep_count; ++k) {
                            if (!keep.empty()) keep += "/";
                            keep += display_name(std::string(rule.keep[k]) + "_a");
                        }
                        log("AR:   盟约 %-6s 需要 %d 种  当前 %d 种  优先保留 %s", rule.label,
                            rule.quota, bond_kinds_owned(state, rule), keep.c_str());
                    } else {
                        log("AR:   盟约 %-6s 需要 %d 种  当前 %d 种", rule.label, rule.quota,
                            bond_kinds_owned(state, rule));
                    }
                }
                for (const ItemInfo& unit : state.chars) {
                    log("AR:   %-16s %-24s %s", display_name(unit.id).c_str(), unit.id.c_str(),
                        unit_is_necessary(state, unit.id) ? "必要" : "可卖");
                }
            } else if (cmd.arg == "state") {
                log("AR: state in_mode=%s coin=%d level=%d round=%d chars=%zu equips=%zu pos=%zu(%s)",
                    state.in_mode ? "yes" : "no", state.coin, state.level, state.round,
                    state.chars.size(), state.equips.size(), state.positions.size(),
                    state.pos_source.c_str());
                log("AR: 场地 player=%d areaType=%d battleCells=%zu charHand=%zu equipHand=%zu",
                    state.player_index, state.battle_area_type, state.battle_cells.size(),
                    state.char_hand_grids.size(), state.equip_hand_grids.size());
                log("AR: 羁绊 迅捷=%d 灵巧=%d 谢拉格=%d(激活=%s)", state.swift, state.skillful,
                    state.kjerag, state.kjerag_active ? "yes" : "no");
                const long long left = state.force_end_ms > 0 ? state.force_end_ms - now_unix_ms() : -1;
                log("AR: 时间 serverState=%d forceEnd=%lld 剩余=%lld ms (%.1f 秒)", state.server_state,
                    state.force_end_ms, left, left / 1000.0);
            } else if (cmd.arg == "deploy") {
                if (!g_live.load()) {
                    log("AR: [%s] 干跑：会尝试部署 inst=%d", mode, cmd.a);
                } else if (try_deploy(state, cmd.a, mode)) {
                    log("AR: [%s] 部署动作已发出 inst=%d", mode, cmd.a);
                } else {
                    log("AR: [%s] inst=%d 没能部署（已在场上 / 无处可放）", mode, cmd.a);
                }
            } else if (cmd.arg == "rule") {
                report_elite_rule(state, cmd.arg2, 2);
            } else if (cmd.arg == "choice") {
                dump_choice(state, mode);
            } else if (cmd.arg == "handgrids") {
                dump_hand_grids(state, mode);
            } else if (cmd.arg == "cansell") {
                probe_can_sell(state, mode);
            } else if (cmd.arg == "instpos") {
                probe_inst_by_pos(state, mode);
            } else if (cmd.arg == "enumop") {
                probe_operation_enum(state, mode);
            } else if (cmd.arg == "enumvals") {
                probe_enum_values(mode);
            } else if (cmd.arg == "movetap") {
                probe_move_taps(true);
            } else if (cmd.arg == "movetap_off") {
                probe_move_taps(false);
            } else if (cmd.arg == "isoptap") {
                probe_isop_tap();
            } else if (cmd.arg == "legal") {
                probe_legal_moves(state, cmd.a, mode);
            } else if (cmd.arg == "move") {
                int dir = cmd.d;
                for (const PosInfo& entry : state.positions) {
                    if (entry.inst == cmd.a && dir < 0) dir = entry.dir >= 0 ? entry.dir : 1;
                }
                if (!g_live.load()) {
                    log("AR: [%s] 干跑：会移动 inst=%d -> (%d,%d) dir=%d", mode, cmd.a, cmd.b,
                        cmd.c, dir < 0 ? 1 : dir);
                } else {
                    do_move(state, cmd.a, cmd.b, cmd.c, dir < 0 ? 1 : dir, mode);
                }
            } else if (cmd.arg == "tiles") {
                probe_tiles(state, mode);
            } else if (cmd.arg == "time") {
                g_timeprobe = TimeProbe{};
                g_timeprobe.next_at = GetTickCount64();
                log("AR: [time] 启动：纯偏移读内存，2 秒 x 3 次");
            } else if (cmd.arg == "right") {
                probe_right_half(state, mode);
            } else if (cmd.arg == "maps") {
                probe_maps(state, mode);
            } else if (cmd.arg == "buildable") {
                probe_buildable(state, cmd.a, mode);
            } else if (cmd.arg == "movesweep") {
                if (!g_live.load()) {
                    log("AR: [%s] 干跑：不扫描。先勾「真实执行」", mode);
                } else {
                    move_sweep_start(state, cmd.a, true);
                }
            }
            return;
        }
    }
}

void drain_commands() {
    for (int guard = 0; guard < 6; ++guard) {
        Cmd cmd;
        {
            std::lock_guard lock(g_cmd_mutex);
            if (g_cmds.empty()) return;
            cmd = g_cmds.front();
            g_cmds.pop_front();
        }
        try {
            exec(cmd);
        } catch (const std::exception& error) {
            log("AR: exec error: %s", error.what());
        } catch (...) {
            log("AR: exec error: unknown");
        }
    }
}

// ---------------------------------------------------------------------------
// A 组循环：买逻各斯 / 买黍 / 都没有就刷新
//
// 一轮 = 一个动作。每个动作之后必须等回包，等不到就停，不硬闯。
//   买   -> 等 g_watch 结算 -> 检查「1 精英 + 2 普通」-> 满足就卖精英
//   刷新 -> 等 refreshSeq 变（或商店内容变）
//
// 干跑模式下只演一遍决策链，然后自己停，不刷屏。

bool can_refresh(const State& state) {
    if (state.choice) return false;   // 三选一期间刷新按钮本来就是灰的
    if (state.free_refresh > 0) return true;
    return state.refresh_price > 0 && state.coin >= state.refresh_price;
}

unsigned slots_hash(const State& state) {
    unsigned hash = 2166136261u;
    for (const SlotInfo& slot : state.slots) {
        for (char ch : slot.id) {
            hash ^= static_cast<unsigned char>(ch);
            hash *= 16777619u;
        }
        hash ^= static_cast<unsigned>(slot.slot + 1);
        hash *= 16777619u;
    }
    return hash;
}

const char* loop_name(int kind) {
    if (kind == kLoopB) return "B循环";
    if (kind == kLoopAB) return "AB循环";
    if (kind == kLoopABVisi) return "ABV循环";
    if (kind == kLoopD) return "D循环";
    if (kind == kLoopAD) return "AD循环";
    if (kind == kLoopD) return "D循环";
    return "A循环";
}

struct ShopLoop {
    bool active = false;
    int kind = kLoopNone;
    int buys = 0;
    int sells = 0;
    int equips = 0;
    int refreshes = 0;
    int max_refresh = 999;
    int wait_kind = 0;             // 1 = 等买入回包, 2 = 等刷新回包
    std::string pending_base;      // 刚买的是谁
    bool pending_sell_newest = false;  // 买完要不要把刚买的那颗卖掉
    int seq_before = -1;
    unsigned hash_before = 0;
    ULONGLONG last_action = 0;
    ULONGLONG deadline = 0;
};

ShopLoop g_loop;
std::atomic<int> g_loop_request{0};   // 1 = start A, 2 = stop, 3 = start B
std::atomic<int> g_loop_max_refresh{999};
std::atomic<bool> g_loop_running{false};

struct LoopStatus {
    bool running = false;
    int kind = kLoopNone;
    int buys = 0;
    int sells = 0;
    int equips = 0;
    int refreshes = 0;
    int max_refresh = 999;
    std::string phase;
    std::string reason;
};
std::mutex g_loop_status_mutex;
LoopStatus g_loop_status;

void publish_loop(const char* phase, const char* reason) {
    LoopStatus status;
    status.running = g_loop.active;
    status.kind = g_loop.kind;
    status.buys = g_loop.buys;
    status.sells = g_loop.sells;
    status.equips = g_loop.equips;
    status.refreshes = g_loop.refreshes;
    status.max_refresh = g_loop.max_refresh;
    status.phase = phase ? phase : "";
    status.reason = reason ? reason : "";
    std::lock_guard lock(g_loop_status_mutex);
    g_loop_status = std::move(status);
    g_loop_running.store(g_loop.active);
}

LoopStatus loop_status_copy() {
    std::lock_guard lock(g_loop_status_mutex);
    return g_loop_status;
}

void loop_finish(const char* reason) {
    if (g_loop.active) {
        log("AR: == %s 结束 (%s) 买=%d 卖=%d 装=%d 刷新=%d ==", loop_name(g_loop.kind), reason,
            g_loop.buys, g_loop.sells, g_loop.equips, g_loop.refreshes);
    }
    g_loop = ShopLoop{};
    g_watch.active = false;
    g_loop_kind.store(0);
    publish_loop("", reason);
}

void loop_start(int kind, int max_refresh) {
    if (max_refresh < 1) max_refresh = 1;
    if (max_refresh > 999) max_refresh = 999;
    g_loop = ShopLoop{};
    g_loop.active = true;
    g_loop.kind = kind;
    g_loop_kind.store(kind);
    g_loop.max_refresh = max_refresh;
    g_loop.last_action = GetTickCount64();
    log("AR: == %s 开始 mode=%s max_refresh=%d ==", loop_name(kind),
        g_live.load() ? "LIVE" : "DRY", max_refresh);
    publish_loop("启动", "");
}

// 统一的买入动作（b_rules 的 lambda 和独立规则共用）
bool perform_buy(const State& state, const char* id, bool sell_after, const char* why) {
    if (g_watch.active) return false;
    const int slot = slot_of(state, id);
    if (slot < 0) return false;
    if (buy_blocked_by_equip_hand(state, id, loop_name(g_loop.kind))) return false;
    if (bench_relief_step(state)) return true;   // 备战席满：先腾位，下一轮再买
    log("AR: %s 买 %s slot=%d price=%d coin=%d  (%s)", loop_name(g_loop.kind),
        display_name(id).c_str(), slot, slot_price_of(state, slot), state.coin, why);
    if (sell_after && !g_allow_sell.load()) {
        log("AR: %s 拦下：这颗买完要卖掉，但「允许卖棋」没开", loop_name(g_loop.kind));
        loop_finish("允许卖棋没开");
        return true;
    }
    watch_start(state, id);
    if (!send_buy(slot)) {
        loop_finish("ReqBuyChess 失败");
        return true;
    }
    ++g_loop.buys;
    g_loop.pending_base = id;
    g_loop.pending_sell_newest = sell_after;
    g_loop.wait_kind = 1;
    g_loop.deadline = GetTickCount64() + 3000;
    publish_loop("等买入回包", "");
    return true;
}

// A 组：奇迹层数 < 328 时，买随身身份牌装上云迹
bool mira_idol_step(const State& state) {
    // 奇迹已经够了（>= 328）—— 这一步整个不进：不装也不买
    if (state.mira < 0 || state.mira >= 328) return false;
    static const std::vector<std::string> kIdol = {"chess_item_1_04_e_a",
                                                   "chess_item_1_04_e_b"};
    // 云迹优先普通版，没有就精锐版
    std::vector<const ItemInfo*> yunji = find_id(state, "chess_char_2_11_a");
    if (yunji.empty()) yunji = find_id(state, "chess_char_2_11_b");

    // 1) 库存有空闲身份牌 -> 先装上
    //    云迹装备槽满了就跳过这一步（别每 tick 重发：之前把循环卡死在这里）
    //    身份牌留给 C 组的雪猎：等买到普通雪猎时由 c_rules 挂上去
    if (!yunji.empty() && !unit_wears(state, *yunji.front(), kIdol) &&
        !equip_slot_full(*yunji.front())) {
        const int equip = free_item_of(state, kIdol);
        if (equip >= 0) {
            char key[64];
            snprintf(key, sizeof(key), "idol %d", equip);
            if (equip_repeat_guard(key)) {
                log("AR: %s A 装 随身身份牌 inst=%d -> 云迹 inst=%d", loop_name(g_loop.kind),
                    equip, yunji.front()->inst);
                send_equip(equip, yunji.front()->inst, -1);
                ++g_loop.equips;
                publish_loop("装云迹", "");
                return true;
            }
        }
    }

    // 2) 奇迹 < 328 且商店有 -> 买
    if (perform_buy(state, "chess_item_1_04_e_a", false, "奇迹<328，补随身身份牌")) {
        return true;
    }
    return false;
}

// 装备防重发：同一件装同一个目标，连续多次没生效就放弃这条，别霸占循环。
// 7 号规则曾在「魔王装备槽已满」时连发 109 次 ReqEquipItem，把刷新饿死了。
std::string g_equip_key;
ULONGLONG g_equip_at = 0;
int g_equip_streak = 0;

bool equip_repeat_guard(const std::string& key) {
    const ULONGLONG now = GetTickCount64();
    if (key == g_equip_key) {
        if (now - g_equip_at < 1200) {
            ++g_equip_streak;
            if (g_equip_streak == 3) {
                log("AR: %s 连续 3 次没生效，放弃这条规则让循环继续", key.c_str());
            }
            return false;
        }
        ++g_equip_streak;
        g_equip_at = now;
        return g_equip_streak < 3;
    }
    g_equip_key = key;
    g_equip_at = now;
    g_equip_streak = 0;
    return true;
}

// 装备槽满了就别硬装（ReqEquipItem 的 replaced=-1 表示不替换，槽满直接失败）
bool equip_slot_full(const ItemInfo& unit) { return unit.slots.size() >= 2; }

// ---------------------------------------------------------------------------
// 装备栏管理
//
// 必要装备（值得占装备栏的）：
//   变形同构体 / 谢拉格不融冰 / 迅捷作战粮 / 拟态物质 / 简易通讯机 /
//   盟约之币 / 可靠怀表 / 奥术法阵 / 随身身份牌
// 其它都算非必要装备 —— 装备栏满了、或必要装备掉在网格外（三合一退回被挤出）
// 时先卖一件非必要装备腾位。

bool is_needed_equip_id(const std::string& id) {
    static const std::vector<std::string> kNeeded = {
        "chess_item_6_03_e_a", "chess_item_6_09_e_b",                         // 变形同构体
        "chess_item_4_10_e_a", "chess_item_4_10_e_b", "chess_item_5_02_e_b",  // 谢拉格不融冰
        "chess_item_3_04_e_a", "chess_item_3_04_e_b",                         // 迅捷作战粮
        "chess_item_5_03_e_a", "chess_item_5_05_e_b",                         // 拟态物质
        "chess_item_2_06_e_a", "chess_item_2_06_e_b",                         // 简易通讯机
        "chess_item_1_03_e_a", "chess_item_1_03_e_b",                         // 盟约之币
        "chess_item_4_11_e_a", "chess_item_4_11_e_b",                         // 可靠怀表
        "chess_item_3_07_e_a", "chess_item_3_07_e_b",                         // 奥术法阵
        "chess_item_1_04_e_a", "chess_item_1_04_e_b",                         // 随身身份牌
    };
    for (const std::string& wanted : kNeeded) {
        if (id == wanted) return true;
    }
    return false;
}

bool equip_hand_cleanup_step(const State& state) {
    const int used = equip_hand_used(state);
    const int cap = equip_hand_capacity(state);
    bool ghost = false;
    for (const ItemInfo& item : state.equips) {
        if (!is_needed_equip_id(item.id)) continue;
        if (is_worn(state, item.inst)) continue;
        if (in_equip_hand(state, item.inst)) continue;
        ghost = true;   // 必要装备在列表里、没穿、也不在网格里
        break;
    }
    if (!ghost && used < cap) return false;

    for (const PosInfo& entry : state.positions) {
        if (entry.type != 1) continue;
        const ItemInfo* item = nullptr;
        for (const ItemInfo& candidate : state.equips) {
            if (candidate.inst == entry.inst) { item = &candidate; break; }
        }
        if (!item) continue;
        if (is_needed_equip_id(item->id)) continue;
        int x = 0;
        int y = 0;
        if (!resolve_pos(state, entry, &x, &y, nullptr)) continue;
        char key[64];
        snprintf(key, sizeof(key), "clean %d", item->inst);
        if (!equip_repeat_guard(key)) continue;
        log("AR: %s 装备栏清理 —— 卖掉非必要装备 %s inst=%d at (%d,%d)",
            loop_name(g_loop.kind), display_name(item->id).c_str(), item->inst, x, y);
        send_sell_xy(x, y);
        ++g_loop.sells;
        publish_loop("清理非必要装备", "");
        return true;
    }
    return false;
}

// 当前是否走「成对卖精锐」策略。走这条路时，买到的普通要留着凑成一对，
// 不能再走「买完就卖普通」那条 —— 否则永远凑不出 1 精锐 + 1 普通。
//   黍           ：全时段生效
//   逻各斯 / 锏  ：剩余时间 > 40 秒才生效
bool pair_sell_active(const State& state, const char* base) {
    if (strcmp(base, "chess_char_5_05_a") == 0) return true;
    const long long left = state.force_end_ms > 0 ? state.force_end_ms - now_unix_ms() : -1;
    return left > static_cast<long long>(g_pair_switch_sec.load()) * 1000LL;
}

// 买卖策略查表（base 是 _a 的基础 id）
const SellPolicyCard* sell_policy_card(const char* base) {
    for (const SellPolicyCard& card : kSellPolicies) {
        if (strcmp(card.base, base) == 0) return &card;
    }
    return nullptr;
}

int sell_policy_of(const char* base) {
    const SellPolicyCard* card = sell_policy_card(base);
    return card ? card->value->load() : 3;   // 表外的（薇薇安娜 / 艾雅法拉等）按原来的「有精锐才卖普通」
}

// 逻各斯 / 锏：策略只在切换点前生效；切换后固定 3（有精锐就卖买到的普通）。
// 仇白：只在 D 组循环里吃切换点（切换后按 3）—— A / B 组里它不看时间。
int effective_sell_policy(const State& state, const char* base) {
    const SellPolicyCard* card = sell_policy_card(base);
    if (!card) return 3;
    const bool time_gated =
        card->time_gated ||
        (d_group_active() && strcmp(base, "chess_char_4_23_a") == 0);
    if (time_gated && !pair_sell_active(state, base)) return 3;
    return card->value->load();
}

// 买到的这颗普通要不要买完就卖
//   4 = 三合一后立即卖掉新合成的精锐（普通一直攒着，买完不卖）
bool policy_sells_bought(const State& state, const char* base) {
    const int policy = effective_sell_policy(state, base);
    if (policy == 1) return true;
    if (policy == 2 || policy == 4) return false;
    const std::string elite = elite_of(base);
    return !elite.empty() && count_id(state, elite) >= 1;
}

// 要不要走「凑成对后卖精锐」那一步
bool policy_sells_elite(const State& state, const char* base) {
    return effective_sell_policy(state, base) == 2;
}

// 精锐 + 普通各一个时，立刻把精锐卖掉。
//   time_gated = true  -> 只在剩余时间 > 40 秒时做（逻各斯 / 锏）
//   time_gated = false -> 全时段生效（黍）
bool sell_elite_when_pair(const State& state, const char* base, bool time_gated) {
    const std::string elite = elite_of(base);
    if (elite.empty()) return false;
    if (count_id(state, elite) < 1) return false;
    if (count_id(state, base) < 1) return false;

    if (time_gated) {
        const long long left = state.force_end_ms > 0 ? state.force_end_ms - now_unix_ms() : -1;
        if (left <= static_cast<long long>(g_pair_switch_sec.load()) * 1000LL) return false;
    }
    if (!g_allow_sell.load()) {
        log("AR: %s %s 有精锐+普通，该卖精锐，但「允许卖棋」没开", loop_name(g_loop.kind),
            display_name(base).c_str());
        return false;
    }

    std::vector<const ItemInfo*> golds = find_id(state, elite);
    const ItemInfo* pick = golds.front();
    for (const ItemInfo* candidate : golds) {
        if (candidate->slots.empty()) {
            pick = candidate;
            break;
        }
    }
    int p0 = 0;
    int p1 = 0;
    if (!pos_of_inst(state, pick->inst, &p0, &p1)) {
        log("AR: %s 精锐 %s inst=%d 没有坐标", loop_name(g_loop.kind),
            display_name(elite).c_str(), pick->inst);
        return false;
    }
    const long long left = state.force_end_ms > 0 ? state.force_end_ms - now_unix_ms() : -1;
    log("AR: %s 卖精锐 %s inst=%d at (%d,%d)  普通=%d 剩余=%lld ms%s", loop_name(g_loop.kind),
        display_name(elite).c_str(), pick->inst, p0, p1, count_id(state, base), left,
        time_gated ? "（>切换点生效）" : "（全时段）");
    send_sell_xy(p0, p1);
    ++g_loop.sells;
    publish_loop("卖精锐", "");
    return true;
}

// ---------------------------------------------------------------------------
// A 组：诗怀雅 —— 买下来立刻卖掉，赚「获得时」给的那一枚盟约之币。
// 装备栏里所有空闲的盟约之币，挂到任意还有装备槽的干员身上就行。

// 挂一件空闲的盟约之币。一次只挂一件（回包由 tick 节奏慢慢来）。
// live=false 只打日志；true 才真的发 ReqEquipItem。
bool wear_coin_step(const State& state, const char* tag, bool live) {
    static const std::vector<std::string> kCoin = {"chess_item_1_03_e_a",
                                                   "chess_item_1_03_e_b"};
    for (const ItemInfo& item : state.equips) {
        bool coin = false;
        for (const std::string& id : kCoin) {
            if (item.id == id) {
                coin = true;
                break;
            }
        }
        if (!coin) continue;
        if (is_worn(state, item.inst)) continue;          // 已经穿上了
        if (!in_equip_hand(state, item.inst)) continue;   // 列表里有、网格里没有的幽灵
        const ItemInfo* host = nullptr;
        for (const ItemInfo& unit : state.chars) {
            if (equip_slot_full(unit)) continue;          // 槽满了就不往上硬塞
            host = &unit;
            break;
        }
        if (!host) {
            log("AR: %s 盟约之币 inst=%d 没地方挂：干员装备槽全满了", tag, item.inst);
            return false;
        }
        char key[64];
        snprintf(key, sizeof(key), "coin %d", item.inst);
        if (live && !equip_repeat_guard(key)) continue;
        log("AR: %s 装 盟约之币 inst=%d -> %s inst=%d", tag, item.inst,
            display_name(host->id).c_str(), host->inst);
        if (live) send_equip(item.inst, host->inst, -1);
        return true;
    }
    return false;
}

// A 组一步：先挂币（装备栏只有 5 格，币堆着会把别的装备堵死），
// 商店里有诗怀雅就买完立刻卖。开关 g_switch_swire 关掉整段跳过。
bool swire_coin_step(const State& state) {
    if (!g_switch_swire.load()) return false;
    const char* tag = loop_name(g_loop.kind);
    if (wear_coin_step(state, tag, g_live.load())) {
        ++g_loop.equips;
        publish_loop("装盟约之币", "");
        return true;
    }

    if (g_watch.active) return false;
    std::string swire = "chess_char_3_27_a";
    int slot = slot_of(state, swire);
    if (slot < 0) {
        swire = "chess_char_3_27_b";
        slot = slot_of(state, swire);
    }
    if (slot < 0) return false;
    const int price = slot_price_of(state, slot);
    if (price > 0 && state.coin < price) {
        log("AR: %s A 诗怀雅在店里，但 coin=%d < price=%d，这轮不买", tag, state.coin, price);
        return false;
    }
    // A 组无金币门槛：只要买得起（coin >= price）就买，不吃 coin>8 那一档
    const bool sell_after = policy_sells_bought(state, "chess_char_3_27_a");
    if (sell_after && !g_allow_sell.load()) {
        log("AR: %s A 诗怀雅要买完就卖，但「允许卖棋」没开，跳过", tag);
        return false;
    }
    return perform_buy(state, swire.c_str(), sell_after,
                       sell_after ? "诗怀雅：拿盟约之币，买完就卖"
                                  : "诗怀雅：拿盟约之币，按策略（2/3/4）留着");
}

// ---------------------------------------------------------------------------
// A 组要买的两张牌。命中一张就买，返回 true。
bool a_try_targets(const State& state) {
    struct Candidate {
        const char* id;
        const char* label;
    };
    static const Candidate kTargets[] = {
        {"chess_char_6_08_a", "逻各斯"},
        {"chess_char_5_05_a", "黍"},
    };
    for (const Candidate& target : kTargets) {
        if (g_watch.active) return false;
        const int slot = slot_of(state, target.id);
        if (slot < 0) continue;
        if (bench_relief_step(state)) return true;   // 备战席满：先腾位，下一轮再买
        const std::string elite_id = elite_of(target.id);
        const int elite_count = elite_id.empty() ? 0 : count_id(state, elite_id);
        const int policy = effective_sell_policy(state, target.id);
        const bool sell_this = policy_sells_bought(state, target.id);
        log("AR: %s 买 %s slot=%d price=%d coin=%d  已有精锐=%d 策略=%d -> %s",
            loop_name(g_loop.kind), target.label, slot, slot_price_of(state, slot), state.coin,
            elite_count, policy,
            sell_this ? "买完把这颗普通卖掉"
                      : (policy == 2 ? "留着凑「精锐+普通」对，精锐由成对规则卖"
                                     : "攒着等三合一"));
        if (sell_this && !g_allow_sell.load()) {
            loop_finish("买完要卖但「允许卖棋」没开");
            return true;
        }
        watch_start(state, target.id);
        if (!send_buy(slot)) {
            loop_finish("ReqBuyChess 失败");
            return true;
        }
        ++g_loop.buys;
        g_loop.pending_base = target.id;
        g_loop.pending_sell_newest = sell_this;
        g_loop.wait_kind = 1;
        g_loop.deadline = GetTickCount64() + 3000;
        publish_loop("等买入回包", "");
        return true;
    }
    return false;
}

// 刷新这一步，A / B / AB 共用。
bool loop_refresh_step(const State& state) {
    if (!can_refresh(state)) {
        loop_finish("没有可做的且刷新不可用");
        return true;
    }
    if (g_loop.refreshes >= g_loop.max_refresh) {
        loop_finish("达到刷新上限");
        return true;
    }
    log("AR: %s 刷新 #%d/%d coin=%d price=%d free=%d", loop_name(g_loop.kind),
        g_loop.refreshes + 1, g_loop.max_refresh, state.coin, state.refresh_price,
        state.free_refresh);
    g_loop.seq_before = state.refresh_seq;
    g_loop.hash_before = slots_hash(state);
    if (!send_refresh()) {
        loop_finish("ReqShopRefresh 失败");
        return true;
    }
    ++g_loop.refreshes;
    g_loop.wait_kind = 2;
    g_loop.deadline = GetTickCount64() + 2500;
    publish_loop("等刷新回包", "");
    return true;
}

// 这两个在下面定义，A 组决策（AB / AD 合并模式）要转发调用
void b_report(const State& state);
bool b_rules(const State& state);
void d_report(const State& state);
bool d_rules(const State& state);

// A 组决策。with_b / with_d = true 时，A 落空继续试 B 组 / D 组（AB、AD 合并循环）。
bool a_decide(const State& state, bool with_b, bool with_d) {
    const char* tag = loop_name(g_loop.kind);

    if (!g_live.load()) {
        if (state.choice) {
            dump_choice(state, "DRY");
            loop_finish("干跑：三选一就是这样选");
            return true;
        }
        for (const auto& item : {std::make_pair("chess_char_6_08_a", "逻各斯"),
                                 std::make_pair("chess_char_5_05_a", "黍")}) {
            log("AR: [DRY] %s 检查 %s (%s) -> %s", tag, item.second, item.first,
                state.visi >= 999
                    ? "远见已满 999，不买也不卖"
                    : (slot_of(state, item.first) >= 0 ? "在商店里，会买" : "不在商店里"));
        }
        log("AR: [DRY] %s 奇迹=%d (<328=%s)  身份牌在手=%s  商店=%s", tag, state.mira,
            state.mira >= 0 && state.mira < 328 ? "yes" : "no",
            owns_item(state, {"chess_item_1_04_e_a", "chess_item_1_04_e_b"}) ? "yes" : "no",
            slot_of(state, "chess_item_1_04_e_a") >= 0 ? "有" : "无");
        if (g_loop.kind == kLoopABVisi) {
            log("AR: [DRY] %s 远见=%d%s", tag, state.visi,
                state.visi >= 150 ? "（>=150，跑 B 组）" : "（<150，跳过 B 组）");
        }
        if (with_b) {
            b_report(state);
        } else if (with_d) {
            d_report(state);
        } else {
            log("AR: [DRY] %s 两个都不在 -> %s (coin=%d price=%d free=%d)", tag,
                can_refresh(state) ? "会刷新" : "刷新不可用", state.coin, state.refresh_price,
                state.free_refresh);
        }
        loop_finish("干跑演完一遍");
        return true;
    }

    if (state.choice) {
        log("AR: %s 检测到三选一（goodsType=%d，%zu 格），先处理", tag, state.goods_type,
            state.slots.size());
        dump_choice(state, tag);
        if (!do_choice(state, true, tag, nullptr)) {
            loop_finish("三选一发送失败");
            return true;
        }
        publish_loop("等三选一回包", "");
        return true;
    }

    // 远见满 999：逻各斯 / 黍 的买卖全停（场上部署照旧）
    const bool visi_capped = state.visi >= 999;
    if (visi_capped) {
        static int s_logged_seq = -1;
        const bool has_a =
            slot_of(state, "chess_char_6_08_a") >= 0 || slot_of(state, "chess_char_5_05_a") >= 0;
        if (has_a && s_logged_seq != state.refresh_seq) {
            s_logged_seq = state.refresh_seq;
            log("AR: %s 远见=%d 已满 999 -> A 组不买也不卖 逻各斯 / 黍", tag, state.visi);
        }
    }

    // 精锐 + 普通各一个就先处理精锐：逻各斯 >切换点 才做，黍全时段做
    // （策略 = 2 才走这一步；1 = 买完就卖普通，3 = 有精锐就卖买到的普通）
    if (!visi_capped) {
        if (policy_sells_elite(state, "chess_char_6_08_a") &&
            sell_elite_when_pair(state, "chess_char_6_08_a", true)) {
            return true;
        }
        if (policy_sells_elite(state, "chess_char_5_05_a") &&
            sell_elite_when_pair(state, "chess_char_5_05_a", false)) {
            return true;
        }
        // 诗怀雅：策略 2 时凑成对后卖精锐
        if (policy_sells_elite(state, "chess_char_3_27_a") &&
            sell_elite_when_pair(state, "chess_char_3_27_a", false)) {
            return true;
        }
    }

    if (g_loop.kind == kLoopABVisi && !with_b && g_loop.refreshes % 10 == 0) {
        log("AR: %s 远见=%d < 150，跳过 B 组只跑 A", loop_name(g_loop.kind), state.visi);
    }
    if (!visi_capped && a_try_targets(state)) return true;
    if (swire_coin_step(state)) return true;
    if (mira_idol_step(state)) return true;
    if (deploy_elites_step(state)) return true;
    if (with_b && b_rules(state)) return true;
    if (with_d && d_rules(state)) return true;
    return loop_refresh_step(state);
}

// 干跑用的 B 组体检表：不动作，只把每条规则的可做性打出来。
int mosha_owned_count(const State& state);
int equip_owned_id(const State& state, const char* id);
void b_report(const State& state) {
    log("AR: [DRY] B循环 coin=%d (>8 %s)  迅捷=%d 灵巧=%d", state.coin,
        state.coin > 8 ? "yes" : "no", state.swift, state.skillful);
    log("AR: [DRY] 1. 锏        商店=%s 已有精锐锏=%d", slot_of(state, "chess_char_6_14_a") >= 0 ? "有" : "无",
        count_id(state, "chess_char_6_14_b"));
    const int viv_total =
        count_id(state, "chess_char_5_11_a") + count_id(state, "chess_char_5_11_b");
    log("AR: [DRY] 2. 薇薇安娜  商店=%s 普通=%d 精锐=%d  精锐上限=%d（合计到 %d 份为止）开关=%s",
        slot_of(state, "chess_char_5_11_a") >= 0 ? "有" : "无",
        count_id(state, "chess_char_5_11_a"), count_id(state, "chess_char_5_11_b"),
        g_viv_limit.load(), g_viv_limit.load() * 3, g_switch_viv.load() ? "ON" : "OFF");
    (void)viv_total;
    log("AR: [DRY] 2b. 艾雅法拉  商店=%s 普通=%d 精锐=%d  精锐上限=%d（合计到 %d 份为止）开关=%s",
        slot_of(state, "chess_char_4_02_a") >= 0 ? "有" : "无",
        count_id(state, "chess_char_4_02_a"), count_id(state, "chess_char_4_02_b"),
        g_eyja_limit.load(), g_eyja_limit.load() * 3, g_switch_eyja.load() ? "ON" : "OFF");
    log("AR: [DRY] 2c. 荒芜拉普兰德  商店=%s 普通=%d 精锐=%d  精锐上限=%d（合计到 %d 份为止）开关=%s",
        slot_of(state, "chess_char_6_06_a") >= 0 ? "有" : "无",
        count_id(state, "chess_char_6_06_a"), count_id(state, "chess_char_6_06_b"),
        g_lapp_limit.load(), g_lapp_limit.load() * 3, g_switch_lapp.load() ? "ON" : "OFF");
    log("AR: [DRY] 3. 魔王      商店=%s 已有精锐=%d（有精锐就不买）",
        slot_of(state, "chess_char_6_12_a") >= 0 ? "有" : "无", count_id(state, "chess_char_6_12_b"));
    log("AR: [DRY] 4. 忍冬      迅捷 %d < 230 = %s  商店=%s  开关=%s", state.swift,
        state.swift >= 0 && state.swift < 230 ? "yes" : "no",
        slot_of(state, "chess_char_3_13_a") >= 0 ? "有" : "无",
        g_switch_rendong.load() ? "ON" : "OFF");
    log("AR: [DRY] 5. 仇白      灵巧 %d < 490 = %s  商店=%s  开关=%s", state.skillful,
        state.skillful >= 0 && state.skillful < 490 ? "yes" : "no",
        slot_of(state, "chess_char_4_23_a") >= 0 ? "有" : "无",
        g_switch_qiubai.load() ? "ON" : "OFF");

    const std::vector<std::string> kIso = {"chess_item_6_03_e_a", "chess_item_6_09_e_b"};
    const std::vector<std::string> kIce = {"chess_item_4_10_e_a", "chess_item_4_10_e_b",
                                           "chess_item_5_02_e_b"};
    auto unit_has = [&](const ItemInfo& unit, const std::vector<std::string>& ids) {
        for (int slot : unit.slots) {
            for (const ItemInfo& item : state.equips) {
                if (item.inst != slot) continue;
                for (const std::string& id : ids) {
                    if (item.id == id) return true;
                }
            }
        }
        return false;
    };
    int miss_iso = 0;
    int miss_ice = 0;
    for (const ItemInfo* unit : find_id(state, "chess_char_5_11_b")) {
        if (!unit_has(*unit, kIso)) ++miss_iso;
        if (!unit_has(*unit, kIce)) ++miss_ice;
    }
    log("AR: [DRY] 6. 精锐薇薇安娜 %zu 个：缺变形同构体=%d 缺不融冰=%d  手里不融冰=%s  商店不融冰=%s 耶拉=%s",
        find_id(state, "chess_char_5_11_b").size(), miss_iso, miss_ice,
        owns_item(state, kIce) ? "yes" : "no",
        slot_of(state, "chess_item_4_10_e_a") >= 0 ? "有" : "无",
        slot_of(state, "chess_char_3_08_a") >= 0 ? "有" : "无");
    log("AR: [DRY] 7. 魔王装备（迅捷作战粮 / 可靠怀表 任意组合，金优先）  魔王=%s  "
        "怀表 普通=%d 精锐=%d  作战粮 普通=%d 精锐=%d  合计=%d",
        count_id(state, "chess_char_6_12_b") ? "精锐" :
            (count_id(state, "chess_char_6_12_a") ? "普通" : "没有"),
        equip_owned_id(state, "chess_item_4_11_e_a"), equip_owned_id(state, "chess_item_4_11_e_b"),
        equip_owned_id(state, "chess_item_3_04_e_a"), equip_owned_id(state, "chess_item_3_04_e_b"),
        mosha_owned_count(state));
    {
        std::vector<const ItemInfo*> jians = find_id(state, "chess_char_6_14_b");
        static const std::vector<std::string> kIso = {"chess_item_6_03_e_a", "chess_item_6_09_e_b"};
        static const std::vector<std::string> kRune = {"chess_item_3_07_e_a",
                                                       "chess_item_3_07_e_b"};
        if (jians.empty()) {
            log("AR: [DRY] 9. 锏装备  没有精锐锏");
        } else {
            log("AR: [DRY] 9. 锏装备  inst=%d 变形同构体=%s 奥术法阵=%s（手里有法阵=%s 商店=%s）",
                jians.front()->inst,
                unit_wears(state, *jians.front(), kIso) ? "已装" : "缺",
                unit_wears(state, *jians.front(), kRune) ? "已装" : "缺",
                owns_item(state, kRune) ? "yes" : "no",
                (slot_of(state, "chess_item_3_07_e_a") >= 0 ||
                 slot_of(state, "chess_item_3_07_e_b") >= 0)
                    ? "有" : "无");
        }
    }
    log("AR: [DRY] C 刷新可用=%s (price=%d free=%d)", can_refresh(state) ? "yes" : "no",
        state.refresh_price, state.free_refresh);
    log("AR: [DRY] 10. 锏普通=%d 精锐=%d | 薇薇安娜普通=%d 精锐=%d | 魔王普通=%d 精锐=%d  拟态=%s 通讯机=%s",
        count_id(state, "chess_char_6_14_a"), count_id(state, "chess_char_6_14_b"),
        count_id(state, "chess_char_5_11_a"), count_id(state, "chess_char_5_11_b"),
        count_id(state, "chess_char_6_12_a"), count_id(state, "chess_char_6_12_b"),
        slot_of(state, "chess_item_5_03_e_a") >= 0 ? "有" : "无",
        slot_of(state, "chess_item_2_06_e_a") >= 0 ? "有" : "无");
}

// B 组决策：1. 锏 -> 2. 薇薇安娜 -> 3. 魔王 -> 4. 忍冬 -> 5. 仇白
//           -> 6. 精锐薇薇安娜装备 -> 7. 魔王装备 -> 刷新
// 9. 给精锐锏装备 变形同构体 + 奥术法阵
//   奥术法阵手里没有（装备栏和锏身上都算）且商店有 -> 先买下来
bool jian_equip_step(const State& state) {
    std::vector<const ItemInfo*> jians = find_id(state, "chess_char_6_14_b");
    if (jians.empty()) return false;
    const ItemInfo* jian = jians.front();

    static const std::vector<std::string> kIso = {"chess_item_6_03_e_a", "chess_item_6_09_e_b"};
    static const std::vector<std::string> kRune = {"chess_item_3_07_e_a", "chess_item_3_07_e_b"};

    if (!unit_wears(state, *jian, kIso)) {
        const int equip = free_item_of(state, kIso);
        if (equip >= 0) {
            log("AR: %s 9. 装 变形同构体 inst=%d -> 锏 inst=%d", loop_name(g_loop.kind), equip,
                jian->inst);
            send_equip(equip, jian->inst, -1);
            ++g_loop.equips;
            publish_loop("装锏", "");
            return true;
        }
    }

    if (!unit_wears(state, *jian, kRune)) {
        const int equip = free_item_of(state, kRune);
        if (equip >= 0) {
            log("AR: %s 9. 装 奥术法阵 inst=%d -> 锏 inst=%d", loop_name(g_loop.kind), equip,
                jian->inst);
            send_equip(equip, jian->inst, -1);
            ++g_loop.equips;
            publish_loop("装锏", "");
            return true;
        }
        if (!owns_item(state, kRune) && state.coin > 8) {
            if (perform_buy(state, "chess_item_3_07_e_a", false, "给锏补奥术法阵")) return true;
            if (perform_buy(state, "chess_item_3_07_e_b", false, "给锏补奥术法阵（金）")) return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 11. 变形同构体管理
//
// 装备席只有 5 格，而缪尔赛思一次给 3 颗 —— 很容易堵死。
//   总数（含身上穿的）> 7  -> 直接销毁空闲的多余，直到回到 7
//   空闲 > 1               -> 把多余的临时挂到 普通锏 / 普通薇薇安娜 / 普通逻各斯 身上
//   空闲至少保留 1 颗

const std::vector<std::string>& iso_ids() {
    static const std::vector<std::string> kIso = {"chess_item_6_03_e_a",
                                                  "chess_item_6_09_e_b"};
    return kIso;
}

int iso_total(const State& state) {
    int total = 0;
    for (const ItemInfo& item : state.equips) {
        for (const std::string& id : iso_ids()) {
            if (item.id == id) {
                ++total;
                break;
            }
        }
    }
    return total;
}

bool iso_manage_step(const State& state) {
    std::vector<const ItemInfo*> all;
    std::vector<const ItemInfo*> free_ones;
    for (const ItemInfo& item : state.equips) {
        bool wanted = false;
        for (const std::string& id : iso_ids()) {
            if (item.id == id) wanted = true;
        }
        if (!wanted) continue;
        all.push_back(&item);
        if (!is_worn(state, item.inst) && in_equip_hand(state, item.inst)) {
            free_ones.push_back(&item);
        }
    }
    const int total = static_cast<int>(all.size());
    if (total == 0) return false;

    // 超过 7 个：销毁空闲的，直到回到 7。
    // 装备栏 5 格被空闲同构体占满时也销毁一颗：占满之后买任何装备都会被服务器拒，
    // 3 秒后变成「买入回包超时」把循环停掉 —— 留着也穿不上，不如腾格子。
    const bool hand_full = equip_hand_full(state);
    if (!free_ones.empty() && (total > 7 || (hand_full && free_ones.size() > 1))) {
        const ItemInfo* victim = free_ones.back();
        int p0 = 0;
        int p1 = 0;
        if (!pos_of_inst(state, victim->inst, &p0, &p1)) return false;
        char key[64];
        snprintf(key, sizeof(key), "destroy %d", victim->inst);
        if (!equip_repeat_guard(key)) return false;
        log("AR: %s 11. 变形同构体销毁空闲的 inst=%d at (%d,%d)（总 %d 空闲 %zu 装备栏 %d/%d%s）",
            loop_name(g_loop.kind), victim->inst, p0, p1, total, free_ones.size(),
            equip_hand_used(state), equip_hand_capacity(state),
            total > 7 ? " 总数>7" : " 装备栏已满");
        send_sell_xy(p0, p1);
        ++g_loop.sells;
        publish_loop("销毁多余同构体", "");
        return true;
    }

    // 空闲超过 1 颗：把多余的临时挂到干员身上。
    // 先挂不会马上被卖掉的：黍 → 精锐/普通逻各斯 → 锏 / 薇薇安娜。
    // 挂到马上要被卖的单位上会被退回来（装备又回到手里，装备栏又满）。
    if (free_ones.size() > 1) {
        static const char* kBases[] = {"chess_char_5_05_b",   // 精锐黍
                                       "chess_char_5_05_a",   // 黍
                                       "chess_char_6_08_b",   // 精锐逻各斯
                                       "chess_char_6_08_a",   // 普通逻各斯
                                       "chess_char_6_14_a",   // 普通锏
                                       "chess_char_5_11_a"};  // 普通薇薇安娜
        const ItemInfo* spare = free_ones.back();
        for (const char* base : kBases) {
            for (const ItemInfo* unit : find_id(state, base)) {
                if (equip_slot_full(*unit)) continue;
                if (unit_wears(state, *unit, iso_ids())) continue;
                char key[64];
                snprintf(key, sizeof(key), "mimic %d", spare->inst);
                if (!equip_repeat_guard(key)) continue;
                log("AR: %s 11. 变形同构体空闲 %zu 颗（总 %d），把 inst=%d 临时挂到 %s inst=%d",
                    loop_name(g_loop.kind), free_ones.size(), total, spare->inst,
                    display_name(unit->id).c_str(), unit->inst);
                send_equip(spare->inst, unit->inst, -1);
                ++g_loop.equips;
                publish_loop("暂存同构体", "");
                return true;
            }
        }
    }
    return false;
}

// 10. 拟态物质 / 简易通讯机 —— 等效于「再买一个同名普通」
//     锏 / 薇薇安娜：已有 2 个普通且还没精锐 -> 拟态物质（chess_item_5_03_e_a）
//     魔王        ：已有普通且还没精锐     -> 简易通讯机（chess_item_2_06_e_a）
bool mimic_merge_step(const State& state) {
    static const std::vector<std::string> kMimic = {"chess_item_5_03_e_a",
                                                    "chess_item_5_05_e_b"};
    static const std::vector<std::string> kPhone = {"chess_item_2_06_e_a",
                                                    "chess_item_2_06_e_b"};
    struct Plan {
        const char* base;
        const char* elite;
        const std::vector<std::string>* items;
        int need_normal;
        const char* name;
    };
    static const Plan kPlans[] = {
        {"chess_char_6_14_a", "chess_char_6_14_b", &kMimic, 2, "锏"},
        {"chess_char_5_11_a", "chess_char_5_11_b", &kMimic, 2, "薇薇安娜"},
        {"chess_char_4_02_a", "chess_char_4_02_b", &kMimic, 2, "艾雅法拉"},
        {"chess_char_6_06_a", "chess_char_6_06_b", &kMimic, 2, "荒芜拉普兰德"},
        {"chess_char_6_12_a", "chess_char_6_12_b", &kPhone, 1, "魔王"},
    };

    for (const Plan& plan : kPlans) {
        // 上限卡（薇薇安娜 / 艾雅法拉 / 荒芜拉普兰德）的「上限」是精锐个数，其余牌 1 个精锐就够；
        // 开关 OFF 或上限 0 -> 这条也不喂（拟态物质就是喂给它的）
        const EliteLimitCard* limit_card = elite_limit_card(plan.base);
        if (limit_card && !limit_card->sw->load()) continue;
        const int elite_goal = limit_card ? limit_card->limit->load() : 1;
        if (count_id(state, plan.elite) >= elite_goal) continue;
        if (count_id(state, plan.base) < plan.need_normal) continue;
        std::vector<const ItemInfo*> units = find_id(state, plan.base);
        if (units.empty()) continue;
        const ItemInfo* target = units.front();
        if (unit_wears(state, *target, *plan.items)) continue;    // 已经装着了

        // 库存有就装
        const int equip = free_item_of(state, *plan.items);
        if (equip >= 0) {
            char key[64];
            snprintf(key, sizeof(key), "mimic %d", equip);
            if (!equip_repeat_guard(key)) continue;
            log("AR: %s 10. %s 装 %s inst=%d -> %s inst=%d（等效第三个同名）",
                loop_name(g_loop.kind), plan.name,
                display_name((*plan.items)[0]).c_str(), equip, plan.name, target->inst);
            send_equip(equip, target->inst, -1);
            ++g_loop.equips;
            publish_loop("拟态合成", "");
            return true;
        }

        // 商店有就买（花钱，受 coin>8 门槛限制）
        if (state.coin > 8) {
            for (const std::string& id : *plan.items) {
                if (perform_buy(state, id.c_str(), false, "等效再买一个同名普通")) return true;
            }
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 魔王装备：迅捷作战粮 / 可靠怀表 任意组合（2 格）
//   - 有哪个装哪个，金（精锐 _e_b）优先；两件普通同名会自动合成一件精锐
//   - 魔王两格都满了就不再额外买；手里合计（含已穿）不足 2 件才补
//   - 商店只出现普通的（_e_a），进阶（_e_b）不会在店里出现
const char* const kMoshaEquipOrder[] = {
    "chess_item_4_11_e_b",   // 可靠怀表·精锐
    "chess_item_3_04_e_b",   // 迅捷作战粮·精锐
    "chess_item_4_11_e_a",   // 可靠怀表
    "chess_item_3_04_e_a",   // 迅捷作战粮
};

bool is_mosha_equip_id(const std::string& id) {
    for (const char* want : kMoshaEquipOrder) {
        if (id == want) return true;
    }
    return false;
}

const ItemInfo* mosha_pick(const State& state) {
    std::vector<const ItemInfo*> moshas = find_id(state, "chess_char_6_12_b");
    if (moshas.empty()) moshas = find_id(state, "chess_char_6_12_a");
    return moshas.empty() ? nullptr : moshas.front();
}

// 魔王身上已经穿了几个这类装备（迅捷粮 / 怀表）
int mosha_worn_count(const State& state, const ItemInfo& mosha) {
    int worn = 0;
    for (int slot : mosha.slots) {
        for (const ItemInfo& item : state.equips) {
            if (item.inst == slot && is_mosha_equip_id(item.id)) ++worn;
        }
    }
    return worn;
}

// 手里空闲、能装的（金优先）；返回 inst，-1 = 没有
int mosha_free_equip(const State& state, std::string* name_out) {
    for (const char* want : kMoshaEquipOrder) {
        for (const ItemInfo& item : state.equips) {
            if (item.id != want) continue;
            if (is_worn(state, item.inst)) continue;
            if (!in_equip_hand(state, item.inst)) continue;
            if (name_out) *name_out = display_name(want);
            return item.inst;
        }
    }
    return -1;
}

// 手里 + 已穿的这类装备合计
int mosha_owned_count(const State& state) {
    int total = 0;
    for (const ItemInfo& item : state.equips) {
        if (is_mosha_equip_id(item.id)) ++total;
    }
    return total;
}

int equip_owned_id(const State& state, const char* id) {
    int total = 0;
    for (const ItemInfo& item : state.equips) {
        if (item.id == id) ++total;
    }
    return total;
}

// B 组七条规则本体。返回 true 表示已经做了一个动作。
bool b_rules(const State& state) {
    // 统一的买入动作：买 -> 挂等回包 -> 可选买完就卖
    auto buy = [&](const char* id, bool sell_after, const char* why) -> bool {
        if (g_watch.active) return false;
        if (state.coin <= 8) return false;   // coin>8 门槛只管「买」，装备/清理不受限
        const int slot = slot_of(state, id);
        if (slot < 0) return false;
        if (buy_blocked_by_equip_hand(state, id, "B循环")) return false;
        if (bench_relief_step(state)) return true;   // 备战席满：先腾位，下一轮再买
        log("AR: B循环 买 %s slot=%d price=%d coin=%d  (%s)", display_name(id).c_str(), slot,
            slot_price_of(state, slot), state.coin, why);
        if (sell_after && !g_allow_sell.load()) {
            log("AR: B循环 拦下：这颗买完要卖掉，但「允许卖棋」没开");
            loop_finish("允许卖棋没开");
            return true;
        }
        watch_start(state, id);
        if (!send_buy(slot)) {
            loop_finish("ReqBuyChess 失败");
            return true;
        }
        ++g_loop.buys;
        g_loop.pending_base = id;
        g_loop.pending_sell_newest = sell_after;
        g_loop.wait_kind = 1;
        g_loop.deadline = GetTickCount64() + 3000;
        publish_loop("等买入回包", "");
        return true;
    };
    auto equip_to = [&](int equip_inst, int target_inst, const char* item_name) -> bool {
        log("AR: B循环 装 %s inst=%d -> 棋子 inst=%d", item_name, equip_inst, target_inst);
        send_equip(equip_inst, target_inst, -1);
        ++g_loop.equips;
        publish_loop("装备中", "");
        return true;
    };
    auto unit_has = [&](const ItemInfo& unit, const std::vector<std::string>& ids) {
        for (int slot : unit.slots) {
            for (const ItemInfo& item : state.equips) {
                if (item.inst != slot) continue;
                for (const std::string& id : ids) {
                    if (item.id == id) return true;
                }
            }
        }
        return false;
    };
    auto free_instance = [&](const std::vector<std::string>& ids) -> int {
        for (const ItemInfo& item : state.equips) {
            bool wanted = false;
            for (const std::string& id : ids) {
                if (item.id == id) wanted = true;
            }
            if (!wanted) continue;
            if (is_worn(state, item.inst)) continue;
            if (!in_equip_hand(state, item.inst)) continue;
            return item.inst;
        }
        return -1;
    };

    const std::vector<std::string> kIso = {"chess_item_6_03_e_a", "chess_item_6_09_e_b"};
    const std::vector<std::string> kIce = {"chess_item_4_10_e_a", "chess_item_4_10_e_b",
                                           "chess_item_5_02_e_b"};
    // 装备/清理/卖精锐这些不花钱的动作不受 coin>8 门槛限制：
    // 买完东西 coin 会掉到 8 以下，已经到手的装备还得装上。
    // 花钱的购买走 buy lambda / perform_buy 调用点，各自有 coin>8 门槛。
    {
        // 装备栏管理：必要装备掉出网格 / 装备栏满 -> 先清非必要装备
        if (equip_hand_cleanup_step(state)) return true;

        // 11. 先清变形同构体，别把装备席堵死
        if (iso_manage_step(state)) return true;

        // 1. 锏：策略 2 且在切换前 -> 凑成对后卖精锐
        if (policy_sells_elite(state, "chess_char_6_14_a") &&
            sell_elite_when_pair(state, "chess_char_6_14_a", true)) {
            return true;
        }
        // 忍冬 / 仇白：策略 2 时同样「凑成对后卖精锐」
        if (policy_sells_elite(state, "chess_char_3_13_a") &&
            sell_elite_when_pair(state, "chess_char_3_13_a", false)) {
            return true;
        }
        if (policy_sells_elite(state, "chess_char_4_23_a") &&
            sell_elite_when_pair(state, "chess_char_4_23_a", false)) {
            return true;
        }

        // 10. 拟态物质 / 简易通讯机：等效于再买一个同名普通
        if (mimic_merge_step(state)) return true;

        const bool jian_sell_after = policy_sells_bought(state, "chess_char_6_14_a");
        const int jian_policy = effective_sell_policy(state, "chess_char_6_14_a");
        if (buy("chess_char_6_14_a", jian_sell_after,
                jian_sell_after ? "按策略：买完卖掉这颗普通"
                                : (jian_policy == 2 ? "留着凑「精锐+普通」对，精锐由成对规则卖"
                                                    : "还没有精锐锏，攒着"))) {
            return true;
        }

        // 2 / 2b / 2c. 薇薇安娜 / 艾雅法拉 / 荒芜拉普兰德：
        //    界面上限 = 想要的「精锐」个数（0~3），0 = 跳过这个干员（永远不买）。
        //    普通版按合成需要自动攒：3 份同名三合一才出精锐，
        //    所以普通+精锐合计的上限是 上限 × 3。
        //    （以前把上限直接当持有总数：设 1 时只买 1 个普通，三合一和拟态物质两条路都够不着，
        //      精锐永远出不来）
        for (const EliteLimitCard& card : kEliteLimitCards) {
            if (!card.sw->load()) continue;
            const int limit = card.limit->load();
            const int elite = count_id(state, elite_of(card.base));
            const int total = count_id(state, card.base) + elite;
            if (elite < limit && total < limit * 3 &&
                buy(card.base, false, "没到精锐上限，普通攒到 3 份合精锐")) {
                return true;
            }
        }

        // 3. 魔王：已有精锐魔王就**不买**多余的（不是买完再卖）
        if (count_id(state, "chess_char_6_12_b") == 0 &&
            buy("chess_char_6_12_a", false, "还没有精锐魔王才买")) {
            return true;
        }

        // 4. 忍冬：迅捷 < 230（受开关控制），买卖策略见 g_policy_rendong（默认 1 = 买完就卖）
        if (g_switch_rendong.load() && state.swift >= 0 && state.swift < 230 &&
            buy("chess_char_3_13_a", policy_sells_bought(state, "chess_char_3_13_a"),
                "迅捷<230，按买卖策略")) {
            return true;
        }

        // 5. 仇白：灵巧 < 490（受开关控制），买卖策略见 g_policy_qiubai（默认 1 = 买完就卖）
        if (g_switch_qiubai.load() && state.skillful >= 0 && state.skillful < 490 &&
            buy("chess_char_4_23_a", policy_sells_bought(state, "chess_char_4_23_a"),
                "灵巧<490，按买卖策略")) {
            return true;
        }

        // 6. -pre 手里一个不融冰都没有：商店有不融冰或耶拉就先拿，不等精锐薇薇安娜
        if (!owns_item(state, kIce)) {
            if (buy("chess_item_4_10_e_a", false, "手里没有不融冰，先拿一件")) return true;
            if (buy("chess_char_3_08_a", true, "耶拉产不融冰，先拿一件")) return true;
        }

        // 6. 精锐薇薇安娜：补齐 变形同构体 + 谢拉格不融冰
        {
            std::vector<const ItemInfo*> vivs = find_id(state, "chess_char_5_11_b");
            bool need_iso = false;
            bool need_ice = false;
            for (const ItemInfo* unit : vivs) {
                if (!unit_has(*unit, kIso)) need_iso = true;
                if (!unit_has(*unit, kIce)) need_ice = true;
            }
            if (need_iso || need_ice) {
                log("AR: B循环 6. 精锐薇薇安娜 %zu 个：缺变形同构体=%s 缺不融冰=%s", vivs.size(),
                    need_iso ? "yes" : "no", need_ice ? "yes" : "no");
                if (need_iso) {
                    const int equip = free_instance(kIso);
                    if (equip >= 0) {
                        for (const ItemInfo* unit : vivs) {
                            if (unit_has(*unit, kIso)) continue;
                            if (equip_slot_full(*unit)) continue;
                            char key[64];
                            snprintf(key, sizeof(key), "equip %d", equip);
                            if (equip_repeat_guard(key)) {
                                return equip_to(equip, unit->inst, "变形同构体");
                            }
                        }
                    }
                    if (buy("chess_item_6_03_e_a", false, "补变形同构体")) return true;
                    if (buy("chess_char_6_19_a", true, "缪尔赛思产变形同构体")) return true;
                }
                if (need_ice) {
                    const int equip = free_instance(kIce);
                    if (equip >= 0) {
                        for (const ItemInfo* unit : vivs) {
                            if (unit_has(*unit, kIce)) continue;
                            if (equip_slot_full(*unit)) continue;
                            char key[64];
                            snprintf(key, sizeof(key), "equip %d", equip);
                            if (equip_repeat_guard(key)) {
                                return equip_to(equip, unit->inst, "谢拉格不融冰");
                            }
                        }
                    }
                    if (buy("chess_item_4_10_e_a", false, "补谢拉格不融冰")) return true;
                    if (buy("chess_char_3_08_a", true, "耶拉产谢拉格不融冰")) return true;
                }
            }
        }

        // 6b 多余的谢拉格不融冰：挂到 逻各斯 / 黍（无论是否精锐）
        //   精锐薇薇安娜还缺不融冰时不算多余，留给 6. 。
        {
            bool viv_need_ice = false;
            for (const ItemInfo* unit : find_id(state, "chess_char_5_11_b")) {
                if (!unit_has(*unit, kIce)) viv_need_ice = true;
            }
            if (!viv_need_ice) {
                for (const ItemInfo& item : state.equips) {
                    bool wanted = false;
                    for (const std::string& id : kIce) {
                        if (item.id == id) wanted = true;
                    }
                    if (!wanted) continue;
                    if (is_worn(state, item.inst)) continue;
                    if (!in_equip_hand(state, item.inst)) continue;
                    static const char* kTgts[] = {"chess_char_5_05_b", "chess_char_5_05_a",
                                                  "chess_char_6_08_b", "chess_char_6_08_a"};
                    for (const char* base : kTgts) {
                        for (const ItemInfo* unit : find_id(state, base)) {
                            if (unit_has(*unit, kIce)) continue;
                            if (equip_slot_full(*unit)) continue;
                            char key[64];
                            snprintf(key, sizeof(key), "stash %d", item.inst);
                            if (!equip_repeat_guard(key)) continue;
                            log("AR: %s 6b 多余不融冰 inst=%d 挂到 %s inst=%d",
                                loop_name(g_loop.kind), item.inst,
                                display_name(unit->id).c_str(), unit->inst);
                            send_equip(item.inst, unit->inst, -1);
                            ++g_loop.equips;
                            publish_loop("暂存不融冰", "");
                            return true;
                        }
                    }
                }

                // 全都没地方挂、装备栏又满了：留 1 件备用就够，多余的销毁腾格子
                if (equip_hand_full(state)) {
                    std::vector<const ItemInfo*> free_ice;
                    for (const ItemInfo& item : state.equips) {
                        bool wanted = false;
                        for (const std::string& id : kIce) {
                            if (item.id == id) wanted = true;
                        }
                        if (!wanted) continue;
                        if (is_worn(state, item.inst)) continue;
                        if (!in_equip_hand(state, item.inst)) continue;
                        free_ice.push_back(&item);
                    }
                    if (free_ice.size() > 1) {
                        const ItemInfo* victim = free_ice.back();
                        int p0 = 0;
                        int p1 = 0;
                        char key[64];
                        snprintf(key, sizeof(key), "destroy %d", victim->inst);
                        if (pos_of_inst(state, victim->inst, &p0, &p1) &&
                            equip_repeat_guard(key)) {
                            log("AR: %s 6b 装备栏满 %d/%d，销毁多余不融冰 inst=%d at (%d,%d)",
                                loop_name(g_loop.kind), equip_hand_used(state),
                                equip_hand_capacity(state), victim->inst, p0, p1);
                            send_sell_xy(p0, p1);
                            ++g_loop.sells;
                            publish_loop("销毁多余不融冰", "");
                            return true;
                        }
                    }
                }
            }
        }

        // 7. 魔王装备：迅捷作战粮 / 可靠怀表 任意组合（2 格），金优先，满了就不再买
        {
            const ItemInfo* mosha = mosha_pick(state);
            const int worn = mosha ? mosha_worn_count(state, *mosha) : 0;
            if (mosha && worn < 2) {
                if (equip_slot_full(*mosha)) {
                    if (g_loop.refreshes % 5 == 0) {
                        log("AR: B循环 7. 魔王 inst=%d 装备槽已满 (%zu 件)，作战粮/怀表 %d/2 装不上",
                            mosha->inst, mosha->slots.size(), worn);
                    }
                } else {
                    std::string name;
                    const int equip = mosha_free_equip(state, &name);
                    log("AR: B循环 7. 魔王 inst=%d 缺作战粮/怀表 %d/2（可装=%s）", mosha->inst, worn,
                        equip >= 0 ? name.c_str() : "无");
                    if (equip >= 0) {
                        char key[64];
                        snprintf(key, sizeof(key), "equip %d", equip);
                        if (equip_repeat_guard(key)) {
                            return equip_to(equip, mosha->inst, name.c_str());
                        }
                    }
                }
            }
            // 两格都满了就不再额外买；手里合计不足 2 件才补（商店只卖普通的，2 件同名合精锐）
            if (!(mosha && equip_slot_full(*mosha)) && (!mosha || worn < 2) &&
                mosha_owned_count(state) < 2) {
                const bool swift_ok = state.swift < 0 || state.swift >= 230;
                // 手里已有 1 件普通的 -> 优先凑第 2 件合精锐
                if (swift_ok && equip_owned_id(state, "chess_item_3_04_e_a") > 0 &&
                    buy("chess_item_3_04_e_a", false, "迅捷作战粮凑第 2 件合精锐")) {
                    return true;
                }
                if (equip_owned_id(state, "chess_item_4_11_e_a") > 0 &&
                    buy("chess_item_4_11_e_a", false, "可靠怀表凑第 2 件合精锐")) {
                    return true;
                }
                // 什么都没有：迅捷粮（迅捷 >= 230 时）→ 怀表，有哪个买哪个
                if (swift_ok && buy("chess_item_3_04_e_a", false, "魔王装备：迅捷作战粮")) {
                    return true;
                }
                if (buy("chess_item_4_11_e_a", false, "魔王装备：可靠怀表")) return true;
            }
        }
    }
    if (state.coin <= 8 && g_loop.refreshes % 5 == 0) {
        log("AR: %s coin=%d 不足 9，B 组不买（装备/清理照常）", loop_name(g_loop.kind), state.coin);
    }

    // 8. 谢拉格 >= 100 且未激活：把 锏 / 魔王 / 哈洛德 放上场刷不融冰
    if (state.kjerag >= 100 && !state.kjerag_active) {
        if (g_loop.refreshes % 5 == 0) {
            log("AR: %s 谢拉格层数 %d 未激活，尝试把 锏/魔王/哈洛德 放上场", loop_name(g_loop.kind),
                state.kjerag);
        }
        if (kjerag_step(state)) return true;
    }
    // 9. 给精锐锏装备 变形同构体 + 奥术法阵
    if (jian_equip_step(state)) return true;
    return deploy_elites_step(state);
}

// B 组循环入口 = 三选一 -> 八条规则 -> 刷新
bool b_decide(const State& state) {
    const char* tag = loop_name(g_loop.kind);
    if (!g_live.load()) {
        if (state.choice) {
            dump_choice(state, "DRY");
            loop_finish("干跑：三选一就是这样选");
            return true;
        }
        b_report(state);
        loop_finish("干跑演完一遍");
        return true;
    }
    if (state.choice) {
        log("AR: %s 检测到三选一（goodsType=%d，%zu 格），先处理", tag, state.goods_type,
            state.slots.size());
        dump_choice(state, tag);
        if (!do_choice(state, true, tag, nullptr)) {
            loop_finish("三选一发送失败");
            return true;
        }
        publish_loop("等三选一回包", "");
        return true;
    }
    if (b_rules(state)) return true;
    return loop_refresh_step(state);
}

// ===========================================================================
// D 组（coin > 8）：赤刃明霄陈（全部 DIY 槽位）/ 锏 / 雪猎 / 角峰 / 仇白 / 魔王
//   ① 陈：薇薇安娜购入逻辑（g_diy_limit = 想要的精锐个数），精锐陈 装 变形同构体 + 不融冰
//   ② 锏 / 雪猎 / 角峰：按买卖策略（默认 4 = 三合一卖精锐）
//   ③ 仇白：默认策略 4，D 循环里吃切换点（切换后按 3），不吃「灵巧 < 490」门槛；
//           精锐仇白 装 变形同构体 + 不融冰
//   ④ 不融冰 / 变形同构体：整套走 B 组的路子（先拿冰 → 耶拉 / 缪尔赛思买完卖 →
//      6b 多余冰挂人 / 销毁 → 11 同构体管理 → 装备栏清理 + 满栏拦截）
//   ⑤ 魔王：同 B 组 3（已有精锐不买）+ 10（简易通讯机）+ 7（两颗进阶可靠怀表）
//          + 8（谢拉格 >= 100 放上场）
// ===========================================================================

bool diy_in_shop(const State& state) {
    for (const SlotInfo& slot : state.slots) {
        if (is_diy_id(slot.id)) return true;
    }
    return false;
}

bool d_rules(const State& state) {
    const char* tag = loop_name(g_loop.kind);
    // 统一的买入动作：买 -> 挂等回包 -> 可选买完就卖（同 b_rules）
    auto buy = [&](const char* id, bool sell_after, const char* why) -> bool {
        if (g_watch.active) return false;
        if (state.coin <= 8) return false;
        const int slot = slot_of(state, id);
        if (slot < 0) return false;
        if (buy_blocked_by_equip_hand(state, id, tag)) return false;
        if (bench_relief_step(state)) return true;   // 备战席满：先腾位，下一轮再买
        log("AR: %s 买 %s slot=%d price=%d coin=%d  (%s)", tag, display_name(id).c_str(), slot,
            slot_price_of(state, slot), state.coin, why);
        if (sell_after && !g_allow_sell.load()) {
            log("AR: %s 拦下：这颗买完要卖掉，但「允许卖棋」没开", tag);
            loop_finish("允许卖棋没开");
            return true;
        }
        watch_start(state, id);
        if (!send_buy(slot)) {
            loop_finish("ReqBuyChess 失败");
            return true;
        }
        ++g_loop.buys;
        g_loop.pending_base = id;
        g_loop.pending_sell_newest = sell_after;
        g_loop.wait_kind = 1;
        g_loop.deadline = GetTickCount64() + 3000;
        publish_loop("等买入回包", "");
        return true;
    };
    auto equip_to = [&](int equip_inst, int target_inst, const char* item_name) -> bool {
        log("AR: %s 装 %s inst=%d -> 棋子 inst=%d", tag, item_name, equip_inst, target_inst);
        send_equip(equip_inst, target_inst, -1);
        ++g_loop.equips;
        publish_loop("装备中", "");
        return true;
    };
    auto unit_has = [&](const ItemInfo& unit, const std::vector<std::string>& ids) {
        for (int slot : unit.slots) {
            for (const ItemInfo& item : state.equips) {
                if (item.inst != slot) continue;
                for (const std::string& id : ids) {
                    if (item.id == id) return true;
                }
            }
        }
        return false;
    };
    auto free_instance = [&](const std::vector<std::string>& ids) -> int {
        for (const ItemInfo& item : state.equips) {
            bool wanted = false;
            for (const std::string& id : ids) {
                if (item.id == id) wanted = true;
            }
            if (!wanted) continue;
            if (is_worn(state, item.inst)) continue;
            if (!in_equip_hand(state, item.inst)) continue;
            return item.inst;
        }
        return -1;
    };
    const std::vector<std::string> kIso = {"chess_item_6_03_e_a", "chess_item_6_09_e_b"};
    const std::vector<std::string> kIce = {"chess_item_4_10_e_a", "chess_item_4_10_e_b",
                                           "chess_item_5_02_e_b"};

    // 给一组精锐补齐 变形同构体 + 谢拉格不融冰（先装库存，再买 / 耶拉 / 缪尔赛思）
    auto fill_iso_ice = [&](const std::vector<const ItemInfo*>& units, const char* who) -> bool {
        if (units.empty()) return false;
        bool need_iso = false;
        bool need_ice = false;
        for (const ItemInfo* unit : units) {
            if (!unit_has(*unit, kIso)) need_iso = true;
            if (!unit_has(*unit, kIce)) need_ice = true;
        }
        if (!need_iso && !need_ice) return false;
        log("AR: %s %s %zu 个：缺变形同构体=%s 缺不融冰=%s", tag, who, units.size(),
            need_iso ? "yes" : "no", need_ice ? "yes" : "no");
        if (need_iso) {
            const int equip = free_instance(kIso);
            if (equip >= 0) {
                for (const ItemInfo* unit : units) {
                    if (unit_has(*unit, kIso)) continue;
                    if (equip_slot_full(*unit)) continue;
                    char key[64];
                    snprintf(key, sizeof(key), "equip %d", equip);
                    if (equip_repeat_guard(key)) {
                        return equip_to(equip, unit->inst, "变形同构体");
                    }
                }
            }
            if (buy("chess_item_6_03_e_a", false, "补变形同构体")) return true;
            if (buy("chess_char_6_19_a", true, "缪尔赛思产变形同构体")) return true;
        }
        if (need_ice) {
            const int equip = free_instance(kIce);
            if (equip >= 0) {
                for (const ItemInfo* unit : units) {
                    if (unit_has(*unit, kIce)) continue;
                    if (equip_slot_full(*unit)) continue;
                    char key[64];
                    snprintf(key, sizeof(key), "equip %d", equip);
                    if (equip_repeat_guard(key)) {
                        return equip_to(equip, unit->inst, "谢拉格不融冰");
                    }
                }
            }
            if (buy("chess_item_4_10_e_a", false, "补谢拉格不融冰")) return true;
            if (buy("chess_char_3_08_a", true, "耶拉产谢拉格不融冰")) return true;
        }
        return false;
    };

    // 6b 多余不融冰的挂载优先级：精锐陈 → 精锐仇白 → 普通陈 → 仇白 → 雪猎 → 角峰 → 锏 → 魔王 → 任意
    auto hosts = [&]() {
        std::vector<const ItemInfo*> out;
        auto append = [&](const std::vector<const ItemInfo*>& list) {
            for (const ItemInfo* unit : list) out.push_back(unit);
        };
        append(find_diy(state, true));
        append(find_id(state, "chess_char_4_23_b"));
        append(find_diy(state, false));
        append(find_id(state, "chess_char_4_23_a"));
        append(find_id(state, "chess_char_2_05_b"));
        append(find_id(state, "chess_char_2_05_a"));
        append(find_id(state, "chess_char_1_06_b"));
        append(find_id(state, "chess_char_1_06_a"));
        append(find_id(state, "chess_char_6_14_b"));
        append(find_id(state, "chess_char_6_14_a"));
        append(find_id(state, "chess_char_6_12_b"));
        append(find_id(state, "chess_char_6_12_a"));
        for (const ItemInfo& unit : state.chars) out.push_back(&unit);
        return out;
    };
    // 精锐陈 / 精锐仇白都穿上了冰以后，多出来的冰挂人；全挂不下且装备栏满 → 销毁多余的
    auto spare_ice_step = [&]() -> bool {
        for (const ItemInfo* unit : find_diy(state, true)) {
            if (!unit_has(*unit, kIce)) return false;   // 精锐陈还缺冰，先走 fill_iso_ice
        }
        for (const ItemInfo* unit : find_id(state, "chess_char_4_23_b")) {
            if (!unit_has(*unit, kIce)) return false;
        }
        for (const ItemInfo& item : state.equips) {
            bool wanted = false;
            for (const std::string& id : kIce) {
                if (item.id == id) wanted = true;
            }
            if (!wanted) continue;
            if (is_worn(state, item.inst)) continue;
            if (!in_equip_hand(state, item.inst)) continue;
            for (const ItemInfo* unit : hosts()) {
                if (unit->inst == item.inst) continue;
                if (unit_has(*unit, kIce)) continue;
                if (equip_slot_full(*unit)) continue;
                char key[64];
                snprintf(key, sizeof(key), "stash %d", item.inst);
                if (!equip_repeat_guard(key)) continue;
                log("AR: %s 6b 多余不融冰 inst=%d 挂到 %s inst=%d", tag, item.inst,
                    display_name(unit->id).c_str(), unit->inst);
                send_equip(item.inst, unit->inst, -1);
                ++g_loop.equips;
                publish_loop("暂存不融冰", "");
                return true;
            }
        }
        if (equip_hand_full(state)) {
            std::vector<const ItemInfo*> free_ice;
            for (const ItemInfo& item : state.equips) {
                bool wanted = false;
                for (const std::string& id : kIce) {
                    if (item.id == id) wanted = true;
                }
                if (!wanted) continue;
                if (is_worn(state, item.inst)) continue;
                if (!in_equip_hand(state, item.inst)) continue;
                free_ice.push_back(&item);
            }
            if (free_ice.size() > 1) {
                const ItemInfo* victim = free_ice.back();
                int p0 = 0;
                int p1 = 0;
                char key[64];
                snprintf(key, sizeof(key), "destroy %d", victim->inst);
                if (pos_of_inst(state, victim->inst, &p0, &p1) && equip_repeat_guard(key)) {
                    log("AR: %s 6b 装备栏满 %d/%d，销毁多余不融冰 inst=%d at (%d,%d)", tag,
                        equip_hand_used(state), equip_hand_capacity(state), victim->inst, p0, p1);
                    send_sell_xy(p0, p1);
                    ++g_loop.sells;
                    publish_loop("销毁多余不融冰", "");
                    return true;
                }
            }
        }
        return false;
    };

    // ── 不花钱的动作：清理 / 同构体管理 / 策略 2 的成对卖精锐 / 装备（不受 coin>8 拦） ──
    {
        if (equip_hand_cleanup_step(state)) return true;
        if (iso_manage_step(state)) return true;

        if (policy_sells_elite(state, "chess_char_6_14_a") &&
            sell_elite_when_pair(state, "chess_char_6_14_a", true)) {
            return true;
        }
        if (policy_sells_elite(state, "chess_char_2_05_a") &&
            sell_elite_when_pair(state, "chess_char_2_05_a", false)) {
            return true;
        }
        if (policy_sells_elite(state, "chess_char_1_06_a") &&
            sell_elite_when_pair(state, "chess_char_1_06_a", false)) {
            return true;
        }
        if (policy_sells_elite(state, "chess_char_4_23_a") &&
            sell_elite_when_pair(state, "chess_char_4_23_a", false)) {
            return true;
        }

        // 10. 拟态物质 / 简易通讯机（锏 / 魔王）
        if (mimic_merge_step(state)) return true;

        // ① 精锐陈（任意 diy _b）：补齐 变形同构体 + 谢拉格不融冰
        if (fill_iso_ice(find_diy(state, true), "精锐陈")) return true;
        // ③ 精锐仇白：补齐 变形同构体 + 谢拉格不融冰
        if (fill_iso_ice(find_id(state, "chess_char_4_23_b"), "精锐仇白")) return true;
        // 6b 多余不融冰
        if (spare_ice_step()) return true;

        // ⑤ 魔王装备：迅捷作战粮 / 可靠怀表 任意组合（2 格），金优先，满了就不再买（同 B 组 7）
        {
            const ItemInfo* mosha = mosha_pick(state);
            const int worn = mosha ? mosha_worn_count(state, *mosha) : 0;
            if (mosha && worn < 2 && !equip_slot_full(*mosha)) {
                std::string name;
                const int equip = mosha_free_equip(state, &name);
                log("AR: %s ⑤ 魔王 inst=%d 缺作战粮/怀表 %d/2（可装=%s）", tag, mosha->inst, worn,
                    equip >= 0 ? name.c_str() : "无");
                if (equip >= 0) {
                    char key[64];
                    snprintf(key, sizeof(key), "equip %d", equip);
                    if (equip_repeat_guard(key)) {
                        return equip_to(equip, mosha->inst, name.c_str());
                    }
                }
            }
            if (!(mosha && equip_slot_full(*mosha)) && (!mosha || worn < 2) &&
                mosha_owned_count(state) < 2) {
                const bool swift_ok = state.swift < 0 || state.swift >= 230;
                if (swift_ok && equip_owned_id(state, "chess_item_3_04_e_a") > 0 &&
                    buy("chess_item_3_04_e_a", false, "迅捷作战粮凑第 2 件合精锐")) {
                    return true;
                }
                if (equip_owned_id(state, "chess_item_4_11_e_a") > 0 &&
                    buy("chess_item_4_11_e_a", false, "可靠怀表凑第 2 件合精锐")) {
                    return true;
                }
                if (swift_ok && buy("chess_item_3_04_e_a", false, "魔王装备：迅捷作战粮")) {
                    return true;
                }
                if (buy("chess_item_4_11_e_a", false, "魔王装备：可靠怀表")) return true;
            }
        }
    }

    // ── 花钱的动作（coin > 8）：按 ① → ⑤ 的优先级，一步一次 ──────────────────
    {
        // ① 赤刃明霄陈（任意 diy 槽位）：精锐数 < 上限 且 合计 < 上限 × 3 → 买普通
        //    购入逻辑完全套用薇薇安娜（g_diy_limit = 想要的精锐个数）
        if (!g_watch.active) {
            const int limit = g_diy_limit.load();
            const int elite = count_diy(state, true);
            const int total = count_diy(state, false);
            if (elite < limit && total < limit * 3) {
                for (const SlotInfo& slot : state.slots) {
                    if (!is_diy_id(slot.id)) continue;
                    if (buy(slot.id.c_str(), false, "陈：没到精锐上限，普通攒到 3 份合精锐")) {
                        return true;
                    }
                }
            }
        }

        // ② 锏 / 雪猎 / 角峰：按买卖策略（默认 4 = 三合一卖精锐）
        if (buy("chess_char_6_14_a", policy_sells_bought(state, "chess_char_6_14_a"),
                "锏：按买卖策略")) {
            return true;
        }
        if (buy("chess_char_2_05_a", policy_sells_bought(state, "chess_char_2_05_a"),
                "雪猎：按买卖策略")) {
            return true;
        }
        if (buy("chess_char_1_06_a", policy_sells_bought(state, "chess_char_1_06_a"),
                "角峰：按买卖策略")) {
            return true;
        }

        // ③ 仇白：默认策略 4，D 循环里吃切换点（切换后按 3），不吃「灵巧 < 490」门槛
        if (g_switch_qiubai.load() &&
            buy("chess_char_4_23_a", policy_sells_bought(state, "chess_char_4_23_a"),
                "仇白：按买卖策略 + 切换点")) {
            return true;
        }

        // ④ 手里一个不融冰都没有：商店有不融冰或耶拉就先拿（同 B 组 6-pre）
        if (!owns_item(state, kIce)) {
            if (buy("chess_item_4_10_e_a", false, "手里没有不融冰，先拿一件")) return true;
            if (buy("chess_char_3_08_a", true, "耶拉产不融冰，先拿一件")) return true;
        }

        // ⑤ 魔王：已有精锐就不买（同 B 组 3）
        if (count_id(state, "chess_char_6_12_b") == 0 &&
            buy("chess_char_6_12_a", false, "还没有精锐魔王才买")) {
            return true;
        }
    }

    // 8. 谢拉格 >= 100 且未激活：把 锏 / 魔王 / 哈洛德 放上场刷不融冰（同 B 组 8）
    if (state.kjerag >= 100 && !state.kjerag_active) {
        if (kjerag_step(state)) return true;
    }
    return deploy_elites_step(state);
}

// D 组干跑体检表
void d_report(const State& state) {
    log("AR: [DRY] D循环 coin=%d (>8 %s)  谢拉格=%d 已激活=%s", state.coin,
        state.coin > 8 ? "yes" : "no", state.kjerag, state.kjerag_active ? "yes" : "no");
    log("AR: [DRY] ① 赤刃明霄陈(diy) 商店=%s 普通=%d 精锐=%d 精锐上限=%d（合计到 %d 份）",
        diy_in_shop(state) ? "有" : "无", count_diy(state, false) - count_diy(state, true),
        count_diy(state, true), g_diy_limit.load(), g_diy_limit.load() * 3);
    log("AR: [DRY] ② 锏    商店=%s 普通=%d 精锐=%d 策略=%d", slot_of(state, "chess_char_6_14_a") >= 0 ? "有" : "无",
        count_id(state, "chess_char_6_14_a"), count_id(state, "chess_char_6_14_b"),
        effective_sell_policy(state, "chess_char_6_14_a"));
    log("AR: [DRY] ② 雪猎  商店=%s 普通=%d 精锐=%d 策略=%d", slot_of(state, "chess_char_2_05_a") >= 0 ? "有" : "无",
        count_id(state, "chess_char_2_05_a"), count_id(state, "chess_char_2_05_b"),
        effective_sell_policy(state, "chess_char_2_05_a"));
    log("AR: [DRY] ② 角峰  商店=%s 普通=%d 精锐=%d 策略=%d", slot_of(state, "chess_char_1_06_a") >= 0 ? "有" : "无",
        count_id(state, "chess_char_1_06_a"), count_id(state, "chess_char_1_06_b"),
        effective_sell_policy(state, "chess_char_1_06_a"));
    log("AR: [DRY] ③ 仇白  商店=%s 普通=%d 精锐=%d 策略=%d 开关=%s", slot_of(state, "chess_char_4_23_a") >= 0 ? "有" : "无",
        count_id(state, "chess_char_4_23_a"), count_id(state, "chess_char_4_23_b"),
        effective_sell_policy(state, "chess_char_4_23_a"),
        g_switch_qiubai.load() ? "ON" : "OFF");
    log("AR: [DRY] ④ 不融冰在手=%s 同构体总数=%d", owns_item(state, {"chess_item_4_10_e_a", "chess_item_4_10_e_b", "chess_item_5_02_e_b"}) ? "yes" : "no",
        iso_total(state));
    log("AR: [DRY] ⑤ 魔王  商店=%s 普通=%d 精锐=%d（有精锐就不买）",
        slot_of(state, "chess_char_6_12_a") >= 0 ? "有" : "无",
        count_id(state, "chess_char_6_12_a"), count_id(state, "chess_char_6_12_b"));
}

// D 组循环入口 = 三选一 -> D 规则 -> 刷新
bool d_decide(const State& state) {
    const char* tag = loop_name(g_loop.kind);
    if (!g_live.load()) {
        if (state.choice) {
            dump_choice(state, "DRY");
            loop_finish("干跑：三选一就是这样选");
            return true;
        }
        d_report(state);
        loop_finish("干跑演完一遍");
        return true;
    }
    if (state.choice) {
        log("AR: %s 检测到三选一（goodsType=%d，%zu 格），先处理", tag, state.goods_type,
            state.slots.size());
        dump_choice(state, tag);
        if (!do_choice(state, true, tag, nullptr)) {
            loop_finish("三选一发送失败");
            return true;
        }
        publish_loop("等三选一回包", "");
        return true;
    }
    if (d_rules(state)) return true;
    return loop_refresh_step(state);
}

// 每 tick 调一次。节流 200 ms，一次只做一个动作。
void loop_tick(const State& state) {
    const int request = g_loop_request.exchange(0);
    if (request == 2) {
        if (g_loop.active) loop_finish("手动停止");
        return;
    }
    if (request == 1) loop_start(kLoopA, g_loop_max_refresh.load());
    if (request == 3) loop_start(kLoopB, g_loop_max_refresh.load());
    if (request == 4) loop_start(kLoopAB, g_loop_max_refresh.load());
    if (request == 5) loop_start(kLoopABVisi, g_loop_max_refresh.load());
    if (request == 8) loop_start(kLoopD, g_loop_max_refresh.load());
    if (request == 9) loop_start(kLoopAD, g_loop_max_refresh.load());

    if (!g_loop.active) return;
    if (g_post_buy.active) return;   // 三选一还没结束，循环暂停
    if (!state.in_mode) {
        loop_finish("离开卫戍协议");
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (now - g_loop.last_action < kLoopActionMs) return;

    if (g_loop.wait_kind == 1) {
        if (g_watch.active) {
            if (now > g_loop.deadline) {
                const bool bench_full = !free_hand_cell(state, nullptr);
                loop_finish(bench_full ? "买入回包超时：备战席已满，请求被拒"
                                       : "买入回包超时（可能被服务器拒绝）");
            }
            return;
        }
        g_loop.wait_kind = 0;
        g_loop.last_action = now;
        if (g_loop.pending_sell_newest) {
            log("AR: %s 把这颗刚买的卖掉", loop_name(g_loop.kind));
            if (sell_newest_unit(state, loop_name(g_loop.kind), g_live.load())) {
                ++g_loop.sells;
                publish_loop("卖完，准备下一轮", "");
            }
        } else if (!g_loop.pending_base.empty() &&
                   effective_sell_policy(state, g_loop.pending_base.c_str()) == 4) {
            // 策略 4：三合一成了精锐就立刻卖掉那张精锐（跟其它卖棋一样要「允许卖棋」）
            if (!g_allow_sell.load()) {
                log("AR: %s 策略 4：三合一精锐该卖，但「允许卖棋」没开，留着",
                    loop_name(g_loop.kind));
            } else if (sell_merged_elite(state, loop_name(g_loop.kind), g_live.load())) {
                ++g_loop.sells;
                publish_loop("卖三合一精锐", "");
            } else {
                log("AR: %s 策略 4：这颗没合成精锐，留着", loop_name(g_loop.kind));
            }
        } else {
            log("AR: %s 这颗留着", loop_name(g_loop.kind));
        }
        g_loop.pending_base.clear();
        g_loop.pending_sell_newest = false;
        return;
    }

    if (g_loop.wait_kind == 2) {
        const bool changed = state.refresh_seq != g_loop.seq_before ||
                             slots_hash(state) != g_loop.hash_before;
        if (!changed) {
            if (now > g_loop.deadline) loop_finish("刷新回包超时（可能金币不够或被拒）");
            return;
        }
        g_loop.wait_kind = 0;
        g_loop.last_action = now;
        publish_loop("商店已换", "");
        return;
    }

    const bool acted =
        (g_loop.kind == kLoopB)
            ? b_decide(state)
            : (g_loop.kind == kLoopD)
                  ? d_decide(state)
                  : a_decide(state,
                             g_loop.kind == kLoopAB ||
                                 (g_loop.kind == kLoopABVisi && state.visi >= 150),
                             g_loop.kind == kLoopAD);
    if (acted) g_loop.last_action = now;
}

// 买入之后的后续动作：等新单位落地，需要的话把它卖掉。
// 三选一和「买入后立即出售」共用这一套（忍冬 / 缪尔赛思 / 耶拉 / 卡涅利安）。
void post_buy_finish() {
    g_post_buy = PostBuyJob{};
    g_last_state = 0;                       // 强制下一 tick 重读状态
    g_loop.last_action = GetTickCount64();  // 循环别在同一 tick 抢跑
}

void post_buy_tick(const State& state) {
    if (!g_post_buy.active) return;
    const ULONGLONG now = GetTickCount64();
    if (g_watch.active) {
        if (now > g_post_buy.deadline) {
            log("AR: %s 回包超时，放弃后续动作", g_post_buy.label.c_str());
            g_watch.active = false;
            post_buy_finish();
        }
        return;
    }

    const bool live = g_live.load();
    const char* label = g_post_buy.label.c_str();

    if (!g_post_buy.sell_after) {
        log("AR: %s 完成（命中目标，保留）", label);
        post_buy_finish();
        return;
    }

    if (!g_allow_sell.load()) {
        log("AR: %s 需要卖掉刚买的那颗，但「允许卖棋」没开，请手动卖掉", label);
    } else {
        sell_newest_unit(state, label, live);
    }
    post_buy_finish();
}

// 文件命令通道：在框架根目录放一个 ar_cmd.txt 就能不用点按钮触发。
// 内容是一个裸 token，比如 choice / dump_shop / dump_owned / loop_start。
void poll_flag_commands() {
    const std::string path = root_path() + "ar_cmd.txt";
    if (path.size() <= 2) return;
    // 绝大多数时候没有这个文件：先查属性就回去，不开文件
    if (GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    FILE* file = nullptr;
    if (fopen_s(&file, path.c_str(), "rb") != 0 || !file) return;
    std::string body;
    char buffer[512];
    size_t got = 0;
    while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0) body.append(buffer, got);
    fclose(file);
    DeleteFileA(path.c_str());

    if (body.size() >= 3 && static_cast<unsigned char>(body[0]) == 0xEF) body.erase(0, 3);
    while (!body.empty() &&
           (body.back() == '\r' || body.back() == '\n' || body.back() == ' ' || body.back() == '\t')) {
        body.pop_back();
    }
    if (body.empty()) return;

    log("AR: flag command '%s'", body.c_str());
    if (body == "live_on" || body == "live") {
        g_live.store(true);
        log("AR: 真实执行 -> ON");
        return;
    }
    if (body == "live_off") {
        g_live.store(false);
        log("AR: 真实执行 -> OFF（干跑）");
        return;
    }
    if (body == "sell_on") {
        g_allow_sell.store(true);
        log("AR: 卖棋 -> 允许");
        return;
    }
    if (body == "sell_off") {
        g_allow_sell.store(false);
        log("AR: 卖棋 -> 禁止");
        return;
    }
    if (body.rfind("legal", 0) == 0) {
        Cmd cmd;
        cmd.op = Op::Probe;
        cmd.arg = "legal";
        const size_t eq = body.find('=');
        if (eq != std::string::npos) cmd.a = atoi(body.c_str() + eq + 1);
        push(std::move(cmd));
        return;
    }
    if (body.rfind("move", 0) == 0) {
        if (body == "move_stop") {
            if (g_sweep.active) move_sweep_finish("手动停止");
            return;
        }
        if (body.rfind("movesweep", 0) == 0) {
            const size_t eq = body.find('=');
            const int inst = eq == std::string::npos ? 0 : atoi(body.c_str() + eq + 1);
            Cmd cmd;
            cmd.op = Op::Probe;
            cmd.arg = "movesweep";
            cmd.a = inst;
            push(std::move(cmd));
            return;
        }
        // move=inst,p0,p1[,dir]
        const size_t eq = body.find('=');
        if (eq == std::string::npos) return;
        int inst = 0;
        int p0 = 0;
        int p1 = 0;
        int dir = -1;
        const char* cursor = body.c_str() + eq + 1;
        inst = atoi(cursor);
        cursor = strchr(cursor, ',');
        if (!cursor) return;
        p0 = atoi(cursor + 1);
        cursor = strchr(cursor + 1, ',');
        if (!cursor) return;
        p1 = atoi(cursor + 1);
        cursor = strchr(cursor + 1, ',');
        if (cursor) dir = atoi(cursor + 1);
        Cmd cmd;
        cmd.op = Op::Probe;
        cmd.arg = "move";
        cmd.a = inst;
        cmd.b = p0;
        cmd.c = p1;
        cmd.d = dir;
        push(std::move(cmd));
        return;
    }
    if (body == "time") {
        Cmd cmd;
        cmd.op = Op::Probe;
        cmd.arg = "time";
        push(std::move(cmd));
        return;
    }
    if (body.rfind("deploy", 0) == 0) {
        const size_t eq = body.find('=');
        Cmd cmd;
        cmd.op = Op::Probe;
        cmd.arg = "deploy";
        cmd.a = eq == std::string::npos ? 0 : atoi(body.c_str() + eq + 1);
        push(std::move(cmd));
        return;
    }
    if (body == "right") {
        Cmd cmd;
        cmd.op = Op::Probe;
        cmd.arg = "right";
        push(std::move(cmd));
        return;
    }
    if (body == "maps") {
        Cmd cmd;
        cmd.op = Op::Probe;
        cmd.arg = "maps";
        push(std::move(cmd));
        return;
    }
    if (body.rfind("buildable", 0) == 0) {
        const size_t eq = body.find('=');
        Cmd cmd;
        cmd.op = Op::Probe;
        cmd.arg = "buildable";
        cmd.a = eq == std::string::npos ? 445 : atoi(body.c_str() + eq + 1);
        push(std::move(cmd));
        return;
    }
    if (body.rfind("tiles", 0) == 0) {
        Cmd cmd;
        cmd.op = Op::Probe;
        cmd.arg = "tiles";
        push(std::move(cmd));
        return;
    }
    if (body.rfind("track", 0) == 0) {
        if (body == "track_off") {
            g_track_inst.store(0);
            g_track_have = false;
            log("AR: TRACK 关闭");
            return;
        }
        const size_t eq = body.find('=');
        const int inst = eq == std::string::npos ? 0 : atoi(body.c_str() + eq + 1);
        g_track_inst.store(inst);
        g_track_have = false;
        log("AR: TRACK 开始追踪 inst=%d", inst);
        return;
    }
    if (body == "loop_start" || body == "loop_a") {
        g_loop_request.store(1);
        return;
    }
    if (body == "loop_b") {
        g_loop_request.store(3);
        return;
    }
    if (body == "loop_ab") {
        g_loop_request.store(4);
        return;
    }
    if (body == "loop_abv") {
        g_loop_request.store(5);
        return;
    }
    if (body == "loop_stop") {
        g_loop_request.store(2);
        return;
    }
    if (body == "sweep") {
        Cmd cmd;
        cmd.op = Op::Sweep;
        push(std::move(cmd));
        return;
    }
    Cmd cmd;
    cmd.op = Op::Probe;
    cmd.arg = body;
    push(std::move(cmd));
}

// ---------------------------------------------------------------------------
// game-thread detour

std::atomic<bool> g_busy{false};
std::atomic<unsigned> g_tick_count{0};

void on_global_update(void* self, void* method) {
    if (g_original_update) g_original_update(self, method);

    const ULONGLONG now = GetTickCount64();
    if (now - g_last_tick < kTickIntervalMs) return;
    if (g_busy.exchange(true)) return;
    g_last_tick = now;
    try {
        if (g_binding.resolved) {
            poll_flag_commands();
            if (now - g_last_state >= kStateRefreshMs) {
                g_last_state = now;
                {
                    ark::il2cpp::Runtime::Attachment attachment(g_runtime);
                    read_state();
                }
                watch_update(state_copy());
            }
            {
                ark::il2cpp::Runtime::Attachment attachment(g_runtime);
                drain_commands();
            }
            {
                ark::il2cpp::Runtime::Attachment attachment(g_runtime);
                const State snapshot = state_copy();
                track_tick(snapshot);
                time_probe_tick();
                move_sweep_tick(snapshot);
                post_buy_tick(snapshot);
                loop_tick(snapshot);
            }
        }
    } catch (const std::exception& error) {
        log("AR: tick error: %s", error.what());
    } catch (...) {
        log("AR: tick error: unknown");
    }
    g_busy.store(false);
    const unsigned index = ++g_tick_count;
    if (index % 60 == 0) log("AR: alive tick=%u", index);
}

// ---------------------------------------------------------------------------
// native input adapter
//
// 框架的 overlay 只有在某个插件注册了 ArkInputAdapterV1、并且 protected_input()
// 返回 true 的时候，才不会画那行红字：
//     NATIVE POLLING INPUT IS NOT PROTECTED
// 纯净框架 + 只有本插件时没人去注册它，红字必现。所以自己挂一个。
//
// ark::UnityInput（框架 plugins\common，随 il2cpp_runtime 一起编进来）用原生钩子
// 接管 UnityEngine.Input 的轮询：被 ImGui 捕获的按键不会漏到游戏里，松开时补一次
// 合成 release。IL2CPP 的 Unity 程序集还没就绪时 initialize() 返回 false，按 250ms
// 重试；游戏版本不匹配会抛异常，这里接住并只打一次日志。

std::unique_ptr<ark::UnityInput> g_input;
bool g_input_ready = false;
std::string g_input_error;
ULONGLONG g_next_input_tick = 0;

void input_set_capture(void* user, bool mouse, bool keyboard) {
    static_cast<ark::UnityInput*>(user)->set_capture(mouse, keyboard);
}

bool input_route_message(void* user, std::uint32_t message, std::uintptr_t wparam,
                         std::intptr_t lparam) {
    return static_cast<ark::UnityInput*>(user)->route_message(message, wparam, lparam);
}

bool input_is_protected(void* user) {
    return static_cast<ark::UnityInput*>(user)->protected_input();
}

void input_adapter_tick() {
    if (!g_input || g_input_ready) return;
    const ULONGLONG now = GetTickCount64();
    if (now < g_next_input_tick) return;
    g_next_input_tick = now + 250;
    try {
        if (g_input->initialize()) {
            g_input_ready = true;
            g_input_error.clear();
            log("AR: native input adapter ready — overlay input protected");
        }
    } catch (const std::exception& error) {
        if (g_input_error != error.what()) {
            g_input_error = error.what();
            log("AR: native input adapter pending: %s", g_input_error.c_str());
        }
        g_next_input_tick = now + 1000;
    }
}

void install_hook() {
    if (g_hook) return;
    try {
        void* klass = g_runtime.find("Torappu", "GlobalInitializerAndUpdater");
        void* method = g_runtime.method(klass, "Update", 0);
        void* target = entry_point(method);
        if (!ark::il2cpp::is_executable(target)) {
            log("AR: hook target not executable");
            return;
        }
        void* original = nullptr;
        const std::uint64_t id = g_host->create_native_hook(
            g_host->owner, target, reinterpret_cast<void*>(&on_global_update), &original);
        if (!id) {
            log("AR: create_native_hook failed（别的插件可能已经钩住这里，先关掉其他钩同回调的插件再试）");
            return;
        }
        g_original_update = reinterpret_cast<InstanceUpdate>(original);
        if (!g_host->enable_native_hook(g_host->owner, id, true)) {
            log("AR: enable_native_hook failed");
            return;
        }
        g_hook = id;
        log("AR: hook installed");
    } catch (const std::exception& error) {
        log("AR: hook install error: %s", error.what());
    }
}

void tick(void*, const ArkFrameV1*) {
    input_adapter_tick();
    if (!g_runtime_ready) {
        const ULONGLONG now = GetTickCount64();
        if (now - g_last_init < kInitRetryMs) return;
        g_last_init = now;
        if (!ark::il2cpp::game_assembly()) return;
        try {
            g_runtime.initialize();
            g_runtime_ready = true;
            log("AR: IL2CPP runtime ready");
        } catch (const std::exception& error) {
            log("AR: runtime not ready: %s", error.what());
            return;
        }
    }
    if (!g_binding.resolved && !resolve_binding()) return;
    install_hook();
}

// ---------------------------------------------------------------------------
// UI

Cmd make(Op op, const char* arg = "", const char* arg2 = "", int a = 0, int b = 0, int c = 0) {
    Cmd cmd;
    cmd.op = op;
    if (arg) cmd.arg = arg;
    if (arg2) cmd.arg2 = arg2;
    cmd.a = a;
    cmd.b = b;
    cmd.c = c;
    return cmd;
}

Cmd buy_and_sell(const char* id) {
    Cmd cmd = make(Op::Buy, id);
    cmd.sell_after = true;
    return cmd;
}

// 已持有精锐时，买到的普通立刻卖掉；还没精锐就攒着等三合一。
Cmd buy_sell_if_elite(const char* id) {
    Cmd cmd = make(Op::Buy, id);
    cmd.sell_if_elite = true;
    return cmd;
}

void button(const char* label, Cmd cmd, const char* tip = nullptr) {
    if (ImGui::Button(label)) push(std::move(cmd));
    if (tip && *tip && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tip);
}

void draw(void*, const ArkFrameV1* frame) {
    static int manual_x = 0;
    static int manual_y = 9;
    static int manual_inst = 0;
    static int manual_equip = 0;
    static int manual_target = 0;

    ImGui::SetCurrentContext(static_cast<ImGuiContext*>(frame->imgui_context));
    ImGui::SetNextWindowSize(ImVec2(760, 820), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("AutoReverse 自动倒转", nullptr)) {
        ImGui::End();
        return;
    }

    const State state = state_copy();

    ImGui::Text("AutoReverse %s   %s   %s", kVersion, g_hook ? "hooked" : "NO HOOK",
                state.in_mode ? "in AutoChess" : "not in mode");
    bool live = g_live.load();
    if (ImGui::Checkbox("真实执行", &live)) {
        g_live.store(live);
        log("AR: 真实执行 -> %s", live ? "ON（会真的发送请求）" : "OFF（只打日志）");
    }
    ImGui::SameLine();
    ImGui::TextColored(live ? ImVec4(1, 0.35f, 0.35f, 1) : ImVec4(0.35f, 1, 0.5f, 1), "%s",
                       live ? "LIVE" : "DRY");
    ImGui::SameLine();
    bool gate_rules = g_gate_rules.load();
    if (ImGui::Checkbox("规则门槛", &gate_rules)) g_gate_rules.store(gate_rules);
    ImGui::SameLine();
    bool gate_coin = g_gate_coin.load();
    if (ImGui::Checkbox("coin>8 门槛", &gate_coin)) g_gate_coin.store(gate_coin);
    ImGui::SameLine();
    if (ImGui::Button("重读")) push(make(Op::Probe, "state"));
    ImGui::SameLine();
    if (ImGui::Button("全 dump")) {
        push(make(Op::Probe, "dump_shop"));
        push(make(Op::Probe, "dump_owned"));
        push(make(Op::Probe, "dump_positions"));
        push(make(Op::Probe, "bonds"));
    }

    ImGui::Separator();
    ImGui::Text("coin %d   level %d   refresh %d (free %d) seq %d   round %d", state.coin,
                state.level, state.refresh_price, state.free_refresh, state.refresh_seq,
                state.round);
    ImGui::Text("迅捷 %d / 230     灵巧 %d / 490", state.swift, state.skillful);
    ImGui::Text("持有 chars=%zu equips=%zu positions=%zu (%s)", state.chars.size(),
                state.equips.size(), state.positions.size(), state.pos_source.c_str());

    // ---- 三选一 ----
    if (state.choice) {
        ImGui::Separator();
        ImGui::TextColored(ImVec4(1, 0.65f, 0.2f, 1),
                           "三选一状态  goodsType=%d  只有 %zu 格  刷新/冻结不可用（必须选一个）",
                           state.goods_type, state.slots.size());
        button("处理三选一（选 + 需要就卖）", make(Op::Choice), "有 A/B 组的就选，否则随便选再卖");
        ImGui::SameLine();
        button("只看不选", make(Op::Probe, "choice"), "dump 三格 + 优先级命中情况");
    }

    // ---- A 组循环 ----
    ImGui::Separator();
    {
        const LoopStatus loop = loop_status_copy();
        static int loop_max = 999;
        if (ImGui::Button(loop.running && loop.kind == kLoopA ? "A 运行中" : "一键 A组循环",
                          ImVec2(140, 0))) {
            g_loop_request.store(1);
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("A 组循环 — 逻各斯 / 黍 / 诗怀雅 / 都没有就刷新");
        if (ImGui::Button(loop.running && loop.kind == kLoopB ? "B 运行中" : "一键 B组循环",
                          ImVec2(140, 0))) {
            g_loop_request.store(3);
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("B 组循环 — 1. 锏 2. 薇薇安娜 3. 魔王 4. 忍冬 5. 仇白 6. 薇薇安娜装备 7. 魔王装备 / 刷新");
        if (ImGui::Button(loop.running && loop.kind == kLoopAB ? "AB 运行中" : "一键 AB组循环",
                          ImVec2(140, 0))) {
            g_loop_request.store(4);
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("AB 合并 — A 组优先，落空转 B 组，再落空才刷新");
        if (ImGui::Button(loop.running && loop.kind == kLoopABVisi ? "ABV 运行中" : "一键 ABV循环",
                          ImVec2(140, 0))) {
            g_loop_request.store(5);
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("AB+远见 — 同 AB，但远见<150 跳过 B 组");
        if (ImGui::Button(loop.running && loop.kind == kLoopD ? "D 运行中" : "一键 D组循环",
                          ImVec2(140, 0))) {
            g_loop_request.store(8);
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("D 组循环 — ①陈 ②锏/雪猎/角峰 ③仇白 ④冰/同构体 ⑤魔王 / 刷新");
        if (ImGui::Button(loop.running && loop.kind == kLoopAD ? "AD 运行中" : "一键 AD组循环",
                          ImVec2(140, 0))) {
            g_loop_request.store(9);
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("AD 合并 — A 组优先（逻各斯/黍/诗怀雅/艾雅法拉），落空转 D 组，再落空才刷新");
        if (ImGui::Button("停止循环", ImVec2(90, 0))) g_loop_request.store(2);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(110);
        if (ImGui::InputInt("max 刷新", &loop_max)) {
            if (loop_max < 1) loop_max = 1;
            if (loop_max > 999) loop_max = 999;
            g_loop_max_refresh.store(loop_max);
        }
        bool allow_sell = g_allow_sell.load();
        if (ImGui::Checkbox("允许卖棋", &allow_sell)) {
            g_allow_sell.store(allow_sell);
            log("AR: 卖棋 -> %s", allow_sell ? "允许" : "禁止");
        }
        ImGui::SameLine();
        bool sw_rendong = g_switch_rendong.load();
        if (ImGui::Checkbox("4. 忍冬", &sw_rendong)) {
            g_switch_rendong.store(sw_rendong);
            log("AR: 开关 忍冬 -> %s", sw_rendong ? "ON" : "OFF");
        }
        ImGui::SameLine();
        bool sw_qiubai = g_switch_qiubai.load();
        if (ImGui::Checkbox("5. 仇白", &sw_qiubai)) {
            g_switch_qiubai.store(sw_qiubai);
            log("AR: 开关 仇白 -> %s", sw_qiubai ? "ON" : "OFF");
        }
        ImGui::SameLine();
        bool sw_swire = g_switch_swire.load();
        if (ImGui::Checkbox("A诗怀雅", &sw_swire)) {
            g_switch_swire.store(sw_swire);
            log("AR: 开关 诗怀雅 -> %s", sw_swire ? "ON" : "OFF");
        }
        ImGui::SameLine();
        bool sw_viv = g_switch_viv.load();
        if (ImGui::Checkbox("2. 薇薇安娜", &sw_viv)) {
            g_switch_viv.store(sw_viv);
            log("AR: 开关 薇薇安娜 -> %s", sw_viv ? "ON" : "OFF");
        }
        ImGui::SameLine();
        bool sw_eyja = g_switch_eyja.load();
        if (ImGui::Checkbox("艾雅法拉", &sw_eyja)) {
            g_switch_eyja.store(sw_eyja);
            log("AR: 开关 艾雅法拉 -> %s", sw_eyja ? "ON" : "OFF");
        }
        ImGui::SameLine();
        bool sw_lapp = g_switch_lapp.load();
        if (ImGui::Checkbox("荒芜拉普兰德", &sw_lapp)) {
            g_switch_lapp.store(sw_lapp);
            log("AR: 开关 荒芜拉普兰德 -> %s", sw_lapp ? "ON" : "OFF");
        }
        ImGui::TextUnformatted("切换点");
        ImGui::SameLine();
        int switch_sec = g_pair_switch_sec.load();
        ImGui::SetNextItemWidth(110);
        if (ImGui::InputInt("秒##pairswitch", &switch_sec)) {
            if (switch_sec < 0) switch_sec = 0;
            if (switch_sec > 600) switch_sec = 600;
            g_pair_switch_sec.store(switch_sec);
            log("AR: 锏/逻各斯 切换点 -> %d 秒", switch_sec);
        }
        // 薇薇安娜 / 艾雅法拉 / 荒芜拉普兰德：精锐上限（0~3，0 = 跳过不买）
        static const char* kLimitNames[] = {"0 个", "1 个", "2 个", "3 个"};
        for (const EliteLimitCard& card : kEliteLimitCards) {
            ImGui::SameLine();
            ImGui::Text("%s精锐上限", card.label);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("想要几个精锐%s（0~3）；0 = 跳过，这个干员永远不买；普通版自动攒够 3 份", card.label);
            }
            ImGui::SameLine();
            int limit = card.limit->load();
            if (limit < 0) limit = 0;
            if (limit > 3) limit = 3;
            char id[64];
            snprintf(id, sizeof(id), "##limit_%s", card.base);
            ImGui::SetNextItemWidth(110);
            if (ImGui::Combo(id, &limit, kLimitNames, 4)) {
                card.limit->store(limit);
                log("AR: %s精锐上限 -> %d 个（普通合计最多 %d 份）%s", card.label, limit, limit * 3,
                    limit == 0 ? "，跳过买入" : "");
            }
        }
        // D 组的陈精锐上限：跟 B 组那三张卡一样 0~3，0 = 跳过不买
        ImGui::SameLine();
        ImGui::TextUnformatted("陈精锐上限");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("D 组：想要几个精锐赤刃明霄陈（0~3，全部 diy 槽位算同一只）；0 = 跳过，永远不买");
        }
        ImGui::SameLine();
        {
            static const char* kDiyLimits[] = {"0 个", "1 个", "2 个", "3 个"};
            int diy_limit = g_diy_limit.load();
            if (diy_limit < 0) diy_limit = 0;
            if (diy_limit > 3) diy_limit = 3;
            ImGui::SetNextItemWidth(110);
            if (ImGui::Combo("##diylimit", &diy_limit, kDiyLimits, 4)) {
                g_diy_limit.store(diy_limit);
                log("AR: 陈精锐上限 -> %d 个（普通合计最多 %d 份）%s", diy_limit, diy_limit * 3,
                    diy_limit == 0 ? "，跳过买入" : "");
            }
        }
        ImGui::TextColored(loop.running ? ImVec4(0.4f, 1, 0.5f, 1) : ImVec4(0.6f, 0.6f, 0.6f, 1),
                           "%s %s  买=%d 卖=%d 装=%d 刷新=%d/%d  %s%s",
                           loop.running ? "运行中" : "停止",
                           loop.running ? loop_name(loop.kind) : "", loop.buys, loop.sells,
                           loop.equips, loop.refreshes, loop.max_refresh, loop.phase.c_str(),
                           loop.reason.empty() ? "" : loop.reason.c_str());
    }

    // ---- 买卖策略 ----
    ImGui::Separator();
    if (ImGui::CollapsingHeader("买卖策略（买入后怎么卖）")) {
        ImGui::TextUnformatted("1 = 立即出售 · 2 = 有精锐形态则出售精锐形态 · 3 = 有精锐形态则出售普通形态");
        ImGui::TextUnformatted("4 = 三合一后立即出售那张精锐 · 逻各斯 / 锏 只在切换点前生效（切换后按 3）");
        static const char* kPolicyNames[] = {"1 立即卖", "2 卖精锐", "3 卖普通", "4 三合一卖精锐"};
        int col = 0;
        for (const SellPolicyCard& card : kSellPolicies) {
            if (col++ % 3 != 0) ImGui::SameLine();
            const bool off = card.sw != nullptr && !card.sw->load();
            if (off) ImGui::BeginDisabled();
            int v = card.value->load() - 1;
            if (v < 0) v = 0;
            if (v > 3) v = 3;
            char id[64];
            snprintf(id, sizeof(id), "##policy_%s", card.base);
            ImGui::SetNextItemWidth(130);
            if (ImGui::Combo(id, &v, kPolicyNames, 4)) {
                card.value->store(v + 1);
                log("AR: 买卖策略 %s -> %d", card.label, v + 1);
            }
            if (off) ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::Text("%s%s", card.label, off ? "（开关 OFF，不买）" : "");
        }
    }

    // ---- 商店 ----
    ImGui::Separator();
    if (ImGui::CollapsingHeader("商店")) {
        for (const SlotInfo& slot : state.slots) {
            ImGui::Text("  %d  %-24s %-32s %2d%s", slot.slot, display_name(slot.id).c_str(),
                        slot.id.c_str(), slot.price, slot.frozen ? " frozen" : "");
            ImGui::SameLine(600);
            char label[64];
            snprintf(label, sizeof(label), "买##s%d", slot.slot);
            if (ImGui::SmallButton(label)) push(make(Op::Buy, slot.id.c_str()));
        }
        if (state.slots.empty()) ImGui::TextDisabled("商店是空的（可能不在准备阶段）");
    }

    // ---- A 组 ----
    ImGui::Separator();
    if (ImGui::CollapsingHeader("A 组 — 单步（逻各斯 / 黍 / 诗怀雅）")) {
        ImGui::TextUnformatted("A 组 — 每面商店，最高优先，无金币门槛");
        button("买 逻各斯", buy_sell_if_elite("chess_char_6_08_a"), "已有精锐就把买到的普通立刻卖掉");
        ImGui::SameLine();
        button("查规则", make(Op::Probe, "rule", "chess_char_6_08_a"), "看有没有精锐");
        ImGui::SameLine();
        ImGui::Text("普通=%d 精锐=%d", count_id(state, "chess_char_6_08_a"),
                    count_id(state, "chess_char_6_08_b"));

        button("买 黍", buy_sell_if_elite("chess_char_5_05_a"), "已有精锐就把买到的普通立刻卖掉");
        ImGui::SameLine();
        button("查规则", make(Op::Probe, "rule", "chess_char_5_05_a"), "");
        ImGui::SameLine();
        ImGui::Text("普通=%d 精锐=%d", count_id(state, "chess_char_5_05_a"),
                    count_id(state, "chess_char_5_05_b"));

        button("买 诗怀雅（买完就卖）", buy_and_sell("chess_char_3_27_a"),
               "获得时给 1 枚盟约之币（精锐 2 枚），拿完立刻卖掉本体");
        ImGui::SameLine();
        button("装 盟约之币（全部）", make(Op::Probe, "coin_equip"),
               "把装备栏里所有空闲的盟约之币挂到任意还有装备槽的干员身上");
        ImGui::SameLine();
        int coins = 0;
        int coins_free = 0;
        for (const ItemInfo& item : state.equips) {
            if (item.id != "chess_item_1_03_e_a" && item.id != "chess_item_1_03_e_b") continue;
            ++coins;
            if (!is_worn(state, item.inst)) ++coins_free;
        }
        ImGui::Text("盟约之币 共=%d 空闲=%d", coins, coins_free);
    }

    // ---- B 组 ----
    ImGui::Separator();
    if (ImGui::CollapsingHeader("B 组 — 单步（1. 到 7.）")) {
        ImGui::Text("B 组 — 资金 > 8 才做（当前 coin=%d）", state.coin);

        button("1. 买 锏", buy_sell_if_elite("chess_char_6_14_a"),
               "已有精锐锏就把买到的普通立刻卖掉");
        ImGui::SameLine();
        ImGui::Text("普通=%d 精锐=%d", count_id(state, "chess_char_6_14_a"),
                    count_id(state, "chess_char_6_14_b"));

        // 2 / 2b / 2c：上限 0 个时按钮置灰（0 = 跳过这个干员）
        static const char* kStepLabels[] = {"2. 买 薇薇安娜", "2b. 买 艾雅法拉",
                                            "2c. 买 荒芜拉普兰德"};
        for (size_t ci = 0; ci < sizeof(kEliteLimitCards) / sizeof(kEliteLimitCards[0]); ++ci) {
            const EliteLimitCard& card = kEliteLimitCards[ci];
            const int limit = card.limit->load();
            const std::string elite_id = elite_of(card.base);
            if (limit <= 0 || !card.sw->load()) ImGui::BeginDisabled();
            Cmd cmd = make(Op::Buy, card.base);
            cmd.limit = limit * 3;   // 上限是精锐个数 → 普通可以攒到 3 份
            button(kStepLabels[ci], cmd, limit <= 0 ? "精锐上限 = 0 个：跳过，不买"
                                                   : "持有合计按「精锐上限 × 3」拦（3 份同名合一个精锐）");
            if (limit <= 0 || !card.sw->load()) ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::Text("普通=%d 精英=%d  精锐上限=%d（合计到 %d）", count_id(state, card.base),
                        elite_id.empty() ? 0 : count_id(state, elite_id), limit, limit * 3);
        }

        Cmd mo = make(Op::Buy, "chess_char_6_12_a");
        mo.skip_if_elite = true;
        button("3. 买 魔王", mo, "已有精锐魔王就不买");
        ImGui::SameLine();
        ImGui::Text("普通=%d 精英=%d", count_id(state, "chess_char_6_12_a"),
                    count_id(state, "chess_char_6_12_b"));

        button("4. 买 忍冬（买完就卖）", buy_and_sell("chess_char_3_13_a"), "迅捷 < 230 才买；产出层数后立刻卖掉");
        ImGui::SameLine();
        button("卖 最新一颗", make(Op::SellNewest), "手动补刀：卖上一次「买」抓到的那颗");
        ImGui::SameLine();
        button("5. 买 仇白（买完就卖）", buy_and_sell("chess_char_4_23_a"),
               "灵巧 < 490 才买；和忍冬一样买完立刻卖掉");

        button("6. 买 缪尔赛思（买完就卖）", buy_and_sell("chess_char_6_19_a"),
               "产出 3 颗变形同构体，然后立刻卖掉本体");
        ImGui::SameLine();
        button("6. 买 耶拉（买完就卖）", buy_and_sell("chess_char_3_08_a"),
               "产出谢拉格不融冰，然后立刻卖掉本体");
        ImGui::SameLine();
        button("6. 买 不融冰", make(Op::Buy, "chess_item_4_10_e_a"), "装备，直接买不用卖");
        ImGui::SameLine();
        button("6. 买 变形同构体", make(Op::Buy, "chess_item_6_03_e_a"), "装备，直接买不用卖");

        button("6. 装 变形同构体", make(Op::EquipRoutine, "chess_char_5_11_b",
                                        "chess_item_6_03_e_a,chess_item_6_09_e_b"),
               "给所有精锐薇薇安娜");
        ImGui::SameLine();
        button("6. 装 不融冰",
               make(Op::EquipRoutine, "chess_char_5_11_b",
                    "chess_item_4_10_e_a,chess_item_4_10_e_b,chess_item_5_02_e_b"),
               "给所有精锐薇薇安娜");

        button("7. 买 迅捷作战粮", make(Op::Buy, "chess_item_3_04_e_a"), "装备，直接买不用卖；迅捷 >= 230 才买");
        ImGui::SameLine();
        button("7. 买 卡涅利安（买完就卖）", buy_and_sell("chess_char_3_02_a"),
               "产出迅捷作战粮，然后立刻卖掉本体");
        ImGui::SameLine();
        button("7. 装 变形同构体+作战粮 → 魔王",
               make(Op::EquipRoutine, "chess_char_6_12_b",
                    "chess_item_6_03_e_a,chess_item_6_09_e_b,chess_item_3_04_e_a"),
               "两颗都装上");

        button("刷新商店", make(Op::Refresh), "ReqShopRefresh()");
        ImGui::SameLine();
        button("升商店等级", make(Op::Upgrade), "会花钱，慎点");
    }

    // ---- 手动 ----
    ImGui::Separator();
    if (ImGui::CollapsingHeader("手动操作（卖坐标 / 卖 instId / 清多余普通 / 装备）")) {
        ImGui::SetNextItemWidth(70);
        ImGui::InputInt("##x", &manual_x);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(70);
        ImGui::InputInt("##y", &manual_y);
        ImGui::SameLine();
        button("卖坐标", make(Op::SellXy, "", "", manual_x, manual_y), "ReqSellOrDestroy(x,y)");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90);
        ImGui::InputInt("##inst", &manual_inst);
        ImGui::SameLine();
        button("卖 instId", make(Op::SellInst, "", "", manual_inst), "先查位置表");
        ImGui::SameLine();
        button("清多余普通", make(Op::Sweep),
               "已有精锐时，把 逻各斯/黍/锏/魔王 的普通版当废牌清掉（一次一颗，可连点）");

        ImGui::SetNextItemWidth(90);
        ImGui::InputInt("##equip", &manual_equip);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90);
        ImGui::InputInt("##target", &manual_target);
        ImGui::SameLine();
        button("装备", make(Op::Equip, "", "", manual_equip, manual_target, -1),
               "ReqEquipItem(equip, target, -1)");
    }

    // ---- 位置表 ----
    ImGui::Separator();
    if (ImGui::CollapsingHeader("位置表")) {
        ImGui::TextUnformatted("位置表 — 场上=y*65536+x，备战席=charHandGrids[-packed]");
        if (ImGui::BeginChild("##pos", ImVec2(0, 150), true)) {
            for (const PosInfo& entry : state.positions) {
                int px = 0;
                int py = 0;
                const char* how = "?";
                const bool ok = resolve_pos(state, entry, &px, &py, &how);
                ImGui::Text("inst=%-5d %-20s packed=%-9d -> %s (%d, %d)", entry.inst,
                            display_name(entry.id).c_str(), entry.packed, ok ? how : "解不出", px, py);
            }
            if (state.positions.empty()) ImGui::TextDisabled("位置表是空的");
        }
        ImGui::EndChild();
    }

    // ---- 持有 ----
    if (ImGui::CollapsingHeader("持有")) {
        if (ImGui::BeginChild("##owned", ImVec2(0, 130), true)) {
            for (const ItemInfo& unit : state.chars) {
                std::string slots;
                for (int slot : unit.slots) slots += std::to_string(slot) + " ";
                ImGui::Text("char  %d  %-22s %s  slots=[%s]", unit.inst,
                            display_name(unit.id).c_str(), is_char_elite(unit.id) ? "精英" : "    ",
                            slots.c_str());
            }
            for (const ItemInfo& item : state.equips) {
                ImGui::Text("equip %d  %-22s %s", item.inst, display_name(item.id).c_str(),
                            is_worn(state, item.inst) ? "已装" : "空闲");
            }
        }
        ImGui::EndChild();
    }

    // ---- 日志 ----
    ImGui::Separator();
    if (ImGui::CollapsingHeader("日志")) {
        if (ImGui::BeginChild("##log", ImVec2(0, 170), true)) {
            std::vector<std::string> lines;
            {
                std::lock_guard lock(g_log_mutex);
                lines.assign(g_log_lines.begin(), g_log_lines.end());
            }
            for (const std::string& line : lines) ImGui::TextUnformatted(line.c_str());
        }
        ImGui::EndChild();
    }

    ImGui::End();
}

}  // namespace

ARK_EXPORT const ArkPluginInfoV1* ark_plugin_query() {
    static const ArkPluginInfoV1 info{sizeof(ArkPluginInfoV1), ARK_ABI_VERSION, IMGUI_VERSION_NUM,
                                      kName, kVersion, "ratman4080"};
    return &info;
}

ARK_EXPORT bool ark_plugin_initialize(const ArkPluginApiV1* api) {
    if (!api || api->size < sizeof(ArkPluginApiV1) || api->abi_version != ARK_ABI_VERSION) {
        return false;
    }
    g_host = api;
    log("AR: initialize (abi=%u imgui=%u)", api->abi_version, api->imgui_version);
    load_meta();
    if (!api->on_frame(api->owner, &tick, nullptr)) {
        log("AR: on_frame registration failed");
        return false;
    }
    if (api->on_draw && !api->on_draw(api->owner, &draw, nullptr)) {
        log("AR: on_draw registration failed");
    }
    // 输入保护：框架 overlay 靠这个头不发红字（纯净框架里没有别的插件会注册它）
    if (api->set_input_adapter && !api->test_host) {
        g_input = std::make_unique<ark::UnityInput>(*api);
        ArkInputAdapterV1 adapter;
        adapter.user = g_input.get();
        adapter.set_capture = input_set_capture;
        adapter.route_message = input_route_message;
        adapter.protected_input = input_is_protected;
        if (api->set_input_adapter(api->owner, &adapter)) {
            log("AR: input adapter registered");
        } else {
            log("AR: input adapter registration rejected");
            g_input.reset();
        }
    }
    return true;
}

// 循环跑着 / 输入钩子还没排空时不接受热重载（框架要求先停手）。
ARK_EXPORT bool ark_plugin_can_unload(char* reason, size_t capacity) {
    const char* why = nullptr;
    if (g_loop_running.load()) {
        why = "循环运行中，先点「停止循环」";
    } else if (g_input && !g_input->can_unload()) {
        why = "输入钩子还有未释放的按键，稍等再试";
    }
    if (!why) return true;
    if (reason && capacity) snprintf(reason, capacity, "%s", why);
    return false;
}

ARK_EXPORT bool ark_plugin_shutdown() {
    step_idle();
    remove_tap(g_tap_isop, "IsOperationValid");
    remove_tap(g_tap_construct, "ConstructOperation");
    remove_tap(g_tap_movechess, "ReqMoveChess");
        remove_tap(g_tap_doop, "DoOperation");
    if (g_hook && g_host && g_host->remove_native_hook) {
        g_host->remove_native_hook(g_host->owner, g_hook);
        g_hook = 0;
    }
    if (g_input) {
        g_input->shutdown();
        if (g_host && g_host->set_input_adapter) {
            g_host->set_input_adapter(g_host->owner, nullptr);
        }
        g_input.reset();
        g_input_ready = false;
    }
    g_original_update = nullptr;
    g_binding = {};
    log("AR: shutdown");
    step_map_close();
    g_host = nullptr;
    return true;
}
