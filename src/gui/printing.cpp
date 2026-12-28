#include "printing.hpp"
#include "../native/printing.hpp"
#include <hyprworks/host.hpp>
#include <algorithm>
#include <array>
#include <cerrno>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace hyprworks::lua {
namespace {

constexpr std::uint64_t document_limit = 256 * 1024 * 1024;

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

}

PrintJob::Document::Document(dbus::FileDescriptor fd) : fd(std::move(fd)) {
    struct stat info{};
    if (fstat(this->fd.get(), &info) < 0 || !S_ISREG(info.st_mode) || info.st_size < 1 ||
        static_cast<std::uint64_t>(info.st_size) > document_limit)
        throw std::runtime_error("print document requires a nonempty regular file within 256 MiB");
    size = static_cast<std::uint64_t>(info.st_size);
}

PrintJob::PrintJob(std::uint64_t token, int wake, Options options) : token(token) {
    thread = std::thread([this, wake, options = std::move(options)] {
        try {
            if (!options.destination.empty()) print_file(*this, options);
            else if (options.document)
                printing::print_document(cancellation.get(), options.document->fd.get(), options.printer, options.title, options.values);
            else printing::enumerate(cancellation.get(), [&](const printing::Printer& printer) {
                if (printers.size() == 64) throw std::runtime_error("printer count exceeds 64");
                printers.push_back({printer.name, printer.description.value, printer.location.value, bool(printer.default_printer)});
            });
        } catch (const std::exception& failure) {
            printers.clear();
            error = failure.what();
        }
        done.store(true, std::memory_order_release);
        const std::uint64_t one = 1;
        while (write(wake, &one, sizeof(one)) < 0 && errno == EINTR) {}
    });
}

PrintJob::~PrintJob() {
    cancel();
    if (thread.joinable()) thread.join();
}

void PrintJob::cancel() noexcept {
    g_cancellable_cancel(cancellation.get());
}

void PrintJob::check() const {
    if (g_cancellable_is_cancelled(cancellation.get())) throw std::runtime_error("print operation cancelled");
}

}
