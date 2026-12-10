#include "DLV_Media.h"

#include <algorithm>
#include <numeric>
#include <random>

namespace NVM { namespace FlashMemory {
	namespace {
		constexpr unsigned int strong_percent = 25;
		constexpr unsigned int max_sensing_level = 7;
		constexpr unsigned int reads_per_relaxation = 100;
		constexpr sim_time_type day_ns = 86400ULL * ONE_SECOND;
		constexpr sim_time_type sensing_ns = 90000;
		constexpr std::array<std::array<unsigned int, 6>, 3> initial_ages{{
			{{14, 28, 42, 56, 70, 85}},
			{{16, 30, 45, 58, 73, 88}},
			{{14, 28, 42, 56, 70, 85}},
		}};
	}

	DLV_Media::DLV_Media(unsigned int channels, unsigned int chips, unsigned int dies,
		unsigned int planes, unsigned int blocks_per_plane, unsigned int seed)
		: chips(chips), dies(dies), planes(planes), blocks_per_plane(blocks_per_plane), seed(seed),
		blocks(std::size_t(channels) * chips * dies * planes * blocks_per_plane), start_age_days(initial_ages)
	{
		// The WL178 coefficients have no block-level process-variation measurements.
		// Sample strong blocks independently of the initialized P/E map.
		std::mt19937 random(seed);
		std::vector<unsigned int> order(blocks_per_plane);
		std::iota(order.begin(), order.end(), 0);
		const auto count = blocks_per_plane * strong_percent / 100;
		for (std::size_t plane = 0; plane < blocks.size(); plane += blocks_per_plane) {
			std::shuffle(order.begin(), order.end(), random);
			for (unsigned int i = 0; i < order.size(); ++i) {
				auto& block = blocks[plane + order[i]];
				block.strong = i < count;
				block.days_per_level = (block.strong ? 15 : 13) + random() % 3;
			}
			strong_blocks += count;
		}
	}

	std::size_t DLV_Media::block_index(const Physical_Page_Address& address) const
	{
		return (((std::size_t(address.ChannelID) * chips + address.ChipID) * dies + address.DieID)
			* planes + address.PlaneID) * blocks_per_plane + address.BlockID;
	}

	bool DLV_Media::Is_strong(const Physical_Page_Address& address) const
	{
		return blocks[block_index(address)].strong;
	}

	void DLV_Media::Use_fast_programming(const Physical_Page_Address& address)
	{
		blocks[block_index(address)].fast = true;
	}

	sim_time_type DLV_Media::Fast_program_time(sim_time_type normal)
	{
		// Table I, case A versus case B. Scale the device's configured tPROG.
		return std::max<sim_time_type>(1, (normal / 1300) * 867 + ((normal % 1300) * 867 + 650) / 1300);
	}

	sim_time_type DLV_Media::Program_time(const Physical_Page_Address& address, sim_time_type normal) const
	{
		return blocks[block_index(address)].fast ? Fast_program_time(normal) : normal;
	}

	void DLV_Media::Record_program(const Physical_Page_Address& address, sim_time_type now, bool precondition)
	{
		auto& block = blocks[block_index(address)];
		block.first_program = std::min(block.first_program, now);
		fast_programs += block.fast && !precondition;
	}

	void DLV_Media::Record_erase(const Physical_Page_Address& address)
	{
		auto& block = blocks[block_index(address)];
		block.first_program = INVALID_TIME;
		block.fast = false;
	}

	sim_time_type DLV_Media::Read_time(const Physical_Page_Address& address, sim_time_type normal, sim_time_type now,
		Read_Observation* observation, bool estimate) const
	{
		const auto& block = blocks[block_index(address)];
		const auto age_days = static_cast<unsigned int>((now - std::min(now, block.first_program)) / day_ns);
		const unsigned int group = block.fast ? 2 : block.strong ? 1 : 0;
		const auto& ages = start_age_days[group];
		const auto start = 1 + static_cast<unsigned int>(std::upper_bound(ages.begin(), ages.end(), age_days) - ages.begin());
		const auto first_sense = std::min(normal, sensing_ns);
		const auto base_level = 1 + static_cast<unsigned int>(std::min<sim_time_type>(max_sensing_level - 1,
			(normal - first_sense + sensing_ns - 1) / sensing_ns));
		const auto retention_level = 1 + age_days / block.days_per_level;
		// The scheduler knows the starting level from its table. Any additional
		// levels required by the physical block are observed at read completion.
		const auto required = estimate ? std::max(base_level, start)
			: std::min(max_sensing_level, std::max(base_level, retention_level) + unsigned(block.fast));
		const auto conventional = normal + (required - base_level) * sensing_ns;
		const auto skipped = std::min(start, required) - 1;
		// Keep half of each omitted round's inferred cost for the extra sensing still required.
		const auto saved = required > 1 ? (conventional - first_sense) * skipped / (2 * (required - 1)) : 0;
		if (observation) {
			observation->group = group;
			observation->age_days = age_days;
			observation->start = start;
			observation->required = required;
		}
		return conventional - saved + (start - std::min(start, required)) * (sensing_ns / 2);
	}

	void DLV_Media::Record_read(const Read_Observation& observation)
	{
		++reads;
		aged_reads += observation.age_days > 0;
		skipped_attempts += std::min(observation.start, observation.required) - 1;
		auto& ages = start_age_days[observation.group];
		auto& count = reads_since_update[observation.group];
		if (observation.start < observation.required) {
			for (unsigned int level = 2; level <= observation.required; ++level) {
				ages[level - 2] = std::min(ages[level - 2], observation.age_days);
			}
			++table_updates;
			count = 0;
		} else if (++count == reads_per_relaxation) {
			const auto previous = ages;
			for (std::size_t i = 0; i < ages.size(); ++i) {
				ages[i] = std::min(ages[i] + 1, initial_ages[observation.group][i]);
			}
			table_relaxations += previous != ages;
			count = 0;
		}
	}

	void DLV_Media::Report_results_in_XML(Utils::XmlWriter& xmlwriter) const
	{
		xmlwriter.Write_attribute_string("Media_Model", "SYNTHETIC_PROCESS_VARIATION_AND_RETENTION");
		xmlwriter.Write_attribute_string("Strong_Block_Seed", std::to_string(seed));
		xmlwriter.Write_attribute_string("Strong_Blocks", std::to_string(strong_blocks));
		xmlwriter.Write_attribute_string("Fast_Program_Pages", std::to_string(fast_programs));
		xmlwriter.Write_attribute_string("Sensing_Read_Pages", std::to_string(reads));
		xmlwriter.Write_attribute_string("Aged_Read_Pages", std::to_string(aged_reads));
		xmlwriter.Write_attribute_string("SL_Table_Updates", std::to_string(table_updates));
		xmlwriter.Write_attribute_string("SL_Table_Relaxations", std::to_string(table_relaxations));
		xmlwriter.Write_attribute_string("Skipped_Sensing_Attempts", std::to_string(skipped_attempts));
	}
}}
