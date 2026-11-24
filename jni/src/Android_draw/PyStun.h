#ifndef IDV_PY_STUN_H
#define IDV_PY_STUN_H
// ============================================================================
// 我是求生者时，监管被击晕 -> 头顶显示还晕几秒(2026-11-24，先验实现，未上机；看日志「[眩晕]」预计/实际纠正)
// ============================================================================
// 游戏没有"还晕几秒"的现成字段，但所有击晕都走状态机(unit.state_machine)，读法和时长公式同 PyStiff.h。
// 认哪些状态 = AttributeComponent 里吃 STUN_RECOVER_SPEED(眩晕恢复速度)的那张表 + 闪光/先知：
//   14 挣脱落地 / 18 板子砸晕 / 24 扛人被砸 / 33 闪光 / 50 通用眩晕(电车撞晕也落到它) / 63 磁铁 / 64 诅咒 / 125 绑刀 / 147 先知
//   不用官方 butcher_state_classify.is_force_control：它漏了 18/33/147，又混进一堆"被推"。163 风吹是推走，也不算。
//   被电车撞飞那一下(65)还没晕，落地切到 50 才开始数。循环动作且不带 stun_time 的(绑刀的一种)没有时长，不显示。
// 亲眼看到状态开头才倒数；读不到就不显示，不猜。独立线程 30ms 一轮，跟自动盖板开没开无关。
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <unistd.h>
#include "PyStiff.h"
#include "PySelf.h"
#include "GameCtx.h"

namespace PyStun {

struct Entry { uint64_t obj; int64_t end_ms; };
// 故意不析构：本线程是 detach 的，进程退出时静态锁先被销毁、线程再去锁就会 FORTIFY abort(11-24 上机崩过一次)
static std::mutex &g_mu = *new std::mutex;
static Entry g_out[PySelf::MAX_HUNTERS];
static int   g_out_n = 0;

static int64_t now_ms()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// 绘制侧：这个场景对象在晕 -> 剩余秒数
static bool remain(uint64_t obj, float &sec)
{
    std::lock_guard<std::mutex> lk(g_mu);
    for (int i = 0; i < g_out_n; i++) {
        if (g_out[i].obj != obj) continue;
        const int64_t t = now_ms();
        sec = g_out[i].end_ms > t ? (g_out[i].end_ms - t) / 1000.f : 0.f;
        return true;
    }
    return false;
}

static bool is_stun_state(int64_t s)
{
    switch (s) { case 14: case 18: case 24: case 33: case 50: case 63: case 64: case 125: case 147: return true; default: return false; }
}

struct Track { uint64_t inst = 0; int64_t ok_ms = 0; int state = 0; double enter = 0; int64_t t0 = 0; float dur_ms = -1.f; bool seen = false; };
static Track g_tracks[PySelf::MAX_HUNTERS];
static int64_t g_i_sm = -1, g_i_state = -1, g_i_dict = -1, g_i_enter = -1, g_i_stp = -1;
static int g_log_left = 200;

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

static void end_phase(Track &k, int64_t now)
{
    if (k.state && k.seen && g_log_left > 0) {
        g_log_left--;
        printf("[眩晕] 结束 状态=%d 预计=%.0fms 实际=%lldms\n", k.state, k.dur_ms, (long long)(now - k.t0));
        fflush(stdout);
    }
    k.state = 0;
}

// 在晕且知道什么时候醒 -> true
static bool update(uint64_t inst, int64_t now, int64_t &end_ms)
{
    if (!PyCore::is_obj(inst)) return false;
    Track &k = track_of(inst);
    PyCore::InstView v, sv, ov;
    bool ok = false;
    if (!PyCore::inst_view(inst, v)) return false;
    uint64_t sm = PyCore::inst_attr(v, g_i_sm, "state_machine", ok);
    if (!ok || !PyCore::inst_view(sm, sv)) return false;
    uint64_t lst = PyCore::inst_attr(sv, g_i_state, "_state", ok);
    int64_t n = 0; uint64_t items = 0;
    if (!ok || !PyCore::read_list(lst, n, items) || n < 1 || n > 8) return false;
    int stun = 0;
    for (int64_t i = 0; i < n; i++) {
        int64_t s = 0;
        if (!PyCore::read_int(getPtr64(items + i * 8), s)) return false;
        if (is_stun_state(s)) stun = (int)s;
    }
    const bool fresh = k.ok_ms && now - k.ok_ms <= 150;     // 上一轮也读成功 -> 新出现的状态就是刚开始
    if (!stun) { k.ok_ms = now; end_phase(k, now); return false; }

    uint64_t sd = PyCore::inst_attr(sv, g_i_dict, "state_dict", ok);
    if (!ok || !PyCore::inst_view(PyCore::get_type_list(sd, stun), ov)) return false;
    PyCore::inst_attr(ov, g_i_enter, "state_enter_time", ok);
    double enter = 0, enter2 = 0;
    if (!ok || !PyStiff::read_f64(PyCore::inst_value_slot(ov, g_i_enter), enter)) return false;
    if (stun != k.state || enter != k.enter) {
        end_phase(k, now);
        uint64_t sp = PyCore::inst_attr(ov, g_i_stp, "st_params", ok);
        PyCore::Dict p;
        if (!ok || !PyCore::is_obj(sp) || getPtr64(sp + 8) != PyRoot::g_dict_type || !PyCore::read_dict(sp, p)) return false;
        float dur = PyStiff::phase_ms(stun, p);
        if (!PyStiff::read_f64(PyCore::inst_value_slot(ov, g_i_enter), enter2) || enter2 != enter) return false;
        k.state = stun; k.enter = enter; k.t0 = now; k.dur_ms = dur; k.seen = fresh;
        if (g_log_left > 0) {
            g_log_left--;
            printf("[眩晕] 进入 状态=%d 预计=%.0fms 看到开头=%d\n", stun, dur, (int)fresh);
            fflush(stdout);
        }
    }
    k.ok_ms = now;
    if (!k.seen || k.dur_ms < 0.f) return false;
    end_ms = k.t0 + (int64_t)k.dur_ms;
    return true;
}

static void thread_main()
{
    while (true) {
        usleep(30000);
        Entry out[PySelf::MAX_HUNTERS];
        int n = 0;
        // 场合跟自动盖板一样：经典局或捉迷藏局 + 我是求生者(变身中也照样能看)
        const GameCtx::Ctx gc = GameCtx::get();
        const bool run = PyRoot::g_ready.load() && (gc.classic() || gc.battle(PyCore::MODE_HIDESEEK))
                      && gc.side == GameCtx::SIDE_SURVIVOR;
        if (run) {
            PySelf::HunterTarget tg[PySelf::MAX_HUNTERS];
            int nh = PySelf::hunter_targets(tg, PySelf::MAX_HUNTERS);
            const int64_t t = now_ms();
            for (int i = 0; i < nh; i++) {
                int64_t end = 0;
                if (update(tg[i].inst, t, end)) out[n++] = {tg[i].obj, end};
            }
        }
        {
            std::lock_guard<std::mutex> lk(g_mu);
            memcpy(g_out, out, sizeof(Entry) * n);
            g_out_n = n;
        }
        if (!run) usleep(200000);
    }
}

static void start()
{
    static bool started = false;
    if (started) return;
    started = true;
    std::thread(thread_main).detach();
}

} // namespace PyStun
#endif
