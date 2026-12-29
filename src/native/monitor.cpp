#include "system.hpp"
#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <span>
#include <unistd.h>

namespace hyprworks::system {
namespace {

bool columns(std::string_view line, std::span<std::string_view> fields) {
    for (auto& field : fields) {
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        if (line.empty()) return false;
        std::size_t length = 0;
        while (length < line.size() && line[length] != ' ' && line[length] != '\t') ++length;
        field = line.substr(0, length);
        line.remove_prefix(length);
    }
    return true;
}

bool number(std::string_view field, std::int64_t& value) {
    const auto parsed = std::from_chars(field.begin(), field.end(), value);
    return parsed.ec == std::errc{} && parsed.ptr == field.end();
}

bool bytes(std::string_view field, std::int64_t unit, std::int64_t& value) {
    std::int64_t count;
    if (!number(field, count) || count < 0 || count > INT64_MAX / unit) return false;
    value = count * unit;
    return true;
}

void rows(Operation& job, const char* path, auto visit) {
    std::ifstream file(path);
    if (!file) throw std::system_error(errno, std::generic_category(), path);
    for (std::string line; std::getline(file, line);) {
        job.check();
        visit(line);
    }
    if (file.bad()) throw std::runtime_error(std::string("cannot read ") + path);
}

}

void sample(Operation& job) {
    const auto ticks = sysconf(_SC_CLK_TCK);
    if (ticks <= 0) throw std::runtime_error("cannot determine clock tick rate");
    rows(job, "/proc/stat", [&](std::string_view line) {
        static constexpr const char* counters[] = {"user", "nice", "system", "idle", "iowait", "irq", "softirq", "steal"};
        std::string_view fields[1 + std::size(counters)];
        if (!line.starts_with("cpu") || !columns(line, fields)) return;
        Record cpu;
        cpu.reserve(3 + std::size(counters));
        cpu.emplace_back("kind", "cpu");
        cpu.emplace_back("name", std::string(fields[0]));
        for (std::size_t i = 0; i < std::size(counters); ++i) {
            std::int64_t value;
            if (!number(fields[i + 1], value)) return;
            cpu.emplace_back(counters[i], value);
        }
        cpu.emplace_back("ticks_per_second", ticks);
        job.send(std::move(cpu));
    });
    Record memory;
    memory.reserve(64);
    memory.emplace_back("kind", "memory");
    rows(job, "/proc/meminfo", [&](std::string_view line) {
        std::string_view fields[3];
        std::int64_t value;
        if (!columns(line, fields) || fields[2] != "kB" || !fields[0].ends_with(':') || !bytes(fields[1], 1024, value)) return;
        fields[0].remove_suffix(1);
        memory.emplace_back(fields[0], value);
    });
    job.send(std::move(memory));
    rows(job, "/proc/diskstats", [&](std::string_view line) {
        std::string_view fields[10];
        std::int64_t reads, writes, read_bytes, written_bytes;
        if (!columns(line, fields) || !number(fields[3], reads) || !number(fields[7], writes) ||
            !bytes(fields[5], 512, read_bytes) || !bytes(fields[9], 512, written_bytes)) return;
        job.send({{"kind", "disk"}, {"name", std::string(fields[2])}, {"reads", reads}, {"writes", writes},
            {"read_bytes", read_bytes}, {"written_bytes", written_bytes}});
    });
    rows(job, "/proc/net/dev", [&](std::string_view line) {
        std::string_view fields[11];
        std::int64_t rx, tx, packets_in, packets_out;
        if (!columns(line, fields) || !fields[0].ends_with(':') || !number(fields[1], rx) || !number(fields[2], packets_in) ||
            !number(fields[9], tx) || !number(fields[10], packets_out)) return;
        fields[0].remove_suffix(1);
        job.send({{"kind", "network"}, {"name", std::string(fields[0])}, {"rx_bytes", rx}, {"tx_bytes", tx},
            {"rx_packets", packets_in}, {"tx_packets", packets_out}});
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
    const auto page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) throw std::runtime_error("cannot determine page size");
    std::string path;
    char buffer[4096];
    for (const auto& dir : std::filesystem::directory_iterator("/proc")) {
        job.check();
        ProcessEntry entry;
        if (!number(dir.path().filename().native(), entry.pid)) continue;
        path = dir.path().native();
        path += "/stat";
        const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t count;
        do count = read(fd, buffer, sizeof(buffer)); while (count < 0 && errno == EINTR);
        close(fd);
        if (count <= 0 || buffer[count - 1] != '\n') continue;
        const std::string_view line(buffer, static_cast<std::size_t>(count));
        const auto begin = line.find('('), end = line.rfind(')');
        if (begin >= end || end == line.npos) continue;
        std::string_view fields[25];
        if (!columns(line.substr(end + 1), std::span(fields).subspan(3)) || fields[3].size() != 1) continue;
        if (!number(fields[4], entry.ppid) || !number(fields[14], entry.user) || !number(fields[15], entry.system) ||
            !number(fields[20], entry.threads) || !number(fields[22], entry.start) || !number(fields[23], entry.virtual_bytes) ||
            !bytes(fields[24], page_size, entry.resident_bytes)) continue;
        entry.name = line.substr(begin + 1, end - begin - 1);
        entry.state = fields[3].front();
        job.send_entry(std::move(entry));
    }
}

}
