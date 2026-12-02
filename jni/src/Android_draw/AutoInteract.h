#ifndef IDV_AUTO_INTERACT_H
#define IDV_AUTO_INTERACT_H

// ============================================================================
// 求生者自动交互：修机 / 开门 / 治疗 三个按钮，满足条件时自动点一下(2026-12-02 静态调研，未上机)
// ============================================================================
//
// 按钮读法同 AutoDrinker：ui_dict['UIBattle'].inter_widget_info，键 "<ui_index>|<目标uid>"，值 list [.., [3] 可见, [4] 可点]
//   4  = BATTLE_INTER_UI_INDEX.FIX        目标 = 密码机 uid(units_by_type[3])       BattlePlayerUnit.find_generator
//   5  = BATTLE_INTER_UI_INDEX.OPEN_DOOR  目标 = 大门开关 uid(units_by_type[12])    BattlePlayerUnit.find_door 返回的是 switch.uid
//   11 = BATTLE_INTER_UI_INDEX.CURE       目标 = 队友 uid(units_by_type[2])         BattlePlayerUnit.find_cured_target
//   三个都是浮动按钮(inter_action_checkers)，按下即触发(inter_index_key_code_map = (KEY_CODE_C_*_DOWN, True))。
// 按钮位置(UIBattleButtonInter.set_widget_pos)：目标模型 'ui' 挂点 cam.world_to_screen 投影；同一目标多个按钮时按
//   ui_show_priority 横排。4/5/11 都是优先级 1 且同一目标上没有排在它们前面的按钮 → 不横移。
//   队友的 'ui' 挂点 = AutoDrinker::socket_world(模型文件值，已上机确认)；
//   密码机/开关的挂点没从模型文件里取出来(在 scene 包里)，先按"模型根 + 高度"算，高度滑条上机对(显示触摸点)。
//
// 什么时候点(用户 2026-12-02 定)：
//   - 只在跑步时：自己的状态列表含 RUN(5)，且除了 HEALTHY(8)/HURT(9) 外没有别的状态
//   - 朝目标跑：近 150ms 的移动方向与"指向目标"的水平夹角 ≤ max_angle_deg(默认 60°，界面 30~120°)
//   - 每个监管都在 4 米以外(三维距离；读不到监管不点)
//   - 修机：那台机进度 > 阈值(默认 90)不点；读不到进度不点
//   - 同一个目标只自动按一次，直到你走出它的按钮显示范围(按钮不亮且离目标 > 50 单位)再回来：
//     按进去(或你手动按进去)后不再按 → 想走时不会被按回去；
//     点了 1.5 秒还没进对应状态(FIX 12 / CURE 14 / OPEN_DOOR 24)算没按上，可再按
//   - 任意两次自动点击至少隔 3 秒
//   - 同时几个都能点：修机 > 开门 > 治疗，同类取近的
// 日志前缀 [自动交互]：每次点击一行(带状态列表/夹角/监管距离/进度)；有候选但被"不是只在跑步"挡住时，状态列表变了记一行
// ============================================================================

#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cmath>
#include <thread>
#include <atomic>
#include <unistd.h>
#include "PyCore.h"
#include "PySelf.h"
#include "AutoQte.h"
#include "AutoDrinker.h"
#include "GameCtx.h"

extern float matrix[16];
extern float px, py;
extern float dist_scale;   // draw_Gui.cpp：1 米 = 11.886 游戏单位

namespace AutoInteract {

// ---- 界面配置(渲染线程写、工作线程读) ----
static bool  enabled = false;
static bool  show_touch_point = false;
static float prog_max = 90.f;            // 密码机进度 > 这个值不自动修
// 密码机 'ui' 挂点高度：游戏在"到挂点三维距离 ≤ 30(inter_dis)"时才让按，2026-12-02 日志里那一刻离机器中心水平 26~27 单位，
// 挂点在正上方(用户确认) → √(30² − 27²) ≈ 13。原先猜的 15 偏高，点歪了一半
static float gen_height = 13.f;
static float switch_height = 12.f;       // 大门开关 'ui' 挂点高度(先验，上机对)
static float off_x = 0.f, off_y = 0.f;   // 屏幕像素微调
static int   hold_ms = 40;
static int   jitter_px = 10;

static const float HUNTER_MIN_M  = 4.f;
static const int   COOLDOWN_MS   = 3000;
static float max_angle_deg = 60.f;         // 朝目标跑的最大夹角(界面 30~120°)
static const int   CONFIRM_MS    = 1500;
static const int   VEL_WINDOW_MS = 150;
static const float MIN_MOVE      = 2.f;    // 窗口内至少移动这么多(游戏单位)才算有方向
static const int   POLL_US       = 16000;
static const float REARM_DIST    = 50.f;   // 离目标超过这么远(游戏单位，= 按钮 show_dis，约 4.2 米)且按钮不亮，才算离开

static const int ST_RUN = 5, ST_HEALTHY = 8, ST_HURT = 9;

enum Kind { K_FIX = 0, K_DOOR = 1, K_CURE = 2, K_N = 3 };   // 顺序 = 优先级
static const int   KIND_IDX[K_N]   = {4, 5, 11};             // BATTLE_INTER_UI_INDEX
static const int   KIND_STATE[K_N] = {12, 24, 14};           // CIVILIAN_STATE.FIX / OPEN_DOOR / CURE
static const int   KIND_UTYPE[K_N] = {3, 12, 2};             // units_by_type 键
static const char *KIND_CN[K_N]    = {"修机", "开门", "治疗"};
static const char *KIND_EN[K_N]    = {"Fix", "Door", "Cure"};

// ---- 发布给渲染线程(显示触摸点) ----
static const int MAX_BTN = 16;
struct Btn {
    int kind; int64_t uid; uint64_t scene;
    bool on;          // 游戏判定可点
    int  arm;         // 0 = 待按、1 = 已按过(等按钮消失)、2 = 刚点完等确认
    bool sel;         // 本轮选中
};
struct View { bool active; int n; Btn b[MAX_BTN]; };
static View g_view[2];
static std::atomic<int> g_view_active{0};
static inline View view() { return g_view[g_view_active.load()]; }

static char g_status[160] = "";
static inline const char *status_text() { return g_status[0] ? g_status : T("未开启", "off"); }

using AutoQte::now_us;
static void log_line(const char *s) { printf("[自动交互] %s\n", s); fflush(stdout); }

// 挂点世界坐标(场景坐标序 X / 高度 / Y)。队友用调酒师那套(模型文件值)；密码机/开关 = 位置 + 高度 × 模型 Y 轴
static bool socket_world(int kind, uint64_t scene, float out[3])
{
    if (kind == K_CURE) return AutoDrinker::socket_world(scene, out);
    uint64_t c = SceneLayout::coor(scene);
    float b[13];
    if (!c || !vm_readv(c + 0x78, b, sizeof(b))) return false;
    const float *pos = b + 10;
    if (!std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2]) || (pos[0] == 0 && pos[2] == 0)) return false;
    const float h = kind == K_FIX ? gen_height : switch_height;
    bool rot_ok = true;
    for (int i = 3; i < 6; i++) if (!std::isfinite(b[i]) || fabsf(b[i]) > 10.f) rot_ok = false;
    float ylen = rot_ok ? sqrtf(b[3] * b[3] + b[4] * b[4] + b[5] * b[5]) : 0.f;
    if (!(ylen > 0.1f && ylen < 10.f)) rot_ok = false;
    for (int k = 0; k < 3; k++) out[k] = rot_ok ? pos[k] + h * b[3 + k] : pos[k] + (k == 1 ? h : 0.f);
    return true;
}

// 屏幕点击位置(叠加层坐标 = 触摸坐标)
static bool tap_point(const float *mtx, float hx, float hy, const float p[3], float &sx, float &sy)
{
    float w = mtx[3] * p[0] + mtx[7] * p[1] + mtx[11] * p[2] + mtx[15];
    if (!(w > 0.01f)) return false;
    sx = hx + (mtx[0] * p[0] + mtx[4] * p[1] + mtx[8] * p[2] + mtx[12]) / w * hx + off_x;
    sy = hy - (mtx[1] * p[0] + mtx[5] * p[1] + mtx[9] * p[2] + mtx[13]) / w * hy + off_y;
    return std::isfinite(sx) && std::isfinite(sy);
}

// inter_widget_info 里 4/5/11 三种按钮
struct Raw { int kind; int64_t uid; bool vis, on; };
static bool read_buttons(Raw *out, int cap, int &n, const char *&why)
{
    static thread_local int64_t i_iwi = -1;
    n = 0;
    uint64_t bd = AutoQte::battle_dict(why, false);
    if (!bd) return false;
    uint64_t s = AutoQte::slot_of(bd, i_iwi, "inter_widget_info");
    if (!s) { bd = AutoQte::battle_dict(why, true); s = bd ? AutoQte::slot_of(bd, i_iwi, "inter_widget_info") : 0; }
    if (!s) { if (bd) why = T("UIBattle 上没有 inter_widget_info", "no inter_widget_info on UIBattle"); return false; }
    uint64_t d = getPtr64(s);
    if (!PyCore::is_obj(d) || getPtr64(d + 8) != PyRoot::g_dict_type) { why = T("inter_widget_info 不是 dict", "inter_widget_info not a dict"); return false; }
    PyCore::Dict k;
    if (!PyCore::read_dict(d, k)) { why = T("inter_widget_info 读不出", "inter_widget_info unreadable"); return false; }
    if (k.n_entries > 512) { why = "inter_widget_info too big"; return false; }
    for (int64_t i = 0; i < k.n_entries && n < cap; i++) {
        uint64_t kp = getPtr64(PyCore::key_slot(k, i));
        if (!PyCore::is_obj(kp)) continue;
        char key[40];
        if (!PyCore::read_str(kp, key, sizeof(key))) continue;
        int idx = 0; long long uid = 0;
        if (sscanf(key, "%d|%lld", &idx, &uid) != 2 || uid <= 0) continue;
        int kind = -1;
        for (int j = 0; j < K_N; j++) if (KIND_IDX[j] == idx) kind = j;
        if (kind < 0) continue;
        int64_t ln = 0; uint64_t items = 0;
        if (!PyCore::read_list(getPtr64(PyCore::value_slot(k, i)), ln, items) || ln < 5) continue;
        bool vis = getPtr64(items + 3 * 8) == PyRoot::g_true;
        bool on  = getPtr64(items + 4 * 8) == PyRoot::g_true;
        out[n++] = {kind, (int64_t)uid, vis, vis && on};
    }
    why = "";
    return true;
}

// 自己的状态列表(state_machine._state)
static bool read_states(uint64_t gu, int *st, int &n)
{
    static thread_local int64_t i_sm = -1, i_state = -1;
    n = 0;
    PyCore::InstView v, sv;
    bool ok = false;
    if (!PyCore::inst_view(gu, v)) return false;
    uint64_t sm = PyCore::inst_attr(v, i_sm, "state_machine", ok);
    if (!ok || !PyCore::inst_view(sm, sv)) return false;
    uint64_t lst = PyCore::inst_attr(sv, i_state, "_state", ok);
    int64_t ln = 0; uint64_t items = 0;
    if (!ok || !PyCore::read_list(lst, ln, items) || ln < 0 || ln > 16) return false;
    for (int64_t i = 0; i < ln; i++) {
        int64_t s = 0;
        if (!PyCore::read_int(getPtr64(items + i * 8), s)) return false;
        st[n++] = (int)s;
    }
    return true;
}

static void states_str(const int *st, int n, char *buf, size_t cap)
{
    size_t o = 0; buf[0] = 0;
    for (int i = 0; i < n && o + 8 < cap; i++) o += snprintf(buf + o, cap - o, i ? ",%d" : "%d", st[i]);
}

static void thread_main()
{
    uint32_t rng = (uint32_t)now_us() | 1;

    // 目标单位(uid -> 实例 / 场景对象)，500ms 一刷
    struct Unit { int kind; int64_t uid; uint64_t obj, scene; };
    static const int MAX_UNIT = 48;
    Unit units[MAX_UNIT]; int un = 0;
    int64_t list_ms = -100000;
    uint64_t last_um = 0;

    // 每个按钮(种类+目标)的"这次亮起按没按过"
    struct Track { int kind; int64_t uid; int arm; int64_t tap_ms; bool seen; };
    static const int MAX_TRACK = 32;
    Track tr[MAX_TRACK]; int tn = 0;

    // 自己的位置历史(算移动方向)
    struct Pos { int64_t t; float x, z; };
    static const int HIST = 32;
    Pos hist[HIST]; int hn = 0, hi = 0;

    int64_t last_tap_ms = -100000;
    char last_block_states[64] = "";

    // 注意：这里不清 tr(按过的记录)。偶发读失败就清会把"已按过"忘掉，回来又按一次；只在换局(unit_mgr 变)时清
    auto publish_off = [&](const char *st) {
        snprintf(g_status, sizeof(g_status), "%s", st);
        hn = 0;
        if (g_view[g_view_active.load()].active) {
            int w = 1 - g_view_active.load();
            memset(&g_view[w], 0, sizeof(View));
            g_view_active.store(w);
        }
    };
    auto fail = [&](const char *why, int sleep_ms) { publish_off(why); usleep(sleep_ms * 1000); };

    while (true) {
        if (!enabled && !show_touch_point) { fail(T("未开启", "off"), 200); continue; }
        if (!PyRoot::g_ready.load()) { fail(T("Python 层未就绪", "Python not ready"), 200); continue; }
        {   // 场合：经典局 + 能操作的求生者
            const GameCtx::Ctx gc = GameCtx::get();
            if (!(gc.classic() && gc.survivor())) { fail(T("不是经典局求生者", "not a survivor in a classic match"), 300); continue; }
        }
        const char *why = "";
        uint64_t md = PyCore::game_kernel_dict(why);
        if (!md) { fail(why, 300); continue; }

        // ---- 自己：GK.g_unit ----
        static thread_local int64_t h_gunit = -1, i_uid = -1, i_model = -1;
        h_gunit = PyCore::find_key(md, "g_unit", h_gunit);
        uint64_t gu = h_gunit >= 0 ? PyCore::get_attr(md, h_gunit) : 0;
        int64_t my_uid = 0;
        if (!PyCore::is_obj(gu) || !PyCore::read_int(AutoDrinker::attr(gu, i_uid, "uid"), my_uid)) { fail(T("读不到自己(不在局内?)", "self unreadable (not in match?)"), 300); continue; }
        uint64_t my_scene = PyCore::get_scene_obj(AutoDrinker::attr(gu, i_model, "model"));
        float me[3];
        if (!my_scene || !AutoDrinker::scene_pos(my_scene, me)) { fail(T("自身坐标读不到", "self position unreadable"), 100); continue; }
        int st[16], sn = 0;
        bool st_ok = read_states(gu, st, sn);

        const int64_t tms = now_us() / 1000;
        hist[hi] = {tms, me[0], me[2]}; hi = (hi + 1) % HIST; if (hn < HIST) hn++;

        // ---- 按钮 ----
        Raw raw[MAX_BTN]; int rn = 0;
        if (!read_buttons(raw, MAX_BTN, rn, why)) { fail(why, 300); continue; }

        // ---- 目标单位列表 ----
        static thread_local int64_t h_um = -1, h_ubt = -1;
        h_um = PyCore::find_key(md, "unit_mgr", h_um);
        uint64_t um = h_um >= 0 ? PyCore::get_attr(md, h_um) : 0;
        if (um != last_um) { last_um = um; list_ms = -100000; tn = 0; }
        if (tms - list_ms > 500) {
            list_ms = tms; un = 0;
            uint64_t ud = PyCore::get_inst_dict(um);
            h_ubt = ud ? PyCore::find_key(ud, "units_by_type", h_ubt) : -1;
            uint64_t ubt = h_ubt >= 0 ? PyCore::get_attr(ud, h_ubt) : 0;
            static thread_local int64_t j_uid = -1, j_model = -1;
            for (int kd = 0; kd < K_N && PyCore::is_obj(ubt); kd++) {
                int64_t ln = 0; uint64_t items = 0;
                if (!PyCore::read_list(PyCore::get_type_list(ubt, KIND_UTYPE[kd]), ln, items)) continue;
                for (int64_t i = 0; i < ln && un < MAX_UNIT; i++) {
                    uint64_t u = getPtr64(items + i * 8);
                    if (!PyCore::is_obj(u) || u == gu) continue;
                    int64_t uid = 0;
                    if (!PyCore::read_int(AutoDrinker::attr(u, j_uid, "uid"), uid) || uid <= 0 || uid == my_uid) continue;
                    units[un++] = {kd, uid, u, PyCore::get_scene_obj(AutoDrinker::attr(u, j_model, "model"))};
                }
            }
        }
        auto find_unit = [&](int kind, int64_t uid) -> const Unit * {
            for (int i = 0; i < un; i++) if (units[i].kind == kind && units[i].uid == uid) return &units[i];
            return nullptr;
        };

        // ---- 按钮亮起/消失：维护"这次亮起按没按过" ----
        // 记录只在"按钮看不见 且 人离目标超过显示范围(show_dis 50)"时删 → 走出范围再回来才重新算。
        // 只看按钮消失不够：修机/治疗中游戏可能把这个按钮藏起来，停下时又亮，会被当成新的一次
        for (int i = 0; i < tn; i++) tr[i].seen = false;
        for (int r = 0; r < rn; r++) {
            if (!raw[r].vis) continue;
            int j = 0;
            for (; j < tn; j++) if (tr[j].kind == raw[r].kind && tr[j].uid == raw[r].uid) break;
            if (j == tn) { if (tn >= MAX_TRACK) continue; tr[tn++] = {raw[r].kind, raw[r].uid, 0, 0, false}; }
            tr[j].seen = true;
        }
        for (int i = 0; i < tn;) {
            bool left = true;                                 // (别叫 far：Windows 头里是宏)
            if (!tr[i].seen) {
                const Unit *u = find_unit(tr[i].kind, tr[i].uid);
                float p[3];
                if (u && u->scene && AutoDrinker::scene_pos(u->scene, p)) {
                    float dx = p[0] - me[0], dy = p[1] - me[1], dz = p[2] - me[2];
                    left = sqrtf(dx * dx + dy * dy + dz * dz) > REARM_DIST;
                }
            }
            if (!tr[i].seen && left) tr[i] = tr[--tn]; else i++;
        }
        bool in_kind_state[K_N] = {false, false, false};
        for (int i = 0; st_ok && i < sn; i++) for (int k = 0; k < K_N; k++) if (st[i] == KIND_STATE[k]) in_kind_state[k] = true;
        for (int i = 0; i < tn; i++) {
            if (in_kind_state[tr[i].kind]) tr[i].arm = 1;   // 已经在修/开门/治疗(自动或手动按进去的)：这次亮起用掉
            else if (tr[i].arm == 2 && st_ok && tms - tr[i].tap_ms > CONFIRM_MS) {   // 状态读不到时不放回去
                char b[96]; snprintf(b, sizeof(b), "%s uid=%lld 点了 %dms 没进状态，可再按", KIND_CN[tr[i].kind], (long long)tr[i].uid, CONFIRM_MS);
                log_line(b);
                tr[i].arm = 0;
            }
        }
        auto track_of = [&](int kind, int64_t uid) -> Track * {
            for (int i = 0; i < tn; i++) if (tr[i].kind == kind && tr[i].uid == uid) return &tr[i];
            return nullptr;
        };

        // ---- 移动方向(近 VEL_WINDOW_MS) ----
        float vx = 0.f, vz = 0.f; bool v_ok = false;
        for (int k = 1; k < hn; k++) {
            const Pos &p = hist[(hi - 1 - k + HIST) % HIST];
            if (tms - p.t >= VEL_WINDOW_MS) {
                vx = me[0] - p.x; vz = me[2] - p.z;
                v_ok = tms - p.t < VEL_WINDOW_MS * 3 && sqrtf(vx * vx + vz * vz) >= MIN_MOVE;
                break;
            }
        }

        // ---- 候选 ----
        View v; memset(&v, 0, sizeof(v)); v.active = true;
        const float ang = max_angle_deg < 30.f ? 30.f : (max_angle_deg > 120.f ? 120.f : max_angle_deg);
        const float min_cos = cosf(ang * 0.01745329f);
        int best = -1; float best_d = 1e9f; float best_cos = 0.f, best_prog = -1.f;
        int n_on = 0, n_angle = 0, n_prog = 0;
        static thread_local int64_t k_prog = -1;
        for (int r = 0; r < rn && v.n < MAX_BTN; r++) {
            if (!raw[r].vis) continue;
            const Unit *u = find_unit(raw[r].kind, raw[r].uid);
            Track *t = track_of(raw[r].kind, raw[r].uid);
            Btn &b = v.b[v.n++];
            b = {raw[r].kind, raw[r].uid, u ? u->scene : 0, raw[r].on, t ? t->arm : 0, false};
            if (!raw[r].on || !t || t->arm != 0 || !u || !u->scene) continue;
            n_on++;
            float tp[3];
            if (!AutoDrinker::scene_pos(u->scene, tp)) continue;
            float dx = tp[0] - me[0], dz = tp[2] - me[2], dl = sqrtf(dx * dx + dz * dz);
            float c = 1.f;
            if (dl > 1.f) {
                if (!v_ok) continue;
                c = (vx * dx + vz * dz) / (sqrtf(vx * vx + vz * vz) * dl);
                if (c < min_cos) continue;
            }
            n_angle++;
            float prog = -1.f;
            if (raw[r].kind == K_FIX) {
                uint64_t ps = AutoDrinker::attr_slot(u->obj, k_prog, "fix_process");
                if (!ps || !PyCore::read_number(ps, prog, -0.5, 100.5) || prog > prog_max) continue;
            }
            n_prog++;
            if (best < 0 || raw[r].kind < v.b[best].kind || (raw[r].kind == v.b[best].kind && dl < best_d)) {
                best = v.n - 1; best_d = dl; best_cos = c; best_prog = prog;
            }
        }
        if (best >= 0) v.b[best].sel = true;
        int w = 1 - g_view_active.load();
        g_view[w] = v;
        g_view_active.store(w);

        if (!enabled) { snprintf(g_status, sizeof(g_status), "%s", T("未开启(只显示触摸点)", "off (touch points only)")); usleep(POLL_US); continue; }
        if (best < 0) {
            snprintf(g_status, sizeof(g_status), "%s",
                     n_on == 0 ? T("待命(没有待按的按钮)", "idle (no pending button)")
                     : n_angle == 0 ? T("有按钮，但没朝着它跑", "button shown, not running toward it")
                     : T("有按钮，但密码机进度超阈值/读不到", "button shown, cipher progress over limit / unreadable"));
            usleep(POLL_US);
            continue;
        }

        // ---- 全局条件：冷却 / 只在跑步 / 监管距离 ----
        if (tms - last_tap_ms < COOLDOWN_MS) { snprintf(g_status, sizeof(g_status), "%s", T("冷却中", "cooling down")); usleep(POLL_US); continue; }
        char sbuf[64]; states_str(st, sn, sbuf, sizeof(sbuf));
        bool run_only = st_ok, has_run = false;
        for (int i = 0; st_ok && i < sn; i++) {
            if (st[i] == ST_RUN) has_run = true;
            else if (st[i] != ST_HEALTHY && st[i] != ST_HURT) run_only = false;
        }
        if (!(run_only && has_run)) {
            if (strcmp(sbuf, last_block_states) != 0) {
                char b[128]; snprintf(b, sizeof(b), "有候选(%s)但不是只在跑步，状态=[%s]%s", KIND_CN[v.b[best].kind], sbuf, st_ok ? "" : " 读不到");
                log_line(b);
                snprintf(last_block_states, sizeof(last_block_states), "%s", sbuf);
            }
            snprintf(g_status, sizeof(g_status), T("不是只在跑步(状态 %s)", "not just running (states %s)"), sbuf);
            usleep(POLL_US);
            continue;
        }
        PySelf::HunterTarget hts[PySelf::MAX_HUNTERS];
        int nh = PySelf::hunter_targets(hts, PySelf::MAX_HUNTERS), nh_ok = 0;
        float hmin = 1e9f;
        for (int i = 0; i < nh; i++) {
            float h[3];
            if (!AutoDrinker::scene_pos(hts[i].obj, h)) continue;
            nh_ok++;
            float d = sqrtf((h[0] - me[0]) * (h[0] - me[0]) + (h[1] - me[1]) * (h[1] - me[1]) + (h[2] - me[2]) * (h[2] - me[2])) / dist_scale;
            if (d < hmin) hmin = d;
        }
        if (nh_ok == 0 || nh_ok < nh) { snprintf(g_status, sizeof(g_status), "%s", T("读不到监管位置", "hunter position unreadable")); usleep(POLL_US); continue; }
        if (hmin <= HUNTER_MIN_M) { snprintf(g_status, sizeof(g_status), T("监管 %.1f 米内，不按", "hunter within %.1fm, holding"), hmin); usleep(POLL_US); continue; }

        // ---- 点击 ----
        const Btn &tb = v.b[best];
        float mtx[16], mtx2[16], hx = px, hy = py;
        bool got = false;
        for (int r = 0; r < 3 && !got; r++) {                    // 渲染线程每帧整块重写矩阵：两次读一样才用
            memcpy(mtx, matrix, sizeof(mtx)); memcpy(mtx2, matrix, sizeof(mtx2));
            got = memcmp(mtx, mtx2, sizeof(mtx)) == 0;
        }
        float sp[3], sx, sy;
        if (!got || !socket_world(tb.kind, tb.scene, sp) || !tap_point(mtx, hx, hy, sp, sx, sy)
            || sx < 0 || sy < 0 || sx > 2.f * hx || sy > 2.f * hy) {
            snprintf(g_status, sizeof(g_status), "%s", T("算不出按钮位置(目标不在屏幕内?)", "can't place the button (target off screen?)"));
            usleep(POLL_US);
            continue;
        }
        if (jitter_px > 0) {
            float ang = AutoQte::frand01(rng) * 6.2831853f, rad = AutoQte::frand01(rng) * (float)jitter_px;
            sx += rad * cosf(ang); sy += rad * sinf(ang);
        }
        int r = Touch::InjectTap(sx, sy, hold_ms < 10 ? 10 : hold_ms);
        last_tap_ms = tms;
        if (Track *t = track_of(tb.kind, tb.uid)) { t->arm = 2; t->tap_ms = tms; }
        {
            char b[200];
            snprintf(b, sizeof(b), "点 %s uid=%lld (%.0f,%.0f) %s 状态=[%s] 夹角=%.0f° 距目标=%.1fm 监管=%.1fm",
                     KIND_CN[tb.kind], (long long)tb.uid, sx, sy, Touch::InjectResultText(r), sbuf,
                     acosf(best_cos > 1.f ? 1.f : best_cos) * 57.29578f, best_d / dist_scale, hmin);
            if (tb.kind == K_FIX) { size_t o = strlen(b); snprintf(b + o, sizeof(b) - o, " 进度=%.1f", best_prog); }
            log_line(b);
        }
        snprintf(g_status, sizeof(g_status), T("已点 %s", "tapped %s"), T(KIND_CN[tb.kind], KIND_EN[tb.kind]));
        usleep(POLL_US);
    }
}

static void start()
{
    static bool started = false;
    if (started) return;
    started = true;
    std::thread(thread_main).detach();
}

} // namespace AutoInteract

#endif
