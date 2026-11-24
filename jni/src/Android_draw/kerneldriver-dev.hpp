#ifndef IDV_KERNEL_DRIVER_DEV_HPP
#define IDV_KERNEL_DRIVER_DEV_HPP

// 增强版 dev 驱动(字符设备 + ioctl)。对外函数与 kerneldriver-qxqd.hpp 一致，
// 换驱动只改 draw_Gui.cpp 的 #include，两个文件不能同时包含。
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

// 驱动要卡密就填在这里(会在探测之前发给驱动)，空 = 不发
static const char *const DRIVER_KEY = "";

enum DriverOp {
    OP_INIT_KEY         = 0x800,
    OP_READ_MEM         = 0x801,
    OP_WRITE_MEM        = 0x802,
    OP_MODULE_BASE      = 0x803,
    OP_HWBP_ADD         = 0x804,
    OP_HWBP_GET_HITS    = 0x805,
    OP_HWBP_ENABLE      = 0x806,
    OP_HWBP_CLEAR       = 0x807,
    OP_HWBP_DISABLE     = 0x809,
    OP_HIDE_PROCESS     = 0x810,
    OP_RECOVER_PROCESS  = 0x811,
};

// 以下结构是跟内核约定的二进制布局，字段顺序/类型不能动
typedef struct _COPY_MEMORY {
    pid_t pid;
    uintptr_t addr;
    void *buffer;
    size_t size;
} COPY_MEMORY, *PCOPY_MEMORY;

typedef struct _MODULE_BASE {
    pid_t pid;
    char *name;
    uintptr_t base;
    short index;
} MODULE_BASE, *PMODULE_BASE;

static const int HW_BP_TYPE_R = 1, HW_BP_TYPE_W = 2, HW_BP_TYPE_RW = 3, HW_BP_TYPE_X = 4;
static const int MAX_MODIFY_REGS = 10;

typedef struct _HW_BP_INFO {
    pid_t pid;
    uintptr_t addr;
    int type;
    int len;
    bool is_write_gp_regs;
    int gp_reg_count;
    int gp_reg_indices[MAX_MODIFY_REGS];
    uint64_t gp_reg_values[MAX_MODIFY_REGS];
    bool is_write_fp_regs;
    int fp_reg_count;
    int fp_reg_indices[MAX_MODIFY_REGS];
    uint64_t fp_reg_values[MAX_MODIFY_REGS][2];
} HW_BP_INFO;

struct REGS_INFO {
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
};

struct HWBP_HIT_ITEM {
    pid_t task_id;
    uintptr_t hit_addr;
    uint64_t hit_time;
    struct REGS_INFO regs_info;
};

typedef struct _HWBP_HIT_ARGS {
    pid_t pid;
    uintptr_t addr;
    void *out_buf;
    int out_len;
    int real_count;
} HWBP_HIT_ARGS;

static_assert(sizeof(COPY_MEMORY) == 32, "COPY_MEMORY layout");
static_assert(sizeof(MODULE_BASE) == 32, "MODULE_BASE layout");
static_assert(sizeof(HW_BP_INFO) == 360, "HW_BP_INFO layout");
static_assert(sizeof(HWBP_HIT_ITEM) == 296, "HWBP_HIT_ITEM layout");
static_assert(sizeof(HWBP_HIT_ARGS) == 32, "HWBP_HIT_ARGS layout");

class c_driver {
private:
    int fd;
    pid_t pid;

    // 名字/属性条件照增强版原头文件：6 位名、不含 _ - :、root 属主、大小 0、访问时间 = 状态时间、1980 年以后
    // (原来还放行块设备，这里只认字符设备)
    static bool is_candidate(const char *name, const std::string &path) {
        static const char *const excluded[] = {"binder", "common", "ashmem"};
        if (std::strlen(name) != 6 || std::strpbrk(name, "_-:") != nullptr) {
            return false;
        }
        for (const char *e : excluded) {
            if (std::strcmp(name, e) == 0) {
                return false;
            }
        }

        struct stat st {};
        if (lstat(path.c_str(), &st) != 0 || !S_ISCHR(st.st_mode)) {
            return false;
        }
        struct tm tmv {};
        localtime_r(&st.st_ctime, &tmv);
        return tmv.tm_year + 1900 > 1980 && st.st_atime == st.st_ctime &&
               st.st_size == 0 && st.st_gid == 0 && st.st_uid == 0;
    }

    // 读自己的一块内存核对，确认这个设备真是能读内存的驱动(原头文件只看 open 成不成功，会认错)
    static bool probe_kernel(int dev_fd) {
        const uint32_t expected = 0x4B524E4C;
        uint32_t actual = 0;
        COPY_MEMORY command{};
        command.pid = getpid();
        command.addr = reinterpret_cast<uintptr_t>(&expected);
        command.buffer = &actual;
        command.size = sizeof(actual);
        return ioctl(dev_fd, OP_READ_MEM, &command) == 0 && actual == expected;
    }

    static bool send_key(int dev_fd, const char *key) {
        char buf[0x100] = {};                        // 驱动可能按 0x100 整块拷，给足
        if (key == nullptr || std::strlen(key) >= sizeof(buf)) {
            return false;
        }
        std::strcpy(buf, key);
        return ioctl(dev_fd, OP_INIT_KEY, buf) == 0;
    }

    // 逐个候选打开 + 探测，第一个通过的就是驱动；找不到返回 -1
    static int find_driver() {
        DIR *dir = opendir("/dev");
        if (dir == nullptr) {
            std::printf("[-] 打不开 /dev：%s\n", std::strerror(errno));
            return -1;
        }

        int found = -1, candidates = 0;
        while (dirent *entry = readdir(dir)) {
            const std::string path = std::string("/dev/") + entry->d_name;
            if (!is_candidate(entry->d_name, path)) {
                continue;
            }
            candidates++;
            int dev_fd = open(path.c_str(), O_RDWR | O_CLOEXEC | O_NONBLOCK);
            if (dev_fd < 0) {
                std::printf("[驱动] 候选 %s 打不开：%s\n", path.c_str(), std::strerror(errno));
                continue;
            }
            if (DRIVER_KEY[0] != '\0' && !send_key(dev_fd, DRIVER_KEY)) {
                std::printf("[驱动] 候选 %s 不接受卡密\n", path.c_str());
            }
            if (probe_kernel(dev_fd)) {
                std::printf("[驱动] %s 读内存核对通过\n", path.c_str());
                found = dev_fd;
                break;
            }
            std::printf("[驱动] 候选 %s 读内存核对不过(不是这个驱动，或者要卡密)\n", path.c_str());
            close(dev_fd);
        }
        closedir(dir);
        if (found < 0) {
            std::printf("[驱动] 没找到可用的 dev 驱动，候选 %d 个\n", candidates);
        }
        return found;
    }

public:
    c_driver() : fd(find_driver()), pid(-1) {
        if (fd < 0) {
            std::printf("[-] 内核获取失败，程序结束\n");
            std::fflush(stdout);
            std::exit(EXIT_FAILURE);
        }
        std::fflush(stdout);
    }

    ~c_driver() {
        if (fd >= 0) {
            close(fd);
        }
    }

    bool ready() const {
        return fd >= 0;
    }

    void initialize(pid_t target_pid) {
        pid = target_pid;
    }

    bool read(uintptr_t addr, void *buffer, size_t size) {
        if (!ready() || pid <= 0 || buffer == nullptr || size == 0) {
            return false;
        }

        COPY_MEMORY command{};
        command.pid = pid;
        command.addr = addr;
        command.buffer = buffer;
        command.size = size;
        return ioctl(fd, OP_READ_MEM, &command) == 0;
    }

    bool write(uintptr_t addr, const void *buffer, size_t size) {
        if (!ready() || pid <= 0 || buffer == nullptr || size == 0) {
            return false;
        }

        COPY_MEMORY command{};
        command.pid = pid;
        command.addr = addr;
        command.buffer = const_cast<void *>(buffer);
        command.size = size;
        return ioctl(fd, OP_WRITE_MEM, &command) == 0;
    }

    template <typename T>
    T read(uintptr_t addr) {
        T result{};
        read(addr, &result, sizeof(T));
        return result;
    }

    template <typename T>
    bool write(uintptr_t addr, const T &value) {
        return write(addr, &value, sizeof(T));
    }

    uintptr_t get_module_base(const char *module_name, short index = 0) {
        char buf[0x100] = {};                        // 同 send_key：给足 0x100
        if (!ready() || pid <= 0 || module_name == nullptr || std::strlen(module_name) >= sizeof(buf)) {
            return 0;
        }
        std::strcpy(buf, module_name);

        MODULE_BASE command{};
        command.pid = pid;
        command.name = buf;
        command.index = index;
        if (ioctl(fd, OP_MODULE_BASE, &command) != 0) {
            return 0;
        }
        return command.base;
    }

    bool hide_process() {
        return ready() && ioctl(fd, OP_HIDE_PROCESS, 0) == 0;
    }

    bool recover_process() {
        return ready() && ioctl(fd, OP_RECOVER_PROCESS, 0) == 0;
    }

    // ---- 硬件断点(增强版才有) ----
    bool hwbp_add(HW_BP_INFO *info) {
        return ready() && info != nullptr && ioctl(fd, OP_HWBP_ADD, info) == 0;
    }

    bool hwbp_enable(HW_BP_INFO *info) {
        return ready() && info != nullptr && ioctl(fd, OP_HWBP_ENABLE, info) == 0;
    }

    bool hwbp_disable(pid_t target_pid, uintptr_t addr) {
        HW_BP_INFO info{};
        info.pid = target_pid;
        info.addr = addr;
        return ready() && ioctl(fd, OP_HWBP_DISABLE, &info) == 0;
    }

    bool hwbp_clear() {
        return ready() && ioctl(fd, OP_HWBP_CLEAR, 0) == 0;
    }

    // 返回命中条数，失败 -1
    int hwbp_hits(HWBP_HIT_ARGS *args) {
        if (!ready() || args == nullptr || args->out_buf == nullptr || args->out_len <= 0) {
            return -1;
        }
        return ioctl(fd, OP_HWBP_GET_HITS, args) == 0 ? args->real_count : -1;
    }
};

static c_driver *driver = new c_driver();
static pid_t pid = -1;

inline int getPID(char *package_name) {
    if (package_name == nullptr || package_name[0] == '\0') {
        return -1;
    }

    char command[256];
    if (std::snprintf(command, sizeof(command), "pidof %s", package_name) >=
        static_cast<int>(sizeof(command))) {
        return -1;
    }

    FILE *process = popen(command, "r");
    if (process == nullptr) {
        return -1;
    }

    pid_t target_pid = -1;
    if (std::fscanf(process, "%d", &target_pid) != 1) {
        target_pid = -1;
    }
    pclose(process);

    if (target_pid > 0) {
        pid = target_pid;
        driver->initialize(target_pid);
    }
    return target_pid;
}

inline int get_name_pid(char *package_name) {
    return getPID(package_name);
}

inline bool PidExamIne() {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/%d", pid);
    return pid > 0 && access(path, F_OK) == 0;
}

inline long getModuleBase(char *module_name) {
    return static_cast<long>(driver->get_module_base(module_name));
}

inline bool vm_readv(unsigned long address, void *buffer, size_t size) {
    return driver->read(address, buffer, size);
}

inline bool vm_writev(unsigned long address, const void *buffer, size_t size) {
    return driver->write(address, buffer, size);
}

inline float getfloat(unsigned long address) {
    return driver->read<float>(address);
}

inline float getFloat(unsigned long address) {
    return driver->read<float>(address);
}

inline int getdword(unsigned long address) {
    return driver->read<int>(address);
}

inline int getDword(unsigned long address) {
    return driver->read<int>(address);
}

inline unsigned int getPtr32(unsigned int address) {
    return driver->read<unsigned int>(address);
}

inline unsigned long getPtr64(unsigned long address) {
    return driver->read<unsigned long>(address) & 0x00FFFFFFFFFFFFFFUL;
}

inline void writedword(unsigned long address, int data) {
    driver->write(address, data);
}

inline void writefloat(unsigned long address, float data) {
    driver->write(address, data);
}

#endif
