#ifndef FLASH_CHIP_H
#define FLASH_CHIP_H

#include <algorithm>
#include <functional>
#include <memory>
#include "../../sim/Sim_Defs.h"
#include "../../sim/Sim_Event.h"
#include "../../sim/Engine.h"
#include "../../sim/Sim_Reporter.h"
#include "../NVM_Chip.h"
#include "FlashTypes.h"
#include "Die.h"
#include "Flash_Command.h"
#include "Block_Latency_Profile.h"
#include "Wordline_Read_Latency_Profile.h"
#include "B47R_Latency_Model.h"
#include <vector>
#include <stdexcept>

namespace NVM
{
	namespace FlashMemory
	{
		class Flash_Chip : public NVM_Chip
		{
			enum class Internal_Status { IDLE, BUSY };
			enum class Chip_Sim_Event_Type { COMMAND_FINISHED };
		public:
			Flash_Chip(const sim_object_id_type&, flash_channel_ID_type channelID, flash_chip_ID_type localChipID,
				Flash_Technology_Type flash_technology, 
				unsigned int dieNo, unsigned int PlaneNoPerDie, unsigned int Block_no_per_plane, unsigned int Page_no_per_block,
				sim_time_type *readLatency, sim_time_type *programLatency, const std::vector<sim_time_type>& wordlineProgramLatencies, sim_time_type eraseLatency,
				sim_time_type suspendProgramLatency, sim_time_type suspendEraseLatency,
				sim_time_type commProtocolDelayRead = 20, sim_time_type commProtocolDelayWrite = 0, sim_time_type commProtocolDelayErase = 0);
			~Flash_Chip();
			flash_channel_ID_type ChannelID;
			flash_chip_ID_type ChipID;         //Flashchip position in its related channel

			void Set_block_latency_profile(const std::shared_ptr<const Block_Latency_Profile>& profile)
			{
				block_latency_profile = profile;
			}

			void Set_wordline_read_latency_profile(const std::shared_ptr<const Wordline_Read_Latency_Profile>& profile)
			{
				wordline_read_latency_profile = profile;
			}

			void Set_formula_model(const std::shared_ptr<const B47R_Latency_Model>& model)
			{
				formula_model = model;
			}
			void Set_dlv_media(const std::shared_ptr<DLV_Media>& model) { dlv_media = model; }
			sim_time_type Get_dlv_read_latency(const Physical_Page_Address& address) const;
			sim_time_type Get_dlv_program_latency(const Physical_Page_Address& address, bool fast) const;

			void Set_temperature_manager(const std::shared_ptr<Temperature_Manager>& manager,
				std::function<bool(const Physical_Page_Address&)> page_is_valid = {});
			bool Has_dynamic_temperature() const { return temperature_manager && !temperature_manager->Is_fixed(); }
			Nand_Temperature Current_temperature() const;
			std::size_t Page_index(const Physical_Page_Address& address) const;

			void StartCMDXfer()
			{
				this->lastTransferStart = Simulator->Time();
			}
			void StartCMDDataInXfer()
			{
				this->lastTransferStart = Simulator->Time();
			}
			void StartDataOutXfer()
			{
				this->lastTransferStart = Simulator->Time();
			}
			void EndCMDXfer(Flash_Command* command)//End transferring write data to the Flash chip
			{
				this->STAT_totalXferTime += (Simulator->Time() - this->lastTransferStart);
				if (this->idleDieNo != die_no)
					STAT_totalOverlappedXferExecTime += (Simulator->Time() - lastTransferStart);
				this->Dies[command->Address[0].DieID]->STAT_TotalXferTime += (Simulator->Time() - lastTransferStart);

				start_command_execution(command);

				this->lastTransferStart = INVALID_TIME;
			}
			void EndCMDDataInXfer(Flash_Command* command)//End transferring write data of a group of multi-plane transactions to the Flash chip
			{
				this->STAT_totalXferTime += (Simulator->Time() - this->lastTransferStart);
				if (this->idleDieNo != die_no)
					STAT_totalOverlappedXferExecTime += (Simulator->Time() - lastTransferStart);
				this->Dies[command->Address[0].DieID]->STAT_TotalXferTime += (Simulator->Time() - lastTransferStart);

				start_command_execution(command);

				this->lastTransferStart = INVALID_TIME;
			}
			void EndDataOutXfer(Flash_Command* command)
			{
				this->STAT_totalXferTime += (Simulator->Time() - this->lastTransferStart);
				if (this->idleDieNo != die_no)
					STAT_totalOverlappedXferExecTime += (Simulator->Time() - lastTransferStart);
				this->Dies[command->Address[0].DieID]->STAT_TotalXferTime += (Simulator->Time() - lastTransferStart);

				this->lastTransferStart = INVALID_TIME;
			}
			void Change_memory_status_preconditioning(const NVM_Memory_Address* address, const void* status_info);
			void Initialize_unmapped_read_page(const Physical_Page_Address& address, LPA_type lpa);
			void Invalidate_programmed_page(const Physical_Page_Address& address);

			/*Inconsistency*/void Change_fake_memory_status_preconditioning(const NVM_Memory_Address* address, const void* status_info);

			void Start_simulation();
			void Validate_simulation_config();
			void Setup_triggers();
			void Execute_simulator_event(MQSimEngine::Sim_Event*);
			typedef void(*ChipReadySignalHandlerType) (Flash_Chip* targetChip, Flash_Command* command);
			void Connect_to_chip_ready_signal(ChipReadySignalHandlerType);
			
			unsigned int Get_page_type(flash_page_ID_type pageID) const
			{
				if (flash_technology == Flash_Technology_Type::MLC) {
					return pageID % 2;
				}
				if (flash_technology == Flash_Technology_Type::TLC) {
					//From: Yaakobi et al., "Characterization and Error-Correcting Codes for TLC Flash Memories", ICNC 2012
					return (pageID <= 5) ? 0 : ((pageID <= 7) ? 1 : (((pageID - 8) >> 1) % 3));
				}
				return 0;
			}

			sim_time_type Get_read_latency(flash_page_ID_type page_id) const
			{
				return _readLatency[Get_page_type(page_id)] + _RBSignalDelayRead;
			}

			sim_time_type Get_read_latency(const Physical_Page_Address& address) const
			{
				if (temperature_manager) return Get_read_latency(address, Current_temperature());
				if (formula_model) return formula_model->Read_time(address) + _RBSignalDelayRead;
				return wordline_read_latency_profile
					? wordline_read_latency_profile->Read_time(address) + _RBSignalDelayRead
					: Get_read_latency(address.PageID);
			}
			sim_time_type Get_read_latency(const Physical_Page_Address& address, Nand_Temperature rt) const;

			sim_time_type Get_average_read_latency(sim_time_type mean) const
			{
				return mean + _RBSignalDelayRead;
			}

			sim_time_type Get_nominal_program_latency(unsigned int page_type) const
			{
				return _programLatency[page_type] + _RBSignalDelayWrite;
			}

			sim_time_type Get_configured_program_latency(flash_page_ID_type page_id) const
			{
				return get_configured_program_time(page_id) + _RBSignalDelayWrite;
			}

			bool Has_PE_profiles() const
			{
				return formula_model || (block_latency_profile && block_latency_profile->Has_PE_profiles());
			}

			sim_time_type Get_configured_program_latency(const Physical_Page_Address& address) const
			{
				if (Has_PE_profiles() || dlv_media) {
					return get_program_time(address) + _RBSignalDelayWrite;
				}
				return Get_configured_program_latency(address.PageID);
			}

			sim_time_type Get_average_program_latency(sim_time_type mean) const
			{
				return mean + _RBSignalDelayWrite;
			}

			sim_time_type Get_nominal_erase_latency() const { return _eraseLatency + _RBSignalDelayErase; }
			sim_time_type Get_erase_latency(const Physical_Page_Address& address) const
			{
				return block_latency_profile ? block_latency_profile->Erase_time(address) + _RBSignalDelayErase
					: Get_nominal_erase_latency();
			}

			sim_time_type Get_die_execution_time(flash_die_ID_type die_id) const
			{
				const auto* die = Dies[die_id];
				return die->STAT_TotalReadTime + die->STAT_TotalProgramTime + die->STAT_TotalEraseTime;
			}

			// Cumulative NAND program time, including the executed part of a live command.
			sim_time_type Get_die_program_time(flash_die_ID_type die_id, sim_time_type now) const;

			sim_time_type Get_command_execution_latency(const Flash_Command& command) const;

			void Suspend(flash_die_ID_type dieID);
			void Resume(flash_die_ID_type dieID);
			sim_time_type GetSuspendProgramTime();
			sim_time_type GetSuspendEraseTime();
			void Report_results_in_XML(std::string name_prefix, Utils::XmlWriter& xmlwriter);
			LPA_type Get_metadata(flash_die_ID_type die_id, flash_plane_ID_type plane_id, flash_block_ID_type block_id, flash_page_ID_type page_id);//A simplification to decrease the complexity of GC execution! The GC unit may need to know the metadata of a page to decide if a page is valid or invalid. 
			
			void Set_metadata(flash_die_ID_type die_id, flash_plane_ID_type plane_id, flash_block_ID_type block_id, flash_page_ID_type page_id, LPA_type LPA);
			
			/*Inconsistency*/LPA_type Get_fake_metadata(flash_die_ID_type die_id, flash_plane_ID_type plane_id, flash_block_ID_type block_id, flash_page_ID_type page_id);//A simplification to decrease the complexity of GC execution! The GC unit may need to know the metadata of a page to decide if a page is valid or invalid. 

			/**/unsigned int get_die_no_in_chip();
			/**/unsigned int get_plane_no_in_die();
			/**/unsigned int get_block_no_in_plane();
				
		private:
			sim_time_type command_execution_latency(const Flash_Command& command, std::size_t phase, bool record_reads,
				DLV_Media::Read_Observation* observation = nullptr) const;
			sim_time_type read_at_temperature(const Physical_Page_Address& address, Nand_Temperature pt, Nand_Temperature rt) const;
			sim_time_type get_program_time(const Physical_Page_Address& address) const
			{
				const auto normal = get_base_program_time(address);
				return dlv_media ? dlv_media->Program_time(address, normal) : normal;
			}
			sim_time_type get_base_program_time(const Physical_Page_Address& address) const
			{
				if (formula_model) return formula_model->Program_time(address);
				return block_latency_profile
					? block_latency_profile->Program_times(address)[address.PageID / static_cast<unsigned int>(flash_technology)]
					: get_configured_program_time(address.PageID);
			}

			sim_time_type get_configured_program_time(flash_page_ID_type page_id) const
			{
				return _wordlineProgramLatencies.empty() ? _programLatency[Get_page_type(page_id)]
					: _wordlineProgramLatencies[page_id / static_cast<unsigned int>(flash_technology)];
			}

			Flash_Technology_Type flash_technology;
			Internal_Status status;
			unsigned int idleDieNo;
			Die** Dies;
			unsigned int die_no;
			unsigned int plane_no_in_die;                  //indicate how many planes in a die
			unsigned int block_no_in_plane;                //indicate how many blocks in a plane
			unsigned int page_no_per_block;                 //indicate how many pages in a block
			const std::vector<sim_time_type> _wordlineProgramLatencies;
			std::shared_ptr<const Block_Latency_Profile> block_latency_profile;
			std::shared_ptr<const Wordline_Read_Latency_Profile> wordline_read_latency_profile;
			std::shared_ptr<const B47R_Latency_Model> formula_model;
			std::shared_ptr<DLV_Media> dlv_media;
			std::shared_ptr<Temperature_Manager> temperature_manager;
			std::vector<Nand_Temperature> page_program_temperatures;
			std::function<bool(const Physical_Page_Address&)> page_is_valid;
			void set_page_program_temperature(const Physical_Page_Address& address, Nand_Temperature temperature);
			sim_time_type *_readLatency, *_programLatency, _eraseLatency;
			sim_time_type _suspendProgramLatency, _suspendEraseLatency;
			sim_time_type _RBSignalDelayRead, _RBSignalDelayWrite, _RBSignalDelayErase;
			sim_time_type lastTransferStart;
			sim_time_type executionStartTime, expectedFinishTime;

			unsigned long STAT_readCount, STAT_progamCount, STAT_eraseCount;
			unsigned long STAT_totalSuspensionCount, STAT_totalResumeCount;
			sim_time_type STAT_totalExecTime, STAT_totalXferTime, STAT_totalOverlappedXferExecTime;

			void start_command_execution(Flash_Command* command);
			void finish_command_execution(Flash_Command* command);
			void broadcast_ready_signal(Flash_Command* command);
			std::vector<ChipReadySignalHandlerType> connectedReadyHandlers;
		};
	}
}

#endif // !FLASH_CHIP_H
