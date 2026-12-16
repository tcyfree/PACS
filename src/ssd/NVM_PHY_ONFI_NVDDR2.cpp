#include <cmath>
#include <stdexcept>
#include "../sim/Engine.h"
#include "NVM_PHY_ONFI_NVDDR2.h"
#include "Stats.h"

namespace SSD_Components {
	namespace {
		bool is_array_read(command_code_type code)
		{
			return code == CMD_READ_PAGE || code == CMD_READ_PAGE_MULTIPLANE
				|| code == CMD_READ_PAGE_COPYBACK || code == CMD_READ_PAGE_COPYBACK_MULTIPLANE;
		}

		bool is_host_read(const NVM_Transaction_Flash& transaction)
		{
			return transaction.Type == Transaction_Type::READ && transaction.Source == Transaction_Source_Type::USERIO
				&& transaction.UserIORequest && transaction.UserIORequest->Type == UserRequestType::READ;
		}

		DieBookKeepingEntry::Temperature_Read_Times read_times_by_temperature(const NVM::FlashMemory::Flash_Chip& chip,
			const NVM::FlashMemory::Physical_Page_Address& address)
		{
			DieBookKeepingEntry::Temperature_Read_Times timings;
			for (std::size_t rt = 0; rt < timings.size(); ++rt) {
				timings[rt] = chip.Get_read_latency(address, static_cast<NVM::FlashMemory::Nand_Temperature>(rt));
			}
			return timings;
		}
	}

	/*hack: using this style to emulate event/delegate*/
	NVM_PHY_ONFI_NVDDR2* NVM_PHY_ONFI_NVDDR2::_my_instance;

	NVM_PHY_ONFI_NVDDR2::NVM_PHY_ONFI_NVDDR2(const sim_object_id_type& id, ONFI_Channel_NVDDR2** channels,
		unsigned int ChannelCount, unsigned int chip_no_per_channel, unsigned int DieNoPerChip, unsigned int PlaneNoPerDie,
		bool pacs_enabled, bool pacs_request_level, bool pacs_cross_channel, PACS_Adaptive_Options pacs_adaptive,
		bool workload_intensity_stats, bool policy_tracks_queue, LB_Mode lb_mode)
		: NVM_PHY_ONFI(id, ChannelCount, chip_no_per_channel, DieNoPerChip, PlaneNoPerDie), channels(channels),
		pacs(pacs_enabled ? new PACS(ChannelCount, chip_no_per_channel, DieNoPerChip, pacs_request_level,
			pacs_cross_channel, pacs_adaptive) : nullptr),
		lb_mode(lb_mode), workload_intensity_stats(workload_intensity_stats),
		track_flash_queue(policy_tracks_queue || workload_intensity_stats || pacs_enabled || LB_uses_latency()),
		average_read_latency(pacs_adaptive.average_read_latency), average_program_latency(pacs_adaptive.average_program_latency)
	{
		WaitingReadTX = new Flash_Transaction_Queue[channel_count];
		WaitingGCRead_TX = new Flash_Transaction_Queue[channel_count];
		WaitingMappingRead_TX = new Flash_Transaction_Queue[channel_count];
		WaitingCopybackWrites = new std::list<DieBookKeepingEntry*>[channel_count];
		bookKeepingTable = new ChipBookKeepingEntry*[channel_count];
		for (unsigned int channelID = 0; channelID < channel_count; channelID++) {
			bookKeepingTable[channelID] = new ChipBookKeepingEntry[chip_no_per_channel];
			for (unsigned int chipID = 0; chipID < chip_no_per_channel; chipID++) {
				bookKeepingTable[channelID][chipID].Expected_command_exec_finish_time = T0; 
				bookKeepingTable[channelID][chipID].Last_transfer_finish_time = T0;
				bookKeepingTable[channelID][chipID].Die_book_keeping_records = new DieBookKeepingEntry[DieNoPerChip];
				bookKeepingTable[channelID][chipID].Status = ChipStatus::IDLE;
				/**///bookKeepingTable[channelID][chipID].SuspendLock = false;
				bookKeepingTable[channelID][chipID].HasSuspend = false;
				bookKeepingTable[channelID][chipID].WaitingReadTXCount = 0;
				bookKeepingTable[channelID][chipID].No_of_active_dies = 0;
				for (unsigned int dieID = 0; dieID < DieNoPerChip; dieID++) {
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].ActiveCommand = NULL;
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].ActiveTransactions.clear();
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].SuspendedCommand = NULL;
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].SuspendedTransactions.clear();
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].ActiveTransfer = nullptr;
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].Free = true;
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].Suspended = false;
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].DieInterleavedTime = INVALID_TIME;
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].Expected_finish_time = INVALID_TIME;
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].RemainingExecTime = INVALID_TIME;
				}
			}
		}
		_my_instance = this;
	}

	void NVM_PHY_ONFI_NVDDR2::Setup_triggers()
	{
		Sim_Object::Setup_triggers();
		for (unsigned int i = 0; i < channel_count; i++) {
			for (unsigned int j = 0; j < chip_no_per_channel; j++) {
				channels[i]->Chips[j]->Connect_to_chip_ready_signal(handle_ready_signal_from_chip);
			}
		}
	}

	void NVM_PHY_ONFI_NVDDR2::Validate_simulation_config()
	{
	}

	void NVM_PHY_ONFI_NVDDR2::Start_simulation()
	{
	}

	inline BusChannelStatus NVM_PHY_ONFI_NVDDR2::Get_channel_status(flash_channel_ID_type channelID)
	{
		return channels[channelID]->GetStatus();
	}

	inline NVM::FlashMemory::Flash_Chip* NVM_PHY_ONFI_NVDDR2::Get_chip(flash_channel_ID_type channelID, flash_chip_ID_type chipID)
	{
		return channels[channelID]->Chips[chipID];
	}

	LPA_type NVM_PHY_ONFI_NVDDR2::Get_metadata(flash_channel_ID_type channe_id, flash_chip_ID_type chip_id, flash_die_ID_type die_id, flash_plane_ID_type plane_id, flash_block_ID_type block_id, flash_page_ID_type page_id)//A simplification to decrease the complexity of GC execution! The GC unit may need to know the metadata of a page to decide if a page is valid or invalid. 
	{
		return channels[channe_id]->Chips[chip_id]->Get_metadata(die_id, plane_id, block_id, page_id);
	}

	void NVM_PHY_ONFI_NVDDR2::Set_metadata(flash_channel_ID_type channe_id, flash_chip_ID_type chip_id, flash_die_ID_type die_id, flash_plane_ID_type plane_id, flash_block_ID_type block_id, flash_page_ID_type page_id, LPA_type LPA){
		 channels[channe_id]->Chips[chip_id]->Set_metadata(die_id, plane_id, block_id, page_id, LPA);
	}
	
	/*Inconsistency*/LPA_type NVM_PHY_ONFI_NVDDR2::Get_fake_metadata(flash_channel_ID_type channe_id, flash_chip_ID_type chip_id, flash_die_ID_type die_id, flash_plane_ID_type plane_id, flash_block_ID_type block_id, flash_page_ID_type page_id)//A simplification to decrease the complexity of GC execution! The GC unit may need to know the metadata of a page to decide if a page is valid or invalid. 
	{
		return channels[channe_id]->Chips[chip_id]->Get_fake_metadata(die_id, plane_id, block_id, page_id);
	}

	inline bool NVM_PHY_ONFI_NVDDR2::HasSuspendedCommand(NVM::FlashMemory::Flash_Chip* chip)
	{
		return bookKeepingTable[chip->ChannelID][chip->ChipID].HasSuspend;
	}

	inline ChipStatus NVM_PHY_ONFI_NVDDR2::GetChipStatus(NVM::FlashMemory::Flash_Chip* chip)
	{
		return bookKeepingTable[chip->ChannelID][chip->ChipID].Status;
	}

	/**//*inline bool NVM_PHY_ONFI_NVDDR2::CheckSuspendLock(NVM::FlashMemory::Flash_Chip* chip)
	{
		return bookKeepingTable[chip->ChannelID][chip->ChipID].SuspendLock;
	}*/
	
	inline sim_time_type NVM_PHY_ONFI_NVDDR2::Expected_finish_time(NVM::FlashMemory::Flash_Chip* chip)
	{
		return bookKeepingTable[chip->ChannelID][chip->ChipID].Expected_command_exec_finish_time;
	}

	sim_time_type NVM_PHY_ONFI_NVDDR2::Expected_finish_time(NVM_Transaction_Flash* transaction)
	{
		return Expected_finish_time(channels[transaction->Address.ChannelID]->Chips[transaction->Address.ChipID]);
	}


	sim_time_type NVM_PHY_ONFI_NVDDR2::Expected_transfer_time(NVM_Transaction_Flash* transaction)
	{
		return NVDDR2DataInTransferTime(transaction->Data_and_metadata_size_in_byte, channels[transaction->Address.ChannelID]);
	}

	sim_time_type NVM_PHY_ONFI_NVDDR2::Estimate_pacs_write_transfer(flash_channel_ID_type channel_id, unsigned int bytes) const
	{
		const auto* channel = channels[channel_id];
		return channel->ProgramCommandTime[1] + NVDDR2DataInTransferTime(bytes, channel);
	}

	NVM_PHY_ONFI_NVDDR2::PACS_Read_Timing NVM_PHY_ONFI_NVDDR2::Estimate_pacs_read(
		const NVM::FlashMemory::Physical_Page_Address& address, unsigned int bytes) const
	{
		return Estimate_pacs_read(address, bytes, pacs && pacs->Adaptive_options().use_average_latency);
	}

	NVM_PHY_ONFI_NVDDR2::PACS_Read_Timing NVM_PHY_ONFI_NVDDR2::Estimate_pacs_read(
		const NVM::FlashMemory::Physical_Page_Address& address, unsigned int bytes, bool use_average) const
	{
		const auto* channel = channels[address.ChannelID];
		const auto* chip = channel->Chips[address.ChipID];
		const auto array_time = use_average ? chip->Get_average_read_latency(pacs->Adaptive_options().average_read_latency)
			: chip->Get_read_latency(address);
		return {channel->ReadCommandTime[1], array_time,
			NVDDR2DataOutTransferTime(bytes, channel)};
	}

	double NVM_PHY_ONFI_NVDDR2::estimate_pacs_program_for_type(
		const NVM::FlashMemory::Physical_Page_Address& address, unsigned int page_type) const
	{
		const auto learned = pacs->Estimate_program_latency(address, page_type);
		return learned > 0 ? learned : channels[address.ChannelID]->Chips[address.ChipID]->Get_nominal_program_latency(page_type);
	}

	double NVM_PHY_ONFI_NVDDR2::Estimate_pacs_page_program(
		const NVM::FlashMemory::Physical_Page_Address& address, bool use_average) const
	{
		const auto* chip = channels[address.ChannelID]->Chips[address.ChipID];
		if (use_average) {
			return chip->Get_average_program_latency(pacs->Adaptive_options().average_program_latency);
		}
		return pacs && pacs->Uses_online_program_profiling() ? estimate_pacs_program_for_type(address, chip->Get_page_type(address.PageID))
			: chip->Get_configured_program_latency(address);
	}

	void DieBookKeepingEntry::Queue_Statistics::Update(bool enqueue, bool user_write, bool user_read,
		sim_time_type now, sim_time_type program_time)
	{
		const auto elapsed = static_cast<long double>(now - last_update);
		area += elapsed * queued;
		user_write_area += elapsed * queued_user_writes;
		user_read_area += elapsed * queued_user_reads;
		user_read_program_overlap += static_cast<long double>(program_time - last_program_time) * queued_user_reads;
		last_update = now;
		last_program_time = program_time;
		if (enqueue) {
			++queued;
			queued_user_writes += user_write;
			queued_user_reads += user_read;
		} else {
			if (queued == 0 || (user_write && queued_user_writes == 0) || (user_read && queued_user_reads == 0)) {
				throw std::logic_error("Flash command dispatched without a queued transaction");
			}
			--queued;
			queued_user_writes -= user_write;
			queued_user_reads -= user_read;
			++dispatched;
			dispatched_user_writes += user_write;
			dispatched_user_reads += user_read;
		}
	}

	sim_time_type DieBookKeepingEntry::Queued_read_time(const NVM::FlashMemory::Flash_Chip& chip) const
	{
		return chip.Has_dynamic_temperature()
			? PACS_queued_reads_by_temperature[static_cast<std::size_t>(chip.Current_temperature())]
			: PACS_queued_read_time;
	}

	void DieBookKeepingEntry::Update_temperature_read(const NVM::FlashMemory::Flash_Chip& chip,
		const NVM::FlashMemory::Physical_Page_Address& address, bool enqueue)
	{
		const auto page_index = chip.Page_index(address);
		if (enqueue) {
			auto& page = PACS_queued_read_pages[page_index];
			if (page.requests == 0) page.latency = read_times_by_temperature(chip, address);
			++page.requests;
			for (std::size_t rt = 0; rt < page.latency.size(); ++rt) PACS_queued_reads_by_temperature[rt] += page.latency[rt];
			return;
		}
		const auto entry = PACS_queued_read_pages.find(page_index);
		if (entry == PACS_queued_read_pages.end()) throw std::logic_error("PACS observed a dispatch without a queued read");
		auto& page = entry->second;
		for (std::size_t rt = 0; rt < page.latency.size(); ++rt) PACS_queued_reads_by_temperature[rt] -= page.latency[rt];
		if (--page.requests == 0) PACS_queued_read_pages.erase(entry);
	}

	void DieBookKeepingEntry::Refresh_temperature_read(const NVM::FlashMemory::Flash_Chip& chip,
		const NVM::FlashMemory::Physical_Page_Address& address)
	{
		const auto entry = PACS_queued_read_pages.find(chip.Page_index(address));
		if (entry == PACS_queued_read_pages.end()) return;
		auto& page = entry->second;
		const auto timings = read_times_by_temperature(chip, address);
		for (std::size_t rt = 0; rt < page.latency.size(); ++rt) {
			PACS_queued_reads_by_temperature[rt] -= page.requests * page.latency[rt];
			PACS_queued_reads_by_temperature[rt] += page.requests * timings[rt];
		}
		page.latency = timings;
	}

	void NVM_PHY_ONFI_NVDDR2::Update_flash_queue(const NVM_Transaction_Flash& transaction, bool enqueue)
	{
		const auto& address = transaction.Address;
		const auto* channel = channels[address.ChannelID];
		const auto* chip = channel->Chips[address.ChipID];
		auto& die = bookKeepingTable[address.ChannelID][address.ChipID].Die_book_keeping_records[address.DieID];
		if (workload_intensity_stats) {
			const auto now = Simulator->Time();
			die.queue_stats.Update(enqueue, transaction.Type == Transaction_Type::WRITE && transaction.Source == Transaction_Source_Type::USERIO,
				is_host_read(transaction), now, chip->Get_die_program_time(address.DieID, now));
		} else if (LB_enabled()) {
			auto& queued = die.queue_stats.queued;
			if (!enqueue && queued == 0) {
				throw std::logic_error("LB queue underflow on dispatch");
			}
			queued = enqueue ? queued + 1 : queued - 1;
		}
		if (!track_flash_queue) {
			return;
		}
		if (enqueue && pacs && pacs->Adaptive_options().read_write_interference_weight > 0 && is_host_read(transaction)) {
			pacs->Observe_host_read(address, Simulator->Time());
		}
		const auto update = [enqueue](sim_time_type& count, sim_time_type amount) {
			if (!enqueue && count < amount) {
				throw std::logic_error("PACS observed a dispatch without a queued operation");
			}
			count = enqueue ? count + amount : count - amount;
		};
		// Workload statistics use actual media timings even when LB places pages using means.
		const bool track_configured = lb_mode != LB_Mode::AVERAGE || workload_intensity_stats;
		const bool track_average = pacs || lb_mode == LB_Mode::AVERAGE || lb_decisions.model;
		sim_time_type work = 0;
		const auto update_read_array = [&]() {
			if (track_average) {
				update(die.PACS_queued_average_read_time, chip->Get_average_read_latency(average_read_latency));
			}
			if (!track_configured) return;
			if (chip->Has_dynamic_temperature()) {
				die.Update_temperature_read(*chip, address, enqueue);
			} else {
				update(die.PACS_queued_read_time, chip->Get_read_latency(address));
			}
		};
		switch (transaction.Type) {
			case Transaction_Type::READ: {
				work = channel->ReadCommandTime[1] + NVDDR2DataOutTransferTime(transaction.Data_and_metadata_size_in_byte, channel);
				update_read_array();
				break;
			}
			case Transaction_Type::WRITE:
				if (static_cast<const NVM_Transaction_Flash_WR&>(transaction).ExecutionMode == WriteExecutionModeType::COPYBACK) {
					work = channel->ReadCommandTime[1] + channel->ProgramCommandTime[1];
					update_read_array();
				} else {
					work = Estimate_pacs_write_transfer(address.ChannelID, transaction.Data_and_metadata_size_in_byte);
				}
				if (pacs && pacs->Uses_online_program_profiling()) {
					update(die.PACS_queued_programs[chip->Get_page_type(address.PageID)], 1);
				} else {
					if (track_configured) {
						update(die.PACS_queued_program_time, chip->Get_configured_program_latency(address));
					}
					if (track_average) {
						update(die.PACS_queued_average_program_time, chip->Get_average_program_latency(average_program_latency));
					}
				}
				break;
			case Transaction_Type::ERASE:
				work = channel->EraseCommandTime[1] + chip->Get_nominal_erase_latency();
				if (LB_uses_latency()) {
					update(die.LB_queued_erase_time, Estimate_lb_media_time(address, transaction.Type));
				}
				break;
			default:
				throw std::logic_error("Unexpected transaction type in PACS");
		}
		update(die.PACS_queued_fixed_work, work);
	}

	uint64_t NVM_PHY_ONFI_NVDDR2::Get_die_queue_length(const NVM::FlashMemory::Physical_Page_Address& address) const
	{
		return bookKeepingTable[address.ChannelID][address.ChipID].Die_book_keeping_records[address.DieID].queue_stats.queued;
	}

	sim_time_type NVM_PHY_ONFI_NVDDR2::Estimate_lb_media_time(const NVM::FlashMemory::Physical_Page_Address& address,
		Transaction_Type type) const
	{
		const auto* chip = channels[address.ChannelID]->Chips[address.ChipID];
		switch (type) {
			case Transaction_Type::READ:
				return LB_fine_enabled() ? chip->Get_read_latency(address) : chip->Get_average_read_latency(average_read_latency);
			case Transaction_Type::WRITE:
				return LB_fine_enabled() ? chip->Get_configured_program_latency(address) : chip->Get_average_program_latency(average_program_latency);
			case Transaction_Type::ERASE:
				return LB_fine_enabled() ? chip->Get_erase_latency(address) : chip->Get_nominal_erase_latency();
			default:
				throw std::logic_error("Unexpected transaction type in LB");
		}
	}

	void NVM_PHY_ONFI_NVDDR2::Stage_lb_work(LB_Load& load, const NVM_Transaction_Flash& entry) const
	{
		const auto time = Estimate_lb_media_time(entry.Address, entry.Type);
		const auto* chip = channels[entry.Address.ChannelID]->Chips[entry.Address.ChipID];
		switch (entry.Type) {
			case Transaction_Type::READ:
				load.read += time;
				if (lb_decisions.model) load.average += chip->Get_average_read_latency(average_read_latency);
				break;
			case Transaction_Type::WRITE:
				load.program += time;
				if (lb_decisions.model) load.average += chip->Get_average_program_latency(average_program_latency);
				break;
			case Transaction_Type::ERASE:
				load.erase += time;
				if (lb_decisions.model) load.average += chip->Get_nominal_erase_latency();
				break;
			default:
				throw std::logic_error("Unexpected transaction type in LB batch");
		}
	}

	LB_Load NVM_PHY_ONFI_NVDDR2::Get_lb_load(const NVM::FlashMemory::Physical_Page_Address& address, const LB_Load* staged) const
	{
		const auto& die = bookKeepingTable[address.ChannelID][address.ChipID].Die_book_keeping_records[address.DieID];
		const auto& chip = *channels[address.ChannelID]->Chips[address.ChipID];
		LB_Load load = staged ? *staged : LB_Load{};
		// Include queued NAND work only. The B47R formula uses nominal erase time in both modes.
		const bool average = lb_mode == LB_Mode::AVERAGE;
		load.read += average ? die.PACS_queued_average_read_time : die.Queued_read_time(chip);
		load.program += average ? die.PACS_queued_average_program_time : die.PACS_queued_program_time;
		load.erase += die.LB_queued_erase_time;
		if (lb_decisions.model) {
			load.average += die.PACS_queued_average_read_time + die.PACS_queued_average_program_time + die.LB_queued_erase_time;
		}
		return load;
	}

	sim_time_type NVM_PHY_ONFI_NVDDR2::Get_die_queued_media_time(const NVM::FlashMemory::Physical_Page_Address& address) const
	{
		return Get_lb_load(address, nullptr).Total();
	}

	// Snapshot only the configured model and the already scheduled transfer.
	// Never read the simulator's actual execution time or event deadline.
	void NVM_PHY_ONFI_NVDDR2::predict_lb_finish(DieBookKeepingEntry& die, sim_time_type array_start) const
	{
		const auto code = die.ActiveCommand->CommandCode;
		const auto type = is_array_read(code) ? Transaction_Type::READ
			: (code == CMD_ERASE_BLOCK || code == CMD_ERASE_BLOCK_MULTIPLANE) ? Transaction_Type::ERASE
			: Transaction_Type::WRITE;
		sim_time_type duration = 0;
		for (const auto& page : die.ActiveCommand->Address) {
			duration = std::max(duration, Estimate_lb_media_time(page, type));
		}
		die.LB_predicted_finish = array_start + duration;
	}

	sim_time_type NVM_PHY_ONFI_NVDDR2::Get_lb_remaining_time(const NVM::FlashMemory::Physical_Page_Address& address) const
	{
		const auto& die = bookKeepingTable[address.ChannelID][address.ChipID].Die_book_keeping_records[address.DieID];
		const auto now = Simulator->Time();
		auto remaining = die.LB_suspended_work;
		if (die.Free || !die.ActiveCommand) return remaining;
		if (die.LB_predicted_finish > now) remaining += die.LB_predicted_finish - now;
		const auto code = die.ActiveCommand->CommandCode;
		if (code == CMD_READ_PAGE_COPYBACK || code == CMD_READ_PAGE_COPYBACK_MULTIPLANE) {
			// Copyback still owes a program until the program command replaces this read.
			sim_time_type program = 0;
			for (const auto& page : die.ActiveCommand->Address) {
				program = std::max(program, Estimate_lb_media_time(page, Transaction_Type::WRITE));
			}
			remaining += program;
		}
		return remaining;
	}

	void NVM_PHY_ONFI_NVDDR2::Record_lb_remaining(uint64_t busy_candidates, bool changed)
	{
		lb_busy_candidates += busy_candidates;
		lb_remaining_changes += changed;
	}

	void NVM_PHY_ONFI_NVDDR2::Record_lb_placement(bool redirected, bool longer_queue, uint64_t plane_candidates)
	{
		++lb_write_pages;
		lb_plane_candidates += plane_candidates;
		lb_redirected_pages += redirected;
		lb_longer_queue_pages += longer_queue;
	}

	void LB_Decision_Stats::Report(Utils::XmlWriter& xmlwriter) const
	{
		xmlwriter.Write_open_tag("Decision_Stats");
		const auto count = [&xmlwriter](const char* label, uint64_t value) {
			xmlwriter.Write_attribute_string(label, std::to_string(value));
		};
		count("Single_Candidate", single);
		count("All_Loads_Equal", equal_load);
		count("Min_Load_Tied_Dies", min_load_tied_dies);
		count("Target_Plane_Only", target_plane_only);
		count("Target_Tied_Die", target_tied_die);
		count("Target_Higher_Load", target_higher_load);
		count("Drop_Load_Changed", drop_load);
		count("Drop_Read_Changed", drop_read);
		count("Drop_Program_Changed", drop_program);
		count("Drop_Erase_Changed", drop_erase);
		count("Drop_Target_WL_Changed", drop_wl);
		count("WL_Higher_Load", wl_higher);
		count("WL_Lower_Load", wl_lower);
		count("WL_Strict_Override", wl_strict_override);
		count("Drop_Target_WL_Die_Changed", drop_wl_die);
		count("Average_Changed", average_changed);
		count("Average_Load_Changed", average_load_changed);
		xmlwriter.Write_close_tag();
	}

	void NVM_PHY_ONFI_NVDDR2::Report_lb(Utils::XmlWriter& xmlwriter) const
	{
		if (LB_enabled()) {
			xmlwriter.Write_open_tag("LB");
			const bool average = lb_mode == LB_Mode::AVERAGE;
			xmlwriter.Write_attribute_string("Policy", lb_beam.read_group_size ? "LB-Fine-Space-Req-RA-V3"
				: lb_beam.use_read_pairs ? "LB-Fine-Space-Req-RA-V2"
				: lb_beam.read_aware ? "LB-Fine-Space-Req-RA"
				: lb_beam.width ? "LB-Fine-Space-Req" : LB_remaining_enabled() ? "LB-Fine-Space-R"
				: LB_space_enabled() ? "LB-Fine-Space" : average ? "LB-Avg" : LB_fine_enabled() ? "LB-Fine" : "LB");
			xmlwriter.Write_attribute_string("Write_Pages", std::to_string(lb_write_pages));
			xmlwriter.Write_attribute_string("Plane_Candidates_Evaluated", std::to_string(lb_plane_candidates));
			xmlwriter.Write_attribute_string("Die_Redirections", std::to_string(lb_redirected_pages));
			if (LB_uses_latency()) {
				xmlwriter.Write_attribute_string("Read_Latency_Source", average ? "AVERAGE" : "CONFIGURED");
				xmlwriter.Write_attribute_string("Program_Latency_Source", average ? "AVERAGE" : "CONFIGURED");
				xmlwriter.Write_attribute_string("Longer_Queue_Selections", std::to_string(lb_longer_queue_pages));
			}
			if (lb_decisions.model) lb_decisions.Report(xmlwriter);
			if (LB_space_enabled()) {
				lb_space.Report(xmlwriter);
			}
			if (lb_beam.read_aware) {
				xmlwriter.Write_attribute_double("Read_Alpha", lb_beam.read_alpha);
				xmlwriter.Write_attribute_string("Future_Mean_Read_ns", std::to_string(lb_beam.mean_read));
				xmlwriter.Write_attribute_string("Planned_Read_Peak_Sum", std::to_string(lb_beam.planned_read_peak_sum));
				xmlwriter.Write_attribute_string("Planned_Read_Conflict_Pairs", std::to_string(lb_beam.planned_read_conflict_pairs));
			}
			if (lb_beam.read_group_size) {
				xmlwriter.Write_attribute_string("Read_Group_Pages", std::to_string(lb_beam.read_group_size));
				xmlwriter.Write_attribute_string("Planned_Group_Conflict_Pairs", std::to_string(lb_beam.planned_group_pairs));
				xmlwriter.Write_attribute_string("Single_Page_Selections", std::to_string(lb_beam.single_pages));
				xmlwriter.Write_attribute_string("Single_Page_Group_Conflict_Pairs", std::to_string(lb_beam.single_group_pairs));
			}
			if (lb_beam.width) {
				xmlwriter.Write_attribute_string("Beam_Width", std::to_string(lb_beam.width));
				xmlwriter.Write_attribute_string("Beam_Requests", std::to_string(lb_beam.requests));
				xmlwriter.Write_attribute_string("Beam_Planned_Requests", std::to_string(lb_beam.planned));
				xmlwriter.Write_attribute_string("Beam_Committed_Requests", std::to_string(lb_beam.committed));
				xmlwriter.Write_attribute_string("Beam_Pages", std::to_string(lb_beam.pages));
				xmlwriter.Write_attribute_string("Beam_Expansions", std::to_string(lb_beam.expansions));
				xmlwriter.Write_attribute_string("Beam_Changed_Selections", std::to_string(lb_beam.changes));
			}
			if (LB_remaining_enabled()) {
				xmlwriter.Write_attribute_string("In_Flight_Candidates", std::to_string(lb_busy_candidates));
				xmlwriter.Write_attribute_string("Remaining_Changed_Selections", std::to_string(lb_remaining_changes));
			}
			if (average) {
				xmlwriter.Write_attribute_string("Average_Read_Latency_ns", std::to_string(average_read_latency));
				xmlwriter.Write_attribute_string("Average_Program_Latency_ns", std::to_string(average_program_latency));
			}
			xmlwriter.Write_close_tag();
		}
	}

	sim_time_type NVM_PHY_ONFI_NVDDR2::Estimate_pacs_channel_ready(flash_channel_ID_type channel) const
	{
		const auto now = Simulator->Time();
		auto finish = now;
		if (channels[channel]->GetStatus() == BusChannelStatus::BUSY) {
			for (unsigned int chip = 0; chip < chip_no_per_channel; ++chip) {
				finish = std::max(finish, bookKeepingTable[channel][chip].Last_transfer_finish_time);
			}
		}
		return finish - now;
	}

	double NVM_PHY_ONFI_NVDDR2::Estimate_pacs_die_ready(const NVM::FlashMemory::Physical_Page_Address& address, bool use_average) const
	{
		const auto& chip = bookKeepingTable[address.ChannelID][address.ChipID];
		const auto* media = channels[address.ChannelID]->Chips[address.ChipID];
		const auto& die = chip.Die_book_keeping_records[address.DieID];
		const auto queued_program = use_average ? die.PACS_queued_average_program_time : die.PACS_queued_program_time;
		const auto queued_read = use_average ? die.PACS_queued_average_read_time : die.Queued_read_time(*media);
		double remaining = die.PACS_queued_fixed_work + queued_program + queued_read;
		for (unsigned int type = 0; type < die.PACS_queued_programs.size(); ++type) {
			if (die.PACS_queued_programs[type]) {
				remaining += die.PACS_queued_programs[type] * estimate_pacs_program_for_type(address, type);
			}
		}
		if (die.Free) {
			return remaining;
		}
		const auto now = Simulator->Time();
		const auto* command = die.ActiveCommand;
		const bool single_program = command->CommandCode == CMD_PROGRAM_PAGE || command->CommandCode == CMD_PROGRAM_PAGE_COPYBACK;
		const bool multiplane_program = command->CommandCode == CMD_PROGRAM_PAGE_MULTIPLANE
			|| command->CommandCode == CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE;
		if ((single_program || multiplane_program) && !use_average && media->Has_dynamic_temperature()) {
			return remaining + (std::max(die.Expected_finish_time, now) - now);
		}
		if (single_program || (use_average && multiplane_program)) {
			double execution = 0;
			for (const auto& page : command->Address) {
				execution = std::max(execution, Estimate_pacs_page_program(page, use_average));
			}
			return remaining + std::max(0.0, double(die.PACS_program_start) - now + execution);
		}
		auto finish = die.Expected_finish_time;
		if (is_array_read(command->CommandCode)) {
			if (use_average) {
				finish = die.PACS_average_read_finish;
			} else if (media->Has_dynamic_temperature() && command->Execution_time == INVALID_TIME) {
				finish = die.PACS_read_start + media->Get_command_execution_latency(*command);
			}
		}
		const auto array_remaining = std::max(finish, now) - now;
		if (command->CommandCode == CMD_READ_PAGE) {
			if (die.ActiveTransfer) {
				return remaining + std::max(chip.Last_transfer_finish_time, now) - now;
			}
			const auto* read = die.ActiveTransactions.front();
			return remaining + std::max(array_remaining, Estimate_pacs_channel_ready(address.ChannelID))
				+ NVDDR2DataOutTransferTime(read->Data_and_metadata_size_in_byte, channels[address.ChannelID]);
		}
		if (command->CommandCode == CMD_READ_PAGE_COPYBACK) {
			const auto& active = command->Address.front();
			return remaining + array_remaining + channels[active.ChannelID]->ProgramCommandTime[1]
				+ Estimate_pacs_page_program(active, use_average);
		}
		return remaining + array_remaining;
	}

	NVM_PHY_ONFI_NVDDR2::Die_Load_Snapshot NVM_PHY_ONFI_NVDDR2::Get_die_load_snapshot(
		const NVM::FlashMemory::Physical_Page_Address& address) const
	{
		const auto& die = bookKeepingTable[address.ChannelID][address.ChipID].Die_book_keeping_records[address.DieID];
		return {die.Free && !die.Suspended && die.PACS_queued_fixed_work == 0, Estimate_pacs_die_ready(address, false)};
	}

	void NVM_PHY_ONFI_NVDDR2::Record_write_load(bool multipage, bool all_idle, double load_gap)
	{
		auto& stats = write_load_stats[multipage];
		++stats.observed;
		stats.all_idle += all_idle;
		stats.gap_under_460us += load_gap < 460000;
	}

	void NVM_PHY_ONFI_NVDDR2::Record_write_placement(bool multipage, std::size_t pages, std::size_t crossed_pages)
	{
		auto& stats = write_load_stats[multipage];
		++stats.placed_requests;
		stats.placed_pages += pages;
		stats.crossed_requests += crossed_pages != 0;
		stats.crossed_pages += crossed_pages;
	}

	void NVM_PHY_ONFI_NVDDR2::Record_completed_read_request(User_Request* request)
	{
		auto& dies = request->NAND_read_dies;
		if (dies.empty()) {
			return;
		}
		auto& stats = _my_instance->read_parallelism_stats;
		++stats.requests;
		stats.pages += dies.size();
		if (dies.size() < 2) {
			return;
		}
		std::sort(dies.begin(), dies.end());
		const auto dies_per_channel = _my_instance->chip_no_per_channel * _my_instance->die_no_per_chip;
		std::size_t distinct_dies = 1, distinct_channels = 1;
		for (std::size_t i = 1; i < dies.size(); ++i) {
			distinct_dies += dies[i] != dies[i - 1];
			distinct_channels += dies[i] / dies_per_channel != dies[i - 1] / dies_per_channel;
		}
		++stats.multipage_requests;
		stats.multipage_pages += dies.size();
		stats.dies += distinct_dies;
		stats.channels += distinct_channels;
		stats.colliding_requests += distinct_dies < dies.size();
		stats.extra_pages_on_shared_dies += dies.size() - distinct_dies;
	}

	void NVM_PHY_ONFI_NVDDR2::Report_workload_intensity(Utils::XmlWriter& xmlwriter) const
	{
		if (!workload_intensity_stats) {
			return;
		}
		xmlwriter.Write_open_tag("Workload_Intensity");
		const auto report = [&xmlwriter](const char* tag, uint64_t value) {
			xmlwriter.Write_attribute_string(tag, std::to_string(value));
		};
		const auto report_real = [&xmlwriter](const char* tag, long double value) {
			xmlwriter.Write_attribute_string(tag, std::to_string(value));
		};
		const auto now = Simulator->Time();
		report("Observed_Time_ns", now);
		uint64_t dispatched_reads = 0;
		long double read_queue_wait = 0, read_program_overlap = 0;
		long double utilization_sum = 0, utilization_squared_sum = 0, queue_sum = 0, queue_squared_sum = 0;
		for (unsigned int channel = 0; channel < channel_count; ++channel) {
			for (unsigned int chip = 0; chip < chip_no_per_channel; ++chip) {
				for (unsigned int die = 0; die < die_no_per_chip; ++die) {
					const auto& stats = bookKeepingTable[channel][chip].Die_book_keeping_records[die].queue_stats;
					const auto elapsed = static_cast<long double>(now - stats.last_update);
					const auto* flash = channels[channel]->Chips[chip];
					const auto nand_time = flash->Get_die_execution_time(die);
					const auto queue_area = stats.area + elapsed * stats.queued;
					const auto read_area = stats.user_read_area + elapsed * stats.queued_user_reads;
					const auto program_overlap = stats.user_read_program_overlap
						+ static_cast<long double>(flash->Get_die_program_time(die, now) - stats.last_program_time) * stats.queued_user_reads;
					const auto utilization = now ? 100.0L * nand_time / now : 0.0L;
					const auto mean_queue = now ? queue_area / now : 0.0L;
					dispatched_reads += stats.dispatched_user_reads;
					read_queue_wait += read_area;
					read_program_overlap += program_overlap;
					utilization_sum += utilization;
					utilization_squared_sum += utilization * utilization;
					queue_sum += mean_queue;
					queue_squared_sum += mean_queue * mean_queue;
					xmlwriter.Write_open_tag("Die");
					report("Channel", channel);
					report("Chip", chip);
					report("Die_Index", die);
					report("NAND_Execution_ns", nand_time);
					report_real("Queue_Integral_ns", queue_area);
					report_real("User_Write_Queue_Integral_ns", stats.user_write_area + elapsed * stats.queued_user_writes);
					report_real("User_Read_Queue_Integral_ns", read_area);
					report_real("User_Read_Program_Overlap_Integral_ns", program_overlap);
					report("Dispatched_Transactions", stats.dispatched);
					report("Dispatched_User_Writes", stats.dispatched_user_writes);
					report("Dispatched_User_Reads", stats.dispatched_user_reads);
					report("Queued_At_End", stats.queued);
					xmlwriter.Write_close_tag();
				}
			}
		}
		for (const bool multipage : {false, true}) {
			const auto& stats = write_load_stats[multipage];
			xmlwriter.Write_open_tag(multipage ? "Multipage_Write" : "Single_Page_Write");
			report("Observed_Requests", stats.observed);
			report("All_Candidate_Dies_Idle_Requests", stats.all_idle);
			report("Die_Load_Gap_Below_460us_Requests", stats.gap_under_460us);
			report("Placed_Requests", stats.placed_requests);
			report("Placed_Pages", stats.placed_pages);
			report("Cross_Channel_Requests", stats.crossed_requests);
			report("Cross_Channel_Pages", stats.crossed_pages);
			xmlwriter.Write_close_tag();
		}
		xmlwriter.Write_open_tag("Read_Performance");
		const auto& read = read_parallelism_stats;
		const auto divide = [](long double sum, uint64_t count) { return count ? sum / count : 0.0L; };
		const auto die_count = uint64_t(channel_count) * chip_no_per_channel * die_no_per_chip;
		const auto stddev = [die_count, &divide](long double sum, long double squared_sum) {
			const auto mean = divide(sum, die_count);
			return std::sqrt(std::max(0.0L, divide(squared_sum, die_count) - mean * mean));
		};
		report("Dispatched_User_Reads", dispatched_reads);
		report("NAND_Read_Requests", read.requests);
		report("NAND_Read_Pages", read.pages);
		report("Multipage_NAND_Read_Requests", read.multipage_requests);
		report("Multipage_NAND_Read_Pages", read.multipage_pages);
		report("Multipage_Requests_With_Die_Collision", read.colliding_requests);
		report("Extra_Read_Pages_On_Shared_Dies", read.extra_pages_on_shared_dies);
		report_real("Mean_Distinct_Dies_Per_Multipage_Read", divide(read.dies, read.multipage_requests));
		report_real("Mean_Distinct_Channels_Per_Multipage_Read", divide(read.channels, read.multipage_requests));
		report_real("Multipage_Read_Die_Collision_Percent", divide(100.0L * read.colliding_requests, read.multipage_requests));
		report_real("Mean_Read_Queue_Wait_ns", divide(read_queue_wait, dispatched_reads));
		report_real("Mean_Read_Queue_Program_Overlap_ns", divide(read_program_overlap, dispatched_reads));
		report_real("Die_Utilization_Stddev_Percentage_Points", stddev(utilization_sum, utilization_squared_sum));
		report_real("Die_Queue_Depth_Stddev", stddev(queue_sum, queue_squared_sum));
		for (unsigned int channel = 0; channel < channel_count; ++channel) {
			xmlwriter.Write_open_tag("Channel");
			report("Channel_ID", channel);
			report("Busy_Time_ns", channels[channel]->Get_busy_time(now));
			xmlwriter.Write_close_tag();
		}
		xmlwriter.Write_close_tag();
		xmlwriter.Write_close_tag();
	}

	NVM_Transaction_Flash* NVM_PHY_ONFI_NVDDR2::Is_chip_busy_with_stream(NVM_Transaction_Flash* transaction)
	{
		ChipBookKeepingEntry* chipBKE = &bookKeepingTable[transaction->Address.ChannelID][transaction->Address.ChipID];
		stream_id_type stream_id = transaction->Stream_id;

		for (unsigned int die_id = 0; die_id < die_no_per_chip; die_id++) {
			for (auto &tr : chipBKE->Die_book_keeping_records[die_id].ActiveTransactions) {
				if (tr->Stream_id == stream_id) {
					return tr;
				}
			}
		}

		return NULL;
	}

	bool NVM_PHY_ONFI_NVDDR2::Is_chip_busy(NVM_Transaction_Flash* transaction)
	{
		ChipBookKeepingEntry* chipBKE = &bookKeepingTable[transaction->Address.ChannelID][transaction->Address.ChipID];
		return (chipBKE->Status != ChipStatus::IDLE);
	}

	void NVM_PHY_ONFI_NVDDR2::Change_flash_page_status_for_preconditioning(const NVM::FlashMemory::Physical_Page_Address& page_address, const LPA_type lpa)
	{
		channels[page_address.ChannelID]->Chips[page_address.ChipID]->Change_memory_status_preconditioning(&page_address, &lpa);
	}

	void NVM_PHY_ONFI_NVDDR2::Initialize_unmapped_read_page(const NVM::FlashMemory::Physical_Page_Address& address, LPA_type lpa)
	{
		channels[address.ChannelID]->Chips[address.ChipID]->Initialize_unmapped_read_page(address, lpa);
	}

	void NVM_PHY_ONFI_NVDDR2::Invalidate_programmed_page(const NVM::FlashMemory::Physical_Page_Address& address)
	{
		channels[address.ChannelID]->Chips[address.ChipID]->Invalidate_programmed_page(address);
	}

	/*Inconsistency*/void NVM_PHY_ONFI_NVDDR2::Change_fake_flash_page_status_for_preconditioning(const NVM::FlashMemory::Physical_Page_Address& page_address, const LPA_type lpa)
	{
		channels[page_address.ChannelID]->Chips[page_address.ChipID]->Change_fake_memory_status_preconditioning(&page_address, &lpa);
	}
	
	void NVM_PHY_ONFI_NVDDR2::Send_command_to_chip(std::list<NVM_Transaction_Flash*>& transaction_list)
	{
		ONFI_Channel_NVDDR2* target_channel = channels[transaction_list.front()->Address.ChannelID];

		NVM::FlashMemory::Flash_Chip* targetChip = target_channel->Chips[transaction_list.front()->Address.ChipID];
		ChipBookKeepingEntry* chipBKE = &bookKeepingTable[transaction_list.front()->Address.ChannelID][transaction_list.front()->Address.ChipID];
		DieBookKeepingEntry* dieBKE = &chipBKE->Die_book_keeping_records[transaction_list.front()->Address.DieID];

		/*If this is not a die-interleaved command execution, and the channel is already busy,
		* then something illegarl is happening*/
		if (target_channel->GetStatus() == BusChannelStatus::BUSY && chipBKE->OngoingDieCMDTransfers.size() == 0) {
			PRINT_ERROR("Bus " << target_channel->ChannelID << ": starting communication on a busy flash channel!");
		}

		if (pacs && pacs->Uses_online_program_profiling()) {
			// A new command on this chip can overlap or suspend a program already being observed.
			for (unsigned int die_id = 0; die_id < die_no_per_chip; ++die_id) {
				chipBKE->Die_book_keeping_records[die_id].Program_observation_start = INVALID_TIME;
			}
		}

		sim_time_type suspendTime = 0;
		if (!dieBKE->Free) {
			if (transaction_list.front()->SuspendRequired) {
				switch (dieBKE->ActiveTransactions.front()->Type) {
					case Transaction_Type::WRITE:
						Stats::IssuedSuspendProgramCMD++;
						suspendTime = target_channel->ProgramSuspendCommandTime + targetChip->GetSuspendProgramTime();
						break;
					case Transaction_Type::ERASE:
						Stats::IssuedSuspendEraseCMD++;
						suspendTime = target_channel->EraseSuspendCommandTime + targetChip->GetSuspendEraseTime();
						break;
					default:
						PRINT_ERROR("Read suspension is not supported!")
				}
				targetChip->Suspend(transaction_list.front()->Address.DieID);
				dieBKE->PrepareSuspend();
				if (chipBKE->OngoingDieCMDTransfers.size()) {
					chipBKE->PrepareSuspend();
				}

				/**//*chipBKE->No_of_active_dies--;
				if (chipBKE->No_of_active_dies == 0) {
					chipBKE->Status = ChipStatus::IDLE;
				}*/

			} else {
				PRINT_ERROR("Read suspension is not supported!")
			}
		}

		dieBKE->Free = false;
		dieBKE->ActiveCommand = new NVM::FlashMemory::Flash_Command();
		for (std::list<NVM_Transaction_Flash*>::iterator it = transaction_list.begin();
			it != transaction_list.end(); it++) {
			if (Tracks_flash_queue()) {
				Update_flash_queue(**it, false);
			}
			dieBKE->ActiveTransactions.push_back(*it);
			dieBKE->ActiveCommand->Address.push_back((*it)->Address);
			NVM::FlashMemory::PageMetadata metadata;
			metadata.LPA = (*it)->LPA;
			dieBKE->ActiveCommand->Meta_data.push_back(metadata);
		}

		switch (transaction_list.front()->Type) {
			case Transaction_Type::READ:
				if (transaction_list.size() == 1) {
					Stats::IssuedReadCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_READ_PAGE;
					DEBUG("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << transaction_list.front()->Address.DieID << ": Sending read command to chip for LPA: " << transaction_list.front()->LPA)
				} else {
					Stats::IssuedMultiplaneReadCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_READ_PAGE_MULTIPLANE;
					DEBUG("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << transaction_list.front()->Address.DieID << ": Sending multi-plane read command to chip for LPA: " << transaction_list.front()->LPA)
				}

				for (std::list<NVM_Transaction_Flash*>::iterator it = transaction_list.begin();
					it != transaction_list.end(); it++) {
					(*it)->STAT_transfer_time += target_channel->ReadCommandTime[transaction_list.size()];
				}
				if (chipBKE->OngoingDieCMDTransfers.size() == 0) {
					targetChip->StartCMDXfer();
					chipBKE->Status = ChipStatus::CMD_IN;
					chipBKE->Last_transfer_finish_time = Simulator->Time() + suspendTime + target_channel->ReadCommandTime[transaction_list.size()];
					Simulator->Register_sim_event(Simulator->Time() + suspendTime + target_channel->ReadCommandTime[transaction_list.size()], this,
						dieBKE, (int)NVDDR2_SimEventType::READ_CMD_ADDR_TRANSFERRED);
				} else {
					dieBKE->DieInterleavedTime = suspendTime + target_channel->ReadCommandTime[transaction_list.size()];
					chipBKE->Last_transfer_finish_time += suspendTime + target_channel->ReadCommandTime[transaction_list.size()];
				}
				chipBKE->OngoingDieCMDTransfers.push(dieBKE);

				dieBKE->Expected_finish_time = chipBKE->Last_transfer_finish_time + targetChip->Get_command_execution_latency(*dieBKE->ActiveCommand);
				if (chipBKE->Expected_command_exec_finish_time < dieBKE->Expected_finish_time) {
					chipBKE->Expected_command_exec_finish_time = dieBKE->Expected_finish_time;
				}
				break;
			case Transaction_Type::WRITE:
				if (((NVM_Transaction_Flash_WR*)transaction_list.front())->ExecutionMode == WriteExecutionModeType::SIMPLE) {
					if (transaction_list.size() == 1) {
						Stats::IssuedProgramCMD++;
						dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE;
						DEBUG("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << transaction_list.front()->Address.DieID << ": Sending program command to chip for LPA: " << transaction_list.front()->LPA)
					} else {
						Stats::IssuedMultiplaneProgramCMD++;
						dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_MULTIPLANE;
						DEBUG("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << transaction_list.front()->Address.DieID << ": Sending multi-plane program command to chip for LPA: " << transaction_list.front()->LPA)
					}

					sim_time_type data_transfer_time = 0;

					for (std::list<NVM_Transaction_Flash*>::iterator it = transaction_list.begin();
						it != transaction_list.end(); it++) {
						(*it)->STAT_transfer_time += target_channel->ProgramCommandTime[transaction_list.size()] + NVDDR2DataInTransferTime((*it)->Data_and_metadata_size_in_byte, target_channel);
						data_transfer_time += NVDDR2DataInTransferTime((*it)->Data_and_metadata_size_in_byte, target_channel);
					}
					if (chipBKE->OngoingDieCMDTransfers.size() == 0) {
						targetChip->StartCMDDataInXfer();
						chipBKE->Status = ChipStatus::CMD_DATA_IN;
						chipBKE->Last_transfer_finish_time = Simulator->Time() + suspendTime + target_channel->ProgramCommandTime[transaction_list.size()] + data_transfer_time;
						Simulator->Register_sim_event(Simulator->Time() + suspendTime + target_channel->ProgramCommandTime[transaction_list.size()] + data_transfer_time,
							this, dieBKE, (int)NVDDR2_SimEventType::PROGRAM_CMD_ADDR_DATA_TRANSFERRED);
					} else {
						dieBKE->DieInterleavedTime = suspendTime + target_channel->ProgramCommandTime[transaction_list.size()] + data_transfer_time;
						chipBKE->Last_transfer_finish_time += suspendTime + target_channel->ProgramCommandTime[transaction_list.size()] + data_transfer_time;
					}
					chipBKE->OngoingDieCMDTransfers.push(dieBKE);

					dieBKE->PACS_program_start = chipBKE->Last_transfer_finish_time;
					dieBKE->Expected_finish_time = chipBKE->Last_transfer_finish_time + targetChip->Get_command_execution_latency(*dieBKE->ActiveCommand);
					if (chipBKE->Expected_command_exec_finish_time < dieBKE->Expected_finish_time) {
						chipBKE->Expected_command_exec_finish_time = dieBKE->Expected_finish_time;
					}
				} else {
					//Copyback write for GC

					if (transaction_list.size() == 1) {
						Stats::IssuedCopybackReadCMD++;
						dieBKE->ActiveCommand->CommandCode = CMD_READ_PAGE_COPYBACK;
					} else {
						Stats::IssuedMultiplaneCopybackProgramCMD++;
						dieBKE->ActiveCommand->CommandCode = CMD_READ_PAGE_COPYBACK_MULTIPLANE;
					}

					for (std::list<NVM_Transaction_Flash*>::iterator it = transaction_list.begin();
						it != transaction_list.end(); it++) {
						(*it)->STAT_transfer_time += target_channel->ReadCommandTime[transaction_list.size()];
					}
					if (chipBKE->OngoingDieCMDTransfers.size() == 0) {
						targetChip->StartCMDXfer();
						chipBKE->Status = ChipStatus::CMD_IN;
						chipBKE->Last_transfer_finish_time = Simulator->Time() + suspendTime + target_channel->ReadCommandTime[transaction_list.size()];
						Simulator->Register_sim_event(Simulator->Time() + suspendTime + target_channel->ReadCommandTime[transaction_list.size()], this,
							dieBKE, (int)NVDDR2_SimEventType::READ_CMD_ADDR_TRANSFERRED);
					} else {
						dieBKE->DieInterleavedTime = suspendTime + target_channel->ReadCommandTime[transaction_list.size()];
						chipBKE->Last_transfer_finish_time += suspendTime + target_channel->ReadCommandTime[transaction_list.size()];
					}
					chipBKE->OngoingDieCMDTransfers.push(dieBKE);

					dieBKE->Expected_finish_time = chipBKE->Last_transfer_finish_time + targetChip->Get_command_execution_latency(*dieBKE->ActiveCommand);
					if (chipBKE->Expected_command_exec_finish_time < dieBKE->Expected_finish_time) {
						chipBKE->Expected_command_exec_finish_time = dieBKE->Expected_finish_time;
					}
				}
				break;
			case Transaction_Type::ERASE:
				//DEBUG2("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << transaction_list.front()->Address.DieID << ": Sending erase command to chip")
				if (transaction_list.size() == 1) {
					Stats::IssuedEraseCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_ERASE_BLOCK;
				} else {
					Stats::IssuedMultiplaneEraseCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_ERASE_BLOCK_MULTIPLANE;
				}

				for (std::list<NVM_Transaction_Flash*>::iterator it = transaction_list.begin();
					it != transaction_list.end(); it++) {
					(*it)->STAT_transfer_time += target_channel->EraseCommandTime[transaction_list.size()];
				}
				if (chipBKE->OngoingDieCMDTransfers.size() == 0) {
					targetChip->StartCMDXfer();
					chipBKE->Status = ChipStatus::CMD_IN;
					chipBKE->Last_transfer_finish_time = Simulator->Time() + suspendTime + target_channel->EraseCommandTime[transaction_list.size()];
					Simulator->Register_sim_event(Simulator->Time() + suspendTime + target_channel->EraseCommandTime[transaction_list.size()],
						this, dieBKE, (int)NVDDR2_SimEventType::ERASE_SETUP_COMPLETED);
				} else {
					dieBKE->DieInterleavedTime = suspendTime + target_channel->EraseCommandTime[transaction_list.size()];
					chipBKE->Last_transfer_finish_time += suspendTime + target_channel->EraseCommandTime[transaction_list.size()];
				}
				chipBKE->OngoingDieCMDTransfers.push(dieBKE);

				dieBKE->Expected_finish_time = chipBKE->Last_transfer_finish_time + targetChip->Get_command_execution_latency(*dieBKE->ActiveCommand);
				if (chipBKE->Expected_command_exec_finish_time < dieBKE->Expected_finish_time) {
					chipBKE->Expected_command_exec_finish_time = dieBKE->Expected_finish_time;
				}
				break;
			default:
				throw std::invalid_argument("NVM_PHY_ONFI_NVDDR2: Unhandled event specified!");
		}

		if (LB_remaining_enabled()) predict_lb_finish(*dieBKE, chipBKE->Last_transfer_finish_time);
		if (is_array_read(dieBKE->ActiveCommand->CommandCode)) {
			dieBKE->PACS_read_start = chipBKE->Last_transfer_finish_time;
			if (pacs) {
				const auto average_latency = targetChip->Get_average_read_latency(pacs->Adaptive_options().average_read_latency);
				dieBKE->PACS_average_read_finish = dieBKE->PACS_read_start + average_latency;
			}
		}
		target_channel->SetStatus(BusChannelStatus::BUSY, targetChip);
	}

	void NVM_PHY_ONFI_NVDDR2::Change_memory_status_preconditioning(const NVM::NVM_Memory_Address* address, const void* status_info)
	{
		channels[((NVM::FlashMemory::Physical_Page_Address*)address)->ChannelID]->Chips[((NVM::FlashMemory::Physical_Page_Address*)address)->ChipID]->Change_memory_status_preconditioning(address, status_info);
	}

	void copy_read_data_to_transaction(NVM_Transaction_Flash_RD* read_transaction, NVM::FlashMemory::Flash_Command* command)
	{
		int i = 0;
		for (auto &address : command->Address) {
			if (address.PlaneID == read_transaction->Address.PlaneID && command->Meta_data[i].LPA != NO_LPA) {
				read_transaction->LPA = command->Meta_data[i].LPA;
			}
			i++;
		}
	}

	void NVM_PHY_ONFI_NVDDR2::Execute_simulator_event(MQSimEngine::Sim_Event* ev)
	{
		DieBookKeepingEntry* dieBKE = (DieBookKeepingEntry*)ev->Parameters;
		flash_channel_ID_type channel_id = dieBKE->ActiveTransactions.front()->Address.ChannelID;
		ONFI_Channel_NVDDR2* targetChannel = channels[channel_id];
		NVM::FlashMemory::Flash_Chip* targetChip = targetChannel->Chips[dieBKE->ActiveTransactions.front()->Address.ChipID];
		ChipBookKeepingEntry *chipBKE = &bookKeepingTable[channel_id][targetChip->ChipID];
		const auto capture_array_execution = [&]() {
			const auto now = Simulator->Time();
			if (targetChip->Has_dynamic_temperature()) {
				if (LB_remaining_enabled()) predict_lb_finish(*dieBKE, now);
				const auto finish = now + dieBKE->ActiveCommand->Execution_time;
				if (dieBKE->Expected_finish_time != finish) {
					dieBKE->Expected_finish_time = finish;
					chipBKE->Expected_command_exec_finish_time = finish;
					for (unsigned int die = 0; die < die_no_per_chip; ++die) {
						const auto& entry = chipBKE->Die_book_keeping_records[die];
						if (!entry.Free) {
							chipBKE->Expected_command_exec_finish_time = std::max(chipBKE->Expected_command_exec_finish_time, entry.Expected_finish_time);
						}
					}
				}
			}
			for (auto* transaction : dieBKE->ActiveTransactions) {
				transaction->STAT_execution_time = dieBKE->Expected_finish_time - now;
			}
		};

		switch ((NVDDR2_SimEventType)ev->Type) {
			case NVDDR2_SimEventType::READ_CMD_ADDR_TRANSFERRED:
				//DEBUG2("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << dieBKE->ActiveTransactions.front()->Address.DieID << ": READ_CMD_ADDR_TRANSFERRED ")
				targetChip->EndCMDXfer(dieBKE->ActiveCommand);
				capture_array_execution();
				chipBKE->OngoingDieCMDTransfers.pop();
				chipBKE->No_of_active_dies++;
				if (chipBKE->OngoingDieCMDTransfers.size() > 0) {
					perform_interleaved_cmd_data_transfer(targetChip, chipBKE->OngoingDieCMDTransfers.front());
					return;
				} else {
					chipBKE->Status = ChipStatus::READING;
					targetChannel->SetStatus(BusChannelStatus::IDLE, targetChip);
				}
				break;
			case NVDDR2_SimEventType::ERASE_SETUP_COMPLETED:
				//DEBUG2("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << dieBKE->ActiveTransactions.front()->Address.DieID << ": ERASE_SETUP_COMPLETED ")
				targetChip->EndCMDXfer(dieBKE->ActiveCommand);
				capture_array_execution();
				chipBKE->OngoingDieCMDTransfers.pop();
				chipBKE->No_of_active_dies++;
				if (chipBKE->OngoingDieCMDTransfers.size() > 0) {
					perform_interleaved_cmd_data_transfer(targetChip, chipBKE->OngoingDieCMDTransfers.front());
					return;
				} else {
					chipBKE->Status = ChipStatus::ERASING;
					targetChannel->SetStatus(BusChannelStatus::IDLE, targetChip);
				}
				break;
			case NVDDR2_SimEventType::PROGRAM_CMD_ADDR_DATA_TRANSFERRED:
			case NVDDR2_SimEventType::PROGRAM_COPYBACK_CMD_ADDR_TRANSFERRED:
				//DEBUG2("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << dieBKE->ActiveTransactions.front()->Address.DieID <<  ": PROGRAM_CMD_ADDR_DATA_TRANSFERRED " )
				if (pacs && pacs->Uses_online_program_profiling() && dieBKE->ActiveCommand->CommandCode == CMD_PROGRAM_PAGE
					&& chipBKE->No_of_active_dies == 0
					&& chipBKE->OngoingDieCMDTransfers.size() == 1 && !chipBKE->HasSuspend && !dieBKE->Suspended) {
					// NAND begins executing at the end of the command and data transfer.
					dieBKE->Program_observation_start = Simulator->Time();
				}
				targetChip->EndCMDDataInXfer(dieBKE->ActiveCommand);
				capture_array_execution();
				chipBKE->OngoingDieCMDTransfers.pop();
				chipBKE->No_of_active_dies++;
				if (chipBKE->OngoingDieCMDTransfers.size() > 0)
				{
					perform_interleaved_cmd_data_transfer(targetChip, chipBKE->OngoingDieCMDTransfers.front());
					return;
				} else {
					chipBKE->Status = ChipStatus::WRITING;
					targetChannel->SetStatus(BusChannelStatus::IDLE, targetChip);
				}
				break;
			case NVDDR2_SimEventType::READ_DATA_TRANSFERRED: {
				//DEBUG2("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << dieBKE->ActiveTransactions.front()->Address.DieID << ": READ_DATA_TRANSFERRED ")
				auto* read = static_cast<NVM_Transaction_Flash_RD*>(dieBKE->ActiveTransfer);
				const auto* related_write = read->RelatedWrite;
				const auto write_channel = related_write && (read->Source == Transaction_Source_Type::USERIO
					|| read->Source == Transaction_Source_Type::CACHE) ? related_write->Address.ChannelID : channel_id;
				targetChip->EndDataOutXfer(dieBKE->ActiveCommand);
				copy_read_data_to_transaction(read, dieBKE->ActiveCommand);
				if (workload_intensity_stats && is_host_read(*read)) {
					const auto& address = read->Address;
					read->UserIORequest->NAND_read_dies.push_back(
						(std::size_t(address.ChannelID) * chip_no_per_channel + address.ChipID) * die_no_per_chip + address.DieID);
				}
	#if 0
				if (tr->ExecutionMode != ExecutionModeType::COPYBACK)
	#endif
				broadcastTransactionServicedSignal(dieBKE->ActiveTransfer);			//handle_transaction_serviced_signal_from_PHY

				for (std::list<NVM_Transaction_Flash*>::iterator it = dieBKE->ActiveTransactions.begin();
					it != dieBKE->ActiveTransactions.end(); it++) {
					if ((*it) == dieBKE->ActiveTransfer) {
						dieBKE->ActiveTransactions.erase(it);
						break;
					}
				}
				dieBKE->ActiveTransfer = NULL;
				if (dieBKE->ActiveTransactions.size() == 0) {
					dieBKE->ClearCommand();
				}

				chipBKE->WaitingReadTXCount--;
				if (chipBKE->No_of_active_dies == 0) {
					if (chipBKE->WaitingReadTXCount == 0) {
						chipBKE->Status = ChipStatus::IDLE;
					} else {
						chipBKE->Status = ChipStatus::WAIT_FOR_DATA_OUT;
					}
				}
				if (chipBKE->Status == ChipStatus::IDLE) {
					if (dieBKE->Suspended) {
						send_resume_command_to_chip(targetChip, chipBKE);
					}
				}
				targetChannel->SetStatus(BusChannelStatus::IDLE, targetChip);
				// An update read can unblock a NAND write on another idle channel.
				if (write_channel != channel_id && channels[write_channel]->GetStatus() == BusChannelStatus::IDLE) {
					broadcastChannelIdleSignal(write_channel);
				}
				break;
			}
			default:
				PRINT_ERROR("Unknown simulation event specified for NVM_PHY_ONFI_NVDDR2!")
		}

		/* Copyback requests are prioritized over other type of requests since they need very short transfer time.
		In addition, they are just used for GC purpose. */
		if (WaitingCopybackWrites[channel_id].size() > 0) {
			DieBookKeepingEntry* waitingBKE = WaitingCopybackWrites[channel_id].front();
			targetChip = channels[channel_id]->Chips[waitingBKE->ActiveTransactions.front()->Address.ChipID];
			ChipBookKeepingEntry* waitingChipBKE = &bookKeepingTable[channel_id][targetChip->ChipID];
			if (waitingBKE->ActiveTransactions.size() > 1) {
				Stats::IssuedMultiplaneCopybackProgramCMD++;
				waitingBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE;
			} else {
				Stats::IssuedCopybackProgramCMD++;
				waitingBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_COPYBACK;
			}
			targetChip->StartCMDXfer();
			waitingChipBKE->Status = ChipStatus::CMD_IN;
			waitingChipBKE->Last_transfer_finish_time = Simulator->Time() + this->channels[channel_id]->ProgramCommandTime[waitingBKE->ActiveTransactions.size()];
			waitingBKE->PACS_program_start = waitingChipBKE->Last_transfer_finish_time;
			if (LB_remaining_enabled()) predict_lb_finish(*waitingBKE, waitingChipBKE->Last_transfer_finish_time);
			Simulator->Register_sim_event(Simulator->Time() + this->channels[channel_id]->ProgramCommandTime[waitingBKE->ActiveTransactions.size()],
				this, waitingBKE, (int)NVDDR2_SimEventType::PROGRAM_COPYBACK_CMD_ADDR_TRANSFERRED);
			waitingChipBKE->OngoingDieCMDTransfers.push(waitingBKE);

			waitingBKE->Expected_finish_time = Simulator->Time() + this->channels[channel_id]->ProgramCommandTime[waitingBKE->ActiveTransactions.size()]
				+ targetChip->Get_command_execution_latency(*waitingBKE->ActiveCommand);
			if (waitingChipBKE->Expected_command_exec_finish_time < waitingBKE->Expected_finish_time) {
				waitingChipBKE->Expected_command_exec_finish_time = waitingBKE->Expected_finish_time;
			}

			WaitingCopybackWrites[channel_id].pop_front();
			channels[channel_id]->SetStatus(BusChannelStatus::BUSY, targetChip);

			return;
		} else if (WaitingMappingRead_TX[channel_id].size() > 0) {
			NVM_Transaction_Flash_RD* waitingTR = (NVM_Transaction_Flash_RD*)WaitingMappingRead_TX[channel_id].front();
			WaitingMappingRead_TX[channel_id].pop_front();
			transfer_read_data_from_chip(&bookKeepingTable[channel_id][waitingTR->Address.ChipID],
				&(bookKeepingTable[channel_id][waitingTR->Address.ChipID].Die_book_keeping_records[waitingTR->Address.DieID]), waitingTR);

			return;
		} else if (WaitingReadTX[channel_id].size() > 0) {
			NVM_Transaction_Flash_RD* waitingTR = (NVM_Transaction_Flash_RD*)WaitingReadTX[channel_id].front();
			WaitingReadTX[channel_id].pop_front();
			transfer_read_data_from_chip(&bookKeepingTable[channel_id][waitingTR->Address.ChipID],
				&(bookKeepingTable[channel_id][waitingTR->Address.ChipID].Die_book_keeping_records[waitingTR->Address.DieID]), waitingTR);

			return;
		} else if (WaitingGCRead_TX[channel_id].size() > 0) {
			NVM_Transaction_Flash_RD* waitingTR = (NVM_Transaction_Flash_RD*)WaitingGCRead_TX[channel_id].front();
			WaitingGCRead_TX[channel_id].pop_front();
			transfer_read_data_from_chip(&bookKeepingTable[channel_id][waitingTR->Address.ChipID],
				&(bookKeepingTable[channel_id][waitingTR->Address.ChipID].Die_book_keeping_records[waitingTR->Address.DieID]), waitingTR);
			return;
		}

		//If the execution reaches here, then the bus channel became idle
		broadcastChannelIdleSignal(channel_id);			//handle_channel_idle_signal
	}

	inline void NVM_PHY_ONFI_NVDDR2::handle_ready_signal_from_chip(NVM::FlashMemory::Flash_Chip* chip, NVM::FlashMemory::Flash_Command* command)
	{
		ChipBookKeepingEntry *chipBKE = &_my_instance->bookKeepingTable[chip->ChannelID][chip->ChipID];
		DieBookKeepingEntry *dieBKE = &(chipBKE->Die_book_keeping_records[command->Address[0].DieID]);
		dieBKE->LB_predicted_finish = T0;
		if (is_array_read(command->CommandCode)) {
			// The ready signal ends the array phase even if its estimated latency was longer.
			dieBKE->PACS_average_read_finish = T0;
		}

		switch (command->CommandCode)
		{
		case CMD_READ_PAGE:
		case CMD_READ_PAGE_MULTIPLANE:
			DEBUG("Chip " << chip->ChannelID << ", " << chip->ChipID << ": finished  read command")
			chipBKE->No_of_active_dies--;
			if (chipBKE->No_of_active_dies == 0)//After finishing the last command, the chip state is changed
				chipBKE->Status = ChipStatus::WAIT_FOR_DATA_OUT;

			for (std::list<NVM_Transaction_Flash*>::iterator it = dieBKE->ActiveTransactions.begin();
				it != dieBKE->ActiveTransactions.end(); it++)
			{
				chipBKE->WaitingReadTXCount++;
				if (_my_instance->channels[chip->ChannelID]->GetStatus() == BusChannelStatus::IDLE)
					_my_instance->transfer_read_data_from_chip(chipBKE, dieBKE, (*it));
				else
				{
					switch (dieBKE->ActiveTransactions.front()->Source)
					{
					case Transaction_Source_Type::CACHE:
					case Transaction_Source_Type::USERIO:
						_my_instance->WaitingReadTX[chip->ChannelID].push_back((*it));
						break;
					case Transaction_Source_Type::GC_WL:
					case Transaction_Source_Type::HSAP_REWRITE:
						_my_instance->WaitingGCRead_TX[chip->ChannelID].push_back((*it));
						break;
					case Transaction_Source_Type::MAPPING:
						_my_instance->WaitingMappingRead_TX[chip->ChannelID].push_back((*it));
						break;
					}
				}
			}
			break;
		case CMD_READ_PAGE_COPYBACK:
		case CMD_READ_PAGE_COPYBACK_MULTIPLANE:
			chipBKE->No_of_active_dies--;
			if (chipBKE->No_of_active_dies == 0)
				chipBKE->Status = ChipStatus::WAIT_FOR_COPYBACK_CMD;
			if (_my_instance->channels[chip->ChannelID]->GetStatus() == BusChannelStatus::IDLE)
			{
				if (dieBKE->ActiveTransactions.size() > 1)
				{
					Stats::IssuedMultiplaneCopybackProgramCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE;
				}
				else
				{
					Stats::IssuedCopybackProgramCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_COPYBACK;
				}

				for (std::list<NVM_Transaction_Flash*>::iterator it = dieBKE->ActiveTransactions.begin();
					it != dieBKE->ActiveTransactions.end(); it++)
				{
					(*it)->STAT_transfer_time += _my_instance->channels[chip->ChannelID]->ProgramCommandTime[dieBKE->ActiveTransactions.size()];
				}
				chip->StartCMDXfer();
				chipBKE->Status = ChipStatus::CMD_IN;
				chipBKE->Last_transfer_finish_time = Simulator->Time() + _my_instance->channels[chip->ChannelID]->ProgramCommandTime[dieBKE->ActiveTransactions.size()];
				dieBKE->PACS_program_start = chipBKE->Last_transfer_finish_time;
				if (_my_instance->LB_remaining_enabled()) _my_instance->predict_lb_finish(*dieBKE, chipBKE->Last_transfer_finish_time);
				Simulator->Register_sim_event(Simulator->Time() + _my_instance->channels[chip->ChannelID]->ProgramCommandTime[dieBKE->ActiveTransactions.size()],
					_my_instance, dieBKE, (int)NVDDR2_SimEventType::PROGRAM_COPYBACK_CMD_ADDR_TRANSFERRED);
				chipBKE->OngoingDieCMDTransfers.push(dieBKE);
				_my_instance->channels[chip->ChannelID]->SetStatus(BusChannelStatus::BUSY, chip);

				dieBKE->Expected_finish_time = Simulator->Time() + _my_instance->channels[chip->ChannelID]->ProgramCommandTime[dieBKE->ActiveTransactions.size()]
					+ chip->Get_command_execution_latency(*dieBKE->ActiveCommand);
				if (chipBKE->Expected_command_exec_finish_time < dieBKE->Expected_finish_time)
					chipBKE->Expected_command_exec_finish_time = dieBKE->Expected_finish_time;
#if 0	
				//Copyback data should be read out in order to get rid of bit error propagation
				Simulator->RegisterEvent(Simulator->Time() + channels[targetChip->ChannelID]->ProgramCommandTime + NVDDR2DataOutTransferTime(targetTransaction->SizeInByte, channels[targetChip->ChannelID]),
					this, targetTransaction, (int)NVDDR2_SimEventType::READ_DATA_TRANSFERRED);
				targetTransaction->STAT_TransferTime += NVDDR2DataOutTransferTime(targetTransaction->SizeInByte, channels[targetChip->ChannelID]);
#endif
			}
			else _my_instance->WaitingCopybackWrites->push_back(dieBKE);
			break;
		case CMD_PROGRAM_PAGE:
		case CMD_PROGRAM_PAGE_MULTIPLANE:
		case CMD_PROGRAM_PAGE_COPYBACK:
		case CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE:
		{
			DEBUG("Chip " << chip->ChannelID << ", " << chip->ChipID << ": finished program command")
			if (chip->Has_dynamic_temperature()) {
				for (const auto& address : command->Address) dieBKE->Refresh_temperature_read(*chip, address);
			}

			if (auto* pacs = _my_instance->Get_pacs()) {
				if (pacs->Uses_online_program_profiling()) {
					const auto& address = command->Address.front();
					// A multi-plane ready signal gives the maximum time and cannot identify individual page timings.
					const auto start = command->Address.size() == 1 ? dieBKE->Program_observation_start : INVALID_TIME;
					pacs->Observe_program(address, chip->Get_page_type(address.PageID), start, Simulator->Time());
				}
				for (const auto* transaction : dieBKE->ActiveTransactions) {
					pacs->Complete_program(transaction->Address);
					if (pacs->Adaptive_options().enabled && transaction->Source == Transaction_Source_Type::USERIO && transaction->UserIORequest) {
						pacs->Observe_request_page_completion(transaction->UserIORequest, Simulator->Time());
					}
				}
			}

			/**/	//chipBKE->SuspendLock = true;

			int i = 0;
			for (std::list<NVM_Transaction_Flash*>::iterator it = dieBKE->ActiveTransactions.begin();
				it != dieBKE->ActiveTransactions.end(); it++, i++)
			{
				((NVM_Transaction_Flash_WR*)(*it))->Content = command->Meta_data[i].LPA;

				_my_instance->broadcastTransactionServicedSignal(*it);		//handle_transaction_serviced_signal_from_PHY
			}

			/**/	//chipBKE->SuspendLock = false;

			dieBKE->ActiveTransactions.clear();
			dieBKE->ClearCommand();

			chipBKE->No_of_active_dies--;
			if (chipBKE->No_of_active_dies == 0 && chipBKE->WaitingReadTXCount == 0)
				chipBKE->Status = ChipStatus::IDLE;
			//Since the time required to send the resume command is very small, we ignore it
			if (chipBKE->Status == ChipStatus::IDLE)
				if (chipBKE->HasSuspend)
					_my_instance->send_resume_command_to_chip(chip, chipBKE);
			break;
		}
		case CMD_ERASE_BLOCK:
		case CMD_ERASE_BLOCK_MULTIPLANE:
			DEBUG("Chip " << chip->ChannelID << ", " << chip->ChipID << ": finished erase command")
			for (std::list<NVM_Transaction_Flash*>::iterator it = dieBKE->ActiveTransactions.begin();
				it != dieBKE->ActiveTransactions.end(); it++)
				_my_instance->broadcastTransactionServicedSignal(*it);			//handle_transaction_serviced_signal_from_PHY
			dieBKE->ActiveTransactions.clear();
			dieBKE->ClearCommand();

			chipBKE->No_of_active_dies--;
			if (chipBKE->No_of_active_dies == 0 && chipBKE->WaitingReadTXCount == 0)
				chipBKE->Status = ChipStatus::IDLE;
			//Since the time required to send the resume command is very small, we ignore it
			if (chipBKE->Status == ChipStatus::IDLE)
				if (chipBKE->HasSuspend)
					_my_instance->send_resume_command_to_chip(chip, chipBKE);
			break;
		default:
			break;
		}

		if (_my_instance->channels[chip->ChannelID]->GetStatus() == BusChannelStatus::IDLE)
			_my_instance->broadcastChannelIdleSignal(chip->ChannelID);		//handle_channel_idle_signal
		else if (chipBKE->Status == ChipStatus::IDLE)
			_my_instance->broadcastChipIdleSignal(chip);		//handle_chip_idle_signal
	}

	inline void NVM_PHY_ONFI_NVDDR2::transfer_read_data_from_chip(ChipBookKeepingEntry* chipBKE, DieBookKeepingEntry* dieBKE, NVM_Transaction_Flash* tr)
	{
		//DEBUG2("Chip " << tr->Address.ChannelID << ", " << tr->Address.ChipID << ": transfer read data started for LPA: " << tr->LPA)
		dieBKE->ActiveTransfer = tr;
		channels[tr->Address.ChannelID]->Chips[tr->Address.ChipID]->StartDataOutXfer();
		chipBKE->Status = ChipStatus::DATA_OUT;
		chipBKE->Last_transfer_finish_time = Simulator->Time() + NVDDR2DataOutTransferTime(tr->Data_and_metadata_size_in_byte, channels[tr->Address.ChannelID]);
		Simulator->Register_sim_event(chipBKE->Last_transfer_finish_time,
			this, dieBKE, (int)NVDDR2_SimEventType::READ_DATA_TRANSFERRED);

		tr->STAT_transfer_time += NVDDR2DataOutTransferTime(tr->Data_and_metadata_size_in_byte, channels[tr->Address.ChannelID]);
		channels[tr->Address.ChannelID]->SetStatus(BusChannelStatus::BUSY, channels[tr->Address.ChannelID]->Chips[tr->Address.ChipID]);
	}

	void NVM_PHY_ONFI_NVDDR2::perform_interleaved_cmd_data_transfer(NVM::FlashMemory::Flash_Chip* chip, DieBookKeepingEntry* bookKeepingEntry)
	{
		ONFI_Channel_NVDDR2* target_channel = channels[bookKeepingEntry->ActiveTransactions.front()->Address.ChannelID];
		/*if (target_channel->Status == BusChannelStatus::BUSY)
			PRINT_ERROR("Requesting communication on a busy bus!")*/

		switch (bookKeepingEntry->ActiveTransactions.front()->Type)
		{
			case Transaction_Type::READ:
				chip->StartCMDXfer();
				bookKeepingTable[chip->ChannelID][chip->ChipID].Status = ChipStatus::CMD_IN;
				Simulator->Register_sim_event(Simulator->Time() + bookKeepingEntry->DieInterleavedTime,
					this, bookKeepingEntry, (int)NVDDR2_SimEventType::READ_CMD_ADDR_TRANSFERRED);
				break;
			case Transaction_Type::WRITE:
				if (((NVM_Transaction_Flash_WR*)bookKeepingEntry->ActiveTransactions.front())->RelatedRead == NULL) {
					chip->StartCMDDataInXfer();
					bookKeepingTable[chip->ChannelID][chip->ChipID].Status = ChipStatus::CMD_DATA_IN;
					Simulator->Register_sim_event(Simulator->Time() + bookKeepingEntry->DieInterleavedTime,
						this, bookKeepingEntry, (int)NVDDR2_SimEventType::PROGRAM_CMD_ADDR_DATA_TRANSFERRED);
				} else {
					chip->StartCMDXfer();
					bookKeepingTable[chip->ChannelID][chip->ChipID].Status = ChipStatus::CMD_IN;
					Simulator->Register_sim_event(Simulator->Time() + bookKeepingEntry->DieInterleavedTime, this,
						bookKeepingEntry, (int)NVDDR2_SimEventType::READ_CMD_ADDR_TRANSFERRED);
				}
				break;
			case Transaction_Type::ERASE:
				chip->StartCMDXfer();
				bookKeepingTable[chip->ChannelID][chip->ChipID].Status = ChipStatus::CMD_IN;
				Simulator->Register_sim_event(Simulator->Time() + bookKeepingEntry->DieInterleavedTime,
					this, bookKeepingEntry, (int)NVDDR2_SimEventType::ERASE_SETUP_COMPLETED);
				break;
			default:
				PRINT_ERROR("NVMController_NVDDR2: Uknown flash transaction type!")
		}
		target_channel->SetStatus(BusChannelStatus::BUSY, chip);
	}

	inline void NVM_PHY_ONFI_NVDDR2::send_resume_command_to_chip(NVM::FlashMemory::Flash_Chip* chip, ChipBookKeepingEntry* chipBKE)
	{
		//DEBUG2("Chip " << chip->ChannelID << ", " << chip->ChipID << ": resume command " )
		for (unsigned int i = 0; i < die_no_per_chip; i++) {
			DieBookKeepingEntry *dieBKE = &chipBKE->Die_book_keeping_records[i];
			//Since the time required to send the resume command is very small, MQSim ignores it to simplify the simulation
			dieBKE->PrepareResume();
			chipBKE->PrepareResume();
			chip->Resume(dieBKE->ActiveCommand->Address[0].DieID);
			switch (dieBKE->ActiveCommand->CommandCode) {
				case CMD_READ_PAGE:
				case CMD_READ_PAGE_MULTIPLANE:
				case CMD_READ_PAGE_COPYBACK:
				case CMD_READ_PAGE_COPYBACK_MULTIPLANE:
					chipBKE->Status = ChipStatus::READING;
					break;
				case CMD_PROGRAM_PAGE:
				case CMD_PROGRAM_PAGE_MULTIPLANE:
				case CMD_PROGRAM_PAGE_COPYBACK:
				case CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE:
					chipBKE->Status = ChipStatus::WRITING;
					break;
				case CMD_ERASE_BLOCK:
				case CMD_ERASE_BLOCK_MULTIPLANE:
					chipBKE->Status = ChipStatus::ERASING;
					break;
			}

		}
	}
}
