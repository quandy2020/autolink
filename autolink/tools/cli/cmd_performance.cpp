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

#include <dirent.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

namespace {

constexpr std::size_t kHistory = 20;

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

bool IsWholeDisk(const std::string& name) {
    auto digits_until = [](const std::string& s, std::size_t* i) {
        if (*i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[*i]))) {
            return false;
        }
        while (*i < s.size() && std::isdigit(static_cast<unsigned char>(s[*i]))) {
            ++(*i);
        }
        return true;
    };
    auto starts = [&](const char* prefix) {
        return name.rfind(prefix, 0) == 0;
    };
    if (starts("nvme")) {
        std::size_t i = 4;
        if (!digits_until(name, &i) || i >= name.size() || name[i] != 'n') {
            return false;
        }
        ++i;
        if (!digits_until(name, &i)) {
            return false;
        }
        return i == name.size();
    }
    if (starts("sd") || starts("vd") || starts("hd")) {
        if (name.size() < 3 || !std::isalpha(static_cast<unsigned char>(name[2]))) {
            return false;
        }
        for (std::size_t i = 2; i < name.size(); ++i) {
            if (!std::isalpha(static_cast<unsigned char>(name[i]))) {
                return false;
            }
        }
        return true;
    }
    if (starts("mmcblk")) {
        std::size_t i = 6;
        if (!digits_until(name, &i)) {
            return false;
        }
        return i == name.size();
    }
    return false;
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
};

struct Raw {
    CpuRaw cpu;
    std::map<std::string, DiskRaw> disks;
    std::map<std::string, NicRaw> nics;
    std::map<std::string, ProcRaw> procs;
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

struct ProcRate {
    double cpu = 0;
    double rss_mb = 0;
    double read_kb_s = 0;
    double write_kb_s = 0;
};

struct Snapshot {
    double time = 0;
    double cpu = 0;
    double mem_mb = 0;
    double iowait = 0;
    std::map<std::string, DiskRate> disks;
    std::map<std::string, NicRate> nics;
    std::map<std::string, ProcRate> procs;
    std::map<std::string, double> values;
};

bool ReadCpu(CpuRaw* cpu) {
    std::string text;
    if (!ReadFile("/proc/stat", &text)) {
        return false;
    }
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("cpu ", 0) != 0) {
            continue;
        }
        const auto parts = SplitWs(line);
        // guest / guest_nice are already inside user / nice.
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
        if (parts.empty()) {
            continue;
        }
        uint64_t v = 0;
        if (ParseU64(parts[0], &v)) {
            kb[line.substr(0, colon)] = v;
        }
    }
    const auto need = [&](const char* key) {
        return kb.count(key) != 0;
    };
    if (!need("MemTotal") || !need("MemFree") || !need("Buffers") ||
        !need("Cached") || !need("SReclaimable") || !need("Shmem")) {
        return false;
    }
    const int64_t used = static_cast<int64_t>(kb["MemTotal"]) -
                         static_cast<int64_t>(kb["MemFree"]) -
                         static_cast<int64_t>(kb["Buffers"]) -
                         static_cast<int64_t>(kb["Cached"]) -
                         static_cast<int64_t>(kb["SReclaimable"]) +
                         static_cast<int64_t>(kb["Shmem"]);
    *used_mb = static_cast<double>(used < 0 ? 0 : used) / 1024.0;
    return true;
}

void ReadDisks(std::map<std::string, DiskRaw>* disks) {
    std::string text;
    if (!ReadFile("/proc/diskstats", &text)) {
        return;
    }
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const auto parts = SplitWs(line);
        if (parts.size() < 14 || !IsWholeDisk(parts[2])) {
            continue;
        }
        DiskRaw d;
        if (!ParseU64(parts[3], &d.reads) || !ParseU64(parts[5], &d.sectors_read) ||
            !ParseU64(parts[6], &d.ms_read) || !ParseU64(parts[7], &d.writes) ||
            !ParseU64(parts[9], &d.sectors_written) ||
            !ParseU64(parts[10], &d.ms_write) ||
            !ParseU64(parts[13], &d.weighted_ms)) {
            continue;
        }
        (*disks)[parts[2]] = d;
    }
}

int ReadSpeedMbps(const std::string& iface) {
    std::string text;
    if (!ReadFile("/sys/class/net/" + iface + "/speed", &text)) {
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
        std::string name = line.substr(0, colon);
        const auto start = name.find_first_not_of(" \t");
        if (start == std::string::npos) {
            continue;
        }
        name = name.substr(start);
        if (name == "lo") {
            continue;
        }
        const auto parts = SplitWs(line.substr(colon + 1));
        if (parts.size() < 9) {
            continue;
        }
        NicRaw n;
        if (!ParseU64(parts[0], &n.rx_bytes) || !ParseU64(parts[8], &n.tx_bytes)) {
            continue;
        }
        n.speed_mbps = ReadSpeedMbps(name);
        (*nics)[name] = n;
    }
}

bool MatchesProcess(const std::string& comm, const std::string& cmdline,
                    const std::vector<std::string>& filters) {
    for (const auto& f : filters) {
        if (f.empty()) {
            continue;
        }
        if (comm.find(f) != std::string::npos ||
            cmdline.find(f) != std::string::npos) {
            return true;
        }
    }
    return false;
}

void ReadProcs(const std::vector<std::string>& filters,
               std::map<std::string, ProcRaw>* procs) {
    if (filters.empty()) {
        return;
    }
    DIR* root = opendir("/proc");
    if (root == nullptr) {
        return;
    }
    while (dirent* ent = readdir(root)) {
        if (ent->d_name[0] < '1' || ent->d_name[0] > '9') {
            continue;
        }
        const std::string pid(ent->d_name);
        std::string stat;
        if (!ReadFile("/proc/" + pid + "/stat", &stat)) {
            continue;
        }
        const auto rparen = stat.rfind(')');
        if (rparen == std::string::npos || rparen < 2) {
            continue;
        }
        const auto lparen = stat.find('(');
        if (lparen == std::string::npos || lparen >= rparen) {
            continue;
        }
        const std::string comm = stat.substr(lparen + 1, rparen - lparen - 1);
        const auto rest = SplitWs(stat.substr(rparen + 1));
        // After comm: state is [0], utime [11], stime [12], rss [21].
        if (rest.size() < 22) {
            continue;
        }
        std::string cmdline;
        ReadFile("/proc/" + pid + "/cmdline", &cmdline);
        for (char& c : cmdline) {
            if (c == '\0') {
                c = ' ';
            }
        }
        if (!MatchesProcess(comm, cmdline, filters)) {
            continue;
        }
        ProcRaw p;
        p.comm = comm;
        uint64_t utime = 0;
        uint64_t stime = 0;
        if (!ParseU64(rest[11], &utime) || !ParseU64(rest[12], &stime) ||
            !ParseU64(rest[21], &p.rss_pages)) {
            continue;
        }
        p.ticks = utime + stime;
        std::string io;
        if (ReadFile("/proc/" + pid + "/io", &io)) {
            std::istringstream ioin(io);
            std::string ioline;
            while (std::getline(ioin, ioline)) {
                const auto parts = SplitWs(ioline);
                if (parts.size() < 2) {
                    continue;
                }
                if (parts[0] == "read_bytes:") {
                    p.has_io = ParseU64(parts[1], &p.read_bytes) || p.has_io;
                } else if (parts[0] == "write_bytes:") {
                    p.has_io = ParseU64(parts[1], &p.write_bytes) || p.has_io;
                }
            }
        }
        (*procs)[pid + " - " + comm] = p;
    }
    closedir(root);
}

bool Sample(const std::vector<std::string>& filters, Raw* raw, double* mem_mb) {
    if (!ReadCpu(&raw->cpu) || !ReadMemMb(mem_mb)) {
        return false;
    }
    ReadDisks(&raw->disks);
    ReadNics(&raw->nics);
    ReadProcs(filters, &raw->procs);
    return true;
}

double Delta(uint64_t cur, uint64_t prev) {
    return cur >= prev ? static_cast<double>(cur - prev) : 0.0;
}

void Flatten(Snapshot* snap) {
    snap->values.clear();
    snap->values["BASIC - system - cpu_usage(%, all-core)"] = snap->cpu;
    snap->values["BASIC - system - memory_usage(MB)"] = snap->mem_mb;
    snap->values["BASIC - system - iowait(%, all-core)"] = snap->iowait;
    for (const auto& item : snap->disks) {
        const std::string p = "BLOCK - " + item.first + " - ";
        snap->values[p + "r/s"] = item.second.r_s;
        snap->values[p + "w/s"] = item.second.w_s;
        snap->values[p + "rkB/s"] = item.second.rkb_s;
        snap->values[p + "wkB/s"] = item.second.wkb_s;
        snap->values[p + "r_await"] = item.second.r_await;
        snap->values[p + "w_await"] = item.second.w_await;
        snap->values[p + "aqu-sz"] = item.second.aqu;
    }
    for (const auto& item : snap->nics) {
        const std::string p = "ETHERNET - " + item.first + " - ";
        snap->values[p + "rxkB/s"] = item.second.rx_kb_s;
        snap->values[p + "txkB/s"] = item.second.tx_kb_s;
        snap->values[p + "%ifutil"] = item.second.ifutil;
    }
    for (const auto& item : snap->procs) {
        const std::string basic = "BASIC - " + item.first + " - ";
        const std::string block = "BLOCK - " + item.first + " - ";
        snap->values[basic + "cpu_usage(%, single-core)"] = item.second.cpu;
        snap->values[basic + "memory_usage(MB, resident)"] = item.second.rss_mb;
        snap->values[block + "read_kB/s"] = item.second.read_kb_s;
        snap->values[block + "write_kB/s"] = item.second.write_kb_s;
    }
}

Snapshot Diff(const Raw& prev, const Raw& cur, double mem_mb, double dt,
              long page_size, long clk_tck) {
    Snapshot snap;
    snap.time = static_cast<double>(std::time(nullptr));
    snap.mem_mb = mem_mb;
    const double total = Delta(cur.cpu.total, prev.cpu.total);
    if (total > 0.0) {
        snap.cpu = 100.0 * (1.0 - Delta(cur.cpu.idle, prev.cpu.idle) / total);
        snap.iowait = 100.0 * Delta(cur.cpu.iowait, prev.cpu.iowait) / total;
    }
    if (dt <= 0.0) {
        Flatten(&snap);
        return snap;
    }
    for (const auto& item : cur.disks) {
        const auto it = prev.disks.find(item.first);
        if (it == prev.disks.end()) {
            continue;
        }
        const auto& a = it->second;
        const auto& b = item.second;
        DiskRate d;
        const double reads = Delta(b.reads, a.reads);
        const double writes = Delta(b.writes, a.writes);
        d.r_s = reads / dt;
        d.w_s = writes / dt;
        d.rkb_s = Delta(b.sectors_read, a.sectors_read) * 0.5 / dt;
        d.wkb_s = Delta(b.sectors_written, a.sectors_written) * 0.5 / dt;
        d.r_await = reads > 0.0 ? Delta(b.ms_read, a.ms_read) / reads : 0.0;
        d.w_await = writes > 0.0 ? Delta(b.ms_write, a.ms_write) / writes : 0.0;
        d.aqu = Delta(b.weighted_ms, a.weighted_ms) / (dt * 1000.0);
        snap.disks[item.first] = d;
    }
    for (const auto& item : cur.nics) {
        const auto it = prev.nics.find(item.first);
        if (it == prev.nics.end()) {
            continue;
        }
        NicRate n;
        n.rx_kb_s = Delta(item.second.rx_bytes, it->second.rx_bytes) / 1024.0 / dt;
        n.tx_kb_s = Delta(item.second.tx_bytes, it->second.tx_bytes) / 1024.0 / dt;
        if (item.second.speed_mbps > 0) {
            const double cap = static_cast<double>(item.second.speed_mbps) * 1.0e6 / 8.0;
            const double rx = n.rx_kb_s * 1024.0;
            const double tx = n.tx_kb_s * 1024.0;
            n.ifutil = 100.0 * std::max(rx, tx) / cap;
        }
        snap.nics[item.first] = n;
    }
    const double page_mb =
        static_cast<double>(page_size) / (1024.0 * 1024.0);
    const double tick = clk_tck > 0 ? static_cast<double>(clk_tck) : 100.0;
    for (const auto& item : cur.procs) {
        ProcRate p;
        p.rss_mb = static_cast<double>(item.second.rss_pages) * page_mb;
        const auto it = prev.procs.find(item.first);
        if (it != prev.procs.end()) {
            p.cpu = 100.0 * (Delta(item.second.ticks, it->second.ticks) / tick) / dt;
            if (item.second.has_io && it->second.has_io) {
                p.read_kb_s =
                    Delta(item.second.read_bytes, it->second.read_bytes) / 1024.0 / dt;
                p.write_kb_s =
                    Delta(item.second.write_bytes, it->second.write_bytes) / 1024.0 / dt;
            }
        }
        snap.procs[item.first] = p;
    }
    Flatten(&snap);
    return snap;
}

nlohmann::json BuildWindow(const std::deque<Snapshot>& hist) {
    nlohmann::json times = nlohmann::json::array();
    std::vector<std::string> keys;
    for (const auto& snap : hist) {
        times.push_back(snap.time);
        for (const auto& item : snap.values) {
            if (std::find(keys.begin(), keys.end(), item.first) == keys.end()) {
                keys.push_back(item.first);
            }
        }
    }
    nlohmann::json system = nlohmann::json::object();
    system["time"] = std::move(times);
    for (const auto& key : keys) {
        nlohmann::json col = nlohmann::json::array();
        for (const auto& snap : hist) {
            const auto it = snap.values.find(key);
            col.push_back(it == snap.values.end() ? 0.0 : it->second);
        }
        system[key] = std::move(col);
    }
    nlohmann::json root;
    root["data"]["system"] = std::move(system);
    return root;
}

std::string Stamp(double unix_time) {
    const std::time_t t = static_cast<std::time_t>(unix_time);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%H:%M:%S", &tm);
    return buf;
}

std::string Num(double v) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << v;
    return out.str();
}

void PrintHuman(const Snapshot& snap) {
    std::cout << Stamp(snap.time) << "  cpu " << Num(snap.cpu) << "%  mem "
              << Num(snap.mem_mb) << " MB  iowait " << Num(snap.iowait) << "%\n";
    for (const auto& item : snap.disks) {
        const auto& d = item.second;
        std::cout << "  " << item.first << "  r/s " << Num(d.r_s) << "  w/s "
                  << Num(d.w_s) << "  rkB/s " << Num(d.rkb_s) << "  wkB/s "
                  << Num(d.wkb_s) << "  r_await " << Num(d.r_await) << "  w_await "
                  << Num(d.w_await) << "  aqu-sz " << Num(d.aqu) << '\n';
    }
    for (const auto& item : snap.nics) {
        const auto& n = item.second;
        std::cout << "  " << item.first << "  rxkB/s " << Num(n.rx_kb_s)
                  << "  txkB/s " << Num(n.tx_kb_s) << "  %ifutil " << Num(n.ifutil)
                  << '\n';
    }
    for (const auto& item : snap.procs) {
        const auto& p = item.second;
        std::cout << "  " << item.first << "  cpu " << Num(p.cpu) << "%  rss "
                  << Num(p.rss_mb) << " MB  rd " << Num(p.read_kb_s) << " kB/s  wr "
                  << Num(p.write_kb_s) << " kB/s\n";
    }
    std::cout << '\n' << std::flush;
}

void SleepFor(double seconds) {
    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(seconds));
    while (!g_stop.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void RunPerformance(double interval, int count, bool as_json,
                    const std::string& dump_path,
                    const std::vector<std::string>& filters) {
    if (interval <= 0.0) {
        throw CLI::RuntimeError(1);
    }
    const long page_size = sysconf(_SC_PAGESIZE);
    const long clk_tck = sysconf(_SC_CLK_TCK);
    if (page_size <= 0 || clk_tck <= 0) {
        throw CLI::RuntimeError(1);
    }

    Raw prev;
    double mem_mb = 0;
    if (!Sample(filters, &prev, &mem_mb)) {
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

    std::signal(SIGINT, OnStop);
    std::signal(SIGTERM, OnStop);

    std::deque<Snapshot> hist;
    int taken = 0;
    while (!g_stop.load() && (count == 0 || taken < count)) {
        const auto t0 = std::chrono::steady_clock::now();
        SleepFor(interval);
        if (g_stop.load()) {
            break;
        }
        Raw cur;
        if (!Sample(filters, &cur, &mem_mb)) {
            std::cerr << "performance: lost /proc\n";
            throw CLI::RuntimeError(1);
        }
        const double dt = std::chrono::duration<double>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        hist.push_back(Diff(prev, cur, mem_mb, dt, page_size, clk_tck));
        if (hist.size() > kHistory) {
            hist.pop_front();
        }
        prev = std::move(cur);
        ++taken;

        const auto window = BuildWindow(hist);
        if (as_json) {
            std::cout << window.dump() << '\n' << std::flush;
        } else {
            PrintHuman(hist.back());
        }
        if (dump) {
            dump << window.dump() << '\n' << std::flush;
        }
    }
}

}  // namespace

namespace autolink {
namespace tools {

void SetupPerformance(CLI::App& app) {
    auto* cmd = app.add_subcommand(
        "performance",
        "Sample CPU, memory, block IO and network (cyber_performance metrics)");
    auto interval = std::make_shared<double>(5.0);
    auto count = std::make_shared<int>(0);
    auto as_json = std::make_shared<bool>(false);
    auto dump = std::make_shared<std::string>();
    auto filters = std::make_shared<std::vector<std::string>>();

    cmd->add_option("-i,--interval", *interval, "Sample period in seconds")
        ->default_val(5.0)
        ->check(CLI::PositiveNumber);
    cmd->add_option("-n,--count", *count,
                    "Number of samples; 0 runs until Ctrl-C")
        ->default_val(0)
        ->check(CLI::NonNegativeNumber);
    cmd->add_flag("--json", *as_json, "Print the rolling 20-sample window as JSON");
    cmd->add_option("-o,--dump", *dump,
                    "Append each window as one JSON line");
    cmd->add_option("-p,--process", *filters,
                    "Process name substring (comm or cmdline); repeatable");
    cmd->callback([interval, count, as_json, dump, filters]() {
        RunPerformance(*interval, *count, *as_json, *dump, *filters);
    });
}

}  // namespace tools
}  // namespace autolink
