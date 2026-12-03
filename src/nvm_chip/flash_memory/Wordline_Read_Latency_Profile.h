#ifndef WORDLINE_READ_LATENCY_PROFILE_H
#define WORDLINE_READ_LATENCY_PROFILE_H

#include <array>
#include "Block_Latency_Profile.h"

namespace NVM
{
	namespace FlashMemory
	{
		class Wordline_Read_Latency_Profile
		{
		public:
			// Each TLC wordline has three consecutive physical pages: LP, MP and UP.
			using Page_Tables = std::array<std::vector<sim_time_type>, 3>;
			using PE_Tables = std::map<unsigned int, Page_Tables>;
			Wordline_Read_Latency_Profile(const PE_Tables& tables, Block_Latency_Profile::Erase_Count erase_count);

			sim_time_type Read_time(const Physical_Page_Address& address) const;
			sim_time_type Mean_read_time(const Physical_Page_Address& address) const;
			sim_time_type Initial_mean() const;

		private:
			PE_Tables tables;
			std::map<unsigned int, std::array<sim_time_type, 3>> page_type_means;
			Block_Latency_Profile::Erase_Count erase_count;
		};
	}
}

#endif
