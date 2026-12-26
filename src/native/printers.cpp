#include "system.hpp"
#include <cups/cups.h>
#include <filesystem>

namespace hyprworks::system {
namespace {

struct Destinations {
    cups_dest_t* data = nullptr;
    int count = cupsGetDests2(CUPS_HTTP_DEFAULT, &data);
    ~Destinations() { cupsFreeDests(count, data); }
};

void control(const std::string& printer, ipp_op_t command) {
    Destinations list;
    const auto* destination = cupsGetDest(printer.c_str(), nullptr, list.count, list.data);
    if (!destination) throw std::runtime_error("unknown printer");
    const auto* uri = cupsGetOption("printer-uri-supported", destination->num_options, destination->options);
    if (!uri) throw std::runtime_error("printer URI unavailable");
    auto* request = ippNewRequest(command);
    if (!request) throw std::bad_alloc();
    ippAddString(request, IPP_TAG_OPERATION, IPP_TAG_URI, "printer-uri", nullptr, uri);
    ippAddString(request, IPP_TAG_OPERATION, IPP_TAG_NAME, "requesting-user-name", nullptr, cupsUser());
    std::unique_ptr<ipp_t, decltype(&ippDelete)> reply(cupsDoRequest(CUPS_HTTP_DEFAULT, request, "/admin/"), ippDelete);
    if (!reply || ippGetStatusCode(reply.get()) >= IPP_STATUS_ERROR_BAD_REQUEST) throw std::runtime_error(cupsLastErrorString());
}

}

void printers(Operation& job) {
    Destinations list;
    if (!list.count && cupsLastError() >= IPP_STATUS_ERROR_BAD_REQUEST && cupsLastError() != IPP_STATUS_ERROR_NOT_FOUND)
        throw std::runtime_error(cupsLastErrorString());
    for (int i = 0; i < list.count; ++i) {
        auto& printer = list.data[i];
        if (printer.instance) continue;
        Record entry{{"kind", "printer"}, {"name", printer.name}, {"default", printer.is_default != 0}};
        for (auto key : {"printer-info", "printer-location", "printer-state", "printer-is-accepting-jobs"})
            if (auto value = cupsGetOption(key, printer.num_options, printer.options)) entry.emplace_back(key, value);
        job.send(std::move(entry));
    }
}

void set_printer(Operation&, const std::string& printer) {
    Destinations list;
    if (!cupsGetDest(printer.c_str(), nullptr, list.count, list.data)) throw std::runtime_error("unknown printer");
    cupsSetDefaultDest(printer.c_str(), nullptr, list.count, list.data);
    if (cupsSetDests2(CUPS_HTTP_DEFAULT, list.count, list.data)) throw std::runtime_error(cupsLastErrorString());
}

void pause_printer(Operation&, const std::string& printer) { control(printer, IPP_OP_PAUSE_PRINTER); }
void resume_printer(Operation&, const std::string& printer) { control(printer, IPP_OP_RESUME_PRINTER); }

void jobs(Operation& job) {
    cups_job_t* jobs = nullptr;
    const auto count = cupsGetJobs2(CUPS_HTTP_DEFAULT, &jobs, nullptr, 1, CUPS_WHICHJOBS_ACTIVE);
    const auto release = [count](cups_job_t* data) { cupsFreeJobs(count, data); };
    std::unique_ptr<cups_job_t, decltype(release)> owned(jobs, release);
    if (count < 0 || (!count && cupsLastError() >= IPP_STATUS_ERROR_BAD_REQUEST)) throw std::runtime_error(cupsLastErrorString());
    for (int i = 0; i < count; ++i) {
        const auto& item = jobs[i];
        job.send({{"kind", "job"}, {"printer", item.dest}, {"id", item.id}, {"title", item.title ? item.title : ""},
            {"state", int(item.state)}, {"size_kib", item.size}});
    }
}

void print(Operation& job, const std::string& printer, const std::string& path) {
    if (!std::filesystem::is_regular_file(path)) throw std::runtime_error("expected a regular file");
    const auto id = cupsPrintFile2(CUPS_HTTP_DEFAULT, printer.c_str(), path.c_str(), std::filesystem::path(path).filename().c_str(), 0, nullptr);
    if (!id) throw std::runtime_error(cupsLastErrorString());
    job.send({{"kind", "submitted"}, {"id", id}});
}

void cancel_print(Operation&, const std::string& printer, int id) {
    if (cupsCancelJob2(CUPS_HTTP_DEFAULT, printer.c_str(), id, 0) >= IPP_STATUS_ERROR_BAD_REQUEST)
        throw std::runtime_error(cupsLastErrorString());
}

}
