#include "printing.hpp"
#include <hyprworks/host.hpp>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
#include <cups/cups.h>

namespace hyprworks::lua {
namespace {

using Clock = std::chrono::steady_clock;
constexpr std::uint64_t document_limit = 256 * 1024 * 1024;

std::string printer_text(const char* value) {
    if (!value) return {};
    const auto length = strnlen(value, 256);
    if (length > 255) throw std::runtime_error("printer metadata exceeds 255 bytes");
    return {value, length};
}

struct Destinations {
    int count = 0;
    cups_dest_t* data = nullptr;
    PrintJob& job;
    std::string_view printer;
    std::exception_ptr error;
    explicit Destinations(PrintJob& job, std::string_view printer = {}) : job(job), printer(printer) {}
    ~Destinations() { cupsFreeDests(count, data); }
    static int add(void* data, unsigned flags, cups_dest_t* destination) noexcept {
        auto& list = *static_cast<Destinations*>(data);
        if (list.error || list.job.cancelled || Clock::now() >= list.job.deadline) return 0;
        try {
            if ((flags & CUPS_DEST_FLAGS_REMOVED) || destination->instance) return 1;
            if (!list.printer.empty()) {
                if (list.printer != destination->name) return 1;
                list.count = cupsCopyDest(destination, 0, &list.data);
                return 0;
            }
            Printer printer{printer_text(destination->name),
                printer_text(cupsGetOption("printer-info", destination->num_options, destination->options)),
                printer_text(cupsGetOption("printer-location", destination->num_options, destination->options)),
                bool(destination->is_default)};
            auto& printers = list.job.printers;
            const auto found = std::ranges::find(printers, printer.name, &Printer::name);
            if (found != printers.end()) *found = std::move(printer);
            else {
                if (printers.size() == 64) throw std::runtime_error("printer count exceeds 64");
                printers.push_back(std::move(printer));
            }
            return 1;
        } catch (...) { list.error = std::current_exception(); return 0; }
    }
    void scan() {
        cupsEnumDests(CUPS_DEST_FLAGS_NONE, 2000, nullptr, 0, 0, add, this);
        if (error) std::rethrow_exception(error);
        job.check();
    }
};

void read_document(PrintJob& job, const PrintJob::Document& document, auto write) {
    std::array<char, 65536> buffer{};
    std::uint64_t offset = 0;
    while (offset < document.size) {
        job.check();
        const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(document.size - offset, buffer.size()));
        const auto count = pread(document.fd.get(), buffer.data(), size, static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw std::runtime_error("print document became unreadable");
        write(std::string_view(buffer.data(), static_cast<std::size_t>(count)));
        offset += static_cast<std::uint64_t>(count);
    }
}

void print(PrintJob& job, const PrintJob::Options& options) {
    if (!options.destination.empty()) {
        host::AtomicFileWriter writer(options.destination);
        read_document(job, *options.document, [&](std::string_view bytes) { writer.append(bytes); });
        job.check();
        writer.commit(false);
        return;
    }
    Destinations destinations(job, options.printer);
    destinations.scan();
    auto* destination = destinations.data;
    if (!destination) throw std::runtime_error("selected printer is unavailable");
    std::array<char, 4096> resource{};
    std::unique_ptr<http_t, decltype(&httpClose)> http(cupsConnectDest(destination, CUPS_DEST_FLAGS_NONE, 3000, nullptr,
        resource.data(), resource.size(), nullptr, nullptr), httpClose);
    if (!http) throw std::runtime_error("cannot connect to printer");
    httpSetTimeout(http.get(), 1, [](http_t*, void* data) {
        auto& job = *static_cast<PrintJob*>(data);
        return !job.cancelled && Clock::now() < job.deadline ? 1 : 0;
    }, &job);
    job.check();
    std::unique_ptr<cups_dinfo_t, decltype(&cupsFreeDestInfo)> info(cupsCopyDestInfo(http.get(), destination), cupsFreeDestInfo);
    if (!info) throw std::runtime_error(cupsLastErrorString());
    struct Settings {
        cups_option_t* values = nullptr;
        int count = 0;
        ~Settings() { cupsFreeOptions(count, values); }
    } settings;
    for (const auto& [name, value] : options.values)
        settings.count = cupsAddOption(name.c_str(), value.c_str(), settings.count, &settings.values);
    job.check();
    int job_id = 0;
    if (cupsCreateDestJob(http.get(), destination, info.get(), &job_id, options.title.c_str(),
        settings.count, settings.values) >= IPP_STATUS_ERROR_BAD_REQUEST) throw std::runtime_error(cupsLastErrorString());
    try {
        job.check();
        if (cupsStartDestDocument(http.get(), destination, info.get(), job_id, options.title.c_str(), CUPS_FORMAT_AUTO,
            0, nullptr, 1) != HTTP_STATUS_CONTINUE) throw std::runtime_error(cupsLastErrorString());
        read_document(job, *options.document, [&](std::string_view bytes) {
            if (cupsWriteRequestData(http.get(), bytes.data(), bytes.size()) != HTTP_STATUS_CONTINUE)
                throw std::runtime_error(cupsLastErrorString());
        });
        job.check();
        if (cupsFinishDestDocument(http.get(), destination, info.get()) >= IPP_STATUS_ERROR_BAD_REQUEST)
            throw std::runtime_error(cupsLastErrorString());
    } catch (...) {
        httpSetTimeout(http.get(), 1, nullptr, nullptr);
        (void)cupsCancelDestJob(http.get(), destination, job_id);
        throw;
    }
}

}

PrintJob::Document::Document(dbus::FileDescriptor fd) : fd(std::move(fd)) {
    struct stat info{};
    if (fstat(this->fd.get(), &info) < 0 || !S_ISREG(info.st_mode) || info.st_size < 1 ||
        static_cast<std::uint64_t>(info.st_size) > document_limit)
        throw std::runtime_error("print document requires a nonempty regular file within 256 MiB");
    size = static_cast<std::uint64_t>(info.st_size);
}

PrintJob::PrintJob(std::uint64_t token, int wake, Options options)
    : token(token), deadline(Clock::now() + std::chrono::seconds(30)) {
    thread = std::thread([this, wake, options = std::move(options)] {
        try {
            if (options.document) print(*this, options);
            else {
                Destinations destinations(*this);
                destinations.scan();
            }
        } catch (const std::exception& failure) { error = failure.what(); }
        done.store(true, std::memory_order_release);
        const std::uint64_t one = 1;
        ssize_t written;
        do { written = write(wake, &one, sizeof(one)); } while (written < 0 && errno == EINTR);
    });
}

PrintJob::~PrintJob() {
    cancelled = true;
    if (thread.joinable()) thread.join();
}

void PrintJob::check() const {
    if (cancelled) throw std::runtime_error("print operation cancelled");
    if (Clock::now() >= deadline) throw std::runtime_error("print operation timed out");
}

}
