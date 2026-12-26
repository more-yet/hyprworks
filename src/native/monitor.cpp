#include "system.hpp"
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unistd.h>

namespace hyprworks::system {
namespace {

void rows(Operation& job, const char* path, auto visit) {
    std::ifstream file(path);
    if (!file) throw std::system_error(errno, std::generic_category(), path);
    for (std::string line; std::getline(file, line);) {
        job.check();
        std::istringstream fields(line);
        visit(fields);
    }
    if (file.bad()) throw std::runtime_error(std::string("cannot read ") + path);
}

}

void sample(Operation& job) {
    rows(job, "/proc/stat", [&](auto& fields) {
        std::string name;
        std::int64_t user, nice, system, idle, wait, irq, softirq, steal;
        if (fields >> name && name.starts_with("cpu") && fields >> user >> nice >> system >> idle >> wait >> irq >> softirq >> steal)
            job.send({{"kind", "cpu"}, {"name", name}, {"user", user}, {"nice", nice}, {"system", system}, {"idle", idle},
                {"iowait", wait}, {"irq", irq}, {"softirq", softirq}, {"steal", steal}, {"ticks_per_second", sysconf(_SC_CLK_TCK)}});
    });
    Record memory{{"kind", "memory"}};
    rows(job, "/proc/meminfo", [&](auto& fields) {
        std::string name, unit;
        std::int64_t value;
        if (fields >> name >> value >> unit && unit == "kB" && name.ends_with(':')) {
            name.pop_back();
            memory.emplace_back(name, value * 1024);
        }
    });
    job.send(std::move(memory));
    rows(job, "/proc/diskstats", [&](auto& fields) {
        std::string name;
        std::int64_t major, minor, reads, writes, merged, read_sectors, written_sectors, ms;
        if (fields >> major >> minor >> name >> reads >> merged >> read_sectors >> ms >> writes >> merged >> written_sectors)
            job.send({{"kind", "disk"}, {"name", name}, {"reads", reads}, {"writes", writes},
                {"read_bytes", read_sectors * 512}, {"written_bytes", written_sectors * 512}});
    });
    rows(job, "/proc/net/dev", [&](auto& fields) {
        std::string name;
        std::int64_t rx, tx, packets_in, packets_out, ignored;
        if (fields >> name >> rx >> packets_in >> ignored >> ignored >> ignored >> ignored >> ignored >> ignored >> tx >> packets_out && name.ends_with(':')) {
            name.pop_back();
            job.send({{"kind", "network"}, {"name", name}, {"rx_bytes", rx}, {"tx_bytes", tx},
                {"rx_packets", packets_in}, {"tx_packets", packets_out}});
        }
    });
    if (!std::filesystem::exists("/sys/class/drm")) return;
    for (const auto& card : std::filesystem::directory_iterator("/sys/class/drm")) {
        const auto name = card.path().filename().string();
        if (!name.starts_with("card") || name.contains('-')) continue;
        Record gpu{{"kind", "gpu"}, {"name", name}};
        for (const auto* key : {"gpu_busy_percent", "mem_busy_percent", "mem_info_vram_total", "mem_info_vram_used", "mem_info_gtt_used"}) {
            std::int64_t value;
            if (std::ifstream(card.path() / "device" / key) >> value) gpu.emplace_back(key, value);
        }
        job.send(std::move(gpu));
    }
}

void processes(Operation& job) {
    for (const auto& dir : std::filesystem::directory_iterator("/proc")) {
        job.check();
        const auto pid = dir.path().filename().string();
        if (pid.find_first_not_of("0123456789") != pid.npos) continue;
        std::ifstream file(dir.path() / "stat");
        std::string line;
        if (!std::getline(file, line, '\0')) continue;
        const auto begin = line.find('('), end = line.rfind(')');
        if (begin >= end || end == line.npos) continue;
        std::istringstream fields(line.substr(end + 1));
        std::string state, ignored;
        std::int64_t ppid, user, system, threads, start, size, rss;
        fields >> state >> ppid;
        for (int i = 5; i <= 13; ++i) fields >> ignored;
        fields >> user >> system >> ignored >> ignored >> ignored >> ignored >> threads >> ignored >> start >> size >> rss;
        if (fields) job.send({{"kind", "process"}, {"pid", std::stoll(pid)}, {"ppid", ppid},
            {"name", line.substr(begin + 1, end - begin - 1)}, {"state", state}, {"user", user}, {"system", system},
            {"threads", threads}, {"start", start}, {"virtual_bytes", size}, {"resident_bytes", rss * sysconf(_SC_PAGESIZE)}});
    }
}

}
