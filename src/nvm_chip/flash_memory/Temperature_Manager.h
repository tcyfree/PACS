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

    std::size_t Phase_at(sim_time_type time) const;
    Nand_Temperature Temperature_in_phase(std::size_t phase) const { return phases[phase].temperature; }
    Nand_Temperature Initial_temperature() const { return phases.front().temperature; }
    void Record_read(std::size_t phase, Nand_Temperature program_temperature);
    void Record_program(std::size_t phase, std::size_t pages) { phases[phase].program_pages += pages; }
    void Report(Utils::XmlWriter& writer) const;

private:
    struct Phase {
        Phase(sim_time_type start, Nand_Temperature value) : start_time(start), temperature(value) {}
        sim_time_type start_time;
        Nand_Temperature temperature;
        std::array<uint64_t, nand_temperature_count> reads_by_program_temperature{};
        uint64_t program_pages = 0;
        uint64_t reads_without_program_temperature = 0;
    };

    std::vector<Phase> phases;
};

}}
#endif
