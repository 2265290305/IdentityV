//微验网络验证//
//如果是AIDE编译jni，请将原main.cpp删除，将此注入好的文件改成main.cpp
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <fcntl.h>
#include <dirent.h>
#include <pthread.h>
#include <fstream>
#include <string.h>
#include <time.h>
#include <malloc.h>
#include <iostream>
#include <fstream>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <errno.h>
#include <signal.h>
#include <vector>
#include <string>
#include <algorithm>

#include<iostream>
#include<ctime>
using namespace std;
#include "draw.h"    //绘制套
#include "AndroidImgui.h"     //创建绘制套
#include "GraphicsManager.h" //获取 当前渲染模式
#include "Android_draw/timer.h"
#include "SoHookIntegration.h"
#include "build_entropy.h"
timer DrawFPS;
float fps = 60;
long int value1,value2,value3;

// 编译期随机熵实际被读取一次，防止链接器/优化器把整段常量数组当死数据丢掉，
// 顺带让每次编译产物字节内容不同（防哈希黑名单），本身不影响任何逻辑。
static volatile unsigned g_entropy_sink = 0;
static void touch_build_entropy() {
    for (unsigned char b : g_build_entropy) {
        g_entropy_sink += b;
    }
    g_entropy_sink += static_cast<unsigned>(g_build_tag[0]);
}

// 运行时把 /proc/<pid>/comm 改成常见系统/内核线程名之一，
// 躲避"进程启动后再扫描进程名"这类动态检测；跟编译期改 LOCAL_MODULE 是两道独立的防线。
static void spoof_process_name() {
    static const char *kDisguiseNames[] = {
        "kworker/u8:3",
        "kworker/0:2",
        "logd.auditd",
        "mdnsd",
        "vndservicemgr",
        "hwservicemanager",
        "wifi_forward",
        "statsd",
    };
    srand(static_cast<unsigned>(time(nullptr)) ^ static_cast<unsigned>(getpid()));
    const char *name = kDisguiseNames[rand() % (sizeof(kDisguiseNames) / sizeof(kDisguiseNames[0]))];
    prctl(PR_SET_NAME, name);
}

// ---- 运行日志(2026-11-19 改)：每次运行一个文件 + latest.log + 只留最近 LOG_KEEP 个 + 每行时间戳 ----
// 原来所有运行都追加进同一个 /data/local/tmp/hack_stdout.log(攒到 900KB / 三十多次运行，靠找最后一个 [基址] 切分)。
// 现在：/data/local/tmp/idv_logs/<启动时间>.log，latest.log 是它的硬链接(adb pull latest.log 就是本次运行)。
// stdout/stderr 都接到一个管道，读线程给每行加「时:分:秒.毫秒」前缀再写文件 —— 现有几百处 printf 一行不用改。
// 进程被强杀时管道里没来得及写的几毫秒日志会丢，可以接受。目录/文件 root 建、0755/0644，adb(shell 用户)直接 pull
static const char *LOG_DIR = "/data/local/tmp/idv_logs";
static const int   LOG_KEEP = 30;
static int g_log_fd = -1;

static void *log_pump(void *arg)
{
    int rfd = (int)(intptr_t)arg;
    char buf[4096], out[4096 + 64 * 32];
    bool line_start = true;
    while (true) {
        ssize_t n = read(rfd, buf, sizeof(buf));
        if (n <= 0) { if (n < 0 && errno == EINTR) continue; break; }
        size_t o = 0;
        for (ssize_t i = 0; i < n; i++) {
            if (line_start) {
                timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
                struct tm tmv; localtime_r(&ts.tv_sec, &tmv);
                o += snprintf(out + o, 32, "%02d:%02d:%02d.%03ld ", tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ts.tv_nsec / 1000000);
                line_start = false;
            }
            out[o++] = buf[i];
            if (buf[i] == '\n') line_start = true;
            if (o > sizeof(out) - 64) { write(g_log_fd, out, o); o = 0; }
        }
        if (o) write(g_log_fd, out, o);
    }
    return nullptr;
}

static void open_run_log()
{
    signal(SIGPIPE, SIG_IGN);                    // 万一读线程没了，写日志失败就算了，不能把整个叠加层带走
    mkdir(LOG_DIR, 0755);
    // 只留最近 LOG_KEEP-1 个旧文件(加上本次 = LOG_KEEP)。文件名是启动时间，按名字排序 = 按时间排序
    std::vector<std::string> olds;
    if (DIR *d = opendir(LOG_DIR)) {
        while (dirent *e = readdir(d)) {
            const char *nm = e->d_name;
            size_t len = strlen(nm);
            if (len > 4 && strcmp(nm + len - 4, ".log") == 0 && strcmp(nm, "latest.log") != 0) olds.push_back(nm);
        }
        closedir(d);
    }
    std::sort(olds.begin(), olds.end());
    for (size_t i = 0; i + (LOG_KEEP - 1) < olds.size(); i++) {
        std::string p = std::string(LOG_DIR) + "/" + olds[i];
        unlink(p.c_str());
    }
    time_t now = time(nullptr);
    struct tm tmv; localtime_r(&now, &tmv);
    char path[256];
    snprintf(path, sizeof(path), "%s/%04d-%02d-%02d_%02d-%02d-%02d.log", LOG_DIR,
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    g_log_fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    std::string latest = std::string(LOG_DIR) + "/latest.log";
    unlink(latest.c_str());
    if (g_log_fd >= 0) link(path, latest.c_str());

    int p[2];
    if (g_log_fd < 0 || pipe(p) != 0) {          // 建不了管道就直接写文件(没有时间戳)，再不行就丢弃
        int fd = g_log_fd >= 0 ? g_log_fd : open("/dev/null", O_WRONLY);
        dup2(fd, STDOUT_FILENO); dup2(fd, STDERR_FILENO);
        return;
    }
    dup2(p[1], STDOUT_FILENO);
    dup2(p[1], STDERR_FILENO);
    close(p[1]);
    pthread_t th;
    pthread_create(&th, nullptr, log_pump, (void *)(intptr_t)p[0]);
    pthread_detach(th);
    setvbuf(stdout, nullptr, _IOLBF, 0);         // 按行刷出，时间戳才贴近真实发生时刻
    setvbuf(stderr, nullptr, _IONBF, 0);
}

void daemonize() {
    pid_t pid = fork();
    if (pid < 0) {
        exit(1);
    }
    if (pid > 0) {
        exit(0); // 父进程退出，子进程继续
    }

    if (setsid() < 0) {
        exit(1);
    }

    spoof_process_name();

    if (chdir("/") < 0) {
        exit(1);
    }

    close(STDIN_FILENO);
    close(STDOUT_FILENO);
    close(STDERR_FILENO);

    // stdin → /dev/null；stdout/stderr 先也占上 /dev/null，保证 open_run_log 里新开的日志文件和管道编号都 ≥ 3。
    // 2026-11-19 的 bug：只占了 0，日志文件拿到 1、管道拿到 2/3，随后 dup2(写端, 1/2) 把日志文件和管道读端都关了，
    // 第一次 printf 写进没人读的管道 → SIGPIPE 杀掉进程，叠加层起不来、日志 0 字节
    open("/dev/null", O_RDONLY);
    open("/dev/null", O_WRONLY);
    open("/dev/null", O_WRONLY);

    open_run_log();
}


int main(int argc, char *argv[]) {

    daemonize();
    touch_build_entropy();
    {   // 运行头：一眼确认手机上跑的是哪个产物/哪次编译(产物名每次随机，构建标记每次编译重新生成)
        const char *exe = argc > 0 && argv[0] ? strrchr(argv[0], '/') : nullptr;
        exe = exe ? exe + 1 : (argc > 0 && argv[0] ? argv[0] : "?");
        time_t now = time(nullptr);
        char ts[32]; strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&now));
        printf("[运行] 启动 %s 产物=%s 构建标记=%s pid=%d\n", ts, exe, g_build_tag, (int)getpid());
        fflush(stdout);
    }
    // 发布版本: 注入功能已停用
    // SoHook::StartListeners();

	   
    value1 = 970061201;
    value2 = 16384;
    value3 = 257;
    
    ::graphics = GraphicsManager::getGraphicsInterface(GraphicsManager::VULKAN);//绘图方式

    //获取屏幕信息    
    ::screen_config(); 

    // 表面按横屏尺寸建(长边 x 短边)。原来是长边 x 长边的正方形，竖屏也能铺满，
    // 但交换链 4 张 3200x3200 占 157MB；游戏只有横屏，改后约 74MB。竖屏时只显示上面短边那一截。
    // 依赖 imgui_impl_vulkan.cpp 里交换链用传入尺寸而不是 currentExtent 的本地修改
    ::native_window_screen_x = (::displayInfo.height > ::displayInfo.width ? ::displayInfo.height : ::displayInfo.width);
    ::native_window_screen_y = (::displayInfo.height < ::displayInfo.width ? ::displayInfo.height : ::displayInfo.width);
    ::abs_ScreenX = (::displayInfo.height > ::displayInfo.width ? ::displayInfo.height : ::displayInfo.width);
    ::abs_ScreenY = (::displayInfo.height < ::displayInfo.width ? ::displayInfo.height : ::displayInfo.width);
    
   // GetPKG();
    
    ::window = android::ANativeWindowCreator::Create("new_edition", native_window_screen_x, native_window_screen_y, permeate_record);
    graphics->Init_Render(::window, native_window_screen_x, native_window_screen_y);
    
    Touch::Init({(float)::abs_ScreenX, (float)::abs_ScreenY}, true);
    Touch::setOrientation(displayInfo.orientation);
    
    new std::thread(read_thread,value1,value2,value3);
    
	DrawFPS.SetFps(fps);
	DrawFPS.AotuFPS_init();
	DrawFPS.setAffinity();
    
    ::init_My_drawdata(); //初始化绘制数据
    
    static bool flag = true;
    while (flag) {
        drawBegin();
        graphics->NewFrame();        
        Layout_tick_UI(&flag);
        graphics->EndFrame();
        // 字体纹理上传后 CPU 侧的图集副本(Alpha8 4MB；字体改单通道上传后不再生成 RGBA32)就没用了。
        // 必须在 EndFrame 之后(NewFrame~EndFrame 期间图集是锁住的)；
        // 按状态判断而不是只做一次：ImGui 上下文重建(录屏穿透那条路径)后会重新生成一份
        ImFontAtlas *atlas = ImGui::GetIO().Fonts;
        if (atlas->TexID && (atlas->TexPixelsAlpha8 || atlas->TexPixelsRGBA32))
            atlas->ClearTexData();
        DrawFPS.SetFps(fps);
	    DrawFPS.AotuFPS();
    }
    
    graphics->Shutdown();
    // 发布版本: 注入功能已停用
    // SoHook::StopListeners();
    android::ANativeWindowCreator::Destroy(::window);
    return 0;
}
