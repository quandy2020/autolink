/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *****************************************************************************/

#include "autolink/tools/cli/cmd_performance.hpp"

#include "autolink/tools/cli/performance_png.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

namespace {

constexpr std::size_t kHistory = 20;
constexpr double kHotCpu = 0.5;

constexpr const char* kCpu = "BASIC - system - cpu_usage(%, all-core)";
constexpr const char* kGpu = "BASIC - system - gpu_usage(%)";
constexpr const char* kMem = "BASIC - system - memory(MB)";
constexpr const char* kIoWait = "BLOCK_DEVICE_IO - system - io_wait_usage(%)";
constexpr const char* kProcCpu = "BASIC - cpu_usage(%, single-core)";
constexpr const char* kProcMem = "BASIC - memory(MB)";
constexpr const char* kProcRd = "BLOCK_DEVICE_IO - block_device_io_read(rkB/s)";
constexpr const char* kProcWr = "BLOCK_DEVICE_IO - block_device_io_write(wkB/s)";
constexpr const char* kProcGpu = "BASIC - gpu_memory(MB)";
constexpr const char* kProcRx = "ETHERNET_DEVICE_IO - ethernet_device_io_read(rkB/s)";
constexpr const char* kProcTx = "ETHERNET_DEVICE_IO - ethernet_device_io_write(wkB/s)";

const char* kDiskMetrics[] = {"r/s", "w/s", "rkB/s", "wkB/s", "r_await", "w_await", "aqu-sz"};
const char* kNicMetrics[] = {"rxkB/s", "txkB/s", "%ifutil"};
const char* kProcFixed[] = {kProcCpu, kProcMem, kProcRd, kProcWr, kProcGpu, kProcRx, kProcTx};

std::atomic<bool> g_stop{false};

void OnStop(int) {
    g_stop.store(true);
}

bool ReadFile(const std::string& path, std::string* out) {
    std::ifstream in(path);
    if (!in) {
        return false;
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    *out = buf.str();
    return true;
}

std::vector<std::string> SplitWs(const std::string& line) {
    std::istringstream in(line);
    std::vector<std::string> parts;
    std::string tok;
    while (in >> tok) {
        parts.push_back(tok);
    }
    return parts;
}

bool ParseU64(const std::string& text, uint64_t* out) {
    char* end = nullptr;
    const unsigned long long v = std::strtoull(text.c_str(), &end, 10);
    if (end == text.c_str()) {
        return false;
    }
    *out = static_cast<uint64_t>(v);
    return true;
}

bool ParseF(const std::string& text, double* out) {
    char* end = nullptr;
    const double v = std::strtod(text.c_str(), &end);
    if (end == text.c_str()) {
        return false;
    }
    *out = v;
    return true;
}

bool EndsWith(const std::string& text, const char* suffix) {
    const std::size_t n = std::strlen(suffix);
    return text.size() >= n && text.compare(text.size() - n, n, suffix) == 0;
}

bool StartsWith(const std::string& text, const char* prefix) {
    return text.rfind(prefix, 0) == 0;
}

std::string Trim(std::string text) {
    while (!text.empty() &&
           std::isspace(static_cast<unsigned char>(text.front()))) {
        text.erase(text.begin());
    }
    while (!text.empty() &&
           std::isspace(static_cast<unsigned char>(text.back()))) {
        text.pop_back();
    }
    return text;
}

bool IsDir(const std::string& path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

double Delta(uint64_t cur, uint64_t prev) {
    return cur >= prev ? static_cast<double>(cur - prev) : 0.0;
}

std::string NowStamp() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    char buf[40];
    std::strftime(buf, sizeof(buf), "%m/%d/%Y, %H:%M:%S", &tm);
    return buf;
}

std::string Num(double v, int prec) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(prec) << v;
    return out.str();
}

double GetD(const std::map<std::string, double>& values, const char* key) {
    const auto it = values.find(key);
    return it == values.end() ? 0.0 : it->second;
}

bool HasKey(const std::map<std::string, double>& values, const char* key) {
    return values.find(key) != values.end();
}

bool SkipDisk(const std::string& name) {
    return StartsWith(name, "loop") || StartsWith(name, "ram") ||
           StartsWith(name, "fd") || StartsWith(name, "sr") ||
           StartsWith(name, "zram") || StartsWith(name, "nbd") ||
           StartsWith(name, "dm-");
}

bool KernelTunnel(const std::string& name) {
    return name == "erspan0" || name == "gretap0" || name == "gre0" ||
           name == "sit0" || name == "tunl0" || name == "ip_vti0" ||
           name == "ip6_vti0" || name == "ip6gre0" || name == "ip6tnl0";
}

std::unordered_set<std::string> BlockDevices() {
    std::unordered_set<std::string> names;
    DIR* root = opendir("/sys/block");
    if (root == nullptr) {
        return names;
    }
    while (dirent* ent = readdir(root)) {
        const std::string name = ent->d_name;
        if (name.empty() || name[0] == '.' || SkipDisk(name)) {
            continue;
        }
        names.insert(name);
    }
    closedir(root);
    return names;
}

bool WantNic(const std::string& name) {
    if (name == "lo" || KernelTunnel(name)) {
        return false;
    }
    struct stat st {};
    if (::stat(("/sys/class/net/" + name + "/device/driver").c_str(), &st) == 0) {
        return true;
    }
    std::string oper;
    std::string type;
    if (!ReadFile("/sys/class/net/" + name + "/operstate", &oper) ||
        !ReadFile("/sys/class/net/" + name + "/type", &type)) {
        return false;
    }
    const auto oper_tok = SplitWs(oper);
    const auto type_tok = SplitWs(type);
    return !oper_tok.empty() && oper_tok[0] == "up" && !type_tok.empty() &&
           type_tok[0] == "1";
}

int NicSpeedMbps(const std::string& name) {
    std::string text;
    if (!ReadFile("/sys/class/net/" + name + "/speed", &text)) {
        return 0;
    }
    const auto parts = SplitWs(text);
    if (parts.empty()) {
        return 0;
    }
    char* end = nullptr;
    const long v = std::strtol(parts[0].c_str(), &end, 10);
    return (end == parts[0].c_str() || v <= 0) ? 0 : static_cast<int>(v);
}

struct CpuRaw {
    uint64_t idle = 0;
    uint64_t iowait = 0;
    uint64_t total = 0;
};

struct DiskRaw {
    uint64_t reads = 0;
    uint64_t sectors_read = 0;
    uint64_t ms_read = 0;
    uint64_t writes = 0;
    uint64_t sectors_written = 0;
    uint64_t ms_write = 0;
    uint64_t weighted_ms = 0;
};

struct NicRaw {
    uint64_t rx_bytes = 0;
    uint64_t tx_bytes = 0;
    int speed_mbps = 0;
};

struct ProcRaw {
    std::string comm;
    uint64_t ticks = 0;
    uint64_t rss_pages = 0;
    uint64_t read_bytes = 0;
    uint64_t write_bytes = 0;
    bool has_io = false;
    bool matched = false;
};

struct Raw {
    bool ok = false;
    std::chrono::steady_clock::time_point at{};
    CpuRaw cpu;
    double mem_mb = 0;
    double gpu = 0;
    std::map<std::string, DiskRaw> disks;
    std::map<std::string, NicRaw> nics;
    std::unordered_map<int, ProcRaw> procs;
};

struct DiskRate {
    double r_s = 0;
    double w_s = 0;
    double rkb_s = 0;
    double wkb_s = 0;
    double r_await = 0;
    double w_await = 0;
    double aqu = 0;
};

struct NicRate {
    double rx_kb_s = 0;
    double tx_kb_s = 0;
    double ifutil = 0;
};

struct ProcView {
    std::string name;
    std::map<std::string, double> values;
};

struct Frame {
    std::string stamp;
    bool autodrive = false;
    double cpu = 0;
    double gpu = 0;
    double mem_mb = 0;
    double iowait = 0;
    std::map<std::string, DiskRate> disks;
    std::map<std::string, NicRate> nics;
    std::vector<ProcView> procs;
};

bool ReadCpu(CpuRaw* cpu) {
    std::string text;
    if (!ReadFile("/proc/stat", &text)) {
        return false;
    }
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!StartsWith(line, "cpu ")) {
            continue;
        }
        const auto parts = SplitWs(line);
        // guest / guest_nice are already included in user / nice.
        if (parts.size() < 9) {
            return false;
        }
        uint64_t fields[8] = {};
        for (int i = 0; i < 8; ++i) {
            if (!ParseU64(parts[static_cast<std::size_t>(i + 1)], &fields[i])) {
                return false;
            }
            cpu->total += fields[i];
        }
        cpu->idle = fields[3];
        cpu->iowait = fields[4];
        return true;
    }
    return false;
}

bool ReadMemMb(double* used_mb) {
    std::string text;
    if (!ReadFile("/proc/meminfo", &text)) {
        return false;
    }
    std::map<std::string, uint64_t> kb;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const auto colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        const auto parts = SplitWs(line.substr(colon + 1));
        uint64_t v = 0;
        if (!parts.empty() && ParseU64(parts[0], &v)) {
            kb[line.substr(0, colon)] = v;
        }
    }
    if (!kb.count("MemTotal")) {
        return false;
    }
    const uint64_t total = kb["MemTotal"];
    if (kb.count("MemAvailable")) {
        const uint64_t available = kb["MemAvailable"];
        *used_mb = static_cast<double>(total > available ? total - available : 0) / 1024.0;
        return true;
    }
    if (!kb.count("MemFree") || !kb.count("Buffers") || !kb.count("Cached") ||
        !kb.count("SReclaimable") || !kb.count("Shmem")) {
        return false;
    }
    const int64_t used = static_cast<int64_t>(total) - static_cast<int64_t>(kb["MemFree"]) -
                         static_cast<int64_t>(kb["Buffers"]) - static_cast<int64_t>(kb["Cached"]) -
                         static_cast<int64_t>(kb["SReclaimable"]) +
                         static_cast<int64_t>(kb["Shmem"]);
    *used_mb = static_cast<double>(used < 0 ? 0 : used) / 1024.0;
    return true;
}

bool ReadSysfsGpu(double* out) {
    std::string text;
    if (!ReadFile("/sys/devices/gpu.0/load", &text)) {
        return false;
    }
    const auto parts = SplitWs(text);
    uint64_t v = 0;
    if (parts.empty() || !ParseU64(parts[0], &v)) {
        return false;
    }
    // Tegra load is per-mille. nvidia-smi and tegrastats are already percent.
    *out = v > 100 ? static_cast<double>(v) / 10.0 : static_cast<double>(v);
    return true;
}

bool ReadNvidiaGpu(double* out) {
    static const char* bin = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        const char* cands[] = {"/usr/bin/nvidia-smi", "/usr/local/bin/nvidia-smi"};
        for (const char* cand : cands) {
            if (access(cand, X_OK) == 0) {
                bin = cand;
                break;
            }
        }
    }
    if (bin == nullptr) {
        return false;
    }
    const std::string cmd = std::string(bin) +
                            " --query-gpu=utilization.gpu --format=csv,noheader,nounits";
    FILE* pipe = popen(cmd.c_str(), "r");
    if (pipe == nullptr) {
        return false;
    }
    char buf[64] = {};
    const bool got = std::fgets(buf, sizeof(buf), pipe) != nullptr;
    pclose(pipe);
    if (!got) {
        return false;
    }
    return ParseF(buf, out);
}

double ReadGpu() {
    enum class Mode { Detect, Sysfs, Nvidia, None };
    static Mode mode = Mode::Detect;
    if (mode == Mode::Detect || mode == Mode::Sysfs) {
        double v = 0;
        if (ReadSysfsGpu(&v)) {
            mode = Mode::Sysfs;
            return v;
        }
    }
    if (mode == Mode::Detect || mode == Mode::Nvidia) {
        double v = 0;
        if (ReadNvidiaGpu(&v)) {
            mode = Mode::Nvidia;
            return v;
        }
    }
    mode = Mode::None;
    return 0;
}

double UnitToMb(uint64_t size, char unit) {
    switch (unit) {
        case 'K':
        case 'k':
            return static_cast<double>(size) / 1024.0;
        case 'M':
        case 'm':
            return static_cast<double>(size);
        case 'G':
        case 'g':
            return static_cast<double>(size) * 1024.0;
        default:
            return static_cast<double>(size) / (1024.0 * 1024.0);
    }
}

std::unordered_map<int, double> ReadGpuMemory() {
    std::unordered_map<int, double> mb;
    std::string text;
    if (ReadFile("/sys/kernel/debug/nvmap/iovmm/maps", &text)) {
        std::istringstream in(text);
        std::string line;
        while (std::getline(in, line)) {
            const auto parts = SplitWs(line);
            if (parts.size() < 4) {
                continue;
            }
            uint64_t pid = 0;
            if (!ParseU64(parts[2], &pid) || pid == 0) {
                continue;
            }
            const std::string& token = parts[3];
            std::size_t i = 0;
            while (i < token.size() && std::isdigit(static_cast<unsigned char>(token[i]))) {
                ++i;
            }
            uint64_t size = 0;
            if (i == 0 || !ParseU64(token.substr(0, i), &size)) {
                continue;
            }
            const char unit = i < token.size() ? token[i] : '\0';
            mb[static_cast<int>(pid)] = UnitToMb(size, unit);
        }
    }
    const char* bin = nullptr;
    if (access("/usr/bin/nvidia-smi", X_OK) == 0) {
        bin = "/usr/bin/nvidia-smi";
    } else if (access("/usr/local/bin/nvidia-smi", X_OK) == 0) {
        bin = "/usr/local/bin/nvidia-smi";
    }
    if (bin == nullptr) {
        return mb;
    }
    const std::string cmd = std::string(bin) +
                            " --query-compute-apps=pid,used_memory --format=csv,noheader,nounits";
    FILE* pipe = popen(cmd.c_str(), "r");
    if (pipe == nullptr) {
        return mb;
    }
    char buf[128];
    while (std::fgets(buf, sizeof(buf), pipe) != nullptr) {
        std::string line = buf;
        const auto comma = line.find(',');
        if (comma == std::string::npos) {
            continue;
        }
        uint64_t pid = 0;
        double used = 0;
        if (ParseU64(Trim(line.substr(0, comma)), &pid) &&
            ParseF(Trim(line.substr(comma + 1)), &used)) {
            mb[static_cast<int>(pid)] = used;
        }
    }
    pclose(pipe);
    return mb;
}

void ReadDisks(const std::unordered_set<std::string>& wanted,
               std::map<std::string, DiskRaw>* disks) {
    std::string text;
    if (!ReadFile("/proc/diskstats", &text)) {
        return;
    }
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const auto parts = SplitWs(line);
        if (parts.size() < 14 || !wanted.count(parts[2])) {
            continue;
        }
        DiskRaw disk;
        if (!ParseU64(parts[3], &disk.reads) || !ParseU64(parts[5], &disk.sectors_read) ||
            !ParseU64(parts[6], &disk.ms_read) || !ParseU64(parts[7], &disk.writes) ||
            !ParseU64(parts[9], &disk.sectors_written) ||
            !ParseU64(parts[10], &disk.ms_write) ||
            !ParseU64(parts[13], &disk.weighted_ms)) {
            continue;
        }
        (*disks)[parts[2]] = disk;
    }
}

void ReadNics(std::map<std::string, NicRaw>* nics) {
    std::string text;
    if (!ReadFile("/proc/net/dev", &text)) {
        return;
    }
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const auto colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        const auto start = line.find_first_not_of(" \t");
        if (start == std::string::npos || start >= colon) {
            continue;
        }
        const std::string name = line.substr(start, colon - start);
        if (!WantNic(name)) {
            continue;
        }
        const auto parts = SplitWs(line.substr(colon + 1));
        if (parts.size() < 9) {
            continue;
        }
        NicRaw nic;
        if (!ParseU64(parts[0], &nic.rx_bytes) || !ParseU64(parts[8], &nic.tx_bytes)) {
            continue;
        }
        nic.speed_mbps = NicSpeedMbps(name);
        (*nics)[name] = nic;
    }
}

bool MatchesFilter(const std::string& comm, const std::string& cmdline,
                   const std::vector<std::string>& filters) {
    for (const auto& filter : filters) {
        if (filter.empty()) {
            continue;
        }
        if (comm.find(filter) != std::string::npos ||
            cmdline.find(filter) != std::string::npos) {
            return true;
        }
    }
    return false;
}

void ReadIo(const std::string& path, ProcRaw* proc) {
    std::string text;
    if (!ReadFile(path, &text)) {
        return;
    }
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const auto parts = SplitWs(line);
        if (parts.size() < 2) {
            continue;
        }
        if (parts[0] == "read_bytes:") {
            proc->has_io = ParseU64(parts[1], &proc->read_bytes) || proc->has_io;
        } else if (parts[0] == "write_bytes:") {
            proc->has_io = ParseU64(parts[1], &proc->write_bytes) || proc->has_io;
        }
    }
}

void ReadProcs(const std::vector<std::string>& filters,
               std::unordered_map<int, ProcRaw>* procs) {
    DIR* root = opendir("/proc");
    if (root == nullptr) {
        return;
    }
    while (dirent* ent = readdir(root)) {
        if (ent->d_name[0] < '1' || ent->d_name[0] > '9') {
            continue;
        }
        const std::string pid_text = ent->d_name;
        uint64_t pid_u = 0;
        if (!ParseU64(pid_text, &pid_u)) {
            continue;
        }
        std::string stat;
        if (!ReadFile("/proc/" + pid_text + "/stat", &stat)) {
            continue;
        }
        const auto rparen = stat.rfind(')');
        const auto lparen = stat.find('(');
        if (lparen == std::string::npos || rparen == std::string::npos || lparen >= rparen) {
            continue;
        }
        ProcRaw proc;
        proc.comm = stat.substr(lparen + 1, rparen - lparen - 1);
        if (!proc.comm.empty() && proc.comm.front() == '[') {
            continue;
        }
        const auto rest = SplitWs(stat.substr(rparen + 1));
        if (rest.size() < 22) {
            continue;
        }
        uint64_t utime = 0;
        uint64_t stime = 0;
        if (!ParseU64(rest[11], &utime) || !ParseU64(rest[12], &stime) ||
            !ParseU64(rest[21], &proc.rss_pages)) {
            continue;
        }
        proc.ticks = utime + stime;
        bool comm_hit = false;
        for (const auto& filter : filters) {
            if (!filter.empty() && proc.comm.find(filter) != std::string::npos) {
                comm_hit = true;
                break;
            }
        }
        std::string cmdline;
        if (!filters.empty() && !comm_hit) {
            ReadFile("/proc/" + pid_text + "/cmdline", &cmdline);
            for (char& ch : cmdline) {
                if (ch == '\0') {
                    ch = ' ';
                }
            }
        }
        proc.matched = MatchesFilter(proc.comm, cmdline, filters);
        ReadIo("/proc/" + pid_text + "/io", &proc);
        (*procs)[static_cast<int>(pid_u)] = std::move(proc);
    }
    closedir(root);
}

Raw Sample(const std::vector<std::string>& filters) {
    Raw raw;
    raw.at = std::chrono::steady_clock::now();
    if (!ReadCpu(&raw.cpu) || !ReadMemMb(&raw.mem_mb)) {
        return raw;
    }
    raw.gpu = ReadGpu();
    ReadDisks(BlockDevices(), &raw.disks);
    ReadNics(&raw.nics);
    ReadProcs(filters, &raw.procs);
    raw.ok = true;
    return raw;
}

class NetMon {
 public:
    NetMon() {
        Start();
    }
    ~NetMon() {
        Stop();
    }
    NetMon(const NetMon&) = delete;
    NetMon& operator=(const NetMon&) = delete;

    void Poll() {
        if (fd_ < 0) {
            return;
        }
        char buf[4096];
        while (true) {
            const ssize_t n = ::read(fd_, buf, sizeof(buf));
            if (n > 0) {
                acc_.append(buf, static_cast<std::size_t>(n));
                continue;
            }
            break;
        }
        const std::string marker = "Refreshing:";
        std::size_t pos = 0;
        while ((pos = acc_.find(marker)) != std::string::npos) {
            Commit(acc_.substr(0, pos));
            acc_.erase(0, pos + marker.size());
        }
        if (child_ > 0) {
            int status = 0;
            if (waitpid(child_, &status, WNOHANG) == child_) {
                child_ = -1;
            }
        }
    }

    bool active() const {
        return active_;
    }

    bool Get(int pid, double* rx_kb_s, double* tx_kb_s) const {
        const auto it = snap_.find(pid);
        if (it == snap_.end()) {
            return false;
        }
        *rx_kb_s = it->second.first;
        *tx_kb_s = it->second.second;
        return true;
    }

 private:
    void Start() {
        if (!HaveBinary("nethogs")) {
            return;
        }
        int fds[2];
        if (pipe(fds) != 0) {
            return;
        }
        const pid_t pid = fork();
        if (pid < 0) {
            close(fds[0]);
            close(fds[1]);
            return;
        }
        if (pid == 0) {
            dup2(fds[1], STDOUT_FILENO);
            const int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDERR_FILENO);
            }
            close(fds[0]);
            close(fds[1]);
            if (geteuid() == 0) {
                execlp("nethogs", "nethogs", "-t", "-d", "1",
                       static_cast<char*>(nullptr));
            } else {
                execlp("sudo", "sudo", "-n", "nethogs", "-t", "-d", "1",
                       static_cast<char*>(nullptr));
            }
            _exit(127);
        }
        close(fds[1]);
        fd_ = fds[0];
        child_ = pid;
        const int flags = fcntl(fd_, F_GETFL, 0);
        fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
    }

    void Stop() {
        if (child_ > 0) {
            kill(child_, SIGTERM);
            waitpid(child_, nullptr, 0);
            child_ = -1;
        }
        if (fd_ >= 0) {
            close(fd_);
            fd_ = -1;
        }
    }

    static bool HaveBinary(const char* name) {
        const char* path = std::getenv("PATH");
        if (path == nullptr) {
            return false;
        }
        std::string dirs = path;
        std::size_t i = 0;
        while (i <= dirs.size()) {
            const auto colon = dirs.find(':', i);
            const std::string dir = dirs.substr(i, colon - i);
            if (!dir.empty() && access((dir + "/" + name).c_str(), X_OK) == 0) {
                return true;
            }
            if (colon == std::string::npos) {
                break;
            }
            i = colon + 1;
        }
        return false;
    }

    static int PidOf(const std::string& path) {
        std::vector<std::string> parts;
        std::string cur;
        for (char ch : path) {
            if (ch == '/') {
                parts.push_back(cur);
                cur.clear();
            } else {
                cur.push_back(ch);
            }
        }
        if (!cur.empty()) {
            parts.push_back(cur);
        }
        if (parts.size() < 2) {
            return -1;
        }
        uint64_t pid = 0;
        if (!ParseU64(parts[parts.size() - 2], &pid) || pid == 0) {
            return -1;
        }
        return static_cast<int>(pid);
    }

    void Commit(const std::string& block) {
        std::unordered_map<int, std::pair<double, double>> next;
        std::istringstream in(block);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            const auto t1 = line.find('\t');
            if (t1 == std::string::npos) {
                continue;
            }
            const auto t2 = line.find('\t', t1 + 1);
            if (t2 == std::string::npos) {
                continue;
            }
            const int pid = PidOf(line.substr(0, t1));
            double tx = 0;
            double rx = 0;
            if (pid <= 0 || !ParseF(line.substr(t1 + 1, t2 - t1 - 1), &tx) ||
                !ParseF(line.substr(t2 + 1), &rx)) {
                continue;
            }
            next[pid] = {rx, tx};
        }
        if (!next.empty()) {
            snap_.swap(next);
            active_ = true;
        }
    }

    int fd_ = -1;
    pid_t child_ = -1;
    bool active_ = false;
    std::string acc_;
    std::unordered_map<int, std::pair<double, double>> snap_;
};

struct DumpProc {
    std::string name;
    int pid = -1;
    std::map<std::string, double> values;
};

void ParseDumpValues(const std::string& path, std::map<std::string, double>* values) {
    std::string text;
    if (!ReadFile(path, &text)) {
        return;
    }
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const auto sep = line.find(" : ");
        if (sep == std::string::npos) {
            continue;
        }
        const std::string key = Trim(line.substr(0, sep));
        double value = 0;
        if (!ParseF(Trim(line.substr(sep + 3)), &value)) {
            continue;
        }
        if (EndsWith(key, "cpu_usage")) {
            (*values)[kProcCpu] = value * 100.0;
        } else if (EndsWith(key, "memory_resident")) {
            (*values)[kProcMem] = value / 1024.0 / 1024.0;
        } else if (EndsWith(key, "disk_read_bytes_second")) {
            (*values)[kProcRd] = value / 1024.0;
        } else if (EndsWith(key, "disk_write_bytes_second")) {
            (*values)[kProcWr] = value / 1024.0;
        }
    }
}

void ParseDumpPid(const std::string& path, int* pid) {
    std::string text;
    if (!ReadFile(path, &text)) {
        return;
    }
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const auto sep = line.find(" : ");
        if (sep == std::string::npos) {
            continue;
        }
        const std::string key = Trim(line.substr(0, sep));
        uint64_t value = 0;
        if (EndsWith(key, "_pid") && ParseU64(Trim(line.substr(sep + 3)), &value)) {
            *pid = static_cast<int>(value);
            return;
        }
    }
}

void ParseDumpLatency(const std::string& path, std::map<std::string, double>* values) {
    std::string text;
    if (!ReadFile(path, &text)) {
        return;
    }
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (line.find("proc_latency :") == std::string::npos) {
            continue;
        }
        const auto sep = line.find(" : ");
        if (sep == std::string::npos) {
            continue;
        }
        std::string name = Trim(line.substr(0, sep));
        const auto prefix = name.find("mainboard_");
        if (prefix != std::string::npos) {
            name.erase(prefix, std::strlen("mainboard_"));
        }
        double value = 0;
        if (!ParseF(Trim(line.substr(sep + 3)), &value)) {
            continue;
        }
        (*values)["E2E_LATENCY - " + name + "(ms)"] = value / 1000.0;
    }
}

std::vector<DumpProc> ReadDumps(const std::string& dir) {
    std::vector<DumpProc> out;
    if (dir.empty() || !IsDir(dir)) {
        return out;
    }
    DIR* root = opendir(dir.c_str());
    if (root == nullptr) {
        return out;
    }
    while (dirent* ent = readdir(root)) {
        const std::string name = ent->d_name;
        if (!EndsWith(name, ".system.data")) {
            continue;
        }
        DumpProc proc;
        proc.name = name.substr(0, name.size() - std::strlen(".system.data"));
        const std::string base = dir + "/" + proc.name;
        ParseDumpValues(base + ".system.data", &proc.values);
        ParseDumpPid(base + ".data", &proc.pid);
        ParseDumpLatency(base + ".latency.data", &proc.values);
        if (!proc.values.empty()) {
            out.push_back(std::move(proc));
        }
    }
    closedir(root);
    return out;
}

std::string DefaultDumps() {
    if (const char* env = std::getenv("AUTOLINK_PERF_DUMPS")) {
        if (env[0] != '\0') {
            return env;
        }
    }
    if (IsDir("/apollo/dumps")) {
        return "/apollo/dumps";
    }
    if (IsDir("dumps")) {
        return "dumps";
    }
    return {};
}

std::string ResolvePng(const std::string& path) {
    if (path.empty()) {
        return {};
    }
    if (path.back() == '/' || IsDir(path)) {
        return path + (path.back() == '/' ? "" : "/") + "performance.png";
    }
    return path;
}

Frame MakeFrame(const Raw& prev, const Raw& cur, double dt, long page_size, long clk_tck,
                int top_n, const NetMon& net, const std::vector<DumpProc>& dumps,
                const std::unordered_map<int, double>& gpu_mb) {
    Frame frame;
    frame.stamp = NowStamp();
    frame.mem_mb = cur.mem_mb;
    frame.gpu = cur.gpu;
    const double total = Delta(cur.cpu.total, prev.cpu.total);
    if (total > 0.0) {
        frame.cpu = 100.0 * (1.0 - Delta(cur.cpu.idle, prev.cpu.idle) / total);
        frame.iowait = 100.0 * Delta(cur.cpu.iowait, prev.cpu.iowait) / total;
        frame.cpu = std::min(100.0, std::max(0.0, frame.cpu));
        frame.iowait = std::min(100.0, std::max(0.0, frame.iowait));
    }
    if (dt > 0.0) {
        for (const auto& item : cur.disks) {
            const auto it = prev.disks.find(item.first);
            if (it == prev.disks.end()) {
                continue;
            }
            const auto& a = it->second;
            const auto& b = item.second;
            DiskRate rate;
            const double reads = Delta(b.reads, a.reads);
            const double writes = Delta(b.writes, a.writes);
            rate.r_s = reads / dt;
            rate.w_s = writes / dt;
            rate.rkb_s = Delta(b.sectors_read, a.sectors_read) * 0.5 / dt;
            rate.wkb_s = Delta(b.sectors_written, a.sectors_written) * 0.5 / dt;
            rate.r_await = reads > 0.0 ? Delta(b.ms_read, a.ms_read) / reads : 0.0;
            rate.w_await = writes > 0.0 ? Delta(b.ms_write, a.ms_write) / writes : 0.0;
            rate.aqu = Delta(b.weighted_ms, a.weighted_ms) / (dt * 1000.0);
            frame.disks[item.first] = rate;
        }
        for (const auto& item : cur.nics) {
            const auto it = prev.nics.find(item.first);
            if (it == prev.nics.end()) {
                continue;
            }
            NicRate rate;
            rate.rx_kb_s = Delta(item.second.rx_bytes, it->second.rx_bytes) / 1024.0 / dt;
            rate.tx_kb_s = Delta(item.second.tx_bytes, it->second.tx_bytes) / 1024.0 / dt;
            if (item.second.speed_mbps > 0) {
                const double cap =
                    static_cast<double>(item.second.speed_mbps) * 1.0e6 / 8.0;
                const double rx = rate.rx_kb_s * 1024.0;
                const double tx = rate.tx_kb_s * 1024.0;
                rate.ifutil = 100.0 * std::max(rx, tx) / cap;
            }
            frame.nics[item.first] = rate;
        }
    }

    struct Cand {
        int pid = 0;
        double cpu = 0;
        bool forced = false;
        ProcView view;
    };
    const double page_mb = static_cast<double>(page_size) / (1024.0 * 1024.0);
    const double tick = clk_tck > 0 ? static_cast<double>(clk_tck) : 100.0;
    std::vector<Cand> cands;
    cands.reserve(cur.procs.size());
    for (const auto& item : cur.procs) {
        Cand cand;
        cand.pid = item.first;
        cand.forced = item.second.matched;
        const double rss = static_cast<double>(item.second.rss_pages) * page_mb;
        double cpu = 0;
        double rd = 0;
        double wr = 0;
        const auto it = prev.procs.find(item.first);
        if (it != prev.procs.end() && dt > 0.0) {
            cpu = 100.0 * (Delta(item.second.ticks, it->second.ticks) / tick) / dt;
            if (item.second.has_io && it->second.has_io) {
                rd = Delta(item.second.read_bytes, it->second.read_bytes) / 1024.0 / dt;
                wr = Delta(item.second.write_bytes, it->second.write_bytes) / 1024.0 / dt;
            }
        }
        cand.cpu = cpu;
        cand.view.values[kProcCpu] = cpu;
        cand.view.values[kProcMem] = rss;
        cand.view.values[kProcRd] = rd;
        cand.view.values[kProcWr] = wr;
        const auto git = gpu_mb.find(item.first);
        cand.view.values[kProcGpu] = git == gpu_mb.end() ? 0.0 : git->second;
        if (net.active()) {
            double rx = 0;
            double tx = 0;
            net.Get(item.first, &rx, &tx);
            cand.view.values[kProcRx] = rx;
            cand.view.values[kProcTx] = tx;
        }
        cand.view.name = std::to_string(item.first) + " - " + item.second.comm;
        cands.push_back(std::move(cand));
    }
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
        if (a.cpu != b.cpu) {
            return a.cpu > b.cpu;
        }
        return GetD(a.view.values, kProcMem) > GetD(b.view.values, kProcMem);
    });

    std::unordered_map<int, const DumpProc*> dump_by_pid;
    for (const auto& dump : dumps) {
        if (dump.pid > 0) {
            dump_by_pid[dump.pid] = &dump;
        }
    }
    std::unordered_set<int> chosen;
    int extra = 0;
    auto take = [&](Cand& cand) {
        if (!chosen.insert(cand.pid).second) {
            return;
        }
        const auto dit = dump_by_pid.find(cand.pid);
        if (dit != dump_by_pid.end()) {
            cand.view.name = dit->second->name;
            for (const auto& kv : dit->second->values) {
                if (StartsWith(kv.first, "E2E_LATENCY - ") ||
                    !HasKey(cand.view.values, kv.first.c_str())) {
                    cand.view.values[kv.first] = kv.second;
                }
            }
        }
        frame.procs.push_back(std::move(cand.view));
    };
    for (auto& cand : cands) {
        if (cand.forced) {
            take(cand);
        }
    }
    for (auto& cand : cands) {
        if (extra >= top_n) {
            break;
        }
        if (cand.cpu < kHotCpu) {
            break;
        }
        if (chosen.count(cand.pid)) {
            continue;
        }
        take(cand);
        ++extra;
    }
    for (const auto& dump : dumps) {
        if (dump.pid > 0 && chosen.count(dump.pid)) {
            continue;
        }
        ProcView view;
        view.name = dump.name;
        view.values = dump.values;
        if (dump.pid > 0) {
            const auto git = gpu_mb.find(dump.pid);
            if (git != gpu_mb.end()) {
                view.values[kProcGpu] = git->second;
            }
            if (net.active()) {
                double rx = 0;
                double tx = 0;
                net.Get(dump.pid, &rx, &tx);
                view.values[kProcRx] = rx;
                view.values[kProcTx] = tx;
            }
        }
        frame.procs.push_back(std::move(view));
    }
    return frame;
}

struct Series {
    int last = 0;
    std::deque<double> values;
};

struct ProcHist {
    int last = 0;
    std::deque<std::string> time;
    std::map<std::string, std::deque<double>> series;
};

template <typename T>
void PushCap(std::deque<T>* queue, T value) {
    if (queue->size() == kHistory) {
        queue->pop_front();
    }
    queue->push_back(std::move(value));
}

class History {
 public:
    void Add(const Frame& frame) {
        ++tick_;
        PushCap(&time_, frame.stamp);
        PushCap(&autodrive_, frame.autodrive);
        auto put = [&](const std::string& key, double value) {
            auto& series = system_[key];
            series.last = tick_;
            PushCap(&series.values, value);
        };
        put(kCpu, frame.cpu);
        put(kGpu, frame.gpu);
        put(kMem, frame.mem_mb);
        put(kIoWait, frame.iowait);
        for (const auto& item : frame.disks) {
            const std::string prefix = "BLOCK_DEVICE_IO - " + item.first + " - ";
            put(prefix + "r/s", item.second.r_s);
            put(prefix + "w/s", item.second.w_s);
            put(prefix + "rkB/s", item.second.rkb_s);
            put(prefix + "wkB/s", item.second.wkb_s);
            put(prefix + "r_await", item.second.r_await);
            put(prefix + "w_await", item.second.w_await);
            put(prefix + "aqu-sz", item.second.aqu);
        }
        for (const auto& item : frame.nics) {
            const std::string prefix = "ETHERNET_DEVICE_IO - " + item.first + " - ";
            put(prefix + "rxkB/s", item.second.rx_kb_s);
            put(prefix + "txkB/s", item.second.tx_kb_s);
            put(prefix + "%ifutil", item.second.ifutil);
        }
        for (auto it = system_.begin(); it != system_.end();) {
            if (tick_ - it->second.last > static_cast<int>(kHistory)) {
                it = system_.erase(it);
            } else {
                ++it;
            }
        }
        for (const auto& proc : frame.procs) {
            auto& hist = procs_[proc.name];
            hist.last = tick_;
            PushCap(&hist.time, frame.stamp);
            for (const auto& kv : proc.values) {
                PushCap(&hist.series[kv.first], kv.second);
            }
        }
        for (auto it = procs_.begin(); it != procs_.end();) {
            if (tick_ - it->second.last > static_cast<int>(kHistory)) {
                it = procs_.erase(it);
            } else {
                ++it;
            }
        }
    }

    nlohmann::json Json() const {
        nlohmann::json data = nlohmann::json::object();
        data["system"] = SystemJson();
        for (const auto& proc : procs_) {
            data[proc.first] = ProcJson(proc.second);
        }
        nlohmann::json root;
        root["data"] = std::move(data);
        return root;
    }

    std::vector<autolink::tools::PerfChartSection> Sections() const {
        std::vector<autolink::tools::PerfChartSection> sections;
        autolink::tools::PerfChartSection system;
        system.name = "system";
        for (const auto& key : SystemKeys()) {
            system.charts.push_back(Chart(key, system_.at(key).values));
        }
        sections.push_back(std::move(system));
        for (const auto& proc : procs_) {
            autolink::tools::PerfChartSection section;
            section.name = proc.first;
            for (const auto& key : ProcKeys(proc.second.series)) {
                section.charts.push_back(Chart(ShortTitle(key), proc.second.series.at(key)));
            }
            sections.push_back(std::move(section));
        }
        if (!sections.empty()) {
            for (auto& chart : sections.front().charts) {
                chart.title = ShortTitle(chart.title);
            }
        }
        return sections;
    }

 private:
    static std::string ShortTitle(const std::string& key) {
        const auto pos = key.find(" - ");
        return pos == std::string::npos ? key : key.substr(pos + 3);
    }

    static autolink::tools::PerfChart Chart(const std::string& title,
                                            const std::deque<double>& values) {
        autolink::tools::PerfChart chart;
        chart.title = title;
        chart.values.assign(values.begin(), values.end());
        return chart;
    }

    std::vector<std::string> SystemKeys() const {
        std::vector<std::string> keys;
        auto add = [&](const std::string& key) {
            if (system_.count(key) != 0) {
                keys.push_back(key);
            }
        };
        add(kCpu);
        add(kGpu);
        add(kMem);
        add(kIoWait);
        std::set<std::string> disks;
        std::set<std::string> nics;
        for (const auto& item : system_) {
            if (StartsWith(item.first, "BLOCK_DEVICE_IO - ")) {
                const auto rest = item.first.substr(std::strlen("BLOCK_DEVICE_IO - "));
                const auto pos = rest.rfind(" - ");
                if (pos == std::string::npos) {
                    continue;
                }
                const auto dev = rest.substr(0, pos);
                if (dev != "system") {
                    disks.insert(dev);
                }
            } else if (StartsWith(item.first, "ETHERNET_DEVICE_IO - ")) {
                const auto rest = item.first.substr(std::strlen("ETHERNET_DEVICE_IO - "));
                const auto pos = rest.rfind(" - ");
                if (pos != std::string::npos) {
                    nics.insert(rest.substr(0, pos));
                }
            }
        }
        for (const auto& dev : disks) {
            for (const char* metric : kDiskMetrics) {
                add("BLOCK_DEVICE_IO - " + dev + " - " + metric);
            }
        }
        for (const auto& dev : nics) {
            for (const char* metric : kNicMetrics) {
                add("ETHERNET_DEVICE_IO - " + dev + " - " + metric);
            }
        }
        return keys;
    }

    static std::vector<std::string> ProcKeys(
        const std::map<std::string, std::deque<double>>& series) {
        std::vector<std::string> keys;
        for (const char* key : kProcFixed) {
            if (series.count(key) != 0) {
                keys.push_back(key);
            }
        }
        for (const auto& item : series) {
            if (StartsWith(item.first, "E2E_LATENCY - ")) {
                keys.push_back(item.first);
            }
        }
        return keys;
    }

    nlohmann::json SystemJson() const {
        nlohmann::json obj = nlohmann::json::object();
        nlohmann::json times = nlohmann::json::array();
        for (const auto& stamp : time_) {
            times.push_back(stamp);
        }
        obj["time"] = std::move(times);
        nlohmann::json drive = nlohmann::json::array();
        for (bool value : autodrive_) {
            drive.push_back(value);
        }
        obj["autodrive"] = std::move(drive);
        for (const auto& key : SystemKeys()) {
            nlohmann::json col = nlohmann::json::array();
            for (double value : system_.at(key).values) {
                col.push_back(value);
            }
            obj[key] = std::move(col);
        }
        return obj;
    }

    static nlohmann::json ProcJson(const ProcHist& proc) {
        nlohmann::json obj = nlohmann::json::object();
        nlohmann::json times = nlohmann::json::array();
        for (const auto& stamp : proc.time) {
            times.push_back(stamp);
        }
        obj["time"] = std::move(times);
        for (const auto& key : ProcKeys(proc.series)) {
            nlohmann::json col = nlohmann::json::array();
            for (double value : proc.series.at(key)) {
                col.push_back(value);
            }
            obj[key] = std::move(col);
        }
        return obj;
    }

    int tick_ = 0;
    std::deque<std::string> time_;
    std::deque<bool> autodrive_;
    std::map<std::string, Series> system_;
    std::map<std::string, ProcHist> procs_;
};

void PrintFrame(const Frame& frame) {
    std::string clock = frame.stamp;
    const auto comma = frame.stamp.find(", ");
    if (comma != std::string::npos) {
        clock = frame.stamp.substr(comma + 2);
    }
    std::cout << clock << "  cpu " << Num(frame.cpu, 1) << "%  gpu " << Num(frame.gpu, 1)
              << "%  mem " << Num(frame.mem_mb, 1) << " MB  iowait " << Num(frame.iowait, 1)
              << "%\n";
    for (const auto& item : frame.disks) {
        const auto& disk = item.second;
        std::cout << "  " << item.first << "  r/s " << Num(disk.r_s, 1) << "  w/s "
                  << Num(disk.w_s, 1) << "  rkB/s " << Num(disk.rkb_s, 1) << "  wkB/s "
                  << Num(disk.wkb_s, 1) << "  r_await " << Num(disk.r_await, 2)
                  << "  w_await " << Num(disk.w_await, 2) << "  aqu-sz " << Num(disk.aqu, 2)
                  << '\n';
    }
    for (const auto& item : frame.nics) {
        const auto& nic = item.second;
        std::cout << "  " << item.first << "  rxkB/s " << Num(nic.rx_kb_s, 1) << "  txkB/s "
                  << Num(nic.tx_kb_s, 1) << "  %ifutil " << Num(nic.ifutil, 2) << '\n';
    }
    for (const auto& proc : frame.procs) {
        std::cout << "  " << proc.name << "  cpu " << Num(GetD(proc.values, kProcCpu), 1)
                  << "%  rss " << Num(GetD(proc.values, kProcMem), 1) << " MB  rd "
                  << Num(GetD(proc.values, kProcRd), 1) << " kB/s  wr "
                  << Num(GetD(proc.values, kProcWr), 1) << " kB/s";
        if (GetD(proc.values, kProcGpu) > 0.0) {
            std::cout << "  gpu " << Num(GetD(proc.values, kProcGpu), 1) << " MB";
        }
        if (HasKey(proc.values, kProcRx)) {
            std::cout << "  rx " << Num(GetD(proc.values, kProcRx), 1) << " kB/s  tx "
                      << Num(GetD(proc.values, kProcTx), 1) << " kB/s";
        }
        for (const auto& kv : proc.values) {
            if (StartsWith(kv.first, "E2E_LATENCY - ")) {
                std::cout << "  " << kv.first << " " << Num(kv.second, 2);
            }
        }
        std::cout << '\n';
    }
    std::cout << '\n' << std::flush;
}

void SleepFor(double seconds) {
    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(seconds));
    while (!g_stop.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

void RunPerformance(double interval, int count, int top_n, bool as_json,
                    const std::string& dump_path, const std::string& png_path,
                    const std::string& dumps_dir,
                    const std::vector<std::string>& filters) {
    const long page_size = sysconf(_SC_PAGESIZE);
    const long clk_tck = sysconf(_SC_CLK_TCK);
    if (page_size <= 0 || clk_tck <= 0) {
        throw CLI::RuntimeError(1);
    }
    Raw prev = Sample(filters);
    if (!prev.ok) {
        std::cerr << "performance: cannot read /proc (Linux only)\n";
        throw CLI::RuntimeError(1);
    }
    std::ofstream dump;
    if (!dump_path.empty()) {
        dump.open(dump_path, std::ios::app);
        if (!dump) {
            std::cerr << "performance: cannot open " << dump_path << '\n';
            throw CLI::RuntimeError(1);
        }
    }
    const std::string png = ResolvePng(png_path);

    std::signal(SIGINT, OnStop);
    std::signal(SIGTERM, OnStop);
    NetMon net;
    History history;
    int taken = 0;
    while (!g_stop.load() && (count == 0 || taken < count)) {
        SleepFor(interval);
        if (g_stop.load()) {
            break;
        }
        net.Poll();
        Raw cur = Sample(filters);
        if (!cur.ok) {
            std::cerr << "performance: lost /proc\n";
            throw CLI::RuntimeError(1);
        }
        const double dt =
            std::chrono::duration<double>(cur.at - prev.at).count();
        const auto gpu_mb = ReadGpuMemory();
        const auto dumps = ReadDumps(dumps_dir);
        Frame frame = MakeFrame(prev, cur, dt, page_size, clk_tck, top_n, net, dumps, gpu_mb);
        history.Add(frame);
        prev = std::move(cur);
        ++taken;
        const auto json = history.Json();
        if (as_json) {
            std::cout << json.dump() << '\n' << std::flush;
        } else {
            PrintFrame(frame);
        }
        if (dump) {
            dump << json.dump() << '\n' << std::flush;
        }
        if (!png.empty() &&
            !autolink::tools::WritePerformancePng(png, history.Sections())) {
            std::cerr << "performance: cannot write " << png << '\n';
            throw CLI::RuntimeError(1);
        }
    }
}

}  // namespace

namespace autolink {
namespace tools {

void SetupPerformance(CLI::App& app) {
    auto* cmd = app.add_subcommand(
        "performance",
        "Sample CPU, GPU, memory, block IO, network and process load");
    auto interval = std::make_shared<double>(5.0);
    auto count = std::make_shared<int>(0);
    auto top_n = std::make_shared<int>(8);
    auto as_json = std::make_shared<bool>(false);
    auto dump = std::make_shared<std::string>();
    auto png = std::make_shared<std::string>();
    auto dumps = std::make_shared<std::string>();
    auto filters = std::make_shared<std::vector<std::string>>();

    cmd->add_option("-i,--interval", *interval, "Sample period in seconds")
        ->default_val(5.0)
        ->check(CLI::PositiveNumber);
    cmd->add_option("-n,--count", *count, "Number of samples; 0 runs until Ctrl-C")
        ->default_val(0)
        ->check(CLI::NonNegativeNumber);
    cmd->add_option("-t,--top", *top_n, "Hottest processes to include; 0 disables")
        ->default_val(8)
        ->check(CLI::NonNegativeNumber);
    cmd->add_flag("--json", *as_json, "Print the rolling 20-sample window as JSON");
    cmd->add_option("-o,--dump", *dump, "Append each window as one JSON line");
    cmd->add_option("--png", *png, "Dashboard PNG, overwritten each sample");
    cmd->add_option("--dumps", *dumps, "Directory of *.system.data process dumps");
    cmd->add_option("-p,--process", *filters,
                    "Process name substring (comm or cmdline); repeatable");
    cmd->callback([interval, count, top_n, as_json, dump, png, dumps, filters]() {
        std::string dumps_dir = *dumps;
        if (dumps_dir.empty()) {
            dumps_dir = DefaultDumps();
        }
        RunPerformance(*interval, *count, *top_n, *as_json, *dump, *png, dumps_dir,
                       *filters);
    });
}

}  // namespace tools
}  // namespace autolink
