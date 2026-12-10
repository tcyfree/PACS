#include "Temperature_Manager.h"
#include "../../utils/XMLWriter.h"
#include <algorithm>
#include <fstream>
#include <numeric>
#include <stdexcept>

namespace NVM { namespace FlashMemory {
namespace {
const std::array<std::string, nand_temperature_count> temperatures = {{"-25", "0", "55", "85"}};

std::string trim(const std::string& text)
{
    const auto first = text.find_first_not_of(" \t\r\n");
    return first == std::string::npos ? "" : text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}
}

Nand_Temperature Parse_nand_temperature(const std::string& value)
{
    const auto position = std::find(temperatures.begin(), temperatures.end(), value);
    if (position == temperatures.end()) {
        throw std::invalid_argument("NAND temperature must be -25, 0, 55 or 85 C: " + value);
    }
    return static_cast<Nand_Temperature>(position - temperatures.begin());
}

Temperature_Manager::Temperature_Manager(const std::string& profile_file, Nand_Temperature initial_temperature)
{
    std::ifstream input(profile_file);
    if (!input) throw std::invalid_argument("Cannot open temperature profile " + profile_file);

    std::string line;
    std::getline(input, line);
    if (line.compare(0, 3, "\xef\xbb\xbf") == 0) line.erase(0, 3);
    if (trim(line) != "Time_ns,Temperature_C") {
        throw std::invalid_argument(profile_file + ": expected CSV header Time_ns,Temperature_C");
    }
    for (std::size_t line_number = 2; std::getline(input, line); ++line_number) {
        if (trim(line).empty()) continue;
        try {
            const auto comma = line.find(',');
            if (comma == std::string::npos || line.find(',', comma + 1) != std::string::npos) {
                throw std::invalid_argument("expected one time and one temperature");
            }
            const auto time = trim(line.substr(0, comma));
            if (time.empty() || time.find_first_not_of("0123456789") != std::string::npos) {
                throw std::invalid_argument("Time_ns must be an unsigned decimal integer");
            }
            const auto start = std::stoull(time);
            if (phases.empty() ? start != T0 : start <= phases.back().start_time) {
                throw std::invalid_argument("Time_ns must start at 0 and strictly increase");
            }
            phases.emplace_back(start, Parse_nand_temperature(trim(line.substr(comma + 1))));
        } catch (const std::exception& error) {
            throw std::invalid_argument(profile_file + ":" + std::to_string(line_number) + ": " + error.what());
        }
    }
    if (input.bad()) throw std::runtime_error("Cannot read temperature profile " + profile_file);
    if (phases.empty()) throw std::invalid_argument(profile_file + ": missing temperature at time 0");
    this->initial_temperature = phases.front().temperature;
    if (initial_temperature != Nand_Temperature::Unset && initial_temperature != Initial_temperature()) {
        throw std::invalid_argument(profile_file + ": Initial_Temperature differs from the time 0 row");
    }
}

Temperature_Manager::Temperature_Manager(Nand_Temperature initial_temperature, Nand_Temperature operating_temperature)
    : initial_temperature(initial_temperature), fixed(true)
{
    phases.emplace_back(T0, operating_temperature);
}

std::size_t Temperature_Manager::Phase_at(sim_time_type time) const
{
    if (fixed) return 0;
    const auto next = std::upper_bound(phases.begin(), phases.end(), time,
        [](sim_time_type time, const Phase& phase) { return time < phase.start_time; });
    return next - phases.begin() - 1;
}

void Temperature_Manager::Record_read(std::size_t phase, Nand_Temperature program_temperature)
{
    if (program_temperature == Nand_Temperature::Unset) {
        ++phases[phase].reads_without_program_temperature;
        return;
    }
    ++phases[phase].reads_by_program_temperature[static_cast<std::size_t>(program_temperature)];
}

void Temperature_Manager::Start_valid_page_sampling(sim_time_type trace_end)
{
    Sample_valid_pages(T0);
    sampling_end = trace_end;
    sample_interval = trace_end == 0 ? 1 : 1 + (trace_end - 1) / 100;
    next_sample_time = sample_interval;
}

void Temperature_Manager::Sample_valid_pages(sim_time_type time)
{
    const auto rt = static_cast<std::size_t>(phases.front().temperature);
    const auto total = std::accumulate(valid_pages_by_pt.begin(), valid_pages_by_pt.end(), uint64_t{0});
    valid_page_samples.push_back({time, total, total - valid_pages_by_pt[rt]});
}

void Temperature_Manager::Sample_before(sim_time_type time)
{
    // Every event at a sample timestamp contributes to that sample.
    while (sample_interval && next_sample_time <= sampling_end && next_sample_time < time) {
        Sample_valid_pages(next_sample_time);
        if (sample_interval > sampling_end - next_sample_time) {
            sample_interval = 0;
        } else {
            next_sample_time += sample_interval;
        }
    }
}

void Temperature_Manager::Update_valid_pages(sim_time_type time, Nand_Temperature previous, Nand_Temperature current)
{
    if (previous == current) return;
    Sample_before(time);
    if (previous != Nand_Temperature::Unset) {
        auto& pages = valid_pages_by_pt[static_cast<std::size_t>(previous)];
        if (pages == 0) throw std::logic_error("Invalid NAND valid-page temperature count");
        --pages;
    }
    if (current != Nand_Temperature::Unset) ++valid_pages_by_pt[static_cast<std::size_t>(current)];
}

void Temperature_Manager::Report(Utils::XmlWriter& writer, sim_time_type end_time)
{
    if (fixed) {
        writer.Write_attribute_string("Initial_Temperature", temperatures[static_cast<std::size_t>(initial_temperature)]);
        writer.Write_attribute_string("Operating_Temperature", temperatures[static_cast<std::size_t>(phases.front().temperature)]);
        Sample_before(end_time);
        if (valid_page_samples.empty() || valid_page_samples.back().time < end_time) Sample_valid_pages(end_time);
        writer.Write_open_tag("Valid_Page_Temperature");
        for (const auto& sample : valid_page_samples) {
            writer.Write_start_element_tag("Sample");
            writer.Write_attribute_string_inline("Time_ns", std::to_string(sample.time));
            writer.Write_attribute_string_inline("Valid_Pages", std::to_string(sample.valid_pages));
            writer.Write_attribute_string_inline("Cross_Temperature_Valid_Pages", std::to_string(sample.cross_temperature_pages));
            writer.Write_end_element_tag();
        }
        writer.Write_close_tag();
    }
    writer.Write_open_tag("Temperature_Profile");
    for (const auto& phase : phases) {
        const auto rt = static_cast<std::size_t>(phase.temperature);
        uint64_t reads = 0;
        for (const auto count : phase.reads_by_program_temperature) reads += count;
        writer.Write_open_tag("Phase");
        writer.Write_attribute_string("Time_ns", std::to_string(phase.start_time));
        writer.Write_attribute_string("Temperature_C", temperatures[rt]);
        writer.Write_attribute_string("Program_Pages", std::to_string(phase.program_pages));
        writer.Write_attribute_string("Read_Pages", std::to_string(reads + phase.reads_without_program_temperature));
        writer.Write_attribute_string("Cross_Temperature_Read_Pages", std::to_string(reads - phase.reads_by_program_temperature[rt]));
        writer.Write_attribute_string("Reads_Without_PT", std::to_string(phase.reads_without_program_temperature));
        for (std::size_t pt = 0; pt < nand_temperature_count; ++pt) {
            writer.Write_start_element_tag("Read");
            writer.Write_attribute_string_inline("PT_C", temperatures[pt]);
            writer.Write_attribute_string_inline("Pages", std::to_string(phase.reads_by_program_temperature[pt]));
            writer.Write_end_element_tag();
        }
        writer.Write_close_tag();
    }
    writer.Write_close_tag();
}

}}
