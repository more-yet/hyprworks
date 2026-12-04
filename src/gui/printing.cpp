#include "printing.hpp"
#include "printing_protocol.hpp"
#include <hyprworks/host.hpp>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <system_error>
#include <dlfcn.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>

namespace hyprworks::lua {
namespace {

constexpr std::uint64_t document_limit = 256 * 1024 * 1024;

std::string helper_path() {
    static const char anchor = 0;
    Dl_info info{};
    if (!dladdr(&anchor, &info) || !info.dli_fname) throw std::runtime_error("cannot locate print helper library");
    const auto library = std::filesystem::canonical(info.dli_fname).parent_path();
    std::error_code error;
    const auto build = std::filesystem::canonical(HYPRWORKS_PRINT_BUILD_DIRECTORY, error);
    if (!error && library == build) return (library / "hyprworks-print").string();
    return (library / HYPRWORKS_PRINT_HELPER_RELATIVE).lexically_normal().string();
}

void print_file(PrintJob& job, const PrintJob::Options& options) {
    host::AtomicFileWriter writer(options.destination);
    const auto& document = *options.document;
    std::array<char, 65536> buffer{};
    std::uint64_t offset = 0;
    while (offset < document.size) {
        job.check();
        const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(document.size - offset, buffer.size()));
        const auto count = pread(document.fd.get(), buffer.data(), size, static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw std::runtime_error("print document became unreadable");
        writer.append(std::string_view(buffer.data(), static_cast<std::size_t>(count)));
        offset += static_cast<std::uint64_t>(count);
    }
    job.check();
    writer.commit(false);
}

void run_helper(PrintJob& job, const PrintJob::Options& options) {
    std::vector<std::string> arguments{helper_path(), std::to_string(getpid()), options.document ? "print" : "enumerate"};
    host::ProcessOptions process_options;
    process_options.output_limit = 64 * sizeof(printing::Printer);
    if (!options.document) process_options.stdin_file = "/dev/null";
    if (options.document) {
        arguments.push_back(options.printer);
        arguments.push_back(options.title);
        for (const auto& [name, value] : options.values) {
            arguments.push_back(name);
            arguments.push_back(value);
        }
        process_options.stdin_fd = options.document->fd.get();
    }
    job.check();
    host::Process process;
    const auto started = process.start(arguments, process_options);
    if (!started) throw std::runtime_error(started.error());
    while (process.running()) {
        job.check();
        auto wait = process.prepare_wait();
        std::array<pollfd, 5> fds{};
        std::ranges::copy(wait.fds, fds.begin());
        fds.back() = {job.cancel_fd, POLLIN, 0};
        if (poll(fds.data(), fds.size(), -1) < 0) {
            if (errno == EINTR) continue;
            throw std::system_error(errno, std::generic_category(), "poll print helper");
        }
        job.check();
        std::copy_n(fds.begin(), wait.fds.size(), wait.fds.begin());
        process.dispatch(wait);
    }
    const auto& result = *process.result();
    if (result.outcome != host::ProcessOutcome::exited || result.exit_code || result.truncated)
        throw std::runtime_error(!result.error.empty() ? result.error :
            !result.stderr_text.empty() ? result.stderr_text : "print helper failed");
    if (options.document) return;
    const auto& output = result.stdout_text;
    if (output.size() % sizeof(printing::Printer)) throw std::runtime_error("invalid printer reply");
    for (std::size_t offset = 0; offset < output.size(); offset += sizeof(printing::Printer)) {
        printing::Printer printer;
        std::memcpy(&printer, output.data() + offset, sizeof(printer));
        if (!std::memchr(printer.name, 0, sizeof(printer.name)) ||
            !std::memchr(printer.description, 0, sizeof(printer.description)) ||
            !std::memchr(printer.location, 0, sizeof(printer.location)) || printer.default_printer > 1)
            throw std::runtime_error("invalid printer metadata");
        job.printers.push_back({printer.name, printer.description, printer.location, bool(printer.default_printer)});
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

PrintJob::PrintJob(std::uint64_t token, int wake, Options options) : token(token) {
    cancel_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (cancel_fd < 0) throw std::system_error(errno, std::generic_category(), "print cancellation descriptor");
    try {
        thread = std::thread([this, wake, options = std::move(options)] {
            try {
                if (!options.destination.empty()) print_file(*this, options);
                else run_helper(*this, options);
            } catch (const std::exception& failure) { error = failure.what(); }
            done.store(true, std::memory_order_release);
            const std::uint64_t one = 1;
            ssize_t written;
            do { written = write(wake, &one, sizeof(one)); } while (written < 0 && errno == EINTR);
        });
    } catch (...) {
        close(cancel_fd);
        throw;
    }
}

PrintJob::~PrintJob() {
    cancel();
    if (thread.joinable()) thread.join();
    close(cancel_fd);
}

void PrintJob::cancel() noexcept {
    if (cancelled.exchange(true)) return;
    const std::uint64_t one = 1;
    while (write(cancel_fd, &one, sizeof(one)) < 0 && errno == EINTR) {}
}

void PrintJob::check() const {
    if (cancelled) throw std::runtime_error("print operation cancelled");
}

}
