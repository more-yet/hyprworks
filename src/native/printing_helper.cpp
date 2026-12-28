#include "printing_protocol.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstring>
#include <filesystem>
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

void publish(const auto& record) {
    if (!write_all(STDOUT_FILENO, {reinterpret_cast<const char*>(&record), sizeof(record)}))
        throw std::runtime_error("cannot publish print helper reply");
}

void copy_text(auto& target, const char* source) {
    if (!source) throw std::runtime_error("missing print metadata");
    const auto length = strnlen(source, sizeof(target));
    if (length == sizeof(target)) throw std::runtime_error("oversized print metadata");
    std::memcpy(target, source, length + 1);
}

struct Destinations {
    int count = 0;
    cups_dest_t* data = nullptr;
    ~Destinations() { cupsFreeDests(count, data); }
};

void destinations(std::string_view command, const char* printer) {
    Destinations destinations;
    destinations.count = cupsGetDests2(CUPS_HTTP_DEFAULT, &destinations.data);
    if (!destinations.count && cupsLastError() >= IPP_STATUS_ERROR_BAD_REQUEST &&
        cupsLastError() != IPP_STATUS_ERROR_NOT_FOUND)
        throw std::runtime_error(cupsLastErrorString());
    if (printer) {
        auto* destination = cupsGetDest(printer, nullptr, destinations.count, destinations.data);
        if (!destination) throw std::runtime_error("unknown printer");
        if (command == "set_default") {
            cupsSetDefaultDest(printer, nullptr, destinations.count, destinations.data);
            if (cupsSetDests2(CUPS_HTTP_DEFAULT, destinations.count, destinations.data))
                throw std::runtime_error(cupsLastErrorString());
            return;
        }
        const auto* uri = cupsGetOption("printer-uri-supported", destination->num_options, destination->options);
        if (!uri) throw std::runtime_error("printer URI unavailable");
        auto* request = ippNewRequest(command == "pause" ? IPP_OP_PAUSE_PRINTER : IPP_OP_RESUME_PRINTER);
        if (!request) throw std::bad_alloc();
        ippAddString(request, IPP_TAG_OPERATION, IPP_TAG_URI, "printer-uri", nullptr, uri);
        ippAddString(request, IPP_TAG_OPERATION, IPP_TAG_NAME, "requesting-user-name", nullptr, cupsUser());
        std::unique_ptr<ipp_t, decltype(&ippDelete)> reply(cupsDoRequest(CUPS_HTTP_DEFAULT, request, "/admin/"), ippDelete);
        if (!reply || ippGetStatusCode(reply.get()) >= IPP_STATUS_ERROR_BAD_REQUEST)
            throw std::runtime_error(cupsLastErrorString());
        return;
    }
    for (int i = 0; i < destinations.count; ++i) {
        const auto& destination = destinations.data[i];
        if (destination.instance) continue;
        hyprworks::printing::Printer printer;
        const auto property = [&](auto& target, const char* name) {
            if (auto* value = cupsGetOption(name, destination.num_options, destination.options)) {
                copy_text(target.value, value);
                target.present = 1;
            }
        };
        copy_text(printer.name, destination.name);
        property(printer.description, "printer-info");
        property(printer.location, "printer-location");
        property(printer.state, "printer-state");
        property(printer.accepting, "printer-is-accepting-jobs");
        printer.default_printer = destination.is_default != 0;
        publish(printer);
    }
}

void jobs() {
    cups_job_t* jobs = nullptr;
    const auto count = cupsGetJobs2(CUPS_HTTP_DEFAULT, &jobs, nullptr, 1, CUPS_WHICHJOBS_ACTIVE);
    const auto release = [count](cups_job_t* data) { cupsFreeJobs(count, data); };
    std::unique_ptr<cups_job_t, decltype(release)> owned(jobs, release);
    if (count < 0 || (!count && cupsLastError() >= IPP_STATUS_ERROR_BAD_REQUEST))
        throw std::runtime_error(cupsLastErrorString());
    for (int i = 0; i < count; ++i) {
        hyprworks::printing::Job job;
        copy_text(job.printer, jobs[i].dest);
        if (jobs[i].title) copy_text(job.title, jobs[i].title);
        job.id = jobs[i].id;
        job.state = jobs[i].state;
        job.size_kib = jobs[i].size;
        publish(job);
    }
}

void submit(const char* printer, const char* path) {
    if (!std::filesystem::is_regular_file(path)) throw std::runtime_error("expected a regular file");
    const auto id = cupsPrintFile2(CUPS_HTTP_DEFAULT, printer, path, std::filesystem::path(path).filename().c_str(), 0, nullptr);
    if (!id) throw std::runtime_error(cupsLastErrorString());
    publish(id);
}

void cancel(const char* printer, std::string_view value) {
    int id = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), id);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || id <= 0)
        throw std::runtime_error("invalid print job");
    if (cupsCancelJob2(CUPS_HTTP_DEFAULT, printer, id, 0) >= IPP_STATUS_ERROR_BAD_REQUEST)
        throw std::runtime_error(cupsLastErrorString());
}

void print(int argc, char** argv) {
    if (argc < 4 || argc > 68 || argc % 2) throw std::runtime_error("invalid print arguments");
    struct stat document{};
    if (fstat(STDIN_FILENO, &document) < 0 || !S_ISREG(document.st_mode) ||
        document.st_size < 1 || document.st_size > 256 * 1024 * 1024)
        throw std::runtime_error("invalid print document");
    const char* printer = argv[2];
    const char* title = argv[3];
    struct Settings {
        cups_option_t* values = nullptr;
        int count = 0;
        ~Settings() { cupsFreeOptions(count, values); }
    } settings;
    for (int i = 4; i < argc; i += 2)
        settings.count = cupsAddOption(argv[i], argv[i + 1], settings.count, &settings.values);
    const int job_id = cupsCreateJob(CUPS_HTTP_DEFAULT, printer, title, settings.count, settings.values);
    if (!job_id) throw std::runtime_error(cupsLastErrorString());
    try {
        if (cupsStartDocument(CUPS_HTTP_DEFAULT, printer, job_id, title, CUPS_FORMAT_AUTO, 1) != HTTP_STATUS_CONTINUE)
            throw std::runtime_error(cupsLastErrorString());
        std::array<char, 65536> buffer{};
        off_t offset = 0;
        while (offset < document.st_size) {
            const auto size = static_cast<std::size_t>(std::min<off_t>(document.st_size - offset, buffer.size()));
            const auto count = pread(STDIN_FILENO, buffer.data(), size, offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw std::runtime_error("print document became unreadable");
            if (cupsWriteRequestData(CUPS_HTTP_DEFAULT, buffer.data(), static_cast<std::size_t>(count)) != HTTP_STATUS_CONTINUE)
                throw std::runtime_error(cupsLastErrorString());
            offset += count;
        }
        if (cupsFinishDocument(CUPS_HTTP_DEFAULT, printer) >= IPP_STATUS_ERROR_BAD_REQUEST)
            throw std::runtime_error(cupsLastErrorString());
    } catch (...) {
        (void)cupsCancelJob2(CUPS_HTTP_DEFAULT, printer, job_id, 0);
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
        const std::string_view command(argv[1]);
        if (argc == 2 && command == "enumerate") destinations(command, nullptr);
        else if (argc == 3 && (command == "set_default" || command == "pause" || command == "resume"))
            destinations(command, argv[2]);
        else if (argc == 2 && command == "jobs") jobs();
        else if (argc == 4 && command == "submit") submit(argv[2], argv[3]);
        else if (argc == 4 && command == "cancel") cancel(argv[2], argv[3]);
        else if (command == "print") print(argc, argv);
        else throw std::runtime_error("invalid print helper operation");
        return 0;
    } catch (const std::exception& error) {
        const std::string_view message(error.what(), strnlen(error.what(), 4096));
        return write_all(STDERR_FILENO, message) ? 1 : 125;
    }
}
