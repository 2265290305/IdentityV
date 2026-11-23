#pragma once
// ============================================================================
// GameCtx.h —— 当前场合：阶段 / 模式 / 阵营 / 角色(2026-11-19)
// ============================================================================
// 每个功能入口只看这里，声明自己适用的场合(见 SKILL idv-reverse-resume 待办 #47 的表)：
//   阶段 + 模式  PyScene(ui_dict 键)：经典 UIBattle / 模仿者 UIBattleCopycat / 林中童话 UIBattleWaterFight / 捉迷藏 UIBattleHideSeek
//               另外经典键下 PySelf::copycat_active() 成立时也算模仿者(老判据，上机验过)
//   阵营        PySelf::camp() = g_cam_ctrl.unit 的 unit_type：1/236(操控信徒) = 监管；2 = 求生者；
//               1027 = 求生者变身成道具(捉迷藏，镜头跟着变身单位)
//   角色 pid    g_cam_ctrl.unit.pid，WaxAim 线程每 16ms 读一次写进 g_pid(变身时变身单位没有 pid，是 -1)
// 任何线程都可以调 get()：只读几个原子量。
#include <atomic>
#include "PyCore.h"
#include "PyScene.h"
#include "PySelf.h"

namespace GameCtx {

enum Side { SIDE_NONE = 0, SIDE_HUNTER = 1, SIDE_SURVIVOR = 2 };
static const int TRANSFORMATION_UNIT_TYPE = 1027;

inline std::atomic<int> g_pid{-1};          // WaxAim 线程写

struct Ctx {
    PyCore::Phase phase;
    PyCore::Mode  mode;        // 非局内 MODE_NONE
    int  side;                 // Side
    int  pid;                  // -1 = 没读到
    bool disguised;            // 捉迷藏里我变成了道具(不能交互)
    bool battle(PyCore::Mode m) const { return phase == PyCore::PHASE_BATTLE && mode == m; }
    bool classic() const { return battle(PyCore::MODE_CLASSIC); }
    bool survivor() const { return side == SIDE_SURVIVOR && !disguised; }   // 能操作的求生者
    bool hunter() const { return side == SIDE_HUNTER; }
};

static inline Ctx get()
{
    Ctx c;
    c.phase = PyScene::phase();
    c.mode = PyScene::mode();
    if (c.mode == PyCore::MODE_CLASSIC && PySelf::copycat_active()) c.mode = PyCore::MODE_COPYCAT;
    const int cp = PySelf::camp();
    c.disguised = (cp == TRANSFORMATION_UNIT_TYPE);
    c.side = (cp == 1 || cp == 236) ? SIDE_HUNTER : (cp == 2 || c.disguised) ? SIDE_SURVIVOR : SIDE_NONE;
    c.pid = g_pid.load();
    return c;
}

static inline const char *mode_name(PyCore::Mode m)
{
    switch (m) {
    case PyCore::MODE_CLASSIC:    return T("经典", "Classic");
    case PyCore::MODE_COPYCAT:    return T("模仿者", "Copycat");
    case PyCore::MODE_WATERFIGHT: return T("林中童话", "Forest's Fable");
    case PyCore::MODE_HIDESEEK:   return T("捉迷藏", "Hide & Seek");
    default:                      return "";
    }
}

} // namespace GameCtx
