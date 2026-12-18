#include "DLV.h"
#include "DLV_HWS.h"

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
	}

	DLV::DLV(Address_Mapping_Unit_Page_Level& mapping, Flash_Block_Manager& blocks, NVM_PHY_ONFI_NVDDR2& phy,
		NVM::FlashMemory::DLV_Media& media, bool gc_only, bool balance, bool nvme)
		: mapping(mapping), blocks(blocks), phy(phy), media(media), chips(blocks.get_chip_no_per_channel()),
		dies(blocks.get_die_no_per_chip()), planes(blocks.get_plane_no_per_die()),
		plane_count(std::size_t(blocks.get_channel_count()) * chips * dies * planes), reservations(plane_count), gc_only(gc_only), balance(balance)
	{
		diagnose = nvme && gc_only && !balance;
		if (diagnose) DLV_Diagnostics::current = &diagnostics;
	}

	void DLV::Observe_release(DLV_Diagnostics::Release kind)
	{
		if (diagnose && !queue.empty()) diagnostics.release(kind, Simulator->Time());
	}

	const std::list<NVM_Transaction*>& DLV::Plan::transactions() const
	{
		return subset.empty() ? (*request)->Transaction_list : subset;
	}

	void DLV::Enqueue(User_Request& request)
	{
		if (diagnose) {
			diagnostics.mark(request, DLV_Diagnostics::Enqueue, Simulator->Time());
			multipage_writes += request.Type == UserRequestType::WRITE && request.Transaction_list.size() > 1;
		}
		queue.push_back(&request);
		enqueued.emplace(&request, Simulator->Time()).first->second.pages = request.Transaction_list.size();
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
			if (entry == outstanding.end()) throw std::logic_error("DLV completion without LPA reservation");
			auto& access = entry->second;
			--(transaction.Type == Transaction_Type::WRITE ? access.writers : access.readers);
			if (access.writers == 0 && access.readers == 0) {
				outstanding.erase(entry);
				Observe_release(DLV_Diagnostics::Active);
			}
			--active_pages;
			auto& slot = reservations.at(plane_index(transaction.Address));
			if (!slot.pending) throw std::logic_error("DLV completion without a Plane reservation");
			if (--slot.pending == 0) slot.until = 0;
		}
		wake();
	}

	std::size_t DLV::plane_index(const Address& address) const
	{
		return ((std::size_t(address.ChannelID) * chips + address.ChipID) * dies + address.DieID) * planes + address.PlaneID;
	}

	// Charge each interval once, to the first failed check in the previous
	// scheduling pass. Repeated scans at the same timestamp add zero.
	void DLV::account_write(const User_Request& request, Wait next, Dependency dependency, bool partial)
	{
		auto& timing = enqueued.at(&request);
		const auto now = Simulator->Time();
		intervals[static_cast<std::size_t>(timing.reason)] += now - timing.last;
		if (diagnose) {
			if (timing.reason == Wait::LPA) lpa_wait[static_cast<unsigned>(timing.dependency)] += now - timing.last;
			timing.dependency = dependency;
			if (next == Wait::LPA && !timing.saw_dependency) {
				timing.saw_dependency = true;
				++blocked_writes;
			}
			if (partial && !timing.saw_partial) {
				timing.saw_partial = true;
				++partial_writes;
			}
		}
		timing.last = now;
		timing.reason = next;
	}

	DLV::Wait DLV::assess(Plan& plan, std::vector<double>& ready)
	{
		const auto& request = **plan.request;
		const bool write = request.Type == UserRequestType::WRITE;
		std::vector<double> staged;
		if (write && balance) staged.resize(plane_count / planes);
		plan.targets.reserve(plan.transactions().size());
		plan.pages.reserve(plan.transactions().size());
		for (const auto* transaction : plan.transactions()) {
			Address address;
			const auto gate = mapping.get_dlv_target(*static_cast<const NVM_Transaction_Flash*>(transaction),
				address, gc_only, plan.overlaps_wl, staged, plan.redirected);
			if (gate != Wait::Eligible) return gate;
			const auto target = plane_index(address);
			plan.targets.push_back(target);
			plan.idle = plan.idle && !reservations[target].pending;
			plan.pages.push_back(address);
		}
		// Busy planes contribute their predicted delay, never an admission veto.
		if (write) plan.strong = DLV_HWS::initial_choices(plan.targets.size(), plan.idle);
		plan.finish = estimate_finish(plan, ready, plan.strong);
		return Wait::Eligible;
	}

	double DLV::estimate_finish(const Plan& plan, const std::vector<double>& ready, std::vector<bool>& strong, std::vector<double>* reserved)
	{
		const auto& request = **plan.request;
		const bool write = request.Type == UserRequestType::WRITE;
		auto finish_by_plane = ready;
		std::unordered_map<std::size_t, std::array<unsigned int, 2>> pages_by_plane;
		double finish = 0;
		std::size_t index = 0;
		for (const auto* transaction : plan.transactions()) {
			const auto& address = plan.pages[index];
			const auto target = plan.targets[index];
			const auto bytes = static_cast<const NVM_Transaction_Flash*>(transaction)->Data_and_metadata_size_in_byte;
			const auto* chip = phy.Get_chip(address.ChannelID, address.ChipID);
			sim_time_type duration;
			if (write) {
				auto& allocated = pages_by_plane[target];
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
			finish = std::max(finish, DLV_HWS::append(finish_by_plane, target, duration));
			++index;
		}
		if (reserved) *reserved = std::move(finish_by_plane);
		return finish;
	}

	void DLV::dispatch(Plan& plan, const std::vector<double>& ready, bool expired)
	{
		auto& request = **plan.request;
		const bool write = request.Type == UserRequestType::WRITE;
		if (write) {
			// Replace a fast page with a normal one whenever the request's
			// estimated completion time is preserved.
			DLV_HWS::release_slack(plan.strong, plan.finish, [&](std::vector<bool>& trial) {
				return estimate_finish(plan, ready, trial);
			});
			// Count each host request once even if several batches were issued.
			auto& timing = enqueued.at(&request);
			timing.all_busy &= std::all_of(plan.targets.begin(), plan.targets.end(),
				[&](std::size_t p) { return reservations[p].pending != 0; });
			timing.all_idle &= plan.idle;
			timing.during_wl |= plan.overlaps_wl;
			timing.reordered |= plan.request != queue.begin();
			redirected += plan.redirected;
			if (!plan.partial) {
				busy_writes += timing.all_busy;
				idle_writes += timing.all_idle;
				writes_during_wl += timing.during_wl;
				reordered_writes += timing.reordered;
			}
		} else {
			reordered_reads += plan.request != queue.begin();
		}
		deadlines += expired && !plan.partial;
		const auto now = Simulator->Time();
		// Host completion still uses the original, unsplit Transaction_list.
		if (diagnose) diagnostics.mark(request, DLV_Diagnostics::Dispatch, now);
		const auto request_pages = enqueued.at(&request).pages;
		if (plan.partial) {
			++partial_batches;
		} else {
			(write ? write_wait : read_wait) += now - enqueued.at(&request).start;
			enqueued.erase(&request);
		}
		std::vector<double> reserved;
		estimate_finish(plan, ready, plan.strong, &reserved);
		for (auto p : plan.targets) {
			++reservations[p].pending;
			reservations[p].until = now + reserved[p];
		}

		std::size_t index = 0;
		for (auto* transaction : plan.transactions()) {
			auto* flash = static_cast<NVM_Transaction_Flash*>(transaction);
			if (write) {
				if (balance) flash->Address = plan.pages[index];
				const bool fast = plan.strong[index++];
				static_cast<NVM_Transaction_Flash_WR*>(flash)->DLV_prefer_fast = fast;
				planned_fast_pages += fast;
				large_fast_pages += fast && request_pages > 4;
			}
			if (flash->DLV_tracked) throw std::logic_error("DLV duplicate page dispatch");
			flash->DLV_tracked = true;
			auto& access = outstanding[LPN_TO_UNIQUE_KEY(flash->Stream_id, flash->LPA)];
			++(write ? access.writers : access.readers);
			++active_pages;
		}
		if (!plan.partial) queue.erase(plan.request);
		mapping.dispatch_transactions(plan.transactions());
	}

	void DLV::Dispatch()
	{
		if (diagnose) diagnostics.rescan(Simulator->Time());
		event_pending = false;
		while (!queue.empty()) {
			std::vector<double> ready(plane_count);
			for (std::size_t p = 0; p < plane_count; ++p)
				ready[p] = std::max(0.0, reservations[p].until - Simulator->Time());
			std::vector<bool> read_planes(plane_count);
			std::unordered_map<LPA_type, bool> earlier;
			std::vector<Plan> write_plans;
			Plan read_plan;
			read_plan.request = queue.end();
			bool dispatched_expired = false;
			const auto now = Simulator->Time();
			for (auto it = queue.begin(); it != queue.end(); ++it) {
				const auto& request = **it;
				const bool write = request.Type == UserRequestType::WRITE;
				Plan plan;
				plan.request = it;
				const bool split = balance && write;
				bool conflict = false, already_sent = false;
				bool active_conflict = false, independent = false;
				const bool inspect = diagnose && write && request.Transaction_list.size() > 1
					&& !enqueued.at(&request).saw_partial;
				for (auto* transaction : request.Transaction_list) {
					const auto* flash = static_cast<const NVM_Transaction_Flash*>(transaction);
					// In-flight siblings are protected by outstanding until completion.
					if (split && flash->DLV_tracked) {
						already_sent = true;
						continue;
					}
					const auto key = LPN_TO_UNIQUE_KEY(flash->Stream_id, flash->LPA);
					const auto active = outstanding.find(key);
					const auto prior = earlier.find(key);
					const bool in_flight = active != outstanding.end() && (write || active->second.writers);
					active_conflict |= in_flight;
					const bool blocked = in_flight
						|| (prior != earlier.end() && (write || prior->second))
						|| (split && mapping.is_lpa_locked_for_gc(flash->Stream_id, flash->LPA));
					conflict |= blocked;
					if (inspect && !blocked && !independent)
						independent = !mapping.is_lpa_locked_for_gc(flash->Stream_id, flash->LPA);
					if (split && !blocked) plan.subset.push_back(transaction);
				}
				for (const auto* transaction : request.Transaction_list) {
					const auto* flash = static_cast<const NVM_Transaction_Flash*>(transaction);
					if (!flash->DLV_tracked) earlier[LPN_TO_UNIQUE_KEY(flash->Stream_id, flash->LPA)] |= write;
				}
				plan.partial = split && conflict;
				if (!conflict && !already_sent) plan.subset.clear();
				const bool expired = now - request.STAT_InitiationTime >= (write ? write_deadline : read_deadline);
				const auto reason = conflict && plan.subset.empty() ? Wait::LPA : assess(plan, ready);
				if (write) {
					// Keep the original first failed gate. Within LPA, prioritize
					// in-flight accesses, then earlier requests, then mapping locks.
					const auto dep = active_conflict ? Dependency::Active : conflict ? Dependency::Earlier : Dependency::Mapping;
					account_write(request, reason, dep, reason == Wait::LPA && independent);
				}
				if (reason != Wait::Eligible) continue;
				if (expired) {
					dispatch(plan, ready, true);
					dispatched_expired = true;
					break;
				}
				if (write) {
					write_plans.push_back(std::move(plan));
				} else {
					for (const auto& page : plan.pages) read_planes[plane_index(page)] = true;
					if (read_plan.request == queue.end() || plan.finish < read_plan.finish) read_plan = std::move(plan);
				}
			}
			if (dispatched_expired) continue;

			Plan* best = read_plan.request == queue.end() ? nullptr : &read_plan;
			for (auto& plan : write_plans) {
				if (std::any_of(plan.pages.begin(), plan.pages.end(), [&](const Address& page) { return read_planes[plane_index(page)]; })) continue;
				if (plan.idle) { best = &plan; break; }
				if (!best || DLV_HWS::prefer(plan.finish, plan.pages.size(), best->finish,
					best == &read_plan ? 0 : best->pages.size())) best = &plan;
			}
			if (!best) return;
			dispatch(*best, ready, false);
		}
	}

	void DLV::Report_results_in_XML(Utils::XmlWriter& xmlwriter) const
	{
		xmlwriter.Write_open_tag("DLV");
		if (diagnose) {
			xmlwriter.Write_open_tag("Diagnostics");
			diagnostics.report(xmlwriter, Simulator->Time());
			xmlwriter.Write_attribute_string("Active_LPA_ns", std::to_string(lpa_wait[0]));
			xmlwriter.Write_attribute_string("Earlier_LPA_ns", std::to_string(lpa_wait[1]));
			xmlwriter.Write_attribute_string("Mapping_Lock_ns", std::to_string(lpa_wait[2]));
			xmlwriter.Write_attribute_string("Multipage_Writes", std::to_string(multipage_writes));
			xmlwriter.Write_attribute_string("Dependency_Blocked_Writes", std::to_string(blocked_writes));
			xmlwriter.Write_attribute_string("Partially_Blocked_Writes", std::to_string(partial_writes));
			xmlwriter.Write_close_tag();
		}
		xmlwriter.Write_attribute_string("Read_Deadline_ns", std::to_string(read_deadline));
		xmlwriter.Write_attribute_string("Write_Deadline_ns", std::to_string(write_deadline));
		xmlwriter.Write_attribute_string("HWS_Model", "PLANE_IDLET");
		xmlwriter.Write_attribute_string("GC_Only", gc_only ? "true" : "false");
		xmlwriter.Write_attribute_string("Writes_Dispatched_During_WL", std::to_string(writes_during_wl));
		xmlwriter.Write_attribute_string("Load_Balancing", balance ? "true" : "false");
		xmlwriter.Write_attribute_string("Partial_Write_Batches", std::to_string(partial_batches));
		xmlwriter.Write_attribute_string("Redirected_Write_Pages", std::to_string(redirected));
		const char* labels[] = {"Eligible", "LPA", "GC", "WL", "Space"};
		for (std::size_t i = 0; i < static_cast<std::size_t>(Wait::Count); ++i) {
			xmlwriter.Write_attribute_string(std::string("Write_Wait_") + labels[i] + "_ns", std::to_string(intervals[i]));
		}
		xmlwriter.Write_attribute_string("Write_Queue_Wait_Total_ns", std::to_string(write_wait));
		xmlwriter.Write_attribute_string("Read_Queue_Wait_Total_ns", std::to_string(read_wait));
		xmlwriter.Write_attribute_string("All_Busy_Write_Dispatches", std::to_string(busy_writes));
		xmlwriter.Write_attribute_string("Fast_Pages_In_Writes_Over_Four_Pages", std::to_string(large_fast_pages));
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
