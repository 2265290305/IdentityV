#ifndef IDV_PY_STIFF_H
#define IDV_PY_STIFF_H
// ============================================================================
// 监管"僵直"识别 + 还剩多久(2026-11-24，先验实现，未上机；看日志「[僵直]」的预计/实际来纠正)
// ============================================================================
// 只认四类(用户定)：空刀后摇 / 收刀·擦刀 / 眩晕 / 小丑火箭冲刺收尾。静态依据见 skill auto-pallet.md 11-19、11-24 两节：
//   unit.state_machine._state(list[int]) = 当前状态；state_dict[状态id] = 状态对象
//   状态对象 .state_enter_time(客户端 enter_state 写、leave_state 置 None)、.st_params(服务端下发的 dict)
//   时长(秒) = (st_params['time'] - start_time) * (1 - start_ratio)；HIT_STUN 带 stun_time 时 = stun_time / 动作速率
// 剩余时间不读游戏钟：本线程看到"进入时刻变了"那一刻起用单调钟倒数；没亲眼看到开头的阶段不算(返回 NONE)，不猜。
// 任何一步读不到 -> NONE -> 盖板走原来的逻辑。只在 AutoPallet 线程里调用。
#include <cstdint>
#include <cstdio>
#include <cmath>
#include "PyCore.h"

namespace PyStiff {

static const int ST_IDLE = 1, ST_MOVE = 2, ST_FLASHED = 33, ST_SKILL_END = 45, ST_CHANNEL = 47, ST_HIT_STUN = 50, ST_PROPHET_STUN = 147;
static const int ST_CATCH = 11;                         // 扛人
static const int ST_MINER_NO_WEAPON = 137;              // 愚人金丢出矿镐、没镐时一直挂着
static const int ST_MAGNET_STUN = 63, ST_CURSE_STUN = 64;   // 磁铁只记日志(结束由服务端 magnet_pole_mgr 管，包里只有它的客户端一半)；诅咒按 time 结束

// 由 pydata skill / skill_state_fix / skill_state_table 生成：普攻(skill_type 1 / 756)链里 state=45、移动 0、砸晕 4 的阶段。
// FINAL = 后面没有下一段(空刀后摇、擦刀)；MID = 后面还接一段(收刀)。2993/2996(奏鸣曲空刀，能走)不在表里
static const int FINAL_IDS[] = {
    1002, 1003, 1006, 1100, 1102, 1103, 1106, 1132, 1133, 1136, 1202, 1203, 1206, 1212,
    1213, 1215, 1402, 1403, 1406, 1502, 1503, 1506, 1602, 1603, 1606, 1610, 1702, 1703,
    1706, 1852, 1853, 1856, 1862, 1863, 1866, 1883, 1884, 1902, 1903, 1906, 2102, 2106,
    2113, 2115, 2302, 2303, 2306, 2400, 2402, 2403, 2406, 2502, 2503, 2506, 2542, 2602,
    2603, 2606, 2619, 2702, 2703, 2706, 2802, 2803, 2806, 2821, 2902, 2903, 2906, 2917,
    2983, 2992, 3302, 3303, 3306, 3622, 3623, 3626, 3802, 3803, 3806, 3825, 4003, 4006,
    4026, 10102, 10103, 10106, 10252, 10253, 10256, 12502, 12503, 12506, 12602, 12603, 12606, 13309,
    13402, 13403, 13406, 13707, 13708, 13711, 14502, 14503, 14506, 14702, 14703, 14706, 15102, 15103,
    15106, 15302, 15311, 15314,
};
static const int MID_IDS[] = {
    1007, 1008, 1107, 1108, 1137, 1138, 1207, 1208, 1216, 1217, 1407, 1408, 1507, 1508,
    1607, 1608, 1707, 1708, 1857, 1858, 1867, 1868, 1907, 1908, 2107, 2108, 2307, 2308,
    2407, 2408, 2507, 2508, 2607, 2608, 2707, 2708, 2807, 2808, 2907, 2908, 2997, 2998,
    3307, 3308, 3627, 3628, 3807, 3808, 4007, 4008, 10107, 10108, 10257, 10258, 12507, 12508,
    12607, 12608, 13407, 13408, 13712, 13713, 14507, 14508, 14708, 15107, 15108, 15315, 15316,
};
// 小丑冲刺收尾 skill_type 103 SAW_STOP(state=47)
static const int SAW_IDS[] = {
    1313, 1314, 1315, 1323, 1324, 1325, 1353, 1354, 1355,
};

enum Kind { NONE = 0, MID = 1, FINAL = 2 };
struct Result { Kind kind; float remain_ms; int state, skill; };

struct Track {
    uint64_t inst = 0;
    int64_t  ok_ms = 0;            // 上一次整套读成功的时刻(判断"亲眼看到开头")
    int      state = 0, skill = 0; // 当前跟踪的僵直阶段，state=0 = 没有
    double   enter = 0;
    int64_t  t0 = 0;
    float    dur_ms = -1.f;        // <0 = 不知道
    bool     seen_start = false;
    uint64_t sm = 0;               // state_dict 里状态对象的缓存(对象随 state_machine 存在)，2 秒过期
    int      c_id[8]; uint64_t c_obj[8]; int c_n = 0; int64_t c_ms = 0;
};
static Track g_tracks[4];
static int64_t g_i_sm = -1, g_i_state = -1, g_i_dict = -1, g_i_enter = -1, g_i_stp = -1;
static int g_log_left = 300;

static bool in_table(const int *t, int n, int v)
{
    for (int i = 0; i < n; i++) if (t[i] == v) return true;
    return false;
}
#define PYSTIFF_IN(t, v) in_table(t, (int)(sizeof(t) / sizeof(t[0])), v)

static Track &track_of(uint64_t inst, int64_t now)
{
    Track *old = &g_tracks[0];
    for (Track &k : g_tracks) {
        if (k.inst == inst) return k;
        if (k.ok_ms < old->ok_ms) old = &k;
    }
    *old = Track();
    old->inst = inst;
    (void)now;
    return *old;
}

// float 对象读成 double：游戏时间可能是 1e9 量级，float 精度不够分辨两次进入
static bool read_f64(uint64_t slot, double &out)
{
    uint64_t vp = getPtr64(slot);
    uint8_t b[24];
    if (!PyCore::is_obj(vp) || !vm_readv(vp, b, 24) || getPtr64(slot) != vp) return false;
    int64_t rc = 0; memcpy(&rc, b, 8);
    uint64_t tp = 0; memcpy(&tp, b + 8, 8); tp &= 0x00FFFFFFFFFFFFFFULL;
    if (rc <= 0 || tp != PyRoot::g_float_type) return false;
    memcpy(&out, b + 16, 8);
    return std::isfinite(out);
}

static uint64_t state_obj(Track &k, uint64_t sm, uint64_t sd, int id, int64_t now)
{
    if (k.sm != sm || now - k.c_ms > 2000) { k.sm = sm; k.c_n = 0; k.c_ms = now; }
    for (int i = 0; i < k.c_n; i++) if (k.c_id[i] == id) return k.c_obj[i];
    uint64_t o = PyCore::get_type_list(sd, id);        // dict(int -> 对象)，跟 units_by_type 同一种查法
    if (PyCore::is_obj(o) && k.c_n < 8) { k.c_id[k.c_n] = id; k.c_obj[k.c_n++] = o; }
    return o;
}

// st_params 里取数字；没有这个键 / 不是数字返回 false
static bool param_num(const PyCore::Dict &p, const char *name, float &out, double lo, double hi)
{
    int64_t i = PyCore::find_key_in(p, name, -1);
    return i >= 0 && PyCore::read_number(PyCore::value_slot(p, i), out, lo, hi);
}

// 阶段时长(毫秒)，读不到返回 -1
static float phase_ms(int state, const PyCore::Dict &p)
{
    float stun = 0.f;
    if (state == ST_HIT_STUN && param_num(p, "stun_time", stun, 0.1, 20.0)) {
        float fr = 1.f, ar = 1.f;                      // 服务端 stun_time / get_action_rate()；final_rate = ori_anim_rate × 它
        if (param_num(p, "final_rate", fr, 0.05, 20.0)) {
            if (!param_num(p, "ori_anim_rate", ar, 0.05, 20.0)) ar = 1.f;
            float r = fr / ar;
            if (r > 0.3f && r < 3.f) stun /= r;
        }
        return stun * 1000.f;
    }
    if (state == ST_MAGNET_STUN && param_num(p, "stun_time", stun, 0.1, 20.0)) return stun * 1000.f;   // 游戏自己上报控制时长也是 stun_time 优先、没有才用 time
    int64_t ie = PyCore::find_key_in(p, "end_with_action", -1);
    if (ie >= 0 && getPtr64(PyCore::value_slot(p, ie)) == PyRoot::g_false) return -1.f;   // 不按动作时长结束
    float time = 0.f, st = 0.f, sr = 0.f;
    if (!param_num(p, "time", time, 0.1, 20.0)) return -1.f;      // -1 = 循环动作，没有时长
    param_num(p, "start_time", st, 0.0, 20.0);
    param_num(p, "start_ratio", sr, 0.0, 1.0);
    float ms = (time - st) * (1.f - sr) * 1000.f;
    return ms > 100.f ? ms : -1.f;
}

static void end_phase(Track &k, int64_t now)
{
    if (k.state && k.seen_start && g_log_left > 0) {
        g_log_left--;
        printf("[僵直] 阶段结束 状态=%d 技能=%d 预计=%.0fms 实际=%lldms\n", k.state, k.skill, k.dur_ms, (long long)(now - k.t0));
        fflush(stdout);
    }
    k.state = 0;
}

// 监管当前的状态列表(state_machine._state)，返回个数，读不到返回 -1。给放板结果判定用(找 18/24 被板砸中)
static int read_states(uint64_t inst, int *out, int cap)
{
    if (!PyCore::is_obj(inst)) return -1;
    PyCore::InstView v, sv;
    bool ok = false;
    if (!PyCore::inst_view(inst, v)) return -1;
    uint64_t sm = PyCore::inst_attr(v, g_i_sm, "state_machine", ok);
    if (!ok || !PyCore::inst_view(sm, sv)) return -1;
    uint64_t lst = PyCore::inst_attr(sv, g_i_state, "_state", ok);
    int64_t n = 0; uint64_t items = 0;
    if (!ok || !PyCore::read_list(lst, n, items) || n < 0 || n > 8) return -1;
    int m = 0;
    for (int64_t i = 0; i < n && m < cap; i++) {
        int64_t s = 0;
        if (!PyCore::read_int(getPtr64(items + i * 8), s)) return -1;
        out[m++] = (int)s;
    }
    return m;
}

// 读这个监管(PySelf 的 unit 实例)现在是不是四类僵直、还剩多久
static Result update(uint64_t inst, int64_t now)
{
    Result res = {NONE, -1.f, 0, 0};
    if (!PyCore::is_obj(inst)) return res;
    Track &k = track_of(inst, now);
    PyCore::InstView v, sv;
    bool ok = false;
    if (!PyCore::inst_view(inst, v)) return res;
    uint64_t sm = PyCore::inst_attr(v, g_i_sm, "state_machine", ok);
    if (!ok || !PyCore::inst_view(sm, sv)) return res;
    uint64_t lst = PyCore::inst_attr(sv, g_i_state, "_state", ok);
    int64_t n = 0; uint64_t items = 0;
    if (!ok || !PyCore::read_list(lst, n, items) || n < 1 || n > 8) return res;

    int stiff = 0;
    bool carry = false, no_pick = false;
    for (int64_t i = 0; i < n; i++) {
        int64_t s = 0;
        if (!PyCore::read_int(getPtr64(items + i * 8), s)) return res;
        if (s == ST_IDLE || s == ST_MOVE) continue;
        if (s == ST_CATCH) { carry = true; continue; }
        if (s == ST_MINER_NO_WEAPON) { no_pick = true; continue; }   // 并存，不影响僵直(砸晕列 5)
        bool cand = s == ST_FLASHED || s == ST_HIT_STUN || s == ST_PROPHET_STUN || s == ST_MAGNET_STUN || s == ST_CURSE_STUN || s == ST_SKILL_END || s == ST_CHANNEL;
        if (!cand || stiff) { stiff = -1; break; }      // 别的状态并存(扛人/翻窗/…)或两个僵直叠着：不认
        stiff = (int)s;
    }
    // 扛人 + 后摇 = 正常僵直(用户定)：砸中走 set_state_in_catch_panel，CATCH 和表里全部后摇对 HIT_BY_PANEL_CARRY 都是 VALID
    if (carry && (stiff != ST_SKILL_END || no_pick)) stiff = -1;   // 没镐 + 扛人：137 对 HIT_BY_PANEL_CARRY 是 0，白砸
    const bool fresh = k.ok_ms && now - k.ok_ms <= 60;   // 上一轮也读成功了：这一轮新出现的阶段就是刚开始
    if (stiff <= 0) { k.ok_ms = now; end_phase(k, now); return res; }

    uint64_t sd = PyCore::inst_attr(sv, g_i_dict, "state_dict", ok);
    if (!ok) return res;
    uint64_t so = state_obj(k, sm, sd, stiff, now);
    PyCore::InstView ov;
    if (!PyCore::inst_view(so, ov)) return res;
    PyCore::inst_attr(ov, g_i_enter, "state_enter_time", ok);
    double enter = 0;
    if (!ok || !read_f64(PyCore::inst_value_slot(ov, g_i_enter), enter)) return res;   // None = 刚离开

    if (stiff != k.state || enter != k.enter) {
        end_phase(k, now);
        uint64_t sp = PyCore::inst_attr(ov, g_i_stp, "st_params", ok);
        PyCore::Dict p;
        if (!ok || !PyCore::is_obj(sp) || getPtr64(sp + 8) != PyRoot::g_dict_type || !PyCore::read_dict(sp, p)) return res;
        int64_t skill = 0;
        if (stiff == ST_SKILL_END || stiff == ST_CHANNEL) {
            int64_t ix = PyCore::find_key_in(p, "skill_id", -1);
            if (ix < 0 || !PyCore::read_int(getPtr64(PyCore::value_slot(p, ix)), skill)) return res;
        }
        float dur = phase_ms(stiff, p);
        double enter2 = 0;
        if (!read_f64(PyCore::inst_value_slot(ov, g_i_enter), enter2) || enter2 != enter) return res;   // 读到一半换阶段了
        k.state = stiff; k.skill = (int)skill; k.enter = enter; k.t0 = now; k.dur_ms = dur; k.seen_start = fresh;
        if (g_log_left > 0) {
            g_log_left--;
            printf("[僵直] 进入 状态=%d 技能=%d 预计=%.0fms 看到开头=%d\n", stiff, (int)skill, dur, (int)fresh);
            fflush(stdout);
        }
    }
    k.ok_ms = now;                                      // 整套读成功才算：中途失败过，下一个新阶段就不当"看到开头"
    res.state = k.state; res.skill = k.skill;
    bool fin = true, mid = false;
    if (k.state == ST_SKILL_END) { mid = PYSTIFF_IN(MID_IDS, k.skill); fin = PYSTIFF_IN(FINAL_IDS, k.skill); }
    else if (k.state == ST_CHANNEL) fin = PYSTIFF_IN(SAW_IDS, k.skill);
    if (mid) { res.kind = MID; return res; }
    if (k.state == ST_MAGNET_STUN) return res;          // 只记「预计/实际」，走原逻辑
    if (!fin || !k.seen_start || k.dur_ms < 0.f) return res;
    res.kind = FINAL;
    res.remain_ms = k.dur_ms - (float)(now - k.t0);
    return res;
}

} // namespace PyStiff
#endif
