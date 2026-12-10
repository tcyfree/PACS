#ifndef DLV_MEDIA_H
#define DLV_MEDIA_H

#include <array>
#include <vector>
#include "Physical_Page_Address.h"
#include "../../sim/Sim_Defs.h"
#include "../../utils/XMLWriter.h"

namespace NVM { namespace FlashMemory {
	class DLV_Media
	{
	public:
		struct Read_Observation {
			unsigned int group = 0, age_days = 0, start = 1, required = 1;
		};

		DLV_Media(unsigned int channels, unsigned int chips, unsigned int dies,
			unsigned int planes, unsigned int blocks, unsigned int seed);
		bool Is_strong(const Physical_Page_Address& address) const;
		void Use_fast_programming(const Physical_Page_Address& address);
		static sim_time_type Fast_program_time(sim_time_type normal);
		sim_time_type Program_time(const Physical_Page_Address& address, sim_time_type normal) const;
		void Record_program(const Physical_Page_Address& address, sim_time_type now, bool precondition = false);
		void Record_erase(const Physical_Page_Address& address);
		sim_time_type Read_time(const Physical_Page_Address& address, sim_time_type normal, sim_time_type now,
			Read_Observation* observation = nullptr, bool estimate = false) const;
		void Record_read(const Read_Observation& observation);
		void Report_results_in_XML(Utils::XmlWriter& xmlwriter) const;

	private:
		struct Block {
			sim_time_type first_program = INVALID_TIME;
			unsigned int days_per_level = 14;
			bool strong = false, fast = false;
		};
		std::size_t block_index(const Physical_Page_Address& address) const;

		const unsigned int chips, dies, planes, blocks_per_plane, seed;
		std::vector<Block> blocks;
		std::array<std::array<unsigned int, 6>, 3> start_age_days;
		std::array<unsigned int, 3> reads_since_update{};
		uint64_t strong_blocks = 0, fast_programs = 0, reads = 0, aged_reads = 0;
		uint64_t table_updates = 0, table_relaxations = 0, skipped_attempts = 0;
	};
}}

#endif
