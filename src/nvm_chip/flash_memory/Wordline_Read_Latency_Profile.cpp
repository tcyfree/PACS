#include "Wordline_Read_Latency_Profile.h"
#include <numeric>
#include <stdexcept>
#include <utility>

namespace NVM
{
	namespace FlashMemory
	{
		Wordline_Read_Latency_Profile::Wordline_Read_Latency_Profile(const PE_Tables& tables,
			Block_Latency_Profile::Erase_Count erase_count)
			: tables(tables), erase_count(std::move(erase_count))
		{
			if (tables.empty() || (tables.size() > 1 && !this->erase_count)) {
				throw std::invalid_argument("Wordline read latency profiles need data and a block erase counter for multiple P/E levels");
			}
			const auto wordlines = tables.begin()->second.front().size();
			for (const auto& profile : tables) {
				auto& means = page_type_means[profile.first];
				for (std::size_t type = 0; type < means.size(); ++type) {
					const auto& page_type = profile.second[type];
					if (wordlines == 0 || page_type.size() != wordlines) {
						throw std::invalid_argument("Wordline read latency profiles require one latency per WL for each page type");
					}
					means[type] = static_cast<sim_time_type>(std::accumulate(page_type.begin(), page_type.end(), 0.0L) / wordlines);
				}
			}
		}

		sim_time_type Wordline_Read_Latency_Profile::Read_time(const Physical_Page_Address& address) const
		{
			const auto& pages = tables.size() == 1 ? tables.begin()->second : Select_PE_profile(tables, erase_count(address));
			return pages[address.PageID % pages.size()].at(address.PageID / pages.size());
		}

		sim_time_type Wordline_Read_Latency_Profile::Mean_read_time(const Physical_Page_Address& address) const
		{
			const auto& means = page_type_means.size() == 1 ? page_type_means.begin()->second
				: Select_PE_profile(page_type_means, erase_count(address));
			return means[address.PageID % means.size()];
		}

		sim_time_type Wordline_Read_Latency_Profile::Initial_mean() const
		{
			const auto& pages = tables.begin()->second;
			long double total = 0;
			for (const auto& page_type : pages) {
				total = std::accumulate(page_type.begin(), page_type.end(), total);
			}
			return static_cast<sim_time_type>(total / (pages.size() * pages.front().size()));
		}
	}
}
