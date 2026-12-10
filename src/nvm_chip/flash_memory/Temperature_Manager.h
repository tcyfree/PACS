#ifndef TEMPERATURE_MANAGER_H
#define TEMPERATURE_MANAGER_H

#include <array>
#include <vector>
#include "../../sim/Sim_Defs.h"

namespace Utils { class XmlWriter; }

namespace NVM { namespace FlashMemory {

enum class Nand_Temperature : uint8_t { Minus25, Zero, C55, C85, Unset };
constexpr std::size_t nand_temperature_count = static_cast<std::size_t>(Nand_Temperature::Unset);

Nand_Temperature Parse_nand_temperature(const std::string& value);

class Temperature_Manager {
public:
    Temperature_Manager(const std::string& profile_file, Nand_Temperature initial_temperature);
    Temperature_Manager(Nand_Temperature initial_temperature, Nand_Temperature operating_temperature);

    std::size_t Phase_at(sim_time_type time) const;
    Nand_Temperature Temperature_in_phase(std::size_t phase) const { return phases[phase].temperature; }
    Nand_Temperature Initial_temperature() const { return initial_temperature; }
    bool Is_fixed() const { return fixed; }
    void Record_read(std::size_t phase, Nand_Temperature program_temperature);
    void Record_program(std::size_t phase, std::size_t pages) { phases[phase].program_pages += pages; }
    void Start_valid_page_sampling(sim_time_type trace_end);
    void Update_valid_pages(sim_time_type time, Nand_Temperature previous, Nand_Temperature current);
    void Report(Utils::XmlWriter& writer, sim_time_type end_time);

private:
    struct Phase {
        Phase(sim_time_type start, Nand_Temperature value) : start_time(start), temperature(value) {}
        sim_time_type start_time;
        Nand_Temperature temperature;
        std::array<uint64_t, nand_temperature_count> reads_by_program_temperature{};
        uint64_t program_pages = 0;
        uint64_t reads_without_program_temperature = 0;
    };

    struct Valid_Page_Sample {
        sim_time_type time;
        uint64_t valid_pages;
        uint64_t cross_temperature_pages;
    };
    void Sample_valid_pages(sim_time_type time);
    void Sample_before(sim_time_type time);

    std::vector<Phase> phases;
    Nand_Temperature initial_temperature = Nand_Temperature::Unset;
    bool fixed = false;
    std::array<uint64_t, nand_temperature_count> valid_pages_by_pt{};
    std::vector<Valid_Page_Sample> valid_page_samples;
    sim_time_type sampling_end = 0, sample_interval = 0, next_sample_time = 0;
};

}}
#endif
