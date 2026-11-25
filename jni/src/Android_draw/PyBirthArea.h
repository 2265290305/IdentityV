#pragma once
// ============================================================================
// PyBirthArea.h —— 准备阶段的出生区选择(我是监管时)：谁选了哪个区
// ============================================================================
// 来历：2026-11-26 反汇编 std_pyc 的 entities/logic/BanLogic、ui/UICustomBirthArea。2026-11-26 已上机。
//   GK.g_avatar.ban_info(普通 dict；BanLogic 的成员被 AvatarMeta 拷到 Avatar 上，没有单独的 BanLogic 实例)
//     顶层：bp_stage / sub_info{2: {sub_stage}} / civilian_select_zone_dct / butcher_select_zone_dct /
//           bot_civilian_select_zone_dct / bot_butcher_select_zone_dct
//     ['info']：role(1=监管 2=求生) / scene_id / c_data / b_data{uid: {entity_id, name, ...}}
//   *_select_zone_dct = {uid: 出生区全局 id(1~88)}，人机在 bot_* 里。监管在求生者全部确认后才看得到结果，所以不读确认状态(用户 11-26)。
//   uid -> 角色：c_data[uid].entity_id == str(eid) 或 uid == str(eid)，eid 是 UIRoomWait.uid2pid 的键(同 UICustomBirthArea.get_cur_pid)。
// ban_info 进局后仍残留(战斗 world 销毁才清)，所以以 UIRoomWait 在 ui_dict 里为前提。
// 画在哪：直接画在游戏选点面板的格子上(用户 11-26：独立窗口太蠢)。布局来自离线解 custom_birth_area.csb：
//   p_map 按根节点 50%/50% 放、锚点(0,0)；p_map_cont 在它里面 (-40,0)、缩放 1 -> 格子坐标原点 = 根中心 + (-40, 0)(设计单位)
//   格子 = (世界坐标转过朝向 − map_center) × map_scale × birth_area_scale(UICustomBirthArea.world_pos_to_cocos_pos)，见 BirthAreaData GROUPS
//   根节点适配同 PyMadEye.h。进场动画 in 把 p_map 从 2 倍、转 30 度收到 1 倍 0 度，第 59 帧(帧速 0.5，约 2 秒)到位 -> 等 READY_MS 才画
// active(选点期间藏天赋树用) = 选点开始(进入任一选区阶段，或已经有人选了) ~ 结束(出现 UILoading / 离开准备阶段)。
//   开始后锁存到结束。11-26 四局日志：sub 会在 302 和 0 之间跳(键名字符串冷页，疑似)，有一局 302 一次都没读到、窗口晚到 bp=4 才出现。
//   所以求生者选点另认一个热信号 UIRoomWait.birth_left_time > 0(on_civilian_pick_area 写，process_time 用)；
//   键名内容读不到时按上次读通过的键指针认；sub 读不到沿用同一 bp_stage 上次的值。
// 冷页：uid2pid 的 eid 对象(ObjectId)进房后会被换出(见 PyGenius.h 座位缓存)，键字符串按对象指针缓存，换房间清空。
// ⚠ ban_info 里的键是服务器下发的，不保证驻留，不能用 find_key 的驻留指针缓存，一律按内容比。
// 线程：300ms 一轮，选点期间 100ms。日志「[选点]」：内容变了才打一行。

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <unistd.h>
#include "PyCore.h"
#include "PyScene.h"
#include "PyGenius.h"
#include "PyMadEye.h"
#include "BirthAreaData.h"

namespace PyBirthArea {

using PyCore::is_obj; using PyCore::Dict; using PyCore::read_dict; using PyCore::key_slot; using PyCore::value_slot;
using PyCore::read_int; using PyCore::read_str; using PyCore::str_equals; using PyCore::find_key; using PyCore::get_attr;
using PyCore::get_inst_dict;

static const int MAX_ROWS = 12;        // 联合狩猎 2 + 8
struct Row {
    int  camp;          // 1 监管 2 求生
    int  pid;           // 角色 id，-1 = 没对上
    int  seat;          // 求生者座位号，0 = 没对上
    int  zone;          // 出生区全局 id，0 = 还没选
    bool bot;
    char uid[32];
};
struct Snap {
    bool hunter = false;                    // 在准备房间且我是监管
    bool active = false;                    // 选点进行中(见文件头)
    int  stage = 0, sub = 0;                // bp_stage / 求生者子阶段(父阶段才有)
    float civ_left = 0;                     // UIRoomWait.birth_left_time：求生者选点倒计时，0 = 没开始/读不到
    int  scene = 0, group = 0;              // group = BirthAreaData 的地图组，0 = 不认识
    int  n = 0, n_sel = 0;                  // 行数 / 其中已经选了区的
    bool panel = false, panel_ready = false;                // 游戏选点面板在 / 且进场动画已放完
    float ox = 0, oy = 0, dw = 0, dh = 0;                   // 格子原点(设计坐标，y 朝上) / 设计分辨率，dw=0 = 读不到
    Row  rows[MAX_ROWS];
};

// 故意不析构，原因见 PyStun.h 的 g_mu
static std::mutex &g_mu = *new std::mutex;
static Snap g_snap;
static uintptr_t g_libbase = 0;
static char g_status[96] = "";
static std::atomic<bool> g_active{false};     // 选点进行中(= g_snap.active)，绘制侧拿来藏天赋树/预知监管/顶部求生者天赋

// ---- 按内容查 dict 的字符串键，返回值指针(0 = 没有) ----
// 键名的内容读不到(冷页)时，才按上次读通过的键指针认；内容读得到就只认内容，所以指针被复用也不会认错
struct SeenKey { const char *name; uint64_t kp; };
static SeenKey g_seen[32];             // 只有读线程用；name 都是字符串常量
static int g_seen_n = 0;
static uint64_t dict_get(uint64_t d, const char *name)
{
    Dict k;
    if (!read_dict(d, k) || k.n_entries > 256) return 0;
    SeenKey *seen = nullptr;
    for (int i = 0; i < g_seen_n; i++) if (strcmp(g_seen[i].name, name) == 0) { seen = &g_seen[i]; break; }
    int64_t cold = -1;
    for (int64_t i = 0; i < k.n_entries; i++) {
        uint64_t kp = getPtr64(key_slot(k, i));
        if (str_equals(kp, name)) {
            if (seen) seen->kp = kp;
            else if (g_seen_n < (int)(sizeof(g_seen) / sizeof(g_seen[0]))) g_seen[g_seen_n++] = {name, kp};
            return getPtr64(value_slot(k, i));
        }
        int64_t len = 0;
        if (seen && kp == seen->kp && (!vm_readv(kp + 0x10, &len, 8) || len <= 0)) cold = i;
    }
    return cold >= 0 ? getPtr64(value_slot(k, cold)) : 0;
}
static bool dict_int(uint64_t d, const char *name, int &out)
{
    int64_t v = 0;
    if (!read_int(dict_get(d, name), v)) return false;
    out = (int)v;
    return true;
}

// ---- 键对象(int / 数字字符串 / ObjectId) -> 字符串，按对象指针缓存。换房间清空 ----
struct KeyCache { uint64_t obj; char s[32]; };
static const int KEY_CACHE_N = 64;
static KeyCache g_keys[KEY_CACHE_N];
static int g_keys_n = 0;
static uint64_t g_panel = 0;
static bool g_started = false;         // 本房间选点已经开始(读线程自己用)

static bool key_string(uint64_t obj, char *out, size_t cap)
{
    for (int i = 0; i < g_keys_n; i++)
        if (g_keys[i].obj == obj) { snprintf(out, cap, "%s", g_keys[i].s); return true; }
    char s[32];
    if (!read_str(obj, s, sizeof(s)) && !PyGenius::eid_key_string(obj, s, sizeof(s))) return false;
    if (g_keys_n < KEY_CACHE_N) {
        g_keys[g_keys_n].obj = obj;
        snprintf(g_keys[g_keys_n].s, sizeof(g_keys[0].s), "%s", s);
        g_keys_n++;
    }
    snprintf(out, cap, "%s", s);
    return true;
}

// 遍历 dict：f(键字符串, 值槽地址, 值指针)
template <class F> static bool each(uint64_t d, bool cached, F f)
{
    Dict k;
    if (!read_dict(d, k) || k.n_entries > 64) return false;
    for (int64_t i = 0; i < k.n_entries; i++) {
        uint64_t kp = getPtr64(key_slot(k, i));
        uint64_t vs = value_slot(k, i), vp = getPtr64(vs);
        if (!is_obj(kp) || !is_obj(vp)) continue;                       // 已删除的条目
        char s[32];
        // ban_info 里的表会整份换新、键对象会被释放复用，不能按指针缓存；uid2pid/uid2pos 的键一个房间内不变，才缓存
        if (cached ? !key_string(kp, s, sizeof(s))
                   : (!read_str(kp, s, sizeof(s)) && !PyGenius::eid_key_string(kp, s, sizeof(s)))) continue;
        f(s, vs, vp);
    }
    return true;
}

static Row *row_of(Snap &s, int camp, const char *uid)
{
    for (int i = 0; i < s.n; i++)
        if (s.rows[i].camp == camp && strcmp(s.rows[i].uid, uid) == 0) return &s.rows[i];
    if (s.n >= MAX_ROWS) return nullptr;
    Row &r = s.rows[s.n++];
    memset(&r, 0, sizeof(r));
    r.camp = camp;
    r.pid = -1;
    snprintf(r.uid, sizeof(r.uid), "%s", uid);
    return &r;
}

struct Seat { char eid[32]; int pid; int seat; };

// 一个阵营：名单 + 选区 + 人机 + 角色
static void read_camp(Snap &s, uint64_t ban, uint64_t info, int camp, const char *data_key, const char *sel_key,
                      const char *bot_key, const Seat *seats, int n_seat)
{
    struct Ent { char uid[32]; char eid[32]; int pid; } ents[MAX_ROWS];
    int n_ent = 0;
    each(dict_get(info, data_key), false, [&](const char *uid, uint64_t, uint64_t vp) {
        row_of(s, camp, uid);
        if (n_ent >= MAX_ROWS) return;
        Ent &e = ents[n_ent++];
        snprintf(e.uid, sizeof(e.uid), "%s", uid);
        e.eid[0] = 0; e.pid = -1;
        uint64_t ep = dict_get(vp, "entity_id");
        if (ep && !read_str(ep, e.eid, sizeof(e.eid)) && !PyGenius::eid_key_string(ep, e.eid, sizeof(e.eid))) e.eid[0] = 0;
        dict_int(vp, "pid", e.pid);
    });
    for (int pass = 0; pass < 2; pass++)
        each(dict_get(ban, pass ? bot_key : sel_key), false, [&](const char *uid, uint64_t, uint64_t vp) {
            int64_t z = 0;
            if (!read_int(vp, z) || z < 1 || z > 1000) return;
            Row *r = row_of(s, camp, uid);
            if (!r) return;
            r->zone = (int)z;
            if (pass) r->bot = true;
        });
    for (int i = 0; i < s.n; i++) {
        Row &r = s.rows[i];
        if (r.camp != camp) continue;
        const char *eid = "";
        for (int j = 0; j < n_ent; j++)
            if (strcmp(ents[j].uid, r.uid) == 0) { eid = ents[j].eid; r.pid = ents[j].pid; break; }
        for (int j = 0; j < n_seat; j++)
            if ((eid[0] && strcmp(seats[j].eid, eid) == 0) || strcmp(seats[j].eid, r.uid) == 0) {
                if (seats[j].pid > 0) r.pid = seats[j].pid;
                r.seat = seats[j].seat;
                break;
            }
    }
}

// UIRoomWait 实例属性上千条，走 find_key(整块读 + 属性名驻留)，不能用 dict_get(有条数上限)
static uint64_t panel_attr(uint64_t panel_dict, const char *name)
{
    int64_t i = find_key(panel_dict, name, -1);
    return i >= 0 ? get_attr(panel_dict, i) : 0;
}

static int read_seats(uint64_t panel_dict, const char *pid_key, const char *pos_key, Seat *out)
{
    int n = 0;
    each(panel_attr(panel_dict, pid_key), true, [&](const char *eid, uint64_t, uint64_t vp) {
        int64_t v = 0;
        if (n >= MAX_ROWS || !read_int(vp, v)) return;
        snprintf(out[n].eid, sizeof(out[n].eid), "%s", eid);
        out[n].pid = (int)v; out[n].seat = 0;
        n++;
    });
    if (pos_key)
        each(panel_attr(panel_dict, pos_key), true, [&](const char *eid, uint64_t, uint64_t vp) {
            int64_t v = 0;
            if (!read_int(vp, v)) return;
            for (int i = 0; i < n; i++) if (strcmp(out[i].eid, eid) == 0) out[i].seat = (int)v;
        });
    return n;
}

// 出生区 id / scene_id -> 地图组。先认已选的区(最准)，没人选再认 scene_id
static int group_of(const Snap &s)
{
    for (int i = 0; i < s.n; i++)
        for (const auto &c : BirthAreaData::CELLS)
            if (s.rows[i].zone == c.id) return c.group;
    for (const auto &g : BirthAreaData::SCENES)
        if (g.scene == s.scene) return g.group;
    return 0;
}

// 现在是哪方在选区：0 没有 / 1 监管 / 2 求生者 / 3 双方。id 来自 pydata/bp_stage_data 的 camp_can_select_zone；
// 父阶段(3/6/701/803/1001)看求生者子阶段，别的阶段里的 sub 是残留、不认
static int pick_stage(const Snap &s)
{
    const bool parent = s.stage == 3 || s.stage == 6 || s.stage == 701 || s.stage == 803 || s.stage == 1001;
    if (parent && s.civ_left > 0.f) return 2;
    switch (parent ? s.sub : s.stage) {
        case 207: case 302: case 702: case 707: case 804: case 1002: case 1007: return 2;
        case 4: case 208: case 801: case 1005: case 1008: return 1;
        case 704: case 708: return 3;
    }
    return 0;
}

// 面板检测到多久后开始画。动画按帧数算约 2 秒，但最后一段缓动看着早就停了，2000 上机偏晚(用户 11-26)
static const int READY_MS = 1600;

// 面板状态 + 格子原点。设计分辨率一局内不变，读不到沿用上次
static void read_layout(Snap &s, uint64_t md, uint64_t uis, uint64_t ui_mgr_obj)
{
    static float dw = 0, dh = 0;
    static int64_t h_ds = -1, h_need = -1, h_px = -1, h_py = -1, h_sx = -1, h_sy = -1, h_added = -1;
    static int64_t panel_since = 0;
    float a = 0, b = 0;
    h_ds = find_key(md, "g_design_size", h_ds);
    if (h_ds >= 0 && PyMadEye::read_pair(get_attr(md, h_ds), a, b, 100.0, 10000.0)) { dw = a; dh = b; }
    uint64_t po = dict_get(uis, "UICustomBirthArea");
    s.panel = po != 0;
    if (!s.panel) panel_since = 0;
    else if (!panel_since) panel_since = PyGenius::now_ms();
    s.panel_ready = s.panel && PyGenius::now_ms() - panel_since >= READY_MS;

    bool need = false, added = true;                                    // 面板没开时按"会挂到层上"算
    PyCore::InstView mv, pv;
    float px = 0, py = 0, sx = 1, sy = 1;
    uint64_t sl;
    if (PyCore::inst_view(ui_mgr_obj, mv)) {
        if ((sl = PyMadEye::attr_slot(mv, h_need, "need_full_screen_phone_adapt"))) PyCore::read_bool(sl, need);
        if ((sl = PyMadEye::attr_slot(mv, h_px, "full_screen_phone_pos_ratio_x")))  PyCore::read_number(sl, px, 0.0, 1.0);
        if ((sl = PyMadEye::attr_slot(mv, h_py, "full_screen_phone_pos_ratio_y")))  PyCore::read_number(sl, py, 0.0, 1.0);
        if ((sl = PyMadEye::attr_slot(mv, h_sx, "full_screen_phone_size_ratio_x"))) PyCore::read_number(sl, sx, 0.1, 1.0);
        if ((sl = PyMadEye::attr_slot(mv, h_sy, "full_screen_phone_size_ratio_y"))) PyCore::read_number(sl, sy, 0.1, 1.0);
    }
    if (po && PyCore::inst_view(po, pv) && (sl = PyMadEye::attr_slot(pv, h_added, "added_to_layer"))) PyCore::read_bool(sl, added);
    if (!need || !added) { px = py = 0; sx = sy = 1; }
    s.dw = dw; s.dh = dh;
    s.ox = dw * px + 0.5f * dw * sx - 40.f;
    s.oy = dh * py + 0.5f * dh * sy;
    static bool last_ready = false;
    if (s.panel_ready && !last_ready) {
        printf("[选点] 面板 设计=%.1fx%.1f 适配=%d/%d 比例=(%.4f,%.4f %.4f,%.4f) 原点=(%.1f,%.1f)\n", dw, dh, need, added, px, py, sx, sy, s.ox, s.oy);
        fflush(stdout);
    }
    last_ready = s.panel_ready;
}

// 返回 false = 链路中途读失败(保留上一份)；s.hunter=false = 明确没有内容
static bool read_once(Snap &s)
{
    static int64_t i_av = -1, i_ban = -1, i_um = -1, i_ui = -1;
    const char *why = "";
    uint64_t md = PyCore::game_kernel_dict(why);
    if (!md) { snprintf(g_status, sizeof(g_status), "%s", why); return false; }

    i_um = find_key(md, "g_ui_mgr", i_um);
    uint64_t um_obj = i_um >= 0 ? get_attr(md, i_um) : 0;
    uint64_t ud = get_inst_dict(um_obj);
    if (!ud) { snprintf(g_status, sizeof(g_status), "g_ui_mgr"); return false; }
    i_ui = find_key(ud, "ui_dict", i_ui);
    uint64_t uis = i_ui >= 0 ? get_attr(ud, i_ui) : 0;
    uint64_t panel = dict_get(uis, "UIRoomWait");
    uint64_t pd = get_inst_dict(panel);
    if (!pd) { snprintf(g_status, sizeof(g_status), "UIRoomWait"); return false; }
    if (panel != g_panel) { g_panel = panel; g_keys_n = 0; g_started = false; }
    if (dict_get(uis, "UILoading")) { g_started = false; snprintf(g_status, sizeof(g_status), "%s", T("进局加载中", "loading")); return true; }

    i_av = find_key(md, "g_avatar", i_av);
    uint64_t ad = i_av >= 0 ? get_inst_dict(get_attr(md, i_av)) : 0;
    if (!ad) { snprintf(g_status, sizeof(g_status), "g_avatar"); return false; }
    i_ban = find_key(ad, "ban_info", i_ban);
    uint64_t ban = i_ban >= 0 ? get_attr(ad, i_ban) : 0;
    Dict bk;
    if (!read_dict(ban, bk)) { snprintf(g_status, sizeof(g_status), "ban_info"); return false; }
    uint64_t info = dict_get(ban, "info");

    int role = 0;
    if (!dict_int(info, "role", role)) {
        int64_t v = 0;                                                  // ban_info 还没写 role：用房间面板的
        if (!read_int(panel_attr(pd, "role"), v)) { snprintf(g_status, sizeof(g_status), "role"); return false; }
        role = (int)v;
    }
    if (role != 1) { snprintf(g_status, sizeof(g_status), "%s", T("我不是监管", "not hunter")); return true; }
    s.hunter = true;
    dict_int(ban, "bp_stage", s.stage);
    dict_int(info, "scene_id", s.scene);
    each(dict_get(ban, "sub_info"), false, [&](const char *k, uint64_t, uint64_t vp) {
        if (strcmp(k, "2") == 0) dict_int(vp, "sub_stage", s.sub);
    });
    static int last_stage = 0, last_sub = 0;
    static uint64_t last_panel = 0;
    if (s.sub == 0 && s.stage == last_stage && panel == last_panel) s.sub = last_sub;
    last_stage = s.stage; last_sub = s.sub; last_panel = panel;
    Dict pk;
    int64_t il = read_dict(pd, pk) ? PyCore::find_key_in(pk, "birth_left_time", -1) : -1;
    if (il >= 0) PyCore::read_number(value_slot(pk, il), s.civ_left, 0.01, 300.0);

    Seat civ[MAX_ROWS], hun[MAX_ROWS];
    int nc = read_seats(pd, "uid2pid", "uid2pos", civ);
    int nh = read_seats(pd, "b_uid2pid", nullptr, hun);
    read_camp(s, ban, info, 2, "c_data", "civilian_select_zone_dct", "bot_civilian_select_zone_dct", civ, nc);
    read_camp(s, ban, info, 1, "b_data", "butcher_select_zone_dct", "bot_butcher_select_zone_dct", hun, nh);
    for (int i = 0; i < s.n; i++) if (s.rows[i].zone) s.n_sel++;
    s.group = group_of(s);
    read_layout(s, md, uis, um_obj);
    if (s.n_sel > 0 || pick_stage(s)) g_started = true;
    s.active = g_started;
    snprintf(g_status, sizeof(g_status), T("正常 阶段%d/%d 已选%d人", "OK stage %d/%d, %d picked"), s.stage, s.sub, s.n_sel);
    return true;
}

static void log_change(const Snap &s)
{
    static char last[512] = "";
    char b[512];
    size_t l = snprintf(b, sizeof(b), "bp=%d sub=%d 倒计时=%s scene=%d 组=%d", s.stage, s.sub, s.civ_left > 0.f ? "有" : "无", s.scene, s.group);
    for (int i = 0; i < s.n && l < sizeof(b); i++) {
        const Row &r = s.rows[i];
        l += snprintf(b + l, sizeof(b) - l, " | %s座%d pid=%d 区%d%s", r.camp == 1 ? "监" : "求", r.seat, r.pid, r.zone,
                      r.bot ? "(机)" : "");
    }
    if (strcmp(b, last) == 0) return;
    snprintf(last, sizeof(last), "%s", b);
    printf("[选点] %s\n", b);
    fflush(stdout);
}

static void thread_main()
{
    while (true) {
        usleep((g_active ? 100 : 300) * 1000);                          // 选点期间读勤一点，面板出现/到位能跟上
        Snap s;
        if (!PyScene::in_prepare()) {
            // 阶段未知多半是一次读失败，不清；明确在大厅/局内才清
            if (!PyScene::in_lobby() && !PyScene::in_match()) continue;
            g_started = false;
            snprintf(g_status, sizeof(g_status), "%s", T("不在准备阶段", "not in prep"));
        } else {
            if (!PyRoot::ensure() || !read_once(s)) continue;
            if (s.hunter) log_change(s);
        }
        static bool was = false;
        if (s.active != was) {
            was = s.active;
            g_active = s.active;
            printf("[选点] 选点%s\n", s.active ? "开始" : "结束");
            fflush(stdout);
        }
        std::lock_guard<std::mutex> lk(g_mu);
        g_snap = s;
    }
}

static void start(uintptr_t libbase)
{
    if (g_libbase != 0) return;
    g_libbase = libbase;
    std::thread(thread_main).detach();
    printf("[选点] 已启动\n");
    fflush(stdout);
}

// ---------------- 给绘制侧用的只读接口 ----------------
static inline Snap snapshot() { std::lock_guard<std::mutex> lk(g_mu); return g_snap; }
static const char *civ_name(int pid)
{
    for (const auto &c : BirthAreaData::CIVS) if (c.pid == pid) return T(c.cn, c.en);
    return nullptr;
}
static const BirthAreaData::Group *group_info(int group)
{
    for (const auto &g : BirthAreaData::GROUPS) if (g.group == group) return &g;
    return nullptr;
}

} // namespace PyBirthArea
