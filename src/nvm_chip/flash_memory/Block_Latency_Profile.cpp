#include "Block_Latency_Profile.h"

#include <fstream>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace NVM
{
	namespace FlashMemory
	{
		namespace
		{
			sim_time_type read_time(std::istringstream& row)
			{
				std::string input;
				if (!(row >> input) || input.find_first_not_of("0123456789") != std::string::npos) {
					throw std::invalid_argument("expected an integer latency in nanoseconds");
				}
				const auto value = std::stoull(input);
				if (value == 0 || value == INVALID_TIME) {
					throw std::invalid_argument("invalid NAND latency");
				}
				return value;
			}
		}

		Block_Latency_Profile::Block_Latency_Profile(unsigned int channels, unsigned int chips, unsigned int dies,
			unsigned int planes, unsigned int block_count, const std::vector<sim_time_type>& program,
			sim_time_type erase, const std::string& filename, const PE_Tables& pe_tables, Erase_Count count,
			Program_Curve curve)
			: chips_per_channel(chips), dies_per_chip(dies), planes_per_die(planes), blocks_per_plane(block_count),
			erase_count(std::move(count)), program_curve(std::move(curve))
		{
			if (program_curve) {
				if (!erase_count || !program.empty() || !filename.empty() || !pe_tables.empty()) {
					throw std::invalid_argument("A P/E program curve requires an erase counter and no latency tables");
				}
				pe_profiles.emplace(0, Timings{erase, program_curve(0)});
				return;
			}
			if (program.empty() && pe_tables.empty()) {
				throw std::invalid_argument("Block latency profiles require a wordline program latency table");
			}
			if (!program.empty()) {
				pe_profiles.emplace(0, Timings{erase, program});
			}
			const auto wordlines = program.empty() ? pe_tables.begin()->second.size() : program.size();
			for (const auto& entry : pe_tables) {
				if (entry.first == 0 || wordlines == 0 || entry.second.size() != wordlines) {
					throw std::invalid_argument("Invalid P/E wordline profile");
				}
				pe_profiles.emplace(entry.first, Timings{erase, entry.second});
			}
			if (pe_profiles.size() > 1 && !erase_count) {
				throw std::invalid_argument("Multiple P/E profiles require a block erase counter");
			}
			if (filename.empty()) {
				return;
			}
			std::ifstream input(filename);
			if (!input) {
				throw std::invalid_argument("Cannot open block latency profile " + filename);
			}
			std::string line;
			unsigned int line_number = 0;
			while (std::getline(input, line)) {
				++line_number;
				std::istringstream row(line.substr(0, line.find('#')));
				row >> std::ws;
				if (row.eof()) {
					continue;
				}
				try {
					uint64_t channel, chip, die, plane, block;
					if (!(row >> channel >> chip >> die >> plane >> block) || channel >= channels || chip >= chips
						|| die >= dies || plane >= planes || block >= block_count) {
						throw std::invalid_argument("physical block address outside the SSD geometry");
					}
					Timings timings;
					timings.erase = read_time(row);
					timings.program.reserve(wordlines);
					for (std::size_t wl = 0; wl < wordlines; ++wl) {
						timings.program.push_back(read_time(row));
					}
					std::string extra;
					if (row >> extra) {
						throw std::invalid_argument("too many wordline latencies");
					}
					const Physical_Page_Address address(channel, chip, die, plane, block, 0);
					if (!blocks.emplace(Block_index(address), std::move(timings)).second) {
						throw std::invalid_argument("duplicate physical block address");
					}
				} catch (const std::exception& error) {
					throw std::invalid_argument(filename + ":" + std::to_string(line_number) + ": " + error.what());
				}
			}
			if (input.bad()) {
				throw std::runtime_error("Cannot read block latency profile " + filename);
			}
		}

		std::size_t Block_Latency_Profile::Block_index(const Physical_Page_Address& address) const
		{
			return (((static_cast<std::size_t>(address.ChannelID) * chips_per_channel + address.ChipID)
				* dies_per_chip + address.DieID) * planes_per_die + address.PlaneID) * blocks_per_plane + address.BlockID;
		}

		const Block_Latency_Profile::Timings& Block_Latency_Profile::timings_for(const Physical_Page_Address& address) const
		{
			if (!blocks.empty()) {
				const auto entry = blocks.find(Block_index(address));
				if (entry != blocks.end()) {
					return entry->second; // Explicit per-block timings take precedence.
				}
			}
			if (pe_profiles.size() > 1) {
				return Select_PE_profile(pe_profiles, erase_count(address));
			}
			return pe_profiles.begin()->second;
		}

		const std::vector<sim_time_type>& Block_Latency_Profile::Program_times(const Physical_Page_Address& address) const
		{
			if (program_curve) {
				const auto erases = erase_count(address);
				if (!erases) return Default_program_times();
				const auto entry = program_by_erase_count.find(erases);
				if (entry != program_by_erase_count.end()) return entry->second;
				return program_by_erase_count.emplace(erases, program_curve(erases)).first->second;
			}
			return timings_for(address).program;
		}

		sim_time_type Block_Latency_Profile::Erase_time(const Physical_Page_Address& address) const
		{
			return timings_for(address).erase;
		}
	}
}
