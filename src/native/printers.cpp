#include "printing.hpp"
#include "helper.hpp"
#include "system.hpp"
#include "worker_wait.hpp"
#include <hyprworks/host.hpp>
#include <cstring>
#include <unistd.h>

namespace hyprworks {
namespace {

template<class Reply>
void run(GCancellable* cancel, std::vector<std::string> arguments, auto receive, std::optional<int> document = {}) {
    WorkerWait worker(cancel);
    arguments.insert(arguments.begin(), {native::helper_path("hyprworks-print"), std::to_string(getpid())});
    host::ProcessOptions options;
    options.output_limit = 4096;
    if (document) options.stdin_fd = document;
    else options.stdin_file = "/dev/null";
    if (g_cancellable_is_cancelled(cancel)) throw std::runtime_error("print operation cancelled");
    host::Process process;
    if (const auto started = process.start(arguments, options); !started) throw std::runtime_error(started.error());
    std::array<std::string, 2> chunks;
    Reply reply{};
    std::size_t used = 0;
    while (process.running()) {
        auto wait = process.prepare_wait();
        if (!worker.wait(wait.fds)) continue;
        process.dispatch(wait, &chunks);
        std::string_view data(chunks[0]);
        while (!data.empty()) {
            const auto count = std::min(sizeof(reply) - used, data.size());
            std::memcpy(reinterpret_cast<char*>(&reply) + used, data.data(), count);
            data.remove_prefix(count);
            used += count;
            if (used == sizeof(reply)) {
                receive(reply);
                used = 0;
            }
        }
    }
    const auto& result = *process.result();
    if (result.outcome != host::ProcessOutcome::exited || result.exit_code)
        throw std::runtime_error(!result.error.empty() ? result.error :
            !result.stderr_text.empty() ? result.stderr_text : "print helper failed");
    if (used) throw std::runtime_error("incomplete print helper reply");
}

void run(GCancellable* cancel, std::vector<std::string> arguments, std::optional<int> document = {}) {
    run<char>(cancel, std::move(arguments), [](char) { throw std::runtime_error("unexpected print helper output"); }, document);
}

void validate(const auto& text) {
    if (!std::memchr(text, 0, sizeof(text))) throw std::runtime_error("invalid print metadata");
}

}

namespace printing {

void enumerate(GCancellable* cancel, const std::function<void(const Printer&)>& receive) {
    run<Printer>(cancel, {"enumerate"}, [&](const Printer& printer) {
        validate(printer.name);
        if (printer.default_printer > 1) throw std::runtime_error("invalid default printer flag");
        for (auto property : {&printer.description, &printer.location, &printer.state, &printer.accepting}) {
            validate(property->value);
            if (property->present > 1) throw std::runtime_error("invalid printer property");
        }
        receive(printer);
    });
}

void print_document(GCancellable* cancel, int fd, const std::string& printer, const std::string& title,
    const std::vector<std::pair<std::string, std::string>>& options) {
    std::vector<std::string> arguments{"print", printer, title};
    for (const auto& [name, value] : options) {
        arguments.push_back(name);
        arguments.push_back(value);
    }
    run(cancel, std::move(arguments), fd);
}

}

namespace system {

void printers(Operation& job) {
    printing::enumerate(job.cancellation(), [&](const printing::Printer& printer) {
        Record entry{{"kind", "printer"}, {"name", printer.name}, {"default", printer.default_printer != 0}};
        const auto add = [&](const char* name, const printing::Property& property) {
            if (property.present) entry.emplace_back(name, property.value);
        };
        add("printer-info", printer.description);
        add("printer-location", printer.location);
        add("printer-state", printer.state);
        add("printer-is-accepting-jobs", printer.accepting);
        job.send(std::move(entry));
    });
}

void set_printer(Operation& job, const std::string& printer) {
    run(job.cancellation(), {"set_default", printer});
}

void pause_printer(Operation& job, const std::string& printer) {
    run(job.cancellation(), {"pause", printer});
}

void resume_printer(Operation& job, const std::string& printer) {
    run(job.cancellation(), {"resume", printer});
}

void jobs(Operation& job) {
    run<printing::Job>(job.cancellation(), {"jobs"}, [&](const printing::Job& item) {
        validate(item.printer);
        validate(item.title);
        job.send({{"kind", "job"}, {"printer", item.printer}, {"id", item.id}, {"title", item.title},
            {"state", item.state}, {"size_kib", item.size_kib}});
    });
}

void print(Operation& job, const std::string& printer, const std::string& path) {
    int id = 0;
    run<int>(job.cancellation(), {"submit", printer, path}, [&](int value) {
        if (id || value <= 0) throw std::runtime_error("invalid print job ID");
        id = value;
    });
    if (!id) throw std::runtime_error("missing print job ID");
    job.send({{"kind", "submitted"}, {"id", id}});
}

void cancel_print(Operation& job, const std::string& printer, int id) {
    run(job.cancellation(), {"cancel", printer, std::to_string(id)});
}

}
}
