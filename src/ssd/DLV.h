#ifndef DLV_H
#define DLV_H

#include <list>
#include <unordered_map>
#include <vector>
#include "SSD_Defs.h"
#include "DLV_HWS.h"
#include "DLV_Diagnostics.h"
#include "../nvm_chip/flash_memory/DLV_Media.h"

namespace SSD_Components
{
	class Address_Mapping_Unit_Page_Level;
	class Flash_Block_Manager;
	class NVM_PHY_ONFI_NVDDR2;
	class NVM_Transaction_Flash;
	class NVM_Transaction;
	class User_Request;

	class DLV
	{
	public:
		DLV(Address_Mapping_Unit_Page_Level& mapping, Flash_Block_Manager& blocks, NVM_PHY_ONFI_NVDDR2& phy,
			NVM::FlashMemory::DLV_Media& media, bool gc_only, bool balance, bool nvme);
		void Observe_release(DLV_Diagnostics::Release kind);
		bool Balancing() const { return balance; }
		void Enqueue(User_Request& request);
		void Dispatch();
		void Complete(const NVM_Transaction_Flash& transaction);
		void Report_results_in_XML(Utils::XmlWriter& xmlwriter) const;

	private:
		using Address = NVM::FlashMemory::Physical_Page_Address;
		using Queue = std::list<User_Request*>;
		struct Plan {
			Queue::iterator request;
			std::list<NVM_Transaction*> subset;
			bool partial = false;
			const std::list<NVM_Transaction*>& transactions() const;
			std::vector<Address> pages;
			std::vector<std::size_t> targets;
			std::vector<bool> strong;
			double finish = 0;
			std::size_t redirected = 0;
			bool idle = true;
			bool overlaps_wl = false;
		};
		struct Access { unsigned int readers = 0, writers = 0; };

		void wake();
		std::size_t plane_index(const Address& address) const;
		using Wait = DLV_HWS::Wait;
		Wait assess(Plan& plan, std::vector<double>& ready);
		enum class Dependency { Active, Earlier, Mapping };
		void account_write(const User_Request& request, Wait next, Dependency dependency, bool partial);
		DLV_Diagnostics diagnostics;
		bool diagnose = false;
		uint64_t lpa_wait[3] = {}, partial_writes = 0, multipage_writes = 0, blocked_writes = 0;
		double estimate_finish(const Plan& plan, const std::vector<double>& ready, std::vector<bool>& strong, std::vector<double>* reserved = nullptr);
		void dispatch(Plan& plan, const std::vector<double>& ready, bool expired);

		Address_Mapping_Unit_Page_Level& mapping;
		Flash_Block_Manager& blocks;
		NVM_PHY_ONFI_NVDDR2& phy;
		NVM::FlashMemory::DLV_Media& media;
		const unsigned int chips, dies, planes;
		const std::size_t plane_count;
		// HWS reservations model Plane IdleT. The TSU still enforces shared Die resources.
		struct Reservation { double until = 0; unsigned int pending = 0; };
		std::vector<Reservation> reservations;
		const bool gc_only, balance;
		uint64_t redirected = 0, partial_batches = 0;
		struct Timing {
			explicit Timing(sim_time_type now) : start(now), last(now) {}
			sim_time_type start, last;
			Wait reason = Wait::Eligible;
			Dependency dependency = Dependency::Active;
			bool saw_partial = false, saw_dependency = false;
			bool all_busy = true, all_idle = true, during_wl = false, reordered = false;
			std::size_t pages = 0;
		};
		std::unordered_map<const User_Request*, Timing> enqueued;
		uint64_t intervals[static_cast<std::size_t>(Wait::Count)] = {};
		uint64_t writes_during_wl = 0;
		uint64_t write_wait = 0, read_wait = 0, busy_writes = 0, large_fast_pages = 0;
		Queue queue;
		std::unordered_map<LPA_type, Access> outstanding;
		bool event_pending = false;
		uint64_t reads = 0, writes = 0, reordered_reads = 0, reordered_writes = 0;
		uint64_t deadlines = 0, idle_writes = 0, planned_fast_pages = 0, active_pages = 0;
	};
}

#endif
