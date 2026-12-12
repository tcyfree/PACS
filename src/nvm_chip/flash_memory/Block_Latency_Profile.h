#ifndef BLOCK_LATENCY_PROFILE_H
#define BLOCK_LATENCY_PROFILE_H

#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "../../sim/Sim_Defs.h"
#include "Physical_Page_Address.h"

namespace NVM
{
	namespace FlashMemory
	{
		// Below the first measurement, use the earliest available curve for a new block.
		template <typename Profile>
		const Profile& Select_PE_profile(const std::map<unsigned int, Profile>& profiles, unsigned int completed_erases)
		{
			const auto next = profiles.upper_bound(completed_erases);
			return (next == profiles.begin() ? next : std::prev(next))->second;
		}

		class Block_Latency_Profile
		{
		public:
			using PE_Tables = std::map<unsigned int, std::vector<sim_time_type>>;
			using Erase_Count = std::function<unsigned int(const Physical_Page_Address&)>;
			using Program_Curve = std::function<std::vector<sim_time_type>(unsigned int)>;
			Block_Latency_Profile(unsigned int channels, unsigned int chips, unsigned int dies,
				unsigned int planes, unsigned int blocks, const std::vector<sim_time_type>& program,
				sim_time_type erase, const std::string& filename, const PE_Tables& pe_tables = {},
				Erase_Count erase_count = {}, Program_Curve program_curve = {});

			std::size_t Block_index(const Physical_Page_Address& address) const;
			const std::vector<sim_time_type>& Program_times(const Physical_Page_Address& address) const;
			sim_time_type Erase_time(const Physical_Page_Address& address) const;
			const std::vector<sim_time_type>& Default_program_times() const { return pe_profiles.begin()->second.program; }
			bool Uses_program_curve() const { return bool(program_curve); }
			bool Has_PE_profiles() const { return Uses_program_curve() || pe_profiles.rbegin()->first != 0; }
			std::size_t PE_profile_count() const { return pe_profiles.size(); }
			std::size_t Override_count() const { return blocks.size(); }

		private:
			struct Timings
			{
				sim_time_type erase;
				std::vector<sim_time_type> program;
			};

			const Timings& timings_for(const Physical_Page_Address& address) const;
			unsigned int chips_per_channel, dies_per_chip, planes_per_die, blocks_per_plane;
			std::map<unsigned int, Timings> pe_profiles;
			Erase_Count erase_count;
			Program_Curve program_curve;
			mutable std::unordered_map<unsigned int, std::vector<sim_time_type>> program_by_erase_count;
			std::unordered_map<std::size_t, Timings> blocks;
		};
	}
}

#endif
