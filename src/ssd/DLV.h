#ifndef DLV_H
#define DLV_H

#include <list>
#include <unordered_map>
#include <vector>
#include "SSD_Defs.h"
#include "../nvm_chip/flash_memory/DLV_Media.h"

namespace SSD_Components
{
	class Address_Mapping_Unit_Page_Level;
	class Flash_Block_Manager;
	class NVM_PHY_ONFI_NVDDR2;
	class NVM_Transaction_Flash;
	class User_Request;

	class DLV
	{
	public:
		DLV(Address_Mapping_Unit_Page_Level& mapping, Flash_Block_Manager& blocks, NVM_PHY_ONFI_NVDDR2& phy,
			NVM::FlashMemory::DLV_Media& media);
		void Enqueue(User_Request& request);
		void Dispatch();
		void Complete(const NVM_Transaction_Flash& transaction);
		void Report_results_in_XML(Utils::XmlWriter& xmlwriter) const;

	private:
		using Address = NVM::FlashMemory::Physical_Page_Address;
		using Queue = std::list<User_Request*>;
		struct Plan {
			Queue::iterator request;
			std::vector<Address> pages;
			std::vector<bool> strong;
			double finish = 0;
			bool idle = true;
		};
		struct Access { unsigned int readers = 0, writers = 0; };

		void wake();
		std::size_t die_index(const Address& address) const;
		bool assess(Plan& plan, std::vector<double>& ready, bool expired);
		double estimate_finish(const Plan& plan, const std::vector<double>& ready, std::vector<bool>& strong);
		void dispatch(Plan& plan, const std::vector<double>& ready, bool expired);

		Address_Mapping_Unit_Page_Level& mapping;
		Flash_Block_Manager& blocks;
		NVM_PHY_ONFI_NVDDR2& phy;
		NVM::FlashMemory::DLV_Media& media;
		const unsigned int chips, dies, planes;
		const std::size_t die_count;
		Queue queue;
		std::unordered_map<LPA_type, Access> outstanding;
		bool event_pending = false;
		uint64_t reads = 0, writes = 0, reordered_reads = 0, reordered_writes = 0;
		uint64_t deadlines = 0, idle_writes = 0, planned_fast_pages = 0, active_pages = 0;
	};
}

#endif
