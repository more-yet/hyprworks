#include "printing_protocol.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <cups/cups.h>

namespace {

bool write_all(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
        const auto written = write(fd, bytes.data(), bytes.size());
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        bytes.remove_prefix(static_cast<std::size_t>(written));
    }
    return true;
}

struct Destinations {
    int count = 0;
    cups_dest_t* data = nullptr;
    ~Destinations() { cupsFreeDests(count, data); }
};

void enumerate() {
    Destinations destinations;
    destinations.count = cupsGetDests2(CUPS_HTTP_DEFAULT, &destinations.data);
    if (!destinations.count && cupsLastError() >= IPP_STATUS_ERROR_BAD_REQUEST &&
        cupsLastError() != IPP_STATUS_ERROR_NOT_FOUND)
        throw std::runtime_error(cupsLastErrorString());
    unsigned count = 0;
    for (int i = 0; i < destinations.count; ++i) {
        const auto& destination = destinations.data[i];
        if (destination.instance) continue;
        if (++count > 64) throw std::runtime_error("printer count exceeds 64");
        hyprworks::printing::Printer printer;
        const auto copy = [](char (&target)[256], const char* source) {
            if (!source) return;
            const auto length = strnlen(source, sizeof(target));
            if (length == sizeof(target)) throw std::runtime_error("printer metadata exceeds 255 bytes");
            std::memcpy(target, source, length);
        };
        copy(printer.name, destination.name);
        copy(printer.description, cupsGetOption("printer-info", destination.num_options, destination.options));
        copy(printer.location, cupsGetOption("printer-location", destination.num_options, destination.options));
        printer.default_printer = destination.is_default != 0;
        if (!write_all(STDOUT_FILENO, {reinterpret_cast<const char*>(&printer), sizeof(printer)}))
            throw std::runtime_error("cannot publish printers");
    }
}

void print(int argc, char** argv) {
    if (argc < 4 || argc > 68 || argc % 2) throw std::runtime_error("invalid print arguments");
    struct stat document{};
    if (fstat(STDIN_FILENO, &document) < 0 || !S_ISREG(document.st_mode) ||
        document.st_size < 1 || document.st_size > 256 * 1024 * 1024)
        throw std::runtime_error("invalid print document");
    Destinations destinations;
    destinations.data = cupsGetNamedDest(CUPS_HTTP_DEFAULT, argv[2], nullptr);
    if (!destinations.data) throw std::runtime_error(cupsLastErrorString());
    destinations.count = 1;
    auto* destination = destinations.data;
    std::array<char, 4096> resource{};
    std::unique_ptr<http_t, decltype(&httpClose)> http(cupsConnectDest(destination, CUPS_DEST_FLAGS_NONE, -1, nullptr,
        resource.data(), resource.size(), nullptr, nullptr), httpClose);
    if (!http) throw std::runtime_error("cannot connect to printer");
    std::unique_ptr<cups_dinfo_t, decltype(&cupsFreeDestInfo)> info(cupsCopyDestInfo(http.get(), destination), cupsFreeDestInfo);
    if (!info) throw std::runtime_error(cupsLastErrorString());
    struct Settings {
        cups_option_t* values = nullptr;
        int count = 0;
        ~Settings() { cupsFreeOptions(count, values); }
    } settings;
    for (int i = 4; i < argc; i += 2)
        settings.count = cupsAddOption(argv[i], argv[i + 1], settings.count, &settings.values);
    int job_id = 0;
    if (cupsCreateDestJob(http.get(), destination, info.get(), &job_id, argv[3],
        settings.count, settings.values) >= IPP_STATUS_ERROR_BAD_REQUEST) throw std::runtime_error(cupsLastErrorString());
    try {
        if (cupsStartDestDocument(http.get(), destination, info.get(), job_id, argv[3], CUPS_FORMAT_AUTO,
            0, nullptr, 1) != HTTP_STATUS_CONTINUE) throw std::runtime_error(cupsLastErrorString());
        std::array<char, 65536> buffer{};
        off_t offset = 0;
        while (offset < document.st_size) {
            const auto size = static_cast<std::size_t>(std::min<off_t>(document.st_size - offset, buffer.size()));
            const auto count = pread(STDIN_FILENO, buffer.data(), size, offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw std::runtime_error("print document became unreadable");
            if (cupsWriteRequestData(http.get(), buffer.data(), static_cast<std::size_t>(count)) != HTTP_STATUS_CONTINUE)
                throw std::runtime_error(cupsLastErrorString());
            offset += count;
        }
        if (cupsFinishDestDocument(http.get(), destination, info.get()) >= IPP_STATUS_ERROR_BAD_REQUEST)
            throw std::runtime_error(cupsLastErrorString());
    } catch (...) {
        (void)cupsCancelDestJob(http.get(), destination, job_id);
        throw;
    }
}

}

int main(int argc, char** argv) {
    if (argc < 3) return 125;
    pid_t parent;
    const std::string_view argument(argv[1]);
    const auto parsed = std::from_chars(argument.data(), argument.data() + argument.size(), parent);
    if (parsed.ec != std::errc{} || parsed.ptr != argument.data() + argument.size() || parent <= 0 ||
        prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != parent) return 125;
    --argc;
    ++argv;
    cupsSetPasswordCB2([](const char*, http_t*, const char*, const char*, void*) -> const char* { return nullptr; }, nullptr);
    try {
        if (argc == 2 && std::string_view(argv[1]) == "enumerate") enumerate();
        else if (argc > 1 && std::string_view(argv[1]) == "print") print(argc, argv);
        else throw std::runtime_error("invalid print helper operation");
        return 0;
    } catch (const std::exception& error) {
        const std::string_view message(error.what(), strnlen(error.what(), 4096));
        return write_all(STDERR_FILENO, message) ? 1 : 125;
    }
}
