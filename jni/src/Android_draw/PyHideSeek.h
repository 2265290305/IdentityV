#pragma once
// ============================================================================
// PyHideSeek.h —— 捉迷藏(躲猫猫 dmm)：画出真人变身后的道具
// ============================================================================
//
// 先验(2026-11-19 静态反编译 std_pyc，apk 0611 版，没上机、没对热更版)：
//   变身 = iCommonCivilian.change_civilian_to_transformation：
//     create_and_add_unit(UNIT_TYPE_CONF.TRANSFORMATION = 1027, {'owner_uid': 本体uid})
//     本体 hs_operate_uid = 变身单位 uid、set_position(-2000,-2000,-2000)、set_visible(False)
//     我自己变身时 g_cam_ctrl.change_unit(变身单位)
//   ⇒ 本体集合里的本体在地下(高度 <= -300 被过滤)，场上那个道具才是人。
//   道具模型：TransformationTransformMgr / PlayerTransformation.create_model 用 world.model(model_path) 新建，
//     set_transform_active(True) 里 `self.unit.model = self.model` ⇒ TransformationUnit.model 永远是当前道具，
//     model+0x20 = 场景数组里那个道具对象(类名 scene\model\..._dmm.gim 之类，读线程按场景物件收、不会画)。
//     切过的旧道具留在 transformation_cache_mgr 里 visible=False，不用管(我们只读 .model)。
//   TransformationUnit.owner = 本体实例(_initial 里 unit_mgr.get_unit(owner_uid))，owner.is_self 判是不是我。
//   不是人的：[1024] SceneTransformation 地图原有道具、[1023] SeparationTransformationUnit 分身假道具 —— 不读。
//
// 没坐实、靠日志看的：还没选道具(transformation_mgr.transformed=False)时 .model 是什么；
//   道具对象的场景坐标是否跟着人走(按 unit.model = 道具 推断会)。所以同时读 unit.position 当兜底，日志两份都打。
//
// 线程：100ms 一轮，只在开关开着时读(不看阶段，见 thread_main)；本局没有 [1027] 时 500ms 一轮。绘制侧每帧读场景坐标自己投影。

#include <atomic>
#include <thread>
#include <unistd.h>
#include <cstdio>
#include <cstdint>
#include <cmath>
#include <cstring>
#include "PyCore.h"
#include "PyScene.h"
#include "SceneLayout.h"

namespace PyHideSeek {

static const int TRANSFORMATION_TYPE = 1027;
static const int MAX_DISGUISE = 16;

struct Disguise {
    uint64_t obj;          // TransformationUnit.model + 0x20：道具的场景对象(0 = 没读到)
    uint64_t owner_body;   // 本体 model + 0x20(绘制侧拿它在 data[] 里查角色名)
    int64_t  uid;          // 变身单位 uid
    bool     mine;         // owner.is_self
    bool     transformed;  // transformation_mgr.transformed(读不到按 true)
    bool     pos_ok;       // pos 有效
    float    pos[3];       // unit.position：X / 高度 / Y
};
struct Snap { Disguise e[MAX_DISGUISE]; int n = 0; };

inline bool enabled = true;                  // 菜单开关(配置键 hideseek_draw)
static Snap g_snap[2];
static std::atomic<int> g_active{0};
static uintptr_t g_libbase = 0;
static char g_status[128] = "";

using PyCore::is_obj;

// 场景对象类名(只给日志用；跟读线程同一条 SceneLayout 类名链)
static void class_name_of(uint64_t obj, char *out, size_t cap)
{
    out[0] = 0;
    if (!obj) return;
    const SceneLayout::Chain ch = SceneLayout::name_chain();
    uint64_t name_obj = SceneLayout::name_node(getPtr64(obj + ch.hop[0]), ch);
    if (!name_obj) return;
    int len = getDword(name_obj + ch.fin + 8);
    if (len <= 0 || len >= (int)cap) return;
    if (vm_readv(getPtr64(name_obj + ch.fin), out, len)) out[len] = 0;
    else out[0] = 0;
}

// unit.position(每帧赋新对象)：读指针 -> 读对象 -> 再读指针确认没变，最多三次
static bool read_vec3(uint64_t slot, float out[3])
{
    for (int t = 0; t < 3; t++) {
        uint64_t vp = getPtr64(slot);
        if (!is_obj(vp)) return false;
        uint8_t b[0x1c];
        if (!vm_readv(vp, b, sizeof(b))) continue;
        if (getPtr64(slot) != vp) continue;
        int64_t rc = 0; memcpy(&rc, b, 8);
        if (rc <= 0) continue;
        float v[3]; memcpy(v, b + 0x10, 12);
        bool ok = true;
        for (int k = 0; k < 3; k++) if (!std::isfinite(v[k]) || fabsf(v[k]) > 1e5f) ok = false;
        if (!ok) continue;
        memcpy(out, v, 12);
        return true;
    }
    return false;
}

// 读一轮。返回 false = 链路不通(原因在 g_status)；本局没有 [1027] 也返回 true(n=0)
static bool refresh_once(Snap &s, int64_t &n_list)
{
    static thread_local int64_t h_um = -1, h_ubt = -1;
    static thread_local int64_t h_model = -1, h_owner = -1, h_pos = -1, h_uid = -1, h_mgr = -1, h_tf = -1;
    static thread_local int64_t h_o_model = -1, h_o_self = -1;
    s.n = 0; n_list = -1;
    const char *why = "";
    uint64_t md = PyCore::game_kernel_dict(why);
    if (!md) { snprintf(g_status, sizeof(g_status), "%s", why); return false; }
    h_um = PyCore::find_key(md, "unit_mgr", h_um);
    uint64_t um = h_um >= 0 ? PyCore::get_attr(md, h_um) : 0;
    if (!is_obj(um)) { snprintf(g_status, sizeof(g_status), "%s", T("unit_mgr 无效", "unit_mgr invalid")); return false; }
    uint64_t ud = getPtr64(um - 0x18);
    h_ubt = PyCore::find_key(ud, "units_by_type", h_ubt);
    uint64_t ubt = h_ubt >= 0 ? PyCore::get_attr(ud, h_ubt) : 0;
    if (!is_obj(ubt)) { snprintf(g_status, sizeof(g_status), "%s", T("units_by_type 无效", "units_by_type invalid")); return false; }
    uint64_t lst = PyCore::get_type_list(ubt, TRANSFORMATION_TYPE);
    int64_t n = 0; uint64_t items = 0;
    if (!PyCore::read_list(lst, n, items)) {
        // (11-19 打 units_by_type 全部键核对类型号的日志已删：1027 已上机坐实，经典局每局刷好几行没用)
        snprintf(g_status, sizeof(g_status), "%s", T("本局没有变身单位[1027]", "no [1027] units this match"));
        n_list = 0;
        return true;
    }
    n_list = n;
    for (int64_t i = 0; i < n && s.n < MAX_DISGUISE; i++) {
        PyCore::InstView v;
        if (!PyCore::inst_view(getPtr64(items + i * 8), v)) continue;
        Disguise &e = s.e[s.n];
        memset(&e, 0, sizeof(e));
        e.transformed = true;
        bool ok = false;
        uint64_t mo = PyCore::inst_attr(v, h_model, "model", ok);
        e.obj = ok ? PyCore::get_scene_obj(mo) : 0;
        uint64_t sl;
        PyCore::inst_attr(v, h_pos, "position", ok);
        if (ok && h_pos >= 0) { sl = PyCore::inst_value_slot(v, h_pos); e.pos_ok = read_vec3(sl, e.pos); }
        PyCore::inst_attr(v, h_uid, "uid", ok);
        if (ok && h_uid >= 0) PyCore::read_int(getPtr64(PyCore::inst_value_slot(v, h_uid)), e.uid);
        // transformation_mgr.transformed(只为日志/标签)
        uint64_t mgr = PyCore::inst_attr(v, h_mgr, "transformation_mgr", ok);
        PyCore::InstView mv;
        if (ok && PyCore::inst_view(mgr, mv)) {
            PyCore::inst_attr(mv, h_tf, "transformed", ok);
            bool b = true;
            if (ok && h_tf >= 0 && PyCore::read_bool(PyCore::inst_value_slot(mv, h_tf), b)) e.transformed = b;
        }
        // 本体：model+0x20(查名字) / is_self(是不是我)
        uint64_t owner = PyCore::inst_attr(v, h_owner, "owner", ok);
        PyCore::InstView ov;
        if (ok && PyCore::inst_view(owner, ov)) {
            uint64_t om = PyCore::inst_attr(ov, h_o_model, "model", ok);
            if (ok) e.owner_body = PyCore::get_scene_obj(om);
            PyCore::inst_attr(ov, h_o_self, "is_self", ok);
            bool b = false;
            if (ok && h_o_self >= 0 && PyCore::read_bool(PyCore::inst_value_slot(ov, h_o_self), b)) e.mine = b;
        }
        if (!e.obj && !e.pos_ok) continue;     // 两个都没有就画不了
        s.n++;
    }
    snprintf(g_status, sizeof(g_status), T("变身单位 %lld 个，读出 %d 个", "%lld disguise units, %d read"), (long long)n, s.n);
    return true;
}

// 新出现的变身单位 / 换了道具对象时打一行：两份坐标、类名，供上机核对先验
static void log_changes(const Snap &s)
{
    static int64_t  seen_uid[MAX_DISGUISE];
    static uint64_t seen_obj[MAX_DISGUISE];
    static bool     seen_tf[MAX_DISGUISE];
    static int      seen_n = 0;
    for (int i = 0; i < s.n; i++) {
        const Disguise &e = s.e[i];
        int k = -1;
        for (int j = 0; j < seen_n; j++) if (seen_uid[j] == e.uid) { k = j; break; }
        if (k >= 0 && seen_obj[k] == e.obj && seen_tf[k] == e.transformed) continue;
        char cn[160];
        class_name_of(e.obj, cn, sizeof(cn));
        float c[3] = {0, 0, 0};
        uint64_t coor = e.obj ? SceneLayout::coor(e.obj) : 0;
        bool c_ok = coor && vm_readv(coor + 0xa0, c, 12);
        printf("[捉迷藏] %s uid=%lld 我的=%d 已变身=%d 道具=0x%llx 类名=%s 场景坐标%s(%.1f,%.1f,%.1f) position%s(%.1f,%.1f,%.1f) 本体=0x%llx\n",
               k < 0 ? "新变身单位" : "换道具", (long long)e.uid, (int)e.mine, (int)e.transformed,
               (unsigned long long)e.obj, cn[0] ? cn : "-", c_ok ? "" : "读不到", c[0], c[1], c[2],
               e.pos_ok ? "" : "读不到", e.pos[0], e.pos[1], e.pos[2], (unsigned long long)e.owner_body);
        fflush(stdout);
        if (k < 0) { if (seen_n >= MAX_DISGUISE) seen_n = 0; k = seen_n++; seen_uid[k] = e.uid; }
        seen_obj[k] = e.obj; seen_tf[k] = e.transformed;
    }
    if (s.n == 0) seen_n = 0;                  // 换局/全没了，下次重新记
}

// 状态文字变了打一行(只为日志能看出卡在哪一步)
static void log_status()
{
    static char last[128] = "";
    if (strcmp(last, g_status) == 0) return;
    snprintf(last, sizeof(last), "%s", g_status);
    printf("[捉迷藏] 状态: %s\n", g_status);
    fflush(stdout);
}

// 不按 PyScene::in_battle() 门控：捉迷藏局内的界面是 UIBattleHideSeek、不是 UIBattle，
// 阶段判定在这个模式里一直不是「局内」(2026-11-19 第一次上机日志一行 [捉迷藏] 都没有就是这个)。
// 直接读 units_by_type[1027]，没有就 500ms 再看，开销只有几次字典查找
static void thread_main()
{
    while (true) {
        if (!enabled || !PyRoot::ensure()) {
            int w = 1 - g_active.load();
            g_snap[w].n = 0;
            g_active = w;
            if (!enabled) snprintf(g_status, sizeof(g_status), "%s", T("未开启", "off"));
            log_status();
            usleep(500 * 1000);
            continue;
        }
        int w = 1 - g_active.load();
        int64_t n_list = -1;
        if (!refresh_once(g_snap[w], n_list)) g_snap[w].n = 0;
        g_active = w;
        log_status();
        log_changes(g_snap[w]);
        usleep((n_list > 0 ? 100 : 500) * 1000);
    }
}

static void start(uintptr_t libbase)
{
    if (g_libbase != 0) return;
    g_libbase = libbase;
    snprintf(g_status, sizeof(g_status), "%s", T("启动中", "starting"));
    std::thread(thread_main).detach();
    printf("[捉迷藏] 已启动\n");
    fflush(stdout);
}

// ---------------- 绘制侧 ----------------
static inline Snap snapshot() { return g_snap[g_active.load()]; }
static inline const char *status_text() { return g_status[0] ? g_status : T("未启动", "not started"); }

} // namespace PyHideSeek
