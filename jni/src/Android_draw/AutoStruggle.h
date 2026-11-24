#ifndef IDV_AUTO_STRUGGLE_H
#define IDV_AUTO_STRUGGLE_H

// ============================================================================
// 自动挣扎(普通经典局，求生者被扛/上椅时的挣扎按钮) —— 2026-11-24 静态，照自动校准/作曲家的写法
// ============================================================================
//
// 游戏逻辑(ui/UIBattlePart/UIBattleStruggle.pyc 反编译伪代码，analysis/goldrush_outgame/pseudo/...)：
//   左右按钮 → check_struggle_turns(1 / 2)，两边都重置 click_timer(默认 1 秒超时→挣脱失败)
//   挣扎中 → start_check_struggle_on_butcher：
//       距上次发包 ≥ 1.0 秒才发 START，两边共用同一个门槛
//   进度增长由服务器下发的 struggle_speed 决定，点击只影响发包频率
//   左右方向不发给服务器(cur_turns 只写不读)，服务器无法校验交替
//
// 本模块：挣扎中每 interval_ms ± jitter 点一次，左右交替。默认 500ms 合计一次(两边合计，不是每边)。
// 注入路径与自动砸板/自动校准相同(Touch::InjectTap)，不做仲裁(同自动校准，见 AutoQte.h 第 24 行)。
//
// 挣扎开始的判据：主角色 GK.g_unit 的 b_catch(被监管扛在气球上)。UIBattle.struggle_flag 要等服务器下发速度才亮，晚几秒，弃用。
// 未上机验证的点：b_catch 变 True 到挣扎真正开始(第一次有效点击)之间的延迟；两个按钮的屏幕坐标(默认 0 = 未设置，不点)。
// 日志 [挣扎]，用来上机核对；探针不可用，靠 pull idv_logs/latest.log。
// ============================================================================

#include <cstdint>
#include <cstring>
#include <cstdio>
#include <ctime>
#include <thread>
#include <atomic>
#include <unistd.h>
#include "PyCore.h"
#include "TouchHelperA.h"
#include "GameCtx.h"
#include "AutoQte.h"

namespace AutoStruggle {

// ---- 界面配置(渲染线程写、挣扎线程读) ----
static bool  enabled = false;                 // 默认关：自动输入有风险，用户自己打开
static float l_x = 0.f, l_y = 0.f;            // 左键屏幕像素；0,0 = 未设置，不点
static float r_x = 0.f, r_y = 0.f;            // 右键
static bool  show_touch_point = false;
static int   interval_ms = 500;               // 两边合计的点击间隔(用户定 0.5 秒)
static int   time_jitter_ms = 50;             // 间隔随机 ±ms
static int   hold_ms = 40;
static int   jitter_px = 20;                  // 位置随机半径

static const int POLL_US = 10000;             // 挣扎线程轮询间隔(10ms)

// ---- 面板状态 ----
static char g_status[160] = "";
static char g_last[192] = "-";
static std::atomic<int> g_ok{0}, g_fail{0}, g_skip{0};

static int64_t now_us_local()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static inline uint32_t xorshift(uint32_t &s) { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
static inline float frand01(uint32_t &s) { return (float)(xorshift(s) >> 8) * (1.0f / 16777216.0f); }
static inline int irand(uint32_t &s, int r) { return r > 0 ? (int)(xorshift(s) % (uint32_t)(2 * r + 1)) - r : 0; }

static void log_line(const char *s) { printf("[挣扎] %s\n", s); fflush(stdout); }

// 读主角色 g_unit 的 b_catch(= 被监管扛在气球上，挣扎开始)。
// 镜头被牵走后 g_cam_ctrl.unit 是监管，所以不能走 cam.unit，要直接读 GK.g_unit(PySelf 里同样的处理)。
// UIBattle.struggle_flag 亮得晚(要等服务器下发速度)，上机日志显示会晚好几秒，不用它。
static bool read_carried(bool &carried, const char *&why)
{
    static thread_local int64_t h_module = -1, i_unit = -1, i_bcatch = -1;
    carried = false;
    uint64_t md = PyCore::game_kernel_dict(why);
    if (!md) return false;
    int64_t iu = PyCore::find_key(md, "g_unit", h_module);
    if (iu < 0) { why = T("没有 g_unit(不在局内)", "no g_unit"); return false; }
    h_module = iu;
    uint64_t u = PyCore::get_attr(md, iu);
    uint64_t ud = PyCore::is_obj(u) ? PyCore::get_inst_dict(u) : 0;
    if (!ud) { why = T("g_unit 实例 dict 无效", "g_unit dict invalid"); return false; }
    uint64_t sb = AutoQte::slot_of(ud, i_bcatch, "b_catch");
    if (!sb || !PyCore::read_bool(sb, carried)) { why = T("g_unit 上没有 b_catch", "no b_catch on g_unit"); return false; }
    why = "";
    return true;
}

static int tap(uint32_t &rng, bool right)
{
    float bx = right ? r_x : l_x, by = right ? r_y : l_y;
    float tx = bx, ty = by;
    if (jitter_px > 0) {
        float ang = frand01(rng) * 6.2831853f, rad = frand01(rng) * (float)jitter_px;
        tx += rad * cosf(ang); ty += rad * sinf(ang);
    }
    int hold = hold_ms < 10 ? 10 : hold_ms;
    int r = Touch::InjectTap(tx, ty, hold);
    if (r == Touch::INJECT_OK) g_ok++; else g_fail++;
    snprintf(g_last, sizeof(g_last), "%s %s (%.0f,%.0f) 按住%dms", right ? "右" : "左", Touch::InjectResultText(r), tx, ty, hold);
    char b[224]; snprintf(b, sizeof(b), "点击 %s", g_last); log_line(b);
    return r;
}

static bool positions_set() { return (l_x > 0.f || l_y > 0.f) && (r_x > 0.f || r_y > 0.f); }

static void thread_main()
{
    uint32_t rng = (uint32_t)now_us_local() | 1;
    bool right_next = false;                  // 第一下点左
    int64_t next_due = 0;                     // 下一次允许点击的时刻(µs)
    bool was_struggling = false;
    char last_why[96] = "";

    while (true) {
        if (!enabled || !PyRoot::g_ready.load()) {
            snprintf(g_status, sizeof(g_status), "%s", enabled ? T("Python 层未就绪", "Python not ready") : T("未开启", "off"));
            was_struggling = false;
            usleep(100000);
            continue;
        }
        {   // 场合：经典局 + 能操作的求生者
            const GameCtx::Ctx gc = GameCtx::get();
            if (!(gc.classic() && gc.survivor())) {
                snprintf(g_status, sizeof(g_status), "%s", T("不是经典局求生者", "not a survivor in a classic match"));
                was_struggling = false;
                usleep(200000);
                continue;
            }
        }
        if (!positions_set()) {
            snprintf(g_status, sizeof(g_status), "%s", T("未设置左右挣扎按钮坐标(0,0 不点)", "struggle button coords not set"));
            usleep(200000);
            continue;
        }

        bool carried = false;
        const char *why = "";
        if (!read_carried(carried, why)) {
            snprintf(g_status, sizeof(g_status), "%s", why);
            if (strcmp(why, last_why) != 0) {
                snprintf(last_why, sizeof(last_why), "%s", why);
                char b[128]; snprintf(b, sizeof(b), "读取失败: %s", why); log_line(b);
            }
            was_struggling = false;
            usleep(100000);
            continue;
        }
        last_why[0] = 0;

        bool struggling = carried;
        if (!struggling) {
            snprintf(g_status, sizeof(g_status), "%s", T("未在挣扎", "not struggling"));
            was_struggling = false;
            usleep(POLL_US);
            continue;
        }
        int64_t t = now_us_local();
        if (!was_struggling) {                // 刚开始挣扎：立即点第一下
            was_struggling = true;
            next_due = t;
            char b[160]; snprintf(b, sizeof(b), "被扛(b_catch)开始挣扎"); log_line(b);
        }
        if (t >= next_due) {
            tap(rng, right_next);
            right_next = !right_next;
            int jit = irand(rng, time_jitter_ms);
            int gap = interval_ms + jit;
            if (gap < 50) gap = 50;
            next_due = t + (int64_t)gap * 1000;
            snprintf(g_status, sizeof(g_status), "挣扎中 间隔%dms", gap);
        }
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

static inline const char *status_text() { return g_status[0] ? g_status : T("未开启", "off"); }
static inline const char *last_result() { return g_last; }

} // namespace AutoStruggle

#endif
