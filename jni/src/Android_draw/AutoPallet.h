#ifndef IDV_AUTO_PALLET_H
#define IDV_AUTO_PALLET_H

// ============================================================================
// 自动盖板(砸板) —— 照搬若辰 10.1.74 的判定和门控(2026-09-26 反汇编，skill auto-pallet.md 若辰一节)
// ============================================================================
//
// 若辰原函数(地址是那个二进制里的)：
//   主循环        0x342B00~0x34453C   (Hex-Rays 超时，全部手读汇编)
//   读板子        sub_344D7C          位置 / 状态 / 朝向
//   命中判定      sub_34517C          见下
//   读监管动作号  sub_344A90          小丑拉锯判定用
//   发点击        sub_34453C -> 触摸队列(source "lianxuan_auto_banzi")
//
// 一、输入(全是场景对象，坐标 objcoor=[obj+0x28]，+0xa0/+0xa4/+0xa8 = X/高度/Y)
//   板子   类名含 woodplane 的场景对象(读线程收集后发布过来)
//   状态   Python PanelUnit.state == 1(IDLE)，见 PyPanel.h。(若辰原版是场景偏移 [[obj+0x750]+0x30]==16，11-18 换掉)
//   朝向   objcoor+0xb8 / +0xc0 当作水平方向向量(x, y)，长度 > 1e-5 才可用
//   自身   PySelf::anchor()，必须是求生者(camp == 2)
//   监管   PySelf::hunter_bodies()(联合狩猎 2 个)；动作号同样是 [[obj+0x750]+0x30]
//          照游戏 is_butcher_can_hit：梦之女巫本体不算、换成她正在操控的信徒；约瑟夫镜世界只算跟我同一世界的；
//          super_armor(霸体：兴奋/破轮轮形态/台球手球形态)不判
//
// 二、命中判定 sub_34517C(自身 S, 监管 H, 板子 P，全部只看水平面)
//   板子立着
//   |S-H| / 11.886 <= 3 米
//   |S-P| <= 25 单位(约 2.1 米)                       —— 自己要站在板子边上才放得下
//   普通：把 H-P 投到板子朝向 d 上
//         |along| <= 8.25 + 0.38  且  |perp| <= 半宽 + 0.38
//   小丑拉锯(类名含 butcher_sxwd 且动作号在 0x1802CE±3)：改成 |H-P| <= 80 单位(约 6.7 米)，不需要朝向
//   多块同时命中时取离自己最近的那块
//   若辰在监管是孽蜥时整套不触发(按翻译名"孽蜥"判)；我们只挡空中的：监管与自身高度差 > 约 1.26 米不判(见 hit_test)
//   破轮轮形态(模型 xxx_wheel.gim)不放板
//
// 三、半宽(界面「触发宽度」，游戏单位，判定用 宽度/2)
//   固定：宽度 = width(默认 12，若辰「暴力」档)
//   随机：每次点完在 [width_lo, width_hi] 之间(步长 0.1)重抽。两种都限制在 5~15
//   (若辰原来的三档：暴力 12 / 演戏 8 / 随机 8~12，都能用这两种方式表示)
//
// 四、门控
//   同一块板点过一次就不再点，直到连续 150ms 没有任何候选(监管离开了判定区)
//   两次点击至少间隔 800ms(失败也算一次)
//   点完记下这块板，等它的状态从 16 变成别的值 = 确认放下(只用于统计/面板显示)
//
// 五、跟若辰的不同(有意的)
//   - 若辰还会合并 Python 侧的板子列表(sub_38F028，3 秒内有效)；这里只用场景对象
//   - 若辰对全部监管取最近的一个；这里对每个监管都判，任一命中就算(联合狩猎两个监管)
//   - 若辰在校准(QTE)进行中不点；我们没有自动校准，不需要
//   - 板子位置/朝向是静态的，按对象缓存 2 秒，每轮只重读附近板子的状态
//
// ⚠ 未上机验证(见 逆向存档\_scripts\pallet_probe.py)：
//   状态 16 的含义、+0xb8/+0xc0 是不是板子朝向、小丑拉锯动作号在这一版是不是 0x1802CE
// ============================================================================

#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cmath>
#include <ctime>
#include <thread>
#include <atomic>
#include <unistd.h>
#include <unordered_map>
#include <string>
#include "PySelf.h"
#include "GameCtx.h"
#include "PyPanel.h"
#include "PyStiff.h"
#include "PyDash.h"
#include "TouchHelperA.h"

// 旧的"快速监管预判"(实测速度过门槛就把位置直线外推 lead_ms)2026-11-28 封存：测速受网络包阶梯更新干扰、不看墙、门槛随网络要调。
// 强位移监管改成按技能单独算(PyDash.h：红蝶刹那生灭 / 鹿头钩墙)。置 1 恢复旧逻辑和它的菜单项；配置键一直保留
#ifndef AUTOPALLET_LEGACY_PREDICT
#define AUTOPALLET_LEGACY_PREDICT 0
#endif

extern float dist_scale;   // draw_Gui.cpp：1 米 = 11.886 游戏单位

namespace AutoPallet {

// ---- 界面配置(渲染线程写、盖板线程读；跟 show_draw_* 一样直接共享，单个 bool/int/float 的撕裂无害) ----
static bool  enabled = true;
// 板子立没立(2026-11-18)：只看 Python PanelUnit.state==1(IDLE)。上机三次和老场景偏移 [[obj+0x750]+0x30]==16 对照通过
// (立着 16↔1、放板同一轮一起变)，老源已删、不留开关、不回退：读不到就不放板，并记「[盖板] Python 读不到板子状态」
static float width = 10.8f;                // 固定模式的触发宽度(游戏单位)
static bool  random_width = false;         // 随机模式：每次点完在下限~上限之间重抽
static float width_lo = 8.0f, width_hi = 12.0f;
static const float WIDTH_MIN = 5.0f, WIDTH_MAX = 15.0f;
// 放行：只在游戏主交互按钮此刻就是"放板"时才点(UIBattle.cbtn_alpha_st == 3，见 PyCore::read_inter_button)。
// 能不能放(三维距离 ≤ 25、板立着、无遮挡、单向板朝向…)交给游戏判，我们只判"什么时候放"(监管进砸中区)；
// 顺带挡住"按钮此刻是翻窗/救人/开箱"时误点成别的动作。3 = PUT_PANEL 于 2026-10-23 国际服上机日志确认。
static const int64_t ALPHA_PUT_PANEL = 3;
// 快速监管预判：监管实测速度超过门槛时，把他的位置往前推 lead_ms，推出来的点落进判定区也算命中(提前点)。
// 门槛依据：监管配表移速 pydata/player.move_speed 绝大多数 54~56 单位/秒(4.54~4.71 m/s，杰克 56)，
// 运行时 = base_speed × 状态倍率 × buff(common_cs/mgr/MoveSpeedMgr.speed_real)，所以超过 ×1.25 基本就是技能冲刺/加速。
// 正常速度走近停住的监管到不了门槛，只走"已进区才点"那条，不会被预判骗板。
// 提前量是时间(≈端到端延迟 L：远端插值落后 + 本轮检测 + 注入 + 网络 + 服务端起倒板)，与速度无关。
// 但要砸中需 0 ≤ L − 提前量 ≤ 穿区时间(区深/速度)：越快容错越小。点早了不要紧——游戏倒板后 1.1s 内一直检测，
// 冲刺中的监管照样冲进来；点晚了就穿过去了。所以宁大勿小，默认 350ms。
static bool  predict_fast = true;
static float fast_mps = 7.1f;              // 预判速度门槛(米/秒) = 4.71 × 1.25
static int   lead_ms = 335;
static float touch_x = 2418.f, touch_y = 1056.f;   // 屏幕像素(横屏方向)，就是游戏里交互(放板)按钮的位置。用户在 3200x1440 上对准的值
static bool  show_touch_point = false;
// 僵直补砸(2026-11-24)：监管处于四类僵直(见 PyStiff.h)且在游戏的完整砸中区里时，不立刻砸，
// 拖到僵直结束前 stiff_lead_ms 以内才砸，把僵直时间用满。小区(原判定区)里的僵直也等(用户定)
static bool  stiff_on = true;
static int   stiff_lead_ms = 100;
// 红蝶/鹿头 技能分支(2026-11-28)：看到技能阶段开头就按游戏规则推出他什么时候进板子的完整砸中区，
// 让服务端开始倒板的时刻落在他进区前 dash_margin_ms：点击时刻 = 看到开头 + 预计进区 − W − 余量，W = 延迟 + C(见下)
static bool  dash_on = true;
static int   dash_margin_ms = 60;

// ---- 延迟自适配：W = 看到远端状态 → 服务端收到我们的放板并开始检查 ≈ RTT + C ----
// RTT = 游戏自己测的 cur_net_delay(左上角那个数，每 2 秒 ping 一次)；C = 本地/服务端处理开销，每次自动点击后用
// 「点击 → Python 看到板子状态变化」的用时 T 反推 C = T − 当时的 RTT，取最近 15 次中位数。样本不足 3 个用默认值。
// cur_net_delay 只有游戏调了 UIDeviceStatus.update_net_delay 才有(训练局/人机局实测读不到) → 按 0 算，整个 T 都记进 C；
// 默认 C = 180：11-24、11-28 两轮实测「用时」167~207ms
static const float NET_RTT_DEFAULT = 0.f, NET_C_DEFAULT = 180.f;
static float g_net_ms = -1.f;                 // 最近读到的游戏延迟，-1 = 没读到
static float g_c_samples[15];
static int   g_c_n = 0, g_c_pos = 0;
static float net_c()
{
    if (g_c_n < 3) return NET_C_DEFAULT;
    float s[15];
    memcpy(s, g_c_samples, sizeof(float) * g_c_n);
    for (int i = 1; i < g_c_n; i++) for (int j = i; j > 0 && s[j] < s[j - 1]; j--) { float x = s[j]; s[j] = s[j - 1]; s[j - 1] = x; }
    return s[g_c_n / 2];
}
static inline float net_rtt() { return g_net_ms >= 0.f ? g_net_ms : NET_RTT_DEFAULT; }
static inline float net_w()   { return net_rtt() + net_c(); }
static inline int   net_c_samples() { return g_c_n; }
static bool  show_range = false;           // 把附近板子的判定矩形画在地上
static int   hold_ms = 30;                 // 按住时长
static int   jitter_px = 50;              // 自动点击的位置随机半径(像素)，0 = 不随机。测试点击不随机
static int   jitter_ms = 5;                // 自动点击的按住时长随机 ±ms

// ---- 若辰写死的判定参数(游戏单位) ----
static const float HALF_LEN          = 8.25f;
static const float MARGIN            = 0.38f;
static const float SELF_BOARD_MAX    = 25.0f;
static const float HUNTER_SELF_MAX_M = 3.0f;
static const float CLOWN_RADIUS      = 80.0f;
static const int   CLOWN_ACTION      = 0x1802CE;
static const int64_t MIN_TAP_INTERVAL_MS = 800;
static const int64_t CLEAR_LAST_BOARD_MS = 150;
static const int   LOOP_US           = 10000;   // 10ms 一轮
static const int   MAX_BOARDS        = 64;
static const int   MAX_RECTS         = 8;
static const float HEIGHT_MAX        = 15.0f;   // 监管与自身的高度差上限(约 1.26 米)，见 hit_test

static inline float clamp_width(float w) { return w < WIDTH_MIN ? WIDTH_MIN : (w > WIDTH_MAX ? WIDTH_MAX : w); }

// ---- 读线程发布过来的板子对象(双缓冲) ----
static uint64_t g_boards[2][MAX_BOARDS];
static int      g_board_n[2] = {0, 0};
static std::atomic<int> g_board_active{0};

static void publish_boards(const uint64_t *b, int n)
{
    int w = 1 - g_board_active.load();
    if (n > MAX_BOARDS) n = MAX_BOARDS;
    memcpy(g_boards[w], b, sizeof(uint64_t) * n);
    g_board_n[w] = n;
    g_board_active.store(w);
}

// ---- 给绘制侧的判定矩形(双缓冲) ----
struct RangeRect {
    uint64_t obj;
    float cx, cy, cz;      // 板子位置 X / Y / 高度
    float ux, uy;          // 单位朝向
    float a, b;            // 沿朝向半长 / 垂直半宽(已含 0.38)
    float r;               // >0 = 小丑拉锯的圆形判定半径
    bool  candidate;       // 这一轮命中的那块
    bool  armed;           // 僵直补砸会接管的那块：画成绿色(完整砸中区)，不受「显示判定范围」开关限制
    float remain_ms;       // armed 时离僵直结束还剩多久，<0 = 还没到最后一段
};
static RangeRect g_rects[2][MAX_RECTS];
static int       g_rect_n[2] = {0, 0};
static std::atomic<int> g_rect_active{0};

// ---- 面板状态 ----
static char g_status[160] = "";   // 空 = 未开启，见 status_text()
static std::atomic<int> g_tap_ok{0}, g_tap_fail{0}, g_confirmed{0};
static char g_last_result[128] = "-";
static float g_half_wid = 6.0f;            // 本轮半宽
static std::atomic<int64_t> g_test_request{0};
// 游戏主交互按钮状态(盖板线程独占读写)
static int64_t g_btn_st = -1;

static int64_t now_ms()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static inline bool finite3(const float *v)
{
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2])
        && fabsf(v[0]) + fabsf(v[1]) + fabsf(v[2]) > 0.0001f;
}

// 场景对象坐标：out = {X, Y, 高度}(跟若辰一样把水平两轴放前面)
static bool read_pos(uint64_t obj, float out[3], uint64_t *coor_out = nullptr)
{
    uint64_t coor = SceneLayout::coor(obj);
    if (coor < 0x5000000000ULL || coor >= 0x8000000000ULL) return false;
    float raw[3];
    if (!vm_readv(coor + 0xa0, raw, sizeof(raw))) return false;
    out[0] = raw[0]; out[1] = raw[2]; out[2] = raw[1];
    if (coor_out) *coor_out = coor;
    return finite3(out);
}

// [[obj+0x750]+0x30]，前后两次读 +0x750 一致才算数(sub_344D7C 同款)。
// 现在只用来读监管动作号(小丑拉锯)，板子状态已改走 Python；这个动作号还是写死偏移，在迁移待办里
static bool read_state(uint64_t obj, int &state)
{
    uint64_t c1 = getPtr64(obj + 0x750);
    if (c1 < 0x5000000000ULL || c1 >= 0x8000000000ULL) return false;
    int32_t v = 0;
    if (!vm_readv(c1 + 0x30, &v, 4)) return false;
    if (getPtr64(obj + 0x750) != c1) return false;
    state = v;
    return true;
}

static inline float hdist(const float *a, const float *b)
{
    float dx = a[0] - b[0], dy = a[1] - b[1];
    return sqrtf(dx * dx + dy * dy);
}

// 场景对象类名(跟读线程同一条，走 SceneLayout 当前生效的类名链；2026-11-18 补：原来这里还写死老五跳链，新版读不出)。
// 监管对象一局只有一两个，按地址缓存
static std::string class_name_of(uint64_t obj)
{
    static std::unordered_map<uint64_t, std::pair<uint64_t, std::string>> cache;
    const SceneLayout::Chain ch = SceneLayout::name_chain();
    uint64_t head = getPtr64(obj + ch.hop[0]);
    auto it = cache.find(obj);
    if (it != cache.end() && it->second.first == head) return it->second.second;
    uint64_t name_obj = SceneLayout::name_node(head, ch);
    if (!name_obj) return std::string();
    int len = getDword(name_obj + ch.fin + 8);
    if (len <= 0 || len >= 256) return std::string();
    std::string s(len, '\0');
    if (!vm_readv(getPtr64(name_obj + ch.fin), &s[0], len)) return std::string();
    if (cache.size() > 16) cache.clear();
    cache[obj] = std::make_pair(head, s);
    return s;
}

// 板子的静态信息(位置/朝向)按对象缓存
struct BoardInfo {
    float pos[3];
    float dir[2];          // 已归一化
    bool  dir_ok;
    int64_t read_ms;
};

// 命中判定，sub_34517C 的等价实现。S=自身 H=监管 P=板子
// 比若辰多一道高度差：游戏 is_unit_in_hit_range 用三维距离(x² = dist² − y² < 12²)，监管离地约 1 米以上就砸不中。
// 为的是孽蜥起跳/滞空(脚本 skills/wildman/jump，孽蜥代号 wildman、模型 lizard)。拿自身脚底比(自己就站在板边)
static bool hit_test(const float *S, const float *H, const BoardInfo &b, float half_wid, bool circle)
{
    if (hdist(S, H) / dist_scale > HUNTER_SELF_MAX_M) return false;
    if (fabsf(H[2] - S[2]) > HEIGHT_MAX) return false;
    if (hdist(S, b.pos) > SELF_BOARD_MAX) return false;
    if (circle) return hdist(H, b.pos) <= CLOWN_RADIUS;
    if (!b.dir_ok) return false;
    float dx = H[0] - b.pos[0], dy = H[1] - b.pos[1];
    float along = fabsf(dx * b.dir[0] + dy * b.dir[1]);
    float perp  = fabsf(b.dir[0] * dy - b.dir[1] * dx);
    if (along > HALF_LEN + MARGIN) return false;
    return perp <= half_wid + MARGIN;
}

// 游戏自己的完整砸中区 iCommonPanel.is_unit_in_hit_range(USEING)：y = |沿 forward 的分量| < 13-3，x² = 三维距离² - y² < 12²。
// forward = unit.model 的 world_rotation_matrix.forward = 模型场景对象旋转的 Z 轴行 +0x90/+0x94/+0x98
// (镜面法向那次跟 Python world_transformation 第 3 行核对过)。各边只收 0.05(约 4 毫米，用户要尽可能少)
static const float ZONE_Y = 10.0f, ZONE_X = 12.0f, ZONE_MARGIN = 0.05f;
static bool panel_forward(uint64_t scene, float f[3])          // f = {X, 水平Y, 高度}，已归一化
{
    uint64_t coor = scene ? SceneLayout::coor(scene) : 0;
    float r[3];
    if (coor < 0x5000000000ULL || coor >= 0x8000000000ULL || !vm_readv(coor + 0x90, r, sizeof(r))) return false;
    float len = sqrtf(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
    if (!std::isfinite(len) || len < 0.01f || fabsf(r[1]) > 0.5f * len) return false;   // 板子立在地上，forward 应当基本水平
    f[0] = r[0] / len; f[1] = r[2] / len; f[2] = r[1] / len;
    return true;
}
static bool zone_test(const float *H, const float *P, const float f[3])
{
    float dx = H[0] - P[0], dy = H[1] - P[1], dz = H[2] - P[2];
    float y = fabsf(dx * f[0] + dy * f[1] + dz * f[2]);
    float x2 = dx * dx + dy * dy + dz * dz - y * y;
    return y < ZONE_Y - ZONE_MARGIN && x2 < (ZONE_X - ZONE_MARGIN) * (ZONE_X - ZONE_MARGIN);
}

// ---- 监管速度估计(盖板线程独占，每个监管一份：联合狩猎两个监管共用一份会互相清空) ----
// 每轮记一个水平位置样本，取最近 VEL_WINDOW_MS 内的样本做最小二乘，得到速度向量(单位/秒)。
// 传送判据用"单次跳变距离 > TELEPORT_JUMP_M"，**不能用相邻样本换算的速度**：远端位置随网络包阶梯式更新
// (几轮不动、然后一跳)，冲刺越快那一跳换算出的速度越高，旧版"> 30m/s 算传送"会把快速冲刺误清掉，正好越快越漏。
struct HunterSample { int64_t t; float x, y; };
static const int   HIST_CAP = 32;
static const int64_t VEL_WINDOW_MS = 80;
static const float TELEPORT_JUMP_M = 5.0f;
struct Track { uint64_t obj; HunterSample hist[HIST_CAP]; int n; int64_t seen_ms; };
static Track g_tracks[PySelf::MAX_HUNTERS];

// ---- 菜单显示用的监管速度(双缓冲，盖板线程写、渲染线程读) ----
// 判定用的 80ms 窗口跟得紧但会跳(远端位置按网络包阶梯更新)，显示另用 300ms 窗口平滑；
// 历史最多 32 个样本 × 10ms ≈ 320ms，够用。只在盖板线程跑到监管那一步时有数(开启自动或显示判定范围、我是求生者)
static const int64_t SPEED_SHOW_WINDOW_MS = 300;
struct HunterSpeed { uint64_t obj; float mps; bool ok; };
static HunterSpeed g_speeds[2][PySelf::MAX_HUNTERS];
static int g_speed_n[2] = {0, 0};
static std::atomic<int> g_speed_active{0};

static void publish_speeds(const HunterSpeed *s, int n)
{
    int w = 1 - g_speed_active.load();
    if (n > 0) memcpy(g_speeds[w], s, sizeof(HunterSpeed) * n);
    g_speed_n[w] = n;
    g_speed_active.store(w);
}

static int hunter_speeds(HunterSpeed *out, int cap)
{
    int a = g_speed_active.load();
    int n = g_speed_n[a] < cap ? g_speed_n[a] : cap;
    memcpy(out, g_speeds[a], sizeof(HunterSpeed) * n);
    return n;
}

// 按监管对象取它的历史；没有就占用最久没见到的那格(换局/换人自然顶掉)
static Track &track_of(uint64_t obj, int64_t t)
{
    Track *old = &g_tracks[0];
    for (Track &k : g_tracks) {
        if (k.obj == obj) { k.seen_ms = t; return k; }
        if (k.seen_ms < old->seen_ms) old = &k;
    }
    old->obj = obj; old->n = 0; old->seen_ms = t;
    return *old;
}

static void hunter_track(Track &k, int64_t t, const float *H)
{
    if (k.n > 0) {
        const HunterSample &p = k.hist[k.n - 1];
        float dt = (float)(t - p.t) / 1000.f;
        if (dt <= 0.f) return;
        float dx = H[0] - p.x, dy = H[1] - p.y;
        if (dt > 0.25f || sqrtf(dx * dx + dy * dy) / dist_scale > TELEPORT_JUMP_M) k.n = 0;   // 断档或传送
    }
    if (k.n == HIST_CAP) { memmove(k.hist, k.hist + 1, sizeof(HunterSample) * (HIST_CAP - 1)); k.n--; }
    k.hist[k.n++] = {t, H[0], H[1]};
}

// 返回 false = 样本不够(少于 3 个或跨度不到 30ms，冲刺刚起步也要尽快出结果)。
// 2026-11-05 删了"刹车"判断(后半段速度 < 前半段 50% 就不预判)：远端位置随网络包阶梯更新，半个窗口(~40ms)里
// 有没有包是随机的，那个标志主要看包落在哪一半，冲刺中会被随机关掉预判；而急停是瞬间的，整体速度掉到门槛下就自然不预判了
static bool hunter_velocity(const Track &k, int64_t now, float &vx, float &vy, int64_t window_ms = VEL_WINDOW_MS)
{
    const HunterSample *h = k.hist;
    int first = k.n;
    while (first > 0 && now - h[first - 1].t <= window_ms) first--;
    int n = k.n - first;
    if (n < 3 || h[k.n - 1].t - h[first].t < 30) return false;
    double st = 0, sx = 0, sy = 0, stt = 0, stx = 0, sty = 0;
    for (int i = first; i < k.n; i++) {
        double tt = (double)(h[i].t - h[first].t) / 1000.0;
        st += tt; sx += h[i].x; sy += h[i].y; stt += tt * tt; stx += tt * h[i].x; sty += tt * h[i].y;
    }
    double den = n * stt - st * st;
    if (den <= 1e-9) return false;
    vx = (float)((n * stx - st * sx) / den);
    vy = (float)((n * sty - st * sy) / den);
    return true;
}

// ---- 红蝶/鹿头 技能分支：每段技能 × 每块板的预测结果(盖板线程独占) ----
// t_in/t_out 都从"看到这段技能开头"起算(毫秒)，按 PyDash::pos_at 的路线 5ms 一步测完整砸中区(zone_test)
static const float DASH_HORIZON_MS = 2000.f;
struct DashPlan {
    uint64_t inst = 0, board = 0; int64_t seen = 0;
    bool  computed = false, stays = false, entered = false, late_logged = false, logged = false;
    float t_in = -1.f, t_out = -1.f, w = 0.f, logged_t_in = -1.f;
};
static DashPlan g_plans[32];
static DashPlan &dash_plan_of(uint64_t inst, int64_t seen, uint64_t board)
{
    DashPlan *old = &g_plans[0];
    for (DashPlan &p : g_plans) {
        if (p.inst == inst && p.seen == seen && p.board == board) return p;
        if (p.seen < old->seen) old = &p;
    }
    *old = DashPlan();
    old->inst = inst; old->seen = seen; old->board = board;
    return *old;
}

static inline uint32_t xorshift(uint32_t &s)
{
    s ^= s << 13; s ^= s >> 17; s ^= s << 5;
    return s;
}

static inline float frand01(uint32_t &s)   // [0, 1)
{
    return (float)(xorshift(s) >> 8) * (1.0f / 16777216.0f);
}

// 随机模式：在 [下限, 上限] 之间按 0.1 步长抽一个宽度，返回半宽。下限 > 上限时按两者中小的为下限
static float pick_random_half_width(uint32_t &rng)
{
    float lo = clamp_width(width_lo), hi = clamp_width(width_hi);
    if (lo > hi) { float t = lo; lo = hi; hi = t; }
    int steps = (int)lroundf((hi - lo) * 10.0f);
    float w = lo + (float)(steps > 0 ? xorshift(rng) % (uint32_t)(steps + 1) : 0) * 0.1f;
    return w * 0.5f;
}

static void do_tap(const char *source)
{
    int r = Touch::InjectTap(touch_x, touch_y, hold_ms);
    if (r == Touch::INJECT_OK) g_tap_ok++; else g_tap_fail++;
    snprintf(g_last_result, sizeof(g_last_result), "%s %s (%.0f,%.0f)", source, Touch::InjectResultText(r), touch_x, touch_y);
    printf("[盖板] %s\n", g_last_result);
    fflush(stdout);
}

// 界面「测试点击」：交给盖板线程去点(注入要阻塞 hold_ms，不能在渲染线程里做)
static inline void request_test_tap() { g_test_request.store(now_ms()); }

static void thread_main()
{
    std::unordered_map<uint64_t, BoardInfo> infos;
    uint64_t last_board = 0;          // 点过的那块(若辰 [sp+0x70])
    int64_t  last_tap_ms = 0;         // 若辰 [sp+0x40]
    int64_t  last_candidate_ms = 0;
    uint64_t pending = 0;             // 点完等状态变化确认的那块
    float    pending_net = -1.f;      // 点击时的游戏延迟(给延迟自适配算 C)
    int64_t  pending_ms = 0;
    uint32_t rng = (uint32_t)now_ms() | 1;
    bool     last_random = false;
    float    last_lo = -1.f, last_hi = -1.f;
    int64_t  py_refresh_ms = 0;
    int      py_sum_last[4] = {-1, -1, -1, -1};
    std::unordered_map<uint64_t, bool> miss_last;   // 板子 obj -> 上次是不是 Python 读不到(只在切换时记日志)
    // 某块板现在立着吗：只看 Python。py_st 给日志用(-999 = 读不到)
    auto board_standing = [&](uint64_t o, const float *pos, int &py_st, int &how) {
        int p = -1;
        int pi = PyPanel::find(o, pos, how);
        bool pok = pi >= 0 && PyPanel::read_state(pi, p);
        py_st = pok ? p : -999;
        return pok && p == PyPanel::ST_IDLE;
    };

    while (true) {
        usleep(LOOP_US);

        int64_t t = now_ms();
        int64_t req = g_test_request.exchange(0);
        if (req != 0 && t - req < 1000) do_tap("test");

        // 固定模式每轮跟着滑块走；随机模式只在开关/上下限变了时重抽(点完一次也会重抽，见末尾)
        if (!random_width) {
            g_half_wid = clamp_width(width) * 0.5f;
        } else if (!last_random || width_lo != last_lo || width_hi != last_hi) {
            g_half_wid = pick_random_half_width(rng);
        }
        last_random = random_width; last_lo = width_lo; last_hi = width_hi;

        int w = 1 - g_rect_active.load();
        g_rect_n[w] = 0;

        if (!enabled && !show_range) {
            snprintf(g_status, sizeof(g_status), "%s", T("未开启", "off"));
            g_rect_n[w] = 0; g_rect_active.store(w);
            publish_speeds(nullptr, 0);
            usleep(20000);
            continue;
        }

        // 游戏主交互按钮(只有开着自动才需要)：每轮读，读成功才更新；偶发读失败(页换出/对象重建)沿用上一次的值，
        // 连续失败超过 BTN_HOLD_MS 才清空，免得一次失败就让"是不是放板"闪掉而漏点。"没有 UIBattle"是真的不在局内，立刻清空。
        // 延迟：游戏自己的放板检查每 ui_update_button_inv 帧才跑一次(UIBattleButton.tick_btn_alpha 的完整检查组)，
        // 屏幕上的按钮也是同一个值，手动按也受同样的延迟，这层绕不过去(2026-10-23 日志估 0.1~0.2s)
        // 场合先判(只读几个原子量，不碰游戏内存)：不是"经典/捉迷藏局 + 能操作的求生者"就不读按钮。2026-11-29
        // 原来先读按钮再判场合，玩监管/在大厅时也每 10ms 读一次
        const GameCtx::Ctx gc = GameCtx::get();
        const bool ctx_ok = (gc.classic() || gc.battle(PyCore::MODE_HIDESEEK)) && gc.survivor();
        if (enabled && !ctx_ok) g_btn_st = -1;
        if (enabled && ctx_ok) {
            static int64_t last_ok_ms = 0;
            static const int64_t BTN_HOLD_MS = 300;
            PyCore::InterButton ib;
            const char *why = "";
            if (PyRoot::g_ready.load() && PyCore::read_inter_button(ib, why)) {
                last_ok_ms = t;
                g_btn_st = ib.alpha_st;
                if (ib.net_ms >= 0.f) g_net_ms = ib.net_ms;
            } else {
                bool not_in_battle = strstr(why, "不在局内") || strstr(why, "not in match");   // PyCore::read_inter_button 的那条原因
                if (not_in_battle || t - last_ok_ms > BTN_HOLD_MS) g_btn_st = -1;
            }
        }

        // 场合：经典局或捉迷藏局(两边都能放板，见 SKILL #47) + 能操作的求生者(捉迷藏里变成道具时不能交互，不跑)
        uint64_t self = 0;
        if (!ctx_ok || !PySelf::anchor(self)) {
            snprintf(g_status, sizeof(g_status), "%s", !ctx_ok ? T("不是求生者/不在经典或捉迷藏局内", "not survivor / not in classic or hide&seek match")
                                                               : T("自身未就绪", "self not ready"));
            g_rect_active.store(w);
            publish_speeds(nullptr, 0);
            usleep(20000);
            continue;
        }
        float S[3];
        if (!read_pos(self, S)) {
            snprintf(g_status, sizeof(g_status), "%s", T("自身坐标读不到", "self position unreadable"));
            g_rect_active.store(w);
            publish_speeds(nullptr, 0);
            continue;
        }

        // 监管：联合狩猎(2v8)有两个，逐个读坐标、测速，下面对每块板任一监管命中就算
        // 霸体(super_armor)的照样读坐标测速(霸体结束时速度现成)，只是不参与命中：游戏 is_butcher_can_hit 直接不判
        struct Hunter { float H[3]; float vx, vy, mps; bool pred_on, circle, armor; PyStiff::Result stiff; PyDash::Event dash; uint64_t inst; };
        PySelf::HunterTarget tgs[PySelf::MAX_HUNTERS];
        uint64_t bodies[PySelf::MAX_HUNTERS];
        int nbody = PySelf::hunter_targets(tgs, PySelf::MAX_HUNTERS);
        for (int i = 0; i < nbody; i++) bodies[i] = tgs[i].obj;
        Hunter hs[PySelf::MAX_HUNTERS];
        HunterSpeed spd[PySelf::MAX_HUNTERS];
        int nh = 0, nearest = -1, nspd = 0;
        bool wheel_form = false;
        for (int i = 0; i < nbody; i++) {
            Hunter &h = hs[nh];
            h.stiff = {PyStiff::NONE, -1.f, 0, 0};
            if (enabled && stiff_on) h.stiff = PyStiff::update(tgs[i].inst, t);   // 每轮都跟，才能看到阶段开头
            if (!read_pos(bodies[i], h.H)) continue;
            h.armor = tgs[i].armor;
            h.inst = tgs[i].inst;
            h.dash = PyDash::Event();
            if (enabled && dash_on) {                                // 每轮都跟，才能看到阶段开头
                h.dash = PyDash::update(tgs[i].inst, bodies[i], t, h.H, S, PySelf::self_uid());
                PyDash::check_moved(tgs[i].inst, t, h.H);
            }
            // 破轮轮形态不放板：ButcherUnit._recover_broken_wheel 在 broken_wheel 为真时 _change_another_model，
            // 当前 model 换成 xxx_wheel.gim(每款皮肤都有一个；polun_e_pzz_wheel_dingzi 是钉子不是本体)
            std::string cn = class_name_of(bodies[i]);
            if (cn.find("polun") != std::string::npos && cn.find("wheel") != std::string::npos
                && cn.find("dingzi") == std::string::npos) { wheel_form = true; continue; }
            // 鹿头(模型 dm65_butcher_ll)：出钩预判要当前图的碰撞网格，见到就预载(2 秒查一次场景 id，换图才重载)
            if (enabled && dash_on && cn.find("butcher_ll") != std::string::npos) PyDash::ensure_mesh();
            // 快速监管预判：速度过门槛才把位置往前推(见 predict_fast 的说明)
            Track &k = track_of(bodies[i], t);
            hunter_track(k, t, h.H);
            h.vx = h.vy = h.mps = 0.f;
            h.pred_on = false;
            if (hunter_velocity(k, t, h.vx, h.vy)) {
                h.mps = sqrtf(h.vx * h.vx + h.vy * h.vy) / dist_scale;
                if (enabled && dash_on) PyDash::calib_forward(bodies[i], h.vx, h.vy, h.mps);   // 模型朝向正负号自校准(出钩射线用)
#if AUTOPALLET_LEGACY_PREDICT
                h.pred_on = predict_fast && h.mps > fast_mps;
#endif
            }
            {   // 菜单显示用的平滑速度(不参与判定)
                float sx = 0.f, sy = 0.f;
                HunterSpeed &sp = spd[nspd++];
                sp.obj = bodies[i];
                sp.ok = hunter_velocity(k, t, sx, sy, SPEED_SHOW_WINDOW_MS);
                sp.mps = sp.ok ? sqrtf(sx * sx + sy * sy) / dist_scale : 0.f;
            }
            // 小丑拉锯改圆形判定
            int action = 0;
            h.circle = cn.find("butcher_sxwd") != std::string::npos && read_state(bodies[i], action)
                    && action > CLOWN_ACTION - 4 && action < CLOWN_ACTION + 4;
            if (nearest < 0 || hdist(S, h.H) < hdist(S, hs[nearest].H)) nearest = nh;
            nh++;
        }
        publish_speeds(spd, nspd);
        bool any_circle = false, any_pred = false;
        for (int i = 0; i < nh; i++) { any_circle |= hs[i].circle; any_pred |= hs[i].pred_on; }

        // 板子：静态信息按对象缓存 2 秒
        int ba = g_board_active.load();
        int nb = g_board_n[ba];
        uint64_t boards[MAX_BOARDS];
        memcpy(boards, g_boards[ba], sizeof(uint64_t) * nb);
        if (infos.size() > 256) infos.clear();

        // Python 板子表 1 秒重扫一次；配对统计变了就打一行(看指针配得上几块、靠坐标配上几块、几块配不上)
        if (t - py_refresh_ms > 1000) {
            py_refresh_ms = t;
            int pn = PyPanel::refresh();
            int c[6] = {0, 0, 0, 0, 0, 0}, nread = 0;
            for (int i = 0; i < nb; i++) {
                auto it = infos.find(boards[i]);
                if (it == infos.end()) continue;
                int how = 0;
                PyPanel::find(boards[i], it->second.pos, how);
                c[how]++; nread++;
            }
            int ptr = c[1] + c[3] + c[4] + c[5];
            if (pn != py_sum_last[0] || ptr != py_sum_last[1] || c[2] != py_sum_last[2] || c[0] != py_sum_last[3]) {
                printf("[板子Py] %s；场景板 %d 块(已读位置 %d)：model指针 %d、idle模型 %d、putdown模型 %d、destroy模型 %d、坐标 %d、配不上 %d\n",
                       PyPanel::status_text(), nb, nread, c[1], c[3], c[4], c[5], c[2], c[0]);
                py_sum_last[0] = pn; py_sum_last[1] = ptr; py_sum_last[2] = c[2]; py_sum_last[3] = c[0];
            }
            // 样本(每张 Python 表打一次，表首实例变了 = 换局)：前 3 块的各指针/坐标/状态 + 离它最近的场景板，查配对为什么失败
            static uint64_t dumped_first = 0;
            if (pn > 0 && nread > 0 && PyPanel::g_list[0].inst != dumped_first) {
                dumped_first = PyPanel::g_list[0].inst;
                for (int k = 0; k < pn && k < 3; k++) {
                    const PyPanel::Panel &pp = PyPanel::g_list[k];
                    int st = -999; PyPanel::read_state(k, st);
                    uint64_t nobj = 0; float nd = 1e9f;
                    const float pyh[3] = {pp.pos[0], pp.pos[2], pp.pos[1]};   // Python {X,高度,Y} → 本文件约定 {X,Y,高度}
                    for (int i = 0; i < nb; i++) {
                        auto it = infos.find(boards[i]);
                        if (it == infos.end() || !pp.pos_ok) continue;
                        float d = hdist(pyh, it->second.pos);
                        if (d < nd) { nd = d; nobj = boards[i]; }
                    }
                    printf("[板子Py] 样本#%d inst=0x%llx state=%d model=%d→0x%llx(%s) static=%d idle=0x%llx putdown=0x%llx destroy=0x%llx\n",
                           k, (unsigned long long)pp.inst, st, (int)pp.model_ok, (unsigned long long)pp.scene,
                           pp.scene ? class_name_of(pp.scene).c_str() : "-", (int)pp.ssm_ok,
                           (unsigned long long)pp.st_scene[0], (unsigned long long)pp.st_scene[1], (unsigned long long)pp.st_scene[2]);
                    if (nobj) {
                        const BoardInfo &bi = infos[nobj];
                        printf("[板子Py]   position=(%.1f,%.1f,%.1f) ok=%d ；最近场景板 0x%llx(%s) 位置=(%.1f,%.1f,%.1f) 水平距离 %.1f\n",
                               pp.pos[0], pp.pos[1], pp.pos[2], (int)pp.pos_ok, (unsigned long long)nobj, class_name_of(nobj).c_str(),
                               bi.pos[0], bi.pos[1], bi.pos[2], nd);
                    } else {
                        printf("[板子Py]   position=(%.1f,%.1f,%.1f) ok=%d ；没算最近场景板\n", pp.pos[0], pp.pos[1], pp.pos[2], (int)pp.pos_ok);
                    }
                }
            }
        }

        uint64_t best = 0;
        float best_d = 1e30f;
        bool  best_pred = false;                     // 命中来自预判(监管还没进区)
        uint64_t sb = 0;                             // 僵直补砸的板(完整砸中区里有僵直监管)
        float sb_d = 1e30f, sb_remain = -1.f;
        bool  sb_final = false;                      // 已经是最后一段(能倒数)
        float sb_f[3] = {0, 0, 0};
        int   armor_h = -1;                          // 有霸体监管站在某块板的判定区里(不放，状态行提示)
        uint64_t db = 0;                             // 红蝶/鹿头 分支：到点该砸的板
        float db_d = 1e30f, db_since = 0.f, db_wait = 1e30f;
        PyDash::Kind db_kind = PyDash::NONE, db_wait_kind = PyDash::NONE;
        DashPlan db_plan;
        int near_n = 0, standing_n = 0;
        for (int i = 0; i < nb; i++) {
            uint64_t o = boards[i];
            auto it = infos.find(o);
            if (it == infos.end() || t - it->second.read_ms > 2000) {
                BoardInfo bi{};
                uint64_t coor = 0;
                if (!read_pos(o, bi.pos, &coor)) { infos.erase(o); continue; }
                float d[2] = {0, 0};
                bi.dir_ok = vm_readv(coor + 0xb8, &d[0], 4) && vm_readv(coor + 0xc0, &d[1], 4)
                         && std::isfinite(d[0]) && std::isfinite(d[1]);
                float len = sqrtf(d[0] * d[0] + d[1] * d[1]);
                if (bi.dir_ok && len > 0.00001f) { bi.dir[0] = d[0] / len; bi.dir[1] = d[1] / len; }
                else bi.dir_ok = false;
                bi.read_ms = t;
                it = infos.insert_or_assign(o, bi).first;
            }
            const BoardInfo &bi = it->second;
            if (hdist(S, bi.pos) > SELF_BOARD_MAX) continue;       // 若辰的预筛([sp+0xcdc])
            near_n++;

            int pst = -999, how = 0;
            bool standing = board_standing(o, bi.pos, pst, how);
            if (standing) standing_n++;
            {   // 附近的板 Python 读不到 → 不放板。只在"读得到↔读不到"切换时记一行
                const bool miss = pst == -999;
                auto lm = miss_last.find(o);
                if (lm == miss_last.end() ? miss : lm->second != miss)
                    printf(miss ? "[盖板] Python 读不到板子状态，不放板 obj=0x%llx 配对=%s 位置=(%.1f,%.1f) 离我%.1f Python板子: %s\n"
                                : "[盖板] 板子状态恢复可读 obj=0x%llx 配对=%s 位置=(%.1f,%.1f) 离我%.1f Python板子: %s\n",
                           (unsigned long long)o, PyPanel::how_name(how), bi.pos[0], bi.pos[1], hdist(S, bi.pos), PyPanel::status_text());
                miss_last[o] = miss;
                if (miss_last.size() > 512) miss_last.clear();
            }

            bool hit = false, hit_pred = false;
            for (int h = 0; standing && h < nh && !hit; h++) {
                const Hunter &hu = hs[h];
                if (hu.armor) {                                      // 霸体：不判，只记一下"在区里"给状态行
                    if (armor_h < 0 && hit_test(S, hu.H, bi, g_half_wid, hu.circle)) armor_h = h;
                    continue;
                }
                if (hu.stiff.kind != PyStiff::NONE) {                // 僵直：动不了，不走立即砸/预判，拖到结束前再砸
                    const int pi = PyPanel::find(o, bi.pos, how);
                    float f[3];
                    if (pi >= 0 && panel_forward(PyPanel::g_list[pi].scene, f)) {
                        if (zone_test(hu.H, bi.pos, f)) {
                            float d = hdist(S, bi.pos);
                            if (d < sb_d) {
                                sb_d = d; sb = o; sb_final = hu.stiff.kind == PyStiff::FINAL; sb_remain = hu.stiff.remain_ms;
                                memcpy(sb_f, f, sizeof(f));
                            }
                        }
                        static uint64_t axis_logged[32]; static int axis_n = 0;   // 每块板记一次：原矩形方向与 forward 的夹角余弦(推断应≈0，即 +0xb8 = 板长方向)
                        bool seen = false;
                        for (int a = 0; a < axis_n; a++) seen |= axis_logged[a] == o;
                        if (!seen && axis_n < 32 && bi.dir_ok) {
                            axis_logged[axis_n++] = o;
                            printf("[僵直] 板子 0x%llx forward=(%.2f,%.2f) 原方向=(%.2f,%.2f) 余弦=%.2f\n", (unsigned long long)o, f[0], f[1],
                                   bi.dir[0], bi.dir[1], f[0] * bi.dir[0] + f[1] * bi.dir[1]);
                        }
                        continue;
                    }
                    // forward 读不到：这块板不做僵直补砸，走原来的逻辑
                }
                hit = hit_test(S, hu.H, bi, g_half_wid, hu.circle);
#if AUTOPALLET_LEGACY_PREDICT
                if (hit || hit_pred || !hu.pred_on) continue;
                // 每 5ms 一个预测点，推到 lead_ms 为止(20ms 步长在高速下一步近半个判定区，会跳过边角)；高度沿用当前值
                for (int dt = 5; dt <= lead_ms && !hit_pred; dt += 5) {
                    float P[3] = {hu.H[0] + hu.vx * dt / 1000.f, hu.H[1] + hu.vy * dt / 1000.f, hu.H[2]};
                    hit_pred = hit_test(S, P, bi, g_half_wid, hu.circle);
                }
#endif
            }
            // 红蝶/鹿头 技能分支：按游戏规则推出他进/出这块板完整砸中区的时刻，排点击时间
            for (int h = 0; standing && h < nh; h++) {
                const Hunter &hu = hs[h];
                if (hu.armor || hu.dash.kind == PyDash::NONE) continue;
                const int pi = PyPanel::find(o, bi.pos, how);
                float f[3];
                if (pi < 0 || !panel_forward(PyPanel::g_list[pi].scene, f)) continue;
                DashPlan &pl = dash_plan_of(hu.inst, hu.dash.seen_ms, o);
                // 鹿头钩墙(1415)路线开头就定了，算一次；红蝶目标在动、出钩时链子跟着朝向走，每轮重算
                if (!pl.computed || hu.dash.kind != PyDash::CHAIN) {
                    pl.computed = true;
                    pl.t_in = pl.t_out = -1.f; pl.stays = false;
                    for (float tt = 0.f; tt <= DASH_HORIZON_MS; tt += 5.f) {
                        float P[3]; bool done = false;
                        if (!PyDash::pos_at(hu.dash, tt, P, done)) break;
                        bool in = zone_test(P, bi.pos, f);
                        if (in && pl.t_in < 0.f) pl.t_in = tt;
                        if (!in && pl.t_in >= 0.f) { pl.t_out = tt; break; }
                        if (done) { pl.stays = in; break; }
                    }
                    pl.w = net_w();
                    // 日志只在第一次算出来、或进区时刻变了 50ms 以上时打(红蝶每轮重算)
                    const bool changed = hu.dash.target_ok && (!pl.logged || (pl.t_in >= 0.f) != (pl.logged_t_in >= 0.f)
                                                               || fabsf(pl.t_in - pl.logged_t_in) > 50.f);
                    if (changed) {
                        pl.logged = true; pl.logged_t_in = pl.t_in;
                        if (pl.t_in >= 0.f)
                            printf("[冲刺] 预测 %s 板子=0x%llx 进区=%.0fms %s%.0fms W=%.0f(延迟%.0f+C%.0f) 余量=%d 计划=看到后%.0fms 离我%.1f\n",
                                   PyDash::kind_name(hu.dash.kind), (unsigned long long)o, pl.t_in, pl.stays ? "停在区里" : "出区=",
                                   pl.stays ? 0.f : pl.t_out, pl.w, net_rtt(), net_c(), dash_margin_ms,
                                   pl.t_in - pl.w - dash_margin_ms, hdist(S, bi.pos));
                        else
                            printf("[冲刺] 预测 %s 板子=0x%llx 路线不经过砸中区\n", PyDash::kind_name(hu.dash.kind), (unsigned long long)o);
                        fflush(stdout);
                    }
                    if (!hu.dash.target_ok) pl.computed = false;         // 目标还没读到：下一轮再算
                }
                if (!pl.entered && zone_test(hu.H, bi.pos, f)) {        // 对照：他实际什么时候进的区(我们画面上)
                    pl.entered = true;
                    printf("[冲刺] 实际进区 %s 板子=0x%llx 看到后%lldms(预测%.0f，画面比服务端晚约半个延迟)\n",
                           PyDash::kind_name(hu.dash.kind), (unsigned long long)o, (long long)(t - hu.dash.seen_ms), pl.t_in);
                    fflush(stdout);
                }
                if (pl.t_in < 0.f) continue;
                const float since = (float)(t - hu.dash.seen_ms);
                const float tap_at = pl.t_in - pl.w - dash_margin_ms;
                const bool too_late = !pl.stays && pl.t_out >= 0.f && since > pl.t_out - pl.w - 33.f;
                if (too_late) {
                    if (!pl.late_logged) { pl.late_logged = true; printf("[冲刺] 来不及 %s 板子=0x%llx 看到后%.0fms 出区=%.0f W=%.0f\n",
                                                                         PyDash::kind_name(hu.dash.kind), (unsigned long long)o, since, pl.t_out, pl.w); fflush(stdout); }
                    continue;
                }
                const float d = hdist(S, bi.pos);
                if (since >= tap_at) {
                    if (d < db_d) { db_d = d; db = o; db_kind = hu.dash.kind; db_since = since; db_plan = pl; }
                } else if (tap_at - since < db_wait) {
                    db_wait = tap_at - since; db_wait_kind = hu.dash.kind;
                }
            }
            if (hit || hit_pred) {
                float d = hdist(S, bi.pos);
                if (d < best_d) { best_d = d; best = o; best_pred = !hit; }
            }
            if (show_range && standing && g_rect_n[w] < MAX_RECTS) {
                RangeRect &r = g_rects[w][g_rect_n[w]++];
                r.obj = o;
                r.cx = bi.pos[0]; r.cy = bi.pos[1]; r.cz = bi.pos[2];
                r.ux = bi.dir[0]; r.uy = bi.dir[1];
                r.a = HALF_LEN + MARGIN; r.b = g_half_wid + MARGIN;
                r.r = any_circle ? CLOWN_RADIUS : 0.f;
                r.candidate = false;
                r.armed = false; r.remain_ms = -1.f;
            }
        }
        for (int i = 0; i < g_rect_n[w]; i++) g_rects[w][i].candidate = best != 0 && g_rects[w][i].obj == best;
        // 另一个监管已经按原逻辑命中时听原逻辑的。绿框只在真会接管时画：按钮是放板、没点过、不在冷却
        if (best != 0 || db != 0 || db_wait < 1e29f || !enabled) sb = 0;   // 技能分支在排队/到点时不走僵直补砸
        if (sb && g_btn_st == ALPHA_PUT_PANEL && sb != last_board && !(last_tap_ms && t - last_tap_ms < MIN_TAP_INTERVAL_MS)) {
            const BoardInfo &bi = infos[sb];
            RangeRect &r = g_rects[w][g_rect_n[w] < MAX_RECTS ? g_rect_n[w]++ : MAX_RECTS - 1];
            float hl = sqrtf(sb_f[0] * sb_f[0] + sb_f[1] * sb_f[1]);
            r.obj = sb;
            r.cx = bi.pos[0]; r.cy = bi.pos[1]; r.cz = bi.pos[2];
            r.ux = sb_f[0] / hl; r.uy = sb_f[1] / hl;
            r.a = ZONE_Y; r.b = ZONE_X; r.r = 0.f;
            r.candidate = false; r.armed = true;
            r.remain_ms = sb_final ? (sb_remain > 0.f ? sb_remain : 0.f) : -1.f;
        }
        g_rect_active.store(w);

        // 点完的那块：Python 状态离开 1(IDLE) = 放下了
        if (pending) {
            int pst = -999, how = 0;
            auto pit = infos.find(pending);
            bool still = pit != infos.end() ? board_standing(pending, pit->second.pos, pst, how) : true;
            if (pst != -999 && !still) {
                g_confirmed++;
                printf("[盖板] 板子状态已变化 obj=0x%llx Python=%d(%s) 用时=%lldms\n",
                       (unsigned long long)pending, pst, PyPanel::state_name(pst), (long long)(t - pending_ms));
                // 延迟自适配：用时 ≈ 延迟 + C ⇒ C 样本 = 用时 − 点击时的延迟
                {   // 点击时延迟读不到按 0(跟 net_rtt() 的默认一致)，整个用时都记进 C
                    if (pending_net < 0.f) pending_net = NET_RTT_DEFAULT;
                    float c = (float)(t - pending_ms) - pending_net;
                    if (c >= 0.f && c <= 400.f) {
                        g_c_samples[g_c_pos] = c; g_c_pos = (g_c_pos + 1) % 15; if (g_c_n < 15) g_c_n++;
                        printf("[延迟] 样本 用时=%lldms 当时延迟=%.0fms C=%.0f → 中位C=%.0f(样本%d) 现在W=%.0f\n",
                               (long long)(t - pending_ms), pending_net, c, net_c(), g_c_n, net_w());
                    }
                }
                fflush(stdout);
                pending = 0;
            } else if (t - pending_ms > 3000) {
                pending = 0;                                         // 3 秒没倒，不再跟踪
            }
        }

        if (!enabled) {
            snprintf(g_status, sizeof(g_status), "%s", T("仅显示范围(未开启自动)", "range only (auto off)"));
            continue;
        }
        if (nh == 0) {
            snprintf(g_status, sizeof(g_status), "%s", wheel_form ? T("破轮轮形态(不放板)", "Breaking Wheel in wheel form (no pallet)") : T("没有监管", "no hunter"));
            continue;
        }
        if (near_n == 0)       { snprintf(g_status, sizeof(g_status), T("附近没有板子(板子%d)", "no pallet nearby (pallets %d)"), nb); last_board = 0; continue; }
        if (standing_n == 0)   { snprintf(g_status, sizeof(g_status), "%s", T("附近没有立着的板子", "no standing pallet nearby")); }

        bool from_dash = false;
        if (best == 0 && db) {
            best = db;
            from_dash = true;
        } else if (best == 0 && db_wait < 1e29f) {                   // 红蝶/鹿头 路线会进区，还没到点
            last_candidate_ms = t;
            snprintf(g_status, sizeof(g_status), T("%s，%.0fms 后砸", "%s, tapping in %.0fms"), PyDash::kind_label(db_wait_kind), db_wait);
            continue;
        }

        bool from_stiff = false;
        if (best == 0 && sb) {
            if (!sb_final || sb_remain > (float)stiff_lead_ms) {     // 还早，等
                last_candidate_ms = t;
                if (sb_final) snprintf(g_status, sizeof(g_status), T("监管僵直，%.1f 秒后砸", "hunter stiff, tapping in %.1fs"), (sb_remain - stiff_lead_ms) / 1000.f);
                else          snprintf(g_status, sizeof(g_status), "%s", T("监管僵直，等最后一段", "hunter stiff, waiting for last phase"));
                continue;
            }
            best = sb;
            from_stiff = true;
        }

        if (best == 0) {
            if (t - last_candidate_ms >= CLEAR_LAST_BOARD_MS) last_board = 0;
            if (armor_h >= 0) snprintf(g_status, sizeof(g_status), "%s", T("霸体监管在判定区(不放板)", "super-armored hunter in range (no pallet)"));
            else if (standing_n) snprintf(g_status, sizeof(g_status), T("监测中%s 监管%d 最近%.1fm 速度%.1fm/s%s", "watching%s hunters %d nearest %.1fm %.1fm/s%s"),
                                     any_circle ? T("(小丑拉锯·圆形)", " (Smiley Face dash, circle)") : "", nh,
                                     hdist(S, hs[nearest].H) / dist_scale, hs[nearest].mps, any_pred ? T(" 预判中", " predicting") : "");
            continue;
        }
        last_candidate_ms = t;
        if (g_btn_st != ALPHA_PUT_PANEL) {
            snprintf(g_status, sizeof(g_status), T("命中但游戏按钮不是放板(%lld)", "hit, but game button is not put-panel (%lld)"),
                     (long long)g_btn_st);
            continue;
        }
        if (best == last_board) { snprintf(g_status, sizeof(g_status), "%s", T("这块已经点过", "already tapped this one")); continue; }
        if (last_tap_ms && t - last_tap_ms < MIN_TAP_INTERVAL_MS) { snprintf(g_status, sizeof(g_status), "%s", T("冷却中", "cooling down")); continue; }

        last_tap_ms = t;
        // 位置：角度均匀、半径均匀(面积上偏向中心)；时长：hold_ms ± jitter_ms，不低于 10ms
        float tx = touch_x, ty = touch_y;
        if (jitter_px > 0) {
            float ang = frand01(rng) * 6.2831853f, rad = frand01(rng) * (float)jitter_px;
            tx += rad * cosf(ang);
            ty += rad * sinf(ang);
        }
        int hold = hold_ms;
        if (jitter_ms > 0) hold += (int)(xorshift(rng) % (uint32_t)(2 * jitter_ms + 1)) - jitter_ms;
        if (hold < 10) hold = 10;
        int r = Touch::InjectTap(tx, ty, hold);
        if (r == Touch::INJECT_OK) {
            g_tap_ok++;
            last_board = best;
            pending = best;
            pending_ms = t;
            pending_net = g_net_ms;
        } else {
            g_tap_fail++;
        }
        snprintf(g_last_result, sizeof(g_last_result), T("auto %s (%.0f,%.0f) %dms 板子=0x%llx%s%s %.1fm/s", "auto %s (%.0f,%.0f) %dms pallet=0x%llx%s%s %.1fm/s"),
                 Touch::InjectResultText(r), tx, ty, hold, (unsigned long long)best, any_circle ? T(" 圆形", " circle") : "",
                 from_dash ? (db_kind == PyDash::BUTTERFLY ? T(" 红蝶", " Red Butterfly") : T(" 鹿头", " Bane"))
                 : from_stiff ? T(" 僵直", " stiff") : best_pred ? T(" 预判", " predicted") : "", hs[nearest].mps);
        if (from_stiff) printf("[僵直] 砸板 预计剩余=%.0fms 提前量=%d\n", sb_remain, stiff_lead_ms);
        if (from_dash) printf("[冲刺] 砸板 %s 看到后%.0fms 预测进区=%.0f %s%.0f W=%.0f(延迟%.0f+C%.0f) 余量=%d\n",
                              PyDash::kind_name(db_kind), db_since, db_plan.t_in, db_plan.stays ? "停在区里" : "出区=",
                              db_plan.stays ? 0.f : db_plan.t_out, db_plan.w, net_rtt(), net_c(), dash_margin_ms);
        printf("[盖板] %s 半宽=%.1f 随机=%d\n", g_last_result, g_half_wid, (int)random_width);
        fflush(stdout);
        if (random_width) g_half_wid = pick_random_half_width(rng);
        snprintf(g_status, sizeof(g_status), "%s", T("已点击", "tapped"));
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
static inline const char *last_result() { return g_last_result; }

static int ranges(RangeRect *out, int cap)
{
    int a = g_rect_active.load();
    int n = g_rect_n[a] < cap ? g_rect_n[a] : cap;
    memcpy(out, g_rects[a], sizeof(RangeRect) * n);
    return n;
}

} // namespace AutoPallet

#endif
