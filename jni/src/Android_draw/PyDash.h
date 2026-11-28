#ifndef IDV_PY_DASH_H
#define IDV_PY_DASH_H
// ============================================================================
// 红蝶 刹那生灭 / 鹿头 链爪钩墙飞行：识别阶段 + 读目标点 + 按游戏规则推路线(2026-11-28 静态先验，未上机；看日志「[冲刺]」纠正)
// ============================================================================
// 读法同 PyStiff.h：unit.state_machine._state 里有 47(SKILL_CHANNEL)时，state_dict[47].st_params['skill_id'] 就是当前技能阶段，
// state_enter_time 变了 = 新的一段。只在自动盖板线程里调用。
//
// 鹿头(skill 1415/1425/1455 = hit_collision_chain，钩子打中墙后被拉过去)：服务端 LSkillClaspStop.tick_when_hit_col 每 33ms：
//   位置 = 钩中点 − 朝向 × min(剩余距离, z(τ))，z = 配表 chain_socket_track['recycle_collision_chain'] 链尖到他的距离，
//   动作 1.6 倍速播放；高度不变；撞到东西就停。钩中点 = 服务端 get_hit_col_skill_args 里的 hit_pos(tuple)，
//   客户端 VSkillClaspStop.cast 从技能参数取它。先读 st_params['hit_pos']，读不到读 skill_dict[技能].hit_pos(vector)。
//   ⚠ z(τ) 从哪一刻开始数(hit_collision_chain 先播 100 动作毫秒)是推断，CHAIN_START_MS，看日志「实际开始移动」纠正
// 红蝶(1612 普通 / 1617、1618 强化 = 刹那生灭)：SkillMouthDash.dash_to_target 每帧朝目标直线飞，不做碰撞，
//   飞到离目标 24 内结束、落点 ≈ 目标前 10。速度 = speed_real × buff：般若相 base_speed 54(1611 arg12)，
//   buff 1601 速度倍率 3.0(1612)、1603 5.0(1617/1618)，加算叠加(MoveSpeedMgr._get_buff_speed_scale) ⇒ 162 / 270 单位/秒。
//   目标 = st_params['dash_target'](uid)；是我就用我的位置，否则读 skill_dict[技能]._target.position
// ============================================================================
#include <cstdint>
#include <cstdio>
#include <cmath>
#include "PyCore.h"
#include "PySelf.h"
#include "PyStiff.h"
#include "WaxAim.h"          // 服务端静态碰撞网格(ColMesh / load_col_into / scene_hit_in)

namespace PyDash {

// CHAIN_THROW = 鹿头出钩(1413/1423/1453 cast_chain)：钩子还在飞，用碰撞网格沿出钩方向打射线判"会不会钩中墙、钩在多远"，
// 服务端 LSkillClaspThrow.tick_clasp 就是这么判的(hit_by_ray_offset_new，静态场景)，墙是死的所以能提前算准；钩不钩得到人算不准(不管)。
// 从 1415 才开始算来不及：11-28 上机看到 1415 后 162ms 他就进区了，W≈200
enum Kind { NONE = 0, BUTTERFLY = 1, CHAIN = 2, CHAIN_THROW = 3 };

static const int ST_CHANNEL = 47;
static const int BUTTERFLY_IDS[] = {1612, 1617, 1618};
static const int CHAIN_IDS[]     = {1415, 1425, 1455};
static const int THROW_IDS[]     = {1413, 1423, 1453};

// ---- 出钩：配表 1413 c_actions ('0','cast_chain',1.6) ('357','extend_chain',1.6)；extend_chain 链尖 z 0→333.3 动作毫秒 33.26→208.02(近似匀速)，
// 链长 max_dis = int(208.02)；超过还没碰到 = 空钩(1416)。链尖高度约 +10.9。服务端每 tick 往前多看 1/30 秒(tick_clasp(now+1/30))
static float       THROW_EXT_START_MS = 357.f;   // ⚠ 357 按真实毫秒理解(11-28 那次 1413 持续 552ms ≈ 357 + 208/… 钩在最远处)，看日志「出钩 实际」纠正
static const float THROW_Z0 = 33.26f, THROW_Z_PER_ANIM_MS = (208.02f - 33.26f) / 333.3f;
static const float THROW_MAX = 208.f, THROW_H = 10.9f, THROW_LOOKAHEAD_MS = 16.f, THROW_RAY_R = 1.f;

static WaxAim::ColMesh g_mesh;                 // 盖板线程自己的一份(WaxAim 那份只给蜡像师线程)
static char    g_mesh_status[96] = "";
static int     g_mesh_scene = -2;      // -2 = 还没试过

// ---- 游戏常数(配表/代码原值) ----
static const float CHAIN_ANIM_RATE  = 1.6f;      // 1415 c_actions 'hit_collision_chain'/'recycle_collision_chain' 的播放倍速
static float       CHAIN_START_MS   = 62.f;      // 进 1415 后多久开始播收链(hit_collision_chain 100 动作毫秒 / 1.6)，推断
static const float CHAIN_MIN_Z      = 6.f;       // 收链末尾 z 会到负数，但人会被墙挡住；最近只算到钩中点前这么远
static const float BUTTERFLY_BASE   = 54.f;      // 般若相 base_speed
static const float BUTTERFLY_STOP   = 10.f;      // 落点在目标前 dash_force_stop_dis
// 收链轨迹：(动作毫秒, 链尖到他的距离)，配表 chain_socket_track[1]['recycle_collision_chain']['hit'] 的 z 分量
static const float CHAIN_Z[][2] = {
    {0.0f, 208.48f}, {33.3f, 208.51f}, {66.7f, 208.47f}, {100.0f, 208.28f}, {133.3f, 201.32f}, {166.7f, 193.74f},
    {200.0f, 184.49f}, {233.3f, 154.88f}, {266.7f, 138.35f}, {300.0f, 116.90f}, {333.3f, 82.40f}, {366.7f, 67.53f},
    {400.0f, 54.64f}, {433.3f, 32.95f}, {466.7f, 24.68f}, {500.0f, 16.66f}, {533.3f, 11.70f}, {566.7f, 11.70f},
};
static const int CHAIN_Z_N = sizeof(CHAIN_Z) / sizeof(CHAIN_Z[0]);

struct Event {
    Kind    kind = NONE;
    int     skill = 0;
    int64_t seen_ms = 0;       // 本线程看到这一段开头的时刻(单调钟)
    bool    fresh = false;     // 上一轮也读成功了，这一段确实是刚开始
    float   start[3] = {0, 0, 0};   // 看到开头时监管的位置 {X, Y, 高度}
    bool    start_ok = false;
    float   target[3] = {0, 0, 0};  // 红蝶 = 冲刺目标；鹿头 = 钩中点
    bool    target_ok = false;
    int     target_src = 0;    // 1 st_params  2 技能对象  3 我自己
    int64_t target_uid = -1;
    bool    moved_logged = false;
    bool    why_logged = false;   // 重试 100ms 后还读不到，再记一次原因
    // CHAIN_THROW：射线算出来的钩中距离(-1 = 空钩/算不出)、预计进 1415 的时刻(看到出钩后 ms)、出钩方向
    float   throw_d = -1.f, throw_th = -1.f, throw_f[2] = {0, 0}, throw_raw_f[2] = {0, 0};
};

struct Track {
    uint64_t inst = 0;
    int64_t  ok_ms = 0;
    double   enter = 0;
    Event    ev;
    Event    last_throw;               // 上一段出钩(1415 开始时拿来跟实际对照)
};
static Track g_tracks[4];

static inline bool in_ids(const int *t, int n, int v) { for (int i = 0; i < n; i++) if (t[i] == v) return true; return false; }

static Track &track_of(uint64_t inst)
{
    Track *old = &g_tracks[0];
    for (Track &k : g_tracks) {
        if (k.inst == inst) return k;
        if (k.ok_ms < old->ok_ms) old = &k;
    }
    *old = Track();
    old->inst = inst;
    return *old;
}

// tuple/list(3 个数字) -> {X, Y, 高度}。服务端 vector2tuple 是 (x, 高度, z)
static bool read_seq3(uint64_t slot, float out[3])
{
    uint64_t o = getPtr64(slot);
    if (!PyCore::is_obj(o)) return false;
    int64_t n = 0;
    if (!vm_readv(o + 0x10, &n, 8) || n != 3) return false;
    uint64_t first = getPtr64(o + 0x18);
    uint64_t base;
    if (PyCore::is_obj(first) && (getPtr64(first + 8) == PyRoot::g_float_type || getPtr64(first + 8) == PyRoot::g_int_type))
        base = o + 0x18;                                // tuple：元素指针直接排在对象里
    else if (PyCore::is_obj(first))
        base = first;                                   // list：+0x18 是元素数组
    else
        return false;
    float v[3];
    for (int i = 0; i < 3; i++) if (!PyCore::read_number(base + i * 8, v[i], -1e5, 1e5)) return false;
    out[0] = v[0]; out[1] = v[2]; out[2] = v[1];
    return true;
}

// math3d.vector(+0x10/+0x14/+0x18 = X/高度/Y) -> {X, Y, 高度}。
// 不能用 PySelf::read_vec3：它要 g_pos_type 已锁定，而锁定只在模仿者模式里发生，经典局里恒读不到(11-28 上机目标全读不到就是这个)。
// 这里只要求 refcount > 0、类型指针合法、三个数有限且不全为 0
static bool read_vec_pos(uint64_t vo, float out[3])
{
    if (!PyCore::is_obj(vo)) return false;
    uint8_t b[0x1c];
    if (!vm_readv(vo, b, sizeof(b))) return false;
    int64_t rc = 0; memcpy(&rc, b, 8);
    uint64_t tp = 0; memcpy(&tp, b + 8, 8); tp &= 0x00FFFFFFFFFFFFFFULL;
    if (rc <= 0 || !PyCore::is_obj(tp) || tp == PyRoot::g_float_type || tp == PyRoot::g_int_type || tp == PyRoot::g_dict_type) return false;
    float r[3]; memcpy(r, b + 0x10, 12);
    for (int k = 0; k < 3; k++) if (!std::isfinite(r[k]) || fabsf(r[k]) > 1e5f) return false;
    if (r[0] == 0.f && r[1] == 0.f && r[2] == 0.f) return false;
    out[0] = r[0]; out[1] = r[2]; out[2] = r[1];
    return true;
}

// 当前场景 id：game_kernel.g_world_mgr.cur_world.scene_id(同 WaxAim::read_scene_id，自己一套序号缓存)
static int read_scene_id()
{
    static int64_t h_wm = -1, h_cw = -1, h_sid = -1;
    const char *why = "";
    uint64_t md = PyCore::game_kernel_dict(why);
    if (!md) return -1;
    h_wm = PyCore::find_key(md, "g_world_mgr", h_wm);
    PyCore::InstView wv, cv;
    bool ok = false;
    if (h_wm < 0 || !PyCore::inst_view(PyCore::get_attr(md, h_wm), wv)) return -1;
    uint64_t cw = PyCore::inst_attr(wv, h_cw, "cur_world", ok);
    if (!ok || !PyCore::inst_view(cw, cv)) return -1;
    uint64_t p = PyCore::inst_attr(cv, h_sid, "scene_id", ok);
    int64_t v = -1;
    return (ok && PyCore::read_int(p, v)) ? (int)v : -1;
}

// 见到鹿头时调：当前图的碰撞网格没加载就加载(解压一次几十毫秒，只在换图后第一次)。只在盖板线程调
static void ensure_mesh()
{
    static int64_t last_try = 0;
    timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t now = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (now - last_try < 2000) return;
    last_try = now;
    int sid = read_scene_id();
    if (sid < 0 || sid == g_mesh_scene) return;
    g_mesh_scene = sid;
    WaxAim::load_col_into(g_mesh, sid, g_mesh_status, sizeof(g_mesh_status));
    printf("[冲刺] 碰撞网格 场景%d %s：%s\n", sid, g_mesh.ok ? "已加载" : "没有", g_mesh_status);
    fflush(stdout);
}
static inline bool mesh_ok() { return g_mesh.ok; }

// 从 O 沿水平方向 (fx,fy) 打链子：返回钩中墙的水平距离，没碰到(空钩)返回 -1。网格坐标 = {X, 高度, Y}
static float throw_ray(const float *H, float fx, float fy)
{
    if (!g_mesh.ok) return -1.f;
    const float STEP = 16.f;
    float h = H[2] + THROW_H;
    for (float d0 = 0.f; d0 < THROW_MAX; d0 += STEP) {
        float d1 = d0 + STEP > THROW_MAX ? THROW_MAX : d0 + STEP;
        float p[3] = {H[0] + fx * d0, h, H[1] + fy * d0};
        float q[3] = {H[0] + fx * d1, h, H[1] + fy * d1};
        float t = WaxAim::scene_hit_in(g_mesh, p, q, THROW_RAY_R);
        if (t >= 0.f) return d0 + (d1 - d0) * t;
    }
    return -1.f;
}

// 场景对象的水平朝向(模型旋转第 3 行 +0x90/+0x98)。人物模型的"前"可能是这一行的反方向，正负号自校准：
// 监管走路时拿实测速度方向比(calib_forward)，1415 读到真钩中点时再比一次；没校准前按 +1
static int g_fwd_vote = 0;                 // >0 = 正，<0 = 反
static inline float fwd_sign() { return g_fwd_vote < 0 ? -1.f : 1.f; }
static bool body_forward_raw(uint64_t body, float &fx, float &fy)
{
    uint64_t coor = body ? SceneLayout::coor(body) : 0;
    float r[3];
    if (coor < 0x5000000000ULL || coor >= 0x8000000000ULL || !vm_readv(coor + 0x90, r, sizeof(r))) return false;
    float len = sqrtf(r[0] * r[0] + r[2] * r[2]);
    if (!std::isfinite(len) || len < 0.3f) return false;
    fx = r[0] / len; fy = r[2] / len;
    return true;
}
static bool body_forward(uint64_t body, float &fx, float &fy)
{
    if (!body_forward_raw(body, fx, fy)) return false;
    fx *= fwd_sign(); fy *= fwd_sign();
    return true;
}
static void vote_forward(float c, const char *src)
{
    if (fabsf(c) < 0.8f) return;
    int before = g_fwd_vote;
    g_fwd_vote += c > 0 ? 1 : -1;
    if (g_fwd_vote > 20) g_fwd_vote = 20;
    if (g_fwd_vote < -20) g_fwd_vote = -20;
    if ((before >= 0) != (g_fwd_vote >= 0) || before == 0) {
        printf("[冲刺] 朝向正负号 %s(来源=%s 余弦=%.2f 票=%d)\n", g_fwd_vote < 0 ? "取反" : "正", src, c, g_fwd_vote);
        fflush(stdout);
    }
}
// 盖板线程每轮调：监管在走(速度 > 3m/s)时，原始 forward 跟速度方向的余弦
static void calib_forward(uint64_t body, float vx, float vy, float mps)
{
    static int64_t last = 0;
    timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t now = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (mps < 3.f || mps > 8.f || now - last < 500) return;    // 走路速度才算(冲刺/传送方向不一定是朝向)
    float fx, fy;
    if (!body_forward_raw(body, fx, fy)) return;
    float v = sqrtf(vx * vx + vy * vy);
    if (v < 1e-3f) return;
    last = now;
    vote_forward((fx * vx + fy * vy) / v, "走路");
}

// 目标读不到时卡在哪一步(日志用)
static char g_why[192] = "";
static void set_why(const char *s) { snprintf(g_why, sizeof(g_why), "%s", s); }

// 对象的类型名(tp_name，类型对象 +0x18)，日志用
static void type_name(uint64_t o, char *out, size_t cap)
{
    out[0] = 0;
    uint64_t tp = PyCore::is_obj(o) ? (getPtr64(o + 8) & 0x00FFFFFFFFFFFFFFULL) : 0;
    uint64_t np = PyCore::is_obj(tp) ? getPtr64(tp + 0x18) : 0;
    if (np && vm_readv(np, out, cap - 1)) out[cap - 1] = 0; else snprintf(out, cap, "?");
    for (size_t i = 0; i < cap && out[i]; i++) if ((unsigned char)out[i] < 0x20 || (unsigned char)out[i] > 0x7e) { out[i] = 0; break; }
}

// st_params 的全部键名(日志用)
static void dict_keys(const PyCore::Dict &p, char *out, size_t cap)
{
    size_t n = 0; out[0] = 0;
    for (int64_t i = 0; i < p.n_entries && n + 2 < cap; i++) {
        char k[40];
        if (!PyCore::read_str(getPtr64(PyCore::key_slot(p, i)), k, sizeof(k))) continue;
        n += snprintf(out + n, cap - n, "%s%s", n ? "," : "", k);
    }
}

// unit.skill_mgr.skill_dict[skill]
static uint64_t skill_obj(uint64_t inst, int skill)
{
    static int64_t i_mgr = -1, i_dict = -1;
    PyCore::InstView v, mv;
    bool ok = false;
    if (!PyCore::inst_view(inst, v)) { set_why("监管实例读不到"); return 0; }
    uint64_t mgr = PyCore::inst_attr(v, i_mgr, "skill_mgr", ok);
    if (!ok) { set_why("监管上没有 skill_mgr"); return 0; }
    if (!PyCore::inst_view(mgr, mv)) { set_why("skill_mgr 的属性表读不到"); return 0; }
    uint64_t sd = PyCore::inst_attr(mv, i_dict, "skill_dict", ok);
    if (!ok) { set_why("skill_mgr 上没有 skill_dict"); return 0; }
    uint64_t so = PyCore::get_type_list(sd, skill);
    if (!PyCore::is_obj(so)) { set_why("skill_dict 里没有这个技能"); return 0; }
    return so;
}

static bool chain_target(uint64_t inst, int skill, const PyCore::Dict *p, Event &e)
{
    if (p) {
        int64_t i = PyCore::find_key_in(*p, "hit_pos", -1);
        if (i >= 0 && read_seq3(PyCore::value_slot(*p, i), e.target)) { e.target_src = 1; return true; }
    }
    static int64_t i_hp = -1;
    PyCore::InstView sv;
    bool ok = false;
    uint64_t so = skill_obj(inst, skill);
    if (!so) return false;
    if (!PyCore::inst_view(so, sv)) { set_why("技能对象的属性表读不到"); return false; }
    uint64_t hp = PyCore::inst_attr(sv, i_hp, "hit_pos", ok);
    if (!ok) { set_why("技能对象上没有 hit_pos"); return false; }
    if (read_vec_pos(hp, e.target)) { e.target_src = 2; return true; }
    if (read_seq3(PyCore::inst_value_slot(sv, i_hp), e.target)) { e.target_src = 2; return true; }   // 万一存的是 tuple
    char tn[48]; type_name(hp, tn, sizeof(tn));
    snprintf(g_why, sizeof(g_why), "技能对象 hit_pos 类型=%s 读不成坐标(vector 类型锁定=%d)", tn, (int)(PySelf::g_pos_type.load() != 0));
    return false;
}

static bool butterfly_target(uint64_t inst, int skill, const PyCore::Dict *p, const float *self_pos, int64_t self_uid, Event &e)
{
    if (p && e.target_uid < 0) {
        int64_t i = PyCore::find_key_in(*p, "dash_target", -1);
        int64_t uid = 0;
        if (i >= 0 && PyCore::read_int(getPtr64(PyCore::value_slot(*p, i)), uid)) e.target_uid = uid;
    }
    if (e.target_uid > 0 && self_uid > 0 && e.target_uid == self_uid && self_pos) {
        e.target[0] = self_pos[0]; e.target[1] = self_pos[1]; e.target[2] = self_pos[2];
        e.target_src = 3;
        return true;
    }
    static int64_t i_tg = -1, i_tuid = -1, i_pos = -1;
    PyCore::InstView sv, tv;
    bool ok = false;
    uint64_t so = skill_obj(inst, skill);
    if (!so) return false;
    if (!PyCore::inst_view(so, sv)) { set_why("技能对象的属性表读不到"); return false; }
    uint64_t tg = PyCore::inst_attr(sv, i_tg, "_target", ok);
    if (!ok) { set_why("技能对象上没有 _target"); return false; }
    if (!PyCore::inst_view(tg, tv)) { char tn[48]; type_name(tg, tn, sizeof(tn)); snprintf(g_why, sizeof(g_why), "_target 属性表读不到(类型=%s)", tn); return false; }
    if (e.target_uid < 0) {                               // 顺便拿目标 uid：是我就用我的位置(更准)
        int64_t uid = 0;
        uint64_t uo = PyCore::inst_attr(tv, i_tuid, "uid", ok);
        if (ok && PyCore::read_int(uo, uid)) {
            e.target_uid = uid;
            if (self_uid > 0 && uid == self_uid && self_pos) {
                e.target[0] = self_pos[0]; e.target[1] = self_pos[1]; e.target[2] = self_pos[2];
                e.target_src = 3;
                return true;
            }
        }
    }
    uint64_t pos = PyCore::inst_attr(tv, i_pos, "position", ok);
    if (!ok) { set_why("_target 上没有 position"); return false; }
    if (read_vec_pos(pos, e.target)) { e.target_src = 2; return true; }
    char tn[48]; type_name(pos, tn, sizeof(tn));
    snprintf(g_why, sizeof(g_why), "_target.position 类型=%s 读不成坐标", tn);
    return false;
}

static const char *kind_name(Kind k)                     // 日志用
{
    return k == BUTTERFLY ? "红蝶刹那生灭" : k == CHAIN ? "鹿头钩墙" : k == CHAIN_THROW ? "鹿头出钩" : "-";
}
static const char *kind_label(Kind k)                    // 界面用
{
    return k == BUTTERFLY ? T("红蝶刹那生灭", "Red Butterfly dash") : k == CHAIN ? T("鹿头钩墙", "Bane chain fly")
         : k == CHAIN_THROW ? T("鹿头出钩", "Bane chain throw") : "-";
}

// 出钩：按当前朝向打链子射线，得钩中点和预计进 1415 的时刻。每轮重算(链子飞行中跟着他的朝向走，ClaspUnit.tick)
static void throw_compute(Event &e, uint64_t body)
{
    e.target_ok = false; e.throw_d = -1.f; e.throw_th = -1.f;
    if (!e.start_ok) return;
    if (!g_mesh.ok) { snprintf(g_why, sizeof(g_why), "没有碰撞网格(%s)", g_mesh_status[0] ? g_mesh_status : "未加载"); return; }
    float fx, fy, rx, ry;
    if (!body_forward_raw(body, rx, ry)) { set_why("鹿头朝向读不到"); return; }
    fx = rx * fwd_sign(); fy = ry * fwd_sign();
    e.throw_raw_f[0] = rx; e.throw_raw_f[1] = ry; e.throw_f[0] = fx; e.throw_f[1] = fy;
    float D = throw_ray(e.start, fx, fy);
    if (D < 0.f) { set_why("空钩(链长内没有墙)"); return; }
    e.throw_d = D;
    float anim = D > THROW_Z0 ? (D - THROW_Z0) / THROW_Z_PER_ANIM_MS : 0.f;
    e.throw_th = THROW_EXT_START_MS + anim / CHAIN_ANIM_RATE - THROW_LOOKAHEAD_MS;
    e.target[0] = e.start[0] + fx * D; e.target[1] = e.start[1] + fy * D; e.target[2] = e.start[2];
    e.target_ok = true;
}

// 1415 读到真钩中点时：跟上一段出钩的预测对照(钩中时刻/距离/方向)，并给朝向正负号投一票
static void compare_throw(Track &k, int64_t now)
{
    const Event &t = k.last_throw, &e = k.ev;
    if (t.kind != CHAIN_THROW || now - t.seen_ms > 2000 || !e.target_ok || !t.start_ok) return;
    float dx = e.target[0] - t.start[0], dy = e.target[1] - t.start[1];
    float D = sqrtf(dx * dx + dy * dy);
    if (D > 1.f) vote_forward((t.throw_raw_f[0] * dx + t.throw_raw_f[1] * dy) / D, "钩中点");
    printf("[冲刺] 出钩 实际 进1415=看到出钩后%lldms(预测%.0f) 钩中距离=%.0f(预测%.0f) 方向余弦=%.2f\n",
           (long long)(e.seen_ms - t.seen_ms), t.throw_th, D, t.throw_d,
           D > 1.f ? (t.throw_f[0] * dx + t.throw_f[1] * dy) / D : 0.f);
    fflush(stdout);
}

// 这个监管(PySelf 的 unit 实例)现在在不在红蝶冲刺 / 鹿头钩墙飞行里。H = 他此刻的位置(场景对象读的)
// 返回的 Event 在整段期间保持(开头那一刻的位置、目标点)；红蝶的目标每轮刷新(目标在动)
static Event update(uint64_t inst, uint64_t body, int64_t now, const float *H, const float *self_pos, int64_t self_uid)
{
    static int64_t i_sm = -1, i_state = -1, i_dict = -1, i_enter = -1, i_stp = -1;
    Event none;
    if (!PyCore::is_obj(inst)) return none;
    Track &k = track_of(inst);
    PyCore::InstView v, sv, ov;
    bool ok = false;
    auto fail = [&]() { return k.ev.kind != NONE ? k.ev : none; };   // 偶发读失败：沿用这一段
    if (!PyCore::inst_view(inst, v)) return fail();
    uint64_t sm = PyCore::inst_attr(v, i_sm, "state_machine", ok);
    if (!ok || !PyCore::inst_view(sm, sv)) return fail();
    uint64_t lst = PyCore::inst_attr(sv, i_state, "_state", ok);
    int64_t n = 0; uint64_t items = 0;
    if (!ok || !PyCore::read_list(lst, n, items) || n < 0 || n > 8) return fail();
    bool has47 = false;
    for (int64_t i = 0; i < n; i++) {
        int64_t s = 0;
        if (!PyCore::read_int(getPtr64(items + i * 8), s)) return fail();
        if (s == ST_CHANNEL) has47 = true;
    }
    const bool fresh = k.ok_ms && now - k.ok_ms <= 60;
    if (!has47) {
        if (k.ev.kind != NONE) { printf("[冲刺] 结束 %s 技能=%d 持续=%lldms\n", kind_name(k.ev.kind), k.ev.skill, (long long)(now - k.ev.seen_ms)); fflush(stdout); }
        k.ev = Event(); k.ok_ms = now; k.enter = 0;
        return none;
    }
    uint64_t sd = PyCore::inst_attr(sv, i_dict, "state_dict", ok);
    if (!ok) return fail();
    uint64_t so = PyCore::get_type_list(sd, ST_CHANNEL);
    if (!PyCore::inst_view(so, ov)) return fail();
    PyCore::inst_attr(ov, i_enter, "state_enter_time", ok);
    double enter = 0;
    if (!ok || !PyStiff::read_f64(PyCore::inst_value_slot(ov, i_enter), enter)) return fail();

    PyCore::Dict p;
    bool p_ok = false;
    auto read_params = [&]() {
        uint64_t sp = PyCore::inst_attr(ov, i_stp, "st_params", ok);
        p_ok = ok && PyCore::is_obj(sp) && getPtr64(sp + 8) == PyRoot::g_dict_type && PyCore::read_dict(sp, p);
        return p_ok;
    };

    if (enter != k.enter) {                               // 新的一段 47
        if (k.ev.kind != NONE) { printf("[冲刺] 结束 %s 技能=%d 持续=%lldms\n", kind_name(k.ev.kind), k.ev.skill, (long long)(now - k.ev.seen_ms)); fflush(stdout); }
        if (k.ev.kind == CHAIN_THROW) k.last_throw = k.ev;
        k.ev = Event();
        k.enter = enter;
        int64_t skill = 0;
        if (!read_params()) { k.enter = 0; return none; }
        int64_t ix = PyCore::find_key_in(p, "skill_id", -1);
        if (ix < 0 || !PyCore::read_int(getPtr64(PyCore::value_slot(p, ix)), skill)) { k.enter = 0; return none; }
        Kind kind = in_ids(BUTTERFLY_IDS, 3, (int)skill) ? BUTTERFLY : in_ids(CHAIN_IDS, 3, (int)skill) ? CHAIN
                  : in_ids(THROW_IDS, 3, (int)skill) ? CHAIN_THROW : NONE;
        k.ok_ms = now;
        if (kind == NONE) return none;                    // 别的技能：记住 enter，这一段不再重读参数
        Event &e = k.ev;
        e.kind = kind; e.skill = (int)skill; e.seen_ms = now; e.fresh = fresh;
        if (H) { e.start[0] = H[0]; e.start[1] = H[1]; e.start[2] = H[2]; e.start_ok = true; }
        g_why[0] = 0;
        if (kind == CHAIN_THROW) {
            throw_compute(e, body);
            printf("[冲刺] 开始 鹿头出钩 技能=%d 看到开头=%d 监管=(%.1f,%.1f,%.1f) 朝向=(%.2f,%.2f) %s 钩中距离=%.0f 预计进1415=%.0fms\n",
                   e.skill, (int)fresh, e.start[0], e.start[1], e.start[2], e.throw_f[0], e.throw_f[1],
                   e.target_ok ? "钩墙" : g_why, e.throw_d, e.throw_th);
            fflush(stdout);
            return e;
        }
        e.target_ok = kind == CHAIN ? chain_target(inst, e.skill, &p, e) : butterfly_target(inst, e.skill, &p, self_pos, self_uid, e);
        printf("[冲刺] 开始 %s 技能=%d 看到开头=%d 监管=(%.1f,%.1f,%.1f) 目标%s=(%.1f,%.1f,%.1f) 来源=%d 目标uid=%lld 我uid=%lld\n",
               kind_name(kind), e.skill, (int)fresh, e.start[0], e.start[1], e.start[2], e.target_ok ? "" : "(读不到)",
               e.target[0], e.target[1], e.target[2], e.target_src, (long long)e.target_uid, (long long)self_uid);
        if (kind == CHAIN && e.target_ok) compare_throw(k, now);
        if (!e.target_ok) {
            char keys[256]; dict_keys(p, keys, sizeof(keys));
            printf("[冲刺]   读不到原因: %s ；st_params 键: %s\n", g_why[0] ? g_why : "-", keys);
        }
        fflush(stdout);
        return e;
    }
    k.ok_ms = now;
    Event &e = k.ev;
    g_why[0] = 0;
    if (e.kind == BUTTERFLY) {                            // 目标在动：每轮刷新
        PyCore::Dict *pp = e.target_uid < 0 && read_params() ? &p : nullptr;
        float old[3] = {e.target[0], e.target[1], e.target[2]};
        if (!butterfly_target(inst, e.skill, pp, self_pos, self_uid, e) && e.target_ok) { e.target[0] = old[0]; e.target[1] = old[1]; e.target[2] = old[2]; }
        else if (!e.target_ok && e.target_src) {
            e.target_ok = true;
            printf("[冲刺] 补读到目标 %s 来源=%d (%.1f,%.1f,%.1f)\n", kind_name(e.kind), e.target_src, e.target[0], e.target[1], e.target[2]);
            fflush(stdout);
        }
    } else if (e.kind == CHAIN && !e.target_ok) {         // 钩中点只读一次，没读到就继续补
        if (chain_target(inst, e.skill, read_params() ? &p : nullptr, e)) {
            e.target_ok = true;
            printf("[冲刺] 补读到钩中点 来源=%d (%.1f,%.1f,%.1f) 晚了%lldms\n", e.target_src, e.target[0], e.target[1], e.target[2], (long long)(now - e.seen_ms));
            fflush(stdout);
            compare_throw(k, now);
        }
    } else if (e.kind == CHAIN_THROW) {                   // 链子跟着他的朝向走：每轮重算，钩墙/空钩翻转或距离变了 8 以上记一行
        float od = e.throw_d;
        throw_compute(e, body);
        if ((od < 0.f) != (e.throw_d < 0.f) || fabsf(od - e.throw_d) > 8.f) {
            printf("[冲刺] 出钩 重算 看到后%lldms 朝向=(%.2f,%.2f) %s 钩中距离=%.0f 预计进1415=%.0fms\n", (long long)(now - e.seen_ms),
                   e.throw_f[0], e.throw_f[1], e.target_ok ? "钩墙" : g_why, e.throw_d, e.throw_th);
            fflush(stdout);
        }
        return e;
    }
    if (e.kind != NONE && !e.target_ok && !e.why_logged && now - e.seen_ms > 100) {
        e.why_logged = true;
        printf("[冲刺]   100ms 后仍读不到目标: %s\n", g_why[0] ? g_why : "-");
        fflush(stdout);
    }
    return e;
}

// ---- 路线：从看到开头起 t 毫秒(服务端时间轴，跟看到开头对齐)时监管在哪 ----
static float chain_z(float anim_ms)
{
    if (anim_ms <= CHAIN_Z[0][0]) return CHAIN_Z[0][1];
    for (int i = 1; i < CHAIN_Z_N; i++)
        if (anim_ms <= CHAIN_Z[i][0]) {
            float r = (anim_ms - CHAIN_Z[i - 1][0]) / (CHAIN_Z[i][0] - CHAIN_Z[i - 1][0]);
            return CHAIN_Z[i - 1][1] + r * (CHAIN_Z[i][1] - CHAIN_Z[i - 1][1]);
        }
    return CHAIN_Z[CHAIN_Z_N - 1][1];
}
static inline float chain_end_ms() { return CHAIN_START_MS + CHAIN_Z[CHAIN_Z_N - 1][0] / CHAIN_ANIM_RATE; }

static inline float butterfly_speed(int skill) { return BUTTERFLY_BASE * (skill == 1612 ? 3.0f : 5.0f); }   // 单位/秒

// 返回 false = 路线算不出来(没有起点/目标)。done = t 已经到了路线终点(之后一直停在 out)
static bool pos_at(const Event &e, float t_ms, float out[3], bool &done)
{
    done = false;
    if (!e.start_ok || !e.target_ok) return false;
    if (e.kind == CHAIN_THROW) {                          // 出钩期间人不动(1413 移动列 = 0)，钩中后按 1415 的收链规则飞
        if (e.throw_th < 0.f) return false;
        if (t_ms < e.throw_th) { out[0] = e.start[0]; out[1] = e.start[1]; out[2] = e.start[2]; return true; }
        Event c = e; c.kind = CHAIN;
        return pos_at(c, t_ms - e.throw_th, out, done);
    }
    if (e.kind == CHAIN) {
        float dx = e.target[0] - e.start[0], dy = e.target[1] - e.start[1];
        float D = sqrtf(dx * dx + dy * dy);
        if (D < 1.f) return false;
        float fx = dx / D, fy = dy / D;
        float z = t_ms < CHAIN_START_MS ? CHAIN_Z[0][1] : chain_z((t_ms - CHAIN_START_MS) * CHAIN_ANIM_RATE);
        if (z < CHAIN_MIN_Z) z = CHAIN_MIN_Z;
        if (z > D) z = D;
        out[0] = e.target[0] - fx * z; out[1] = e.target[1] - fy * z; out[2] = e.start[2];   // 高度不变(服务端 cur_butcher_pos.y = butcher_pos.y)
        done = t_ms >= chain_end_ms();
        return true;
    }
    if (e.kind == BUTTERFLY) {
        float dx = e.target[0] - e.start[0], dy = e.target[1] - e.start[1], dz = e.target[2] - e.start[2];
        float L = sqrtf(dx * dx + dy * dy + dz * dz);
        if (L < 1.f) return false;
        float s = butterfly_speed(e.skill) * t_ms / 1000.f;
        float end = L - BUTTERFLY_STOP;
        if (end < 0.f) end = 0.f;
        if (s >= end) { s = end; done = true; }
        out[0] = e.start[0] + dx / L * s; out[1] = e.start[1] + dy / L * s; out[2] = e.start[2] + dz / L * s;
        return true;
    }
    return false;
}

// 对照日志：他在我们画面上第一次离开起点 3 单位以上的时刻 vs 路线预测的时刻(校准 CHAIN_START_MS / 红蝶速度)。
// 画面比服务端晚约半个延迟，所以实际值应比预测大 ≈ 延迟/2
static void check_moved(uint64_t inst, int64_t now, const float *H)
{
    Track &k = track_of(inst);
    Event &e = k.ev;
    if (e.kind == NONE || !e.start_ok || !e.target_ok || e.moved_logged || !H) return;
    float dx = H[0] - e.start[0], dy = H[1] - e.start[1];
    if (sqrtf(dx * dx + dy * dy) <= 3.f) return;
    e.moved_logged = true;
    float pred = -1.f;
    for (float tt = 0.f; tt <= 2000.f; tt += 5.f) {
        float P[3]; bool done = false;
        if (!pos_at(e, tt, P, done)) break;
        float ex = P[0] - e.start[0], ey = P[1] - e.start[1];
        if (sqrtf(ex * ex + ey * ey) > 3.f) { pred = tt; break; }
        if (done) break;
    }
    printf("[冲刺] 实际开始移动 %s 看到后%lldms 预测=%.0fms\n", kind_name(e.kind), (long long)(now - e.seen_ms), pred);
    fflush(stdout);
}

} // namespace PyDash
#endif
