#include "DLV.h"

#include <algorithm>
#include <array>
#include <utility>
#include "Address_Mapping_Unit_Page_Level.h"
#include "Flash_Block_Manager.h"

namespace SSD_Components
{
	namespace {
		constexpr sim_time_type read_deadline = ONE_SECOND / 2;
		constexpr sim_time_type write_deadline = 5ULL * ONE_SECOND;
		constexpr std::size_t hot_write_max_pages = 4;
	}

	DLV::DLV(Address_Mapping_Unit_Page_Level& mapping, Flash_Block_Manager& blocks, NVM_PHY_ONFI_NVDDR2& phy,
		NVM::FlashMemory::DLV_Media& media)
		: mapping(mapping), blocks(blocks), phy(phy), media(media), chips(blocks.get_chip_no_per_channel()),
		dies(blocks.get_die_no_per_chip()), planes(blocks.get_plane_no_per_die()),
		die_count(std::size_t(blocks.get_channel_count()) * chips * dies)
	{
	}

	void DLV::Enqueue(User_Request& request)
	{
		queue.push_back(&request);
		reads += request.Type == UserRequestType::READ;
		writes += request.Type == UserRequestType::WRITE;
		wake();
	}

	void DLV::wake()
	{
		if (!queue.empty() && !event_pending) {
			event_pending = true;
			Simulator->Register_sim_event(Simulator->Time(), &mapping);
		}
	}

	void DLV::Complete(const NVM_Transaction_Flash& transaction)
	{
		if (transaction.DLV_tracked) {
			const auto key = LPN_TO_UNIQUE_KEY(transaction.Stream_id, transaction.LPA);
			auto entry = outstanding.find(key);
			auto& access = entry->second;
			--(transaction.Type == Transaction_Type::WRITE ? access.writers : access.readers);
			if (access.writers == 0 && access.readers == 0) outstanding.erase(entry);
			--active_pages;
		}
		wake();
	}

	std::size_t DLV::die_index(const Address& address) const
	{
		return (std::size_t(address.ChannelID) * chips + address.ChipID) * dies + address.DieID;
	}

	bool DLV::assess(Plan& plan, std::vector<double>& ready, bool expired)
	{
		const auto& request = **plan.request;
		const bool write = request.Type == UserRequestType::WRITE;
		bool any_idle = false;
		plan.pages.reserve(request.Transaction_list.size());
		for (const auto* transaction : request.Transaction_list) {
			Address address;
			if (!mapping.get_dlv_target(*static_cast<const NVM_Transaction_Flash*>(transaction), address)) return false;
			auto& available_at = ready[die_index(address)];
			if (available_at < 0) available_at = phy.Get_die_load_snapshot(address).ready_time;
			const bool idle = available_at == 0;
			any_idle = any_idle || idle;
			plan.idle = plan.idle && idle;
			plan.pages.push_back(address);
		}
		// Reconsider busy requests when a transaction completes. A ready die can
		// start its part of a striped request while another die is still busy.
		if (!any_idle && !expired) return false;
		if (write) plan.strong.assign(plan.pages.size(), !plan.idle && plan.pages.size() <= hot_write_max_pages);
		plan.finish = estimate_finish(plan, ready, plan.strong);
		return true;
	}

	double DLV::estimate_finish(const Plan& plan, const std::vector<double>& ready, std::vector<bool>& strong)
	{
		const auto& request = **plan.request;
		const bool write = request.Type == UserRequestType::WRITE;
		auto finish_by_die = ready;
		std::unordered_map<std::size_t, std::array<unsigned int, 2>> pages_by_plane;
		double finish = 0;
		std::size_t index = 0;
		for (const auto* transaction : request.Transaction_list) {
			const auto& address = plan.pages[index];
			const auto die = die_index(address);
			const auto bytes = static_cast<const NVM_Transaction_Flash*>(transaction)->Data_and_metadata_size_in_byte;
			const auto* chip = phy.Get_chip(address.ChannelID, address.ChipID);
			sim_time_type duration;
			if (write) {
				auto& allocated = pages_by_plane[die * planes + address.PlaneID];
				auto normal = address;
				if (!blocks.Preview_dlv_write_page(normal, request.Stream_id, false, allocated[0])) {
					// A very large request can span a GC cycle. Use the current frontier
					// to estimate pages whose eventual block is still unknown.
					blocks.Preview_dlv_write_page(normal, request.Stream_id, false, 0);
				}
				auto program = chip->Get_dlv_program_latency(normal, false);
				if (strong[index]) {
					auto fast = address;
					if (blocks.Preview_dlv_write_page(fast, request.Stream_id, true, allocated[1])) {
						const auto time = chip->Get_dlv_program_latency(fast, true);
						strong[index] = time < program;
						program = std::min(program, time);
					} else {
						strong[index] = false;
					}
				}
				++allocated[strong[index]];
				duration = phy.Estimate_pacs_write_transfer(address.ChannelID, bytes) + program;
			} else {
				const auto bus = phy.Estimate_pacs_read(address, bytes);
				duration = bus.command + chip->Get_dlv_read_latency(address) + bus.data_out;
			}
			finish_by_die[die] += duration;
			finish = std::max(finish, finish_by_die[die]);
			++index;
		}
		return finish;
	}

	void DLV::dispatch(Plan& plan, const std::vector<double>& ready, bool expired)
	{
		auto& request = **plan.request;
		const bool write = request.Type == UserRequestType::WRITE;
		if (write) {
			// Replace a fast page with a normal one whenever the request's
			// estimated completion time is preserved.
			for (std::size_t i = 0; i < plan.strong.size(); ++i) {
				if (!plan.strong[i]) continue;
				auto trial = plan.strong;
				trial[i] = false;
				const auto finish = estimate_finish(plan, ready, trial);
				if (finish <= plan.finish) {
					plan.strong = std::move(trial);
					plan.finish = finish;
				}
			}
			idle_writes += plan.idle;
			reordered_writes += plan.request != queue.begin();
		} else {
			reordered_reads += plan.request != queue.begin();
		}
		deadlines += expired;

		std::size_t index = 0;
		for (auto* transaction : request.Transaction_list) {
			auto* flash = static_cast<NVM_Transaction_Flash*>(transaction);
			if (write) {
				const bool fast = plan.strong[index++];
				static_cast<NVM_Transaction_Flash_WR*>(flash)->DLV_prefer_fast = fast;
				planned_fast_pages += fast;
			}
			flash->DLV_tracked = true;
			auto& access = outstanding[LPN_TO_UNIQUE_KEY(flash->Stream_id, flash->LPA)];
			++(write ? access.writers : access.readers);
			++active_pages;
		}
		queue.erase(plan.request);
		mapping.dispatch_transactions(request.Transaction_list);
	}

	void DLV::Dispatch()
	{
		event_pending = false;
		while (!queue.empty()) {
			std::vector<double> ready(die_count, -1);
			std::vector<bool> read_dies(die_count);
			std::unordered_map<LPA_type, bool> earlier;
			std::vector<Plan> write_plans;
			Plan read_plan;
			read_plan.request = queue.end();
			bool dispatched_expired = false;
			const auto now = Simulator->Time();
			for (auto it = queue.begin(); it != queue.end(); ++it) {
				const auto& request = **it;
				const bool write = request.Type == UserRequestType::WRITE;
				bool conflict = false;
				for (const auto* transaction : request.Transaction_list) {
					const auto* flash = static_cast<const NVM_Transaction_Flash*>(transaction);
					const auto key = LPN_TO_UNIQUE_KEY(flash->Stream_id, flash->LPA);
					const auto active = outstanding.find(key);
					const auto prior = earlier.find(key);
					conflict = conflict || (active != outstanding.end() && (write || active->second.writers))
						|| (prior != earlier.end() && (write || prior->second));
				}
				for (const auto* transaction : request.Transaction_list) {
					const auto* flash = static_cast<const NVM_Transaction_Flash*>(transaction);
					earlier[LPN_TO_UNIQUE_KEY(flash->Stream_id, flash->LPA)] |= write;
				}
				if (conflict) continue;

				const bool expired = now - request.STAT_InitiationTime >= (write ? write_deadline : read_deadline);
				Plan plan;
				plan.request = it;
				if (!assess(plan, ready, expired)) continue;
				if (expired) {
					dispatch(plan, ready, true);
					dispatched_expired = true;
					break;
				}
				if (write) {
					write_plans.push_back(std::move(plan));
				} else {
					for (const auto& page : plan.pages) read_dies[die_index(page)] = true;
					if (read_plan.request == queue.end() || plan.finish < read_plan.finish) read_plan = std::move(plan);
				}
			}
			if (dispatched_expired) continue;

			Plan* best = read_plan.request == queue.end() ? nullptr : &read_plan;
			for (auto& plan : write_plans) {
				if (std::any_of(plan.pages.begin(), plan.pages.end(), [&](const Address& page) { return read_dies[die_index(page)]; })) continue;
				if (!best || plan.finish < best->finish) best = &plan;
			}
			if (!best) return;
			dispatch(*best, ready, false);
		}
	}

	void DLV::Report_results_in_XML(Utils::XmlWriter& xmlwriter) const
	{
		xmlwriter.Write_open_tag("DLV");
		xmlwriter.Write_attribute_string("Read_Deadline_ns", std::to_string(read_deadline));
		xmlwriter.Write_attribute_string("Write_Deadline_ns", std::to_string(write_deadline));
		xmlwriter.Write_attribute_string("Hot_Write_Max_Pages", std::to_string(hot_write_max_pages));
		xmlwriter.Write_attribute_string("Read_Requests", std::to_string(reads));
		xmlwriter.Write_attribute_string("Write_Requests", std::to_string(writes));
		xmlwriter.Write_attribute_string("Reordered_Read_Requests", std::to_string(reordered_reads));
		xmlwriter.Write_attribute_string("Reordered_Write_Requests", std::to_string(reordered_writes));
		xmlwriter.Write_attribute_string("Deadline_FIFO_Dispatches", std::to_string(deadlines));
		xmlwriter.Write_attribute_string("Idle_Normal_Write_Requests", std::to_string(idle_writes));
		xmlwriter.Write_attribute_string("Planned_Fast_Pages", std::to_string(planned_fast_pages));
		xmlwriter.Write_attribute_string("Pending_Requests_At_End", std::to_string(queue.size()));
		xmlwriter.Write_attribute_string("Outstanding_Pages_At_End", std::to_string(active_pages));
		media.Report_results_in_XML(xmlwriter);
		xmlwriter.Write_close_tag();
	}
}
