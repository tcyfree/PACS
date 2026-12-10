#include "../../sim/Sim_Defs.h"
#include "../../sim/Engine.h"
#include "Flash_Chip.h"


namespace NVM
{
	namespace FlashMemory
	{
		Flash_Chip::Flash_Chip(const sim_object_id_type& id, flash_channel_ID_type channelID, flash_chip_ID_type localChipID,
			Flash_Technology_Type flash_technology, 
			unsigned int dieNo, unsigned int PlaneNoPerDie, unsigned int Block_no_per_plane, unsigned int Page_no_per_block,
			sim_time_type* readLatency, sim_time_type* programLatency, const std::vector<sim_time_type>& wordlineProgramLatencies, sim_time_type eraseLatency,
			sim_time_type suspendProgramLatency, sim_time_type suspendEraseLatency,
			sim_time_type commProtocolDelayRead, sim_time_type commProtocolDelayWrite, sim_time_type commProtocolDelayErase)
			: NVM_Chip(id), ChannelID(channelID), ChipID(localChipID), flash_technology(flash_technology),
			status(Internal_Status::IDLE), die_no(dieNo), plane_no_in_die(PlaneNoPerDie), block_no_in_plane(Block_no_per_plane), page_no_per_block(Page_no_per_block),
			_wordlineProgramLatencies(wordlineProgramLatencies),
			_RBSignalDelayRead(commProtocolDelayRead), _RBSignalDelayWrite(commProtocolDelayWrite), _RBSignalDelayErase(commProtocolDelayErase),
			lastTransferStart(INVALID_TIME), executionStartTime(INVALID_TIME), expectedFinishTime(INVALID_TIME),
			STAT_readCount(0), STAT_progamCount(0), STAT_eraseCount(0),
			STAT_totalSuspensionCount(0), STAT_totalResumeCount(0),
			STAT_totalExecTime(0), STAT_totalXferTime(0), STAT_totalOverlappedXferExecTime(0)
		{
			int bits_per_cell = static_cast<int>(flash_technology);
			_readLatency = new sim_time_type[bits_per_cell];
			_programLatency = new sim_time_type[bits_per_cell];
			for (int i = 0; i < bits_per_cell; i++) {
				_readLatency[i] = readLatency[i];
				_programLatency[i] = programLatency[i];
			}
			_eraseLatency = eraseLatency;
			_suspendProgramLatency = suspendProgramLatency;
			_suspendEraseLatency = suspendEraseLatency;
			idleDieNo = dieNo;
			Dies = new Die*[dieNo];
			for (unsigned int dieID = 0; dieID < dieNo; dieID++) {
				Dies[dieID] = new Die(PlaneNoPerDie, Block_no_per_plane, Page_no_per_block);
			}
		}

		Flash_Chip::~Flash_Chip()
		{
			for (unsigned int dieID = 0; dieID < die_no; dieID++) {
				delete Dies[dieID];
			}
			delete[] Dies;
			delete[] _readLatency;
			delete[] _programLatency;
		}

		void Flash_Chip::Connect_to_chip_ready_signal(ChipReadySignalHandlerType function)		
		{
			connectedReadyHandlers.push_back(function);
		}

		void Flash_Chip::Set_temperature_manager(const std::shared_ptr<Temperature_Manager>& manager,
			std::function<bool(const Physical_Page_Address&)> is_valid)
		{
			temperature_manager = manager;
			page_is_valid = std::move(is_valid);
			page_program_temperatures.assign(std::size_t(die_no) * plane_no_in_die * block_no_in_plane * page_no_per_block,
				Nand_Temperature::Unset);
		}

		Nand_Temperature Flash_Chip::Current_temperature() const
		{
			return temperature_manager->Temperature_in_phase(temperature_manager->Phase_at(Simulator->Time()));
		}

		std::size_t Flash_Chip::Page_index(const Physical_Page_Address& address) const
		{
			const auto plane = std::size_t(address.DieID) * plane_no_in_die + address.PlaneID;
			return (plane * block_no_in_plane + address.BlockID) * page_no_per_block + address.PageID;
		}
		
		void Flash_Chip::Start_simulation()
		{
		}

		void Flash_Chip::Validate_simulation_config()
		{
			if (Dies == NULL || die_no == 0) {
				PRINT_ERROR("Flash chip " << ID() << ": has no dies!")
			}

			for (unsigned int i = 0; i < die_no; i++) {
				if (Dies[i]->Planes == NULL) {
					PRINT_ERROR("Flash chip" << ID() << ": die (" + ID() + ") has no planes!")
				}
			}
		}
		
		void Flash_Chip::Change_memory_status_preconditioning(const NVM_Memory_Address* address, const void* status_info)
		{
			Physical_Page_Address* flash_address = (Physical_Page_Address*)address;
			Dies[flash_address->DieID]->Planes[flash_address->PlaneID]->Blocks[flash_address->BlockID]->Pages[flash_address->PageID].Metadata.LPA = *(LPA_type*)status_info;
			if (dlv_media) dlv_media->Record_program(*flash_address, 0, true);
			if (temperature_manager) {
				set_page_program_temperature(*flash_address, temperature_manager->Initial_temperature());
			}
		}

		void Flash_Chip::Initialize_unmapped_read_page(const Physical_Page_Address& address, LPA_type lpa)
		{
			Set_metadata(address.DieID, address.PlaneID, address.BlockID, address.PageID, lpa);
			if (dlv_media) dlv_media->Record_program(address, Simulator->Time(), true);
			if (temperature_manager) {
				set_page_program_temperature(address, temperature_manager->Is_fixed()
					? Current_temperature() : temperature_manager->Initial_temperature());
			}
		}

		void Flash_Chip::set_page_program_temperature(const Physical_Page_Address& address, Nand_Temperature temperature)
		{
			auto& previous = page_program_temperatures[Page_index(address)];
			if (page_is_valid && page_is_valid(address)) {
				temperature_manager->Update_valid_pages(Simulator->Time(), previous, temperature);
			}
			previous = temperature;
		}

		void Flash_Chip::Invalidate_programmed_page(const Physical_Page_Address& address)
		{
			// Preserve the PT for reads already queued to this physical page.
			temperature_manager->Update_valid_pages(Simulator->Time(), page_program_temperatures[Page_index(address)],
				Nand_Temperature::Unset);
		}

		/*Inconsistency*/void Flash_Chip::Change_fake_memory_status_preconditioning(const NVM_Memory_Address* address, const void* status_info)
		{
			Physical_Page_Address* flash_address = (Physical_Page_Address*)address;
			Dies[flash_address->DieID]->Planes[flash_address->PlaneID]->Blocks[flash_address->BlockID]->Pages[flash_address->PageID].Fake_Metadata.LPA = *(LPA_type*)status_info;
		}
		
		void Flash_Chip::Setup_triggers()
		{
			MQSimEngine::Sim_Object::Setup_triggers();
		}
		
		void Flash_Chip::Execute_simulator_event(MQSimEngine::Sim_Event* ev)
		{
			Chip_Sim_Event_Type eventType = (Chip_Sim_Event_Type)ev->Type;
			Flash_Command* command = (Flash_Command*)ev->Parameters;

			switch (eventType) {
				case Chip_Sim_Event_Type::COMMAND_FINISHED:
					finish_command_execution(command);
					break;
			}
		}

		LPA_type Flash_Chip::Get_metadata(flash_die_ID_type die_id, flash_plane_ID_type plane_id, flash_block_ID_type block_id, flash_page_ID_type page_id)//A simplification to decrease the complexity of GC execution! The GC unit may need to know the metadata of a page to decide if a page is valid or invalid. 
		{
			Page* page = &(Dies[die_id]->Planes[plane_id]->Blocks[block_id]->Pages[page_id]);
			return Dies[die_id]->Planes[plane_id]->Blocks[block_id]->Pages[page_id].Metadata.LPA;
		}

		void Flash_Chip::Set_metadata(flash_die_ID_type die_id, flash_plane_ID_type plane_id, flash_block_ID_type block_id, flash_page_ID_type page_id, LPA_type LPA)//A simplification to decrease the complexity of GC execution! The GC unit may need to know the metadata of a page to decide if a page is valid or invalid. 
		{
			Dies[die_id]->Planes[plane_id]->Blocks[block_id]->Pages[page_id].Metadata.LPA = LPA;
		}
		
		/*Inconsistency*/LPA_type Flash_Chip::Get_fake_metadata(flash_die_ID_type die_id, flash_plane_ID_type plane_id, flash_block_ID_type block_id, flash_page_ID_type page_id)//A simplification to decrease the complexity of GC execution! The GC unit may need to know the metadata of a page to decide if a page is valid or invalid. 
		{
			Page* page = &(Dies[die_id]->Planes[plane_id]->Blocks[block_id]->Pages[page_id]);
			return Dies[die_id]->Planes[plane_id]->Blocks[block_id]->Pages[page_id].Fake_Metadata.LPA;
		}

		/**/
		unsigned int Flash_Chip::get_die_no_in_chip()
		{
			return die_no;
		}
		unsigned int Flash_Chip::get_plane_no_in_die()
		{
			return plane_no_in_die;
		}

		unsigned int Flash_Chip::get_block_no_in_plane()
		{
			return block_no_in_plane;
		}

		sim_time_type Flash_Chip::Get_die_program_time(flash_die_ID_type die_id, sim_time_type now) const
		{
			const auto* die = Dies[die_id];
			const auto is_program = [](const Flash_Command* command) {
				return command && (command->CommandCode == CMD_PROGRAM_PAGE || command->CommandCode == CMD_PROGRAM_PAGE_MULTIPLANE
					|| command->CommandCode == CMD_PROGRAM_PAGE_COPYBACK || command->CommandCode == CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE);
			};
			auto time = die->STAT_TotalProgramTime;
			if (is_program(die->CurrentCMD)) {
				const auto remaining = std::max(die->Expected_finish_time, now) - now;
				time += die->CurrentCMD->Execution_time - remaining;
			}
			if (is_program(die->SuspendedCMD)) {
				time += die->SuspendedCMD->Execution_time - die->RemainingSuspendedExecTime;
			}
			return time;
		}

		sim_time_type Flash_Chip::read_at_temperature(const Physical_Page_Address& address, Nand_Temperature pt, Nand_Temperature rt) const
		{
			// MQSim can read a newly mapped page before its first modeled program.
			if (pt == Nand_Temperature::Unset) pt = temperature_manager->Is_fixed() ? rt : temperature_manager->Initial_temperature();
			return formula_model->Read_time(address, pt, rt) + _RBSignalDelayRead;
		}

		sim_time_type Flash_Chip::Get_read_latency(const Physical_Page_Address& address, Nand_Temperature rt) const
		{
			return read_at_temperature(address, page_program_temperatures[Page_index(address)], rt);
		}

		sim_time_type Flash_Chip::Get_command_execution_latency(const Flash_Command& command) const
		{
			const auto phase = temperature_manager ? temperature_manager->Phase_at(Simulator->Time()) : 0;
			return command_execution_latency(command, phase, false);
		}

		sim_time_type Flash_Chip::Get_dlv_read_latency(const Physical_Page_Address& address) const
		{
			return dlv_media->Read_time(address, Get_read_latency(address), Simulator->Time(), nullptr, true);
		}

		sim_time_type Flash_Chip::Get_dlv_program_latency(const Physical_Page_Address& address, bool fast) const
		{
			const auto normal = get_base_program_time(address);
			return (fast ? DLV_Media::Fast_program_time(normal) : normal) + _RBSignalDelayWrite;
		}

		sim_time_type Flash_Chip::command_execution_latency(const Flash_Command& command, std::size_t phase, bool record_reads,
			DLV_Media::Read_Observation* observation) const
		{
			sim_time_type latency = 0;
			switch (command.CommandCode) {
				case CMD_READ_PAGE:
				case CMD_READ_PAGE_MULTIPLANE:
				case CMD_READ_PAGE_COPYBACK:
				case CMD_READ_PAGE_COPYBACK_MULTIPLANE:
					if (temperature_manager) {
						const auto rt = temperature_manager->Temperature_in_phase(phase);
						for (const auto& address : command.Address) {
							const auto pt = page_program_temperatures[Page_index(address)];
							if (record_reads) temperature_manager->Record_read(phase, pt);
								const auto read = read_at_temperature(address, pt, rt);
								latency = std::max(latency, dlv_media ? dlv_media->Read_time(address, read, Simulator->Time(), observation) : read);
						}
					} else {
							for (const auto& address : command.Address) {
								const auto read = Get_read_latency(address);
								latency = std::max(latency, dlv_media ? dlv_media->Read_time(address, read, Simulator->Time(), observation) : read);
							}
					}
					return latency;
				case CMD_PROGRAM_PAGE:
				case CMD_PROGRAM_PAGE_MULTIPLANE:
				case CMD_PROGRAM_PAGE_COPYBACK:
				case CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE:
					// A multi-plane command waits for its slowest plane.
					for (const auto& address : command.Address) latency = std::max(latency, get_program_time(address));
					return latency + _RBSignalDelayWrite;
				case CMD_ERASE_BLOCK:
				case CMD_ERASE_BLOCK_MULTIPLANE:
					if (!block_latency_profile) return _eraseLatency + _RBSignalDelayErase;
					for (const auto& address : command.Address) latency = std::max(latency, block_latency_profile->Erase_time(address));
					return latency + _RBSignalDelayErase;
				default:
					throw std::invalid_argument("Unsupported command for flash chip.");
			}
		}

		void Flash_Chip::start_command_execution(Flash_Command* command)
		{
			Die* targetDie = Dies[command->Address[0].DieID];

			//If this is a simple command (not multiplane) then there should be only one address
			if (command->Address.size() > 1
				&& (command->CommandCode == CMD_READ_PAGE
					|| command->CommandCode == CMD_PROGRAM_PAGE
					|| command->CommandCode == CMD_ERASE_BLOCK)) {
				PRINT_ERROR("Flash chip " << ID() << ": executing a flash operation on a busy die!")
			}

			const auto now = Simulator->Time();
			if (temperature_manager) command->Temperature_phase = temperature_manager->Phase_at(now);
			command->Execution_time = command_execution_latency(*command, command->Temperature_phase, true,
				dlv_media ? &command->DLV_read : nullptr);
			targetDie->Expected_finish_time = now + command->Execution_time;
			targetDie->CommandFinishEvent = Simulator->Register_sim_event(targetDie->Expected_finish_time,
				this, command, static_cast<int>(Chip_Sim_Event_Type::COMMAND_FINISHED));
			targetDie->CurrentCMD = command;
			targetDie->Status = DieStatus::BUSY;
			idleDieNo--;

			if (status == Internal_Status::IDLE) {
				executionStartTime = Simulator->Time();
				expectedFinishTime = targetDie->Expected_finish_time;
				status = Internal_Status::BUSY;
			}

			DEBUG("Command execution started on channel: " << this->ChannelID << " chip: " << this->ChipID)
		}

		void Flash_Chip::finish_command_execution(Flash_Command* command)
		{
			Die* targetDie = Dies[command->Address[0].DieID];

			const auto execution_time = command->Execution_time;
			targetDie->Expected_finish_time = INVALID_TIME;
			targetDie->CommandFinishEvent = NULL;
			targetDie->CurrentCMD = NULL;
			targetDie->Status = DieStatus::IDLE;
			this->idleDieNo++;
			if (idleDieNo == die_no) {
				this->status = Internal_Status::IDLE;
				STAT_totalExecTime += Simulator->Time() - executionStartTime;
				if (this->lastTransferStart != INVALID_TIME) {
					STAT_totalOverlappedXferExecTime += Simulator->Time() - lastTransferStart;
				}
			}

			switch (command->CommandCode)
			{
				case CMD_READ_PAGE:
				case CMD_READ_PAGE_MULTIPLANE:
				case CMD_READ_PAGE_COPYBACK:
				case CMD_READ_PAGE_COPYBACK_MULTIPLANE:
					targetDie->STAT_TotalReadTime += execution_time;
					if (dlv_media) dlv_media->Record_read(command->DLV_read);
					DEBUG("Channel " << this->ChannelID << " Chip " << this->ChipID << "- Finished executing read command")
					for (unsigned int planeCntr = 0; planeCntr < command->Address.size(); planeCntr++) {
						STAT_readCount++;
						targetDie->Planes[command->Address[planeCntr].PlaneID]->Read_count++;
						targetDie->Planes[command->Address[planeCntr].PlaneID]->Blocks[command->Address[planeCntr].BlockID]->Pages[command->Address[planeCntr].PageID].Read_metadata(command->Meta_data[planeCntr]);
					}
					break;
				case CMD_PROGRAM_PAGE:
				case CMD_PROGRAM_PAGE_MULTIPLANE:
				case CMD_PROGRAM_PAGE_COPYBACK:
				case CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE:
					targetDie->STAT_TotalProgramTime += execution_time;
					if (temperature_manager) {
						const auto pt = temperature_manager->Temperature_in_phase(command->Temperature_phase);
						for (const auto& address : command->Address) set_page_program_temperature(address, pt);
						temperature_manager->Record_program(command->Temperature_phase, command->Address.size());
					}
					DEBUG("Channel " << this->ChannelID << " Chip " << this->ChipID << "- Finished executing program command")
					for (unsigned int planeCntr = 0; planeCntr < command->Address.size(); planeCntr++) {
						STAT_progamCount++;
						if (dlv_media) dlv_media->Record_program(command->Address[planeCntr], Simulator->Time());
						targetDie->Planes[command->Address[planeCntr].PlaneID]->Progam_count++;
						targetDie->Planes[command->Address[planeCntr].PlaneID]->Blocks[command->Address[planeCntr].BlockID]->Pages[command->Address[planeCntr].PageID].Write_metadata(command->Meta_data[planeCntr]);
					}
					break;
				case CMD_ERASE_BLOCK:
				case CMD_ERASE_BLOCK_MULTIPLANE:
				{
					targetDie->STAT_TotalEraseTime += execution_time;
					for (unsigned int planeCntr = 0; planeCntr < command->Address.size(); planeCntr++) {
						STAT_eraseCount++;
							if (dlv_media) dlv_media->Record_erase(command->Address[planeCntr]);
						targetDie->Planes[command->Address[planeCntr].PlaneID]->Erase_count++;
						Block* targetBlock = targetDie->Planes[command->Address[planeCntr].PlaneID]->Blocks[command->Address[planeCntr].BlockID];
						if (temperature_manager) {
							const auto& address = command->Address[planeCntr];
							const auto first_page = Page_index(address) - address.PageID;
							std::fill_n(page_program_temperatures.begin() + first_page, page_no_per_block, Nand_Temperature::Unset);
						}
						for (unsigned int i = 0; i < page_no_per_block; i++) {
							//targetBlock->Pages[i].Metadata.SourceStreamID = NO_STREAM;
							//targetBlock->Pages[i].Metadata.Status = FREE_PAGE;
							targetBlock->Pages[i].Metadata.LPA = NO_LPA;
						}
					}
					break;
				}
				default:
					PRINT_ERROR("Flash chip " << ID() << ": unhandled flash command type!")
			}

			//In MQSim, flash chips always announce their status using the ready/busy signal; the controller does not issue a die status read command 
			broadcast_ready_signal(command);		//handle_ready_signal_from_chip
		}

		void Flash_Chip::broadcast_ready_signal(Flash_Command* command)
		{
			for (std::vector<ChipReadySignalHandlerType>::iterator it = connectedReadyHandlers.begin();
				it != connectedReadyHandlers.end(); it++) {
				(*it)(this, command);
			}
		}

		void Flash_Chip::Suspend(flash_die_ID_type dieID)
		{
			STAT_totalExecTime += Simulator->Time() - executionStartTime;

			Die* targetDie = Dies[dieID];
			if (targetDie->Suspended) {
				PRINT_ERROR("Flash chip" << ID() << ": suspending a previously suspended flash chip! This is illegal.")
			}

			/*if (targetDie->CurrentCMD & CMD_READ != 0)
			throw "Suspend is not supported for read operations!";*/

			targetDie->RemainingSuspendedExecTime = targetDie->Expected_finish_time - Simulator->Time();
			Simulator->Ignore_sim_event(targetDie->CommandFinishEvent);//The simulator engine should not execute the finish event for the suspended command
			targetDie->CommandFinishEvent = NULL;

			targetDie->SuspendedCMD = targetDie->CurrentCMD;
			targetDie->CurrentCMD = NULL;
			targetDie->Suspended = true;
			STAT_totalSuspensionCount++;

			targetDie->Status = DieStatus::IDLE;
			this->idleDieNo++;
			if (this->idleDieNo == die_no) {
				this->status = Internal_Status::IDLE;
			}

			executionStartTime = INVALID_TIME;
			expectedFinishTime = INVALID_TIME;
		}

		void Flash_Chip::Resume(flash_die_ID_type dieID)
		{
			Die* targetDie = Dies[dieID];
			if (!targetDie->Suspended) {
				PRINT_ERROR("Flash chip " << ID() << ": resume flash command is requested, but there is no suspended flash command!")
			}

			targetDie->CurrentCMD = targetDie->SuspendedCMD;
			targetDie->SuspendedCMD = NULL;
			targetDie->Suspended = false;
			STAT_totalResumeCount++;

			targetDie->Expected_finish_time = Simulator->Time() + targetDie->RemainingSuspendedExecTime;
			targetDie->CommandFinishEvent = Simulator->Register_sim_event(targetDie->Expected_finish_time,
				this, targetDie->CurrentCMD, static_cast<int>(Chip_Sim_Event_Type::COMMAND_FINISHED));
			if (targetDie->Expected_finish_time > this->expectedFinishTime) {
				this->expectedFinishTime = targetDie->Expected_finish_time;
			}

			targetDie->Status = DieStatus::BUSY;
			this->idleDieNo--;
			this->status = Internal_Status::BUSY;
			executionStartTime = Simulator->Time();
		}

		sim_time_type Flash_Chip::GetSuspendProgramTime()
		{
			return _suspendProgramLatency;
		}
	
		sim_time_type Flash_Chip::GetSuspendEraseTime()
		{
			return _suspendEraseLatency;
		}

		void Flash_Chip::Report_results_in_XML(std::string name_prefix, Utils::XmlWriter& xmlwriter)
		{
			std::string tmp = name_prefix;
			xmlwriter.Write_start_element_tag(tmp + ".FlashChips");

			std::string attr = "ID";
			std::string val = "@" + std::to_string(ChannelID) + "@" + std::to_string(ChipID);
			xmlwriter.Write_attribute_string_inline(attr, val);

			attr = "Fraction_of_Time_in_Execution";
			val = std::to_string(STAT_totalExecTime / double(Simulator->Time()));
			xmlwriter.Write_attribute_string_inline(attr, val);

			attr = "Fraction_of_Time_in_DataXfer";
			val = std::to_string(STAT_totalXferTime / double(Simulator->Time()));
			xmlwriter.Write_attribute_string_inline(attr, val);

			attr = "Fraction_of_Time_in_DataXfer_and_Execution";
			val = std::to_string(STAT_totalOverlappedXferExecTime / double(Simulator->Time()));
			xmlwriter.Write_attribute_string_inline(attr, val);

			attr = "Fraction_of_Time_Idle";
			val = std::to_string((Simulator->Time() - STAT_totalOverlappedXferExecTime - STAT_totalXferTime) / double(Simulator->Time()));
			xmlwriter.Write_attribute_string_inline(attr, val);
		
			xmlwriter.Write_end_element_tag();
		}
	}
}
