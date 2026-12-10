#include <string>
#include "TSU_Base.h"
#include "DLV.h"
#include "QSTR_MED.h"

#define TRTOSTR(TR) (TR->Type == Transaction_Type::READ ? "Read, " : (TR->Type == Transaction_Type::WRITE ? "Write, " : "Erase, ") )

namespace SSD_Components
{
	TSU_Base* TSU_Base::_my_instance = NULL;

	TSU_Base::TSU_Base(const sim_object_id_type& id, FTL* ftl, NVM_PHY_ONFI_NVDDR2* NVMController, Flash_Scheduling_Type Type,
		unsigned int ChannelCount, unsigned int chip_no_per_channel, unsigned int DieNoPerChip, unsigned int PlaneNoPerDie,
		sim_time_type WriteReasonableSuspensionTimeForRead,
		sim_time_type EraseReasonableSuspensionTimeForRead,
		sim_time_type EraseReasonableSuspensionTimeForWrite,
		bool EraseSuspensionEnabled, bool ProgramSuspensionEnabled)
		: Sim_Object(id), ftl(ftl), _NVMController(NVMController), type(Type),
		channel_count(ChannelCount), chip_no_per_channel(chip_no_per_channel), die_no_per_chip(DieNoPerChip), plane_no_per_die(PlaneNoPerDie),
		eraseSuspensionEnabled(EraseSuspensionEnabled), programSuspensionEnabled(ProgramSuspensionEnabled),
		writeReasonableSuspensionTimeForRead(WriteReasonableSuspensionTimeForRead), eraseReasonableSuspensionTimeForRead(EraseReasonableSuspensionTimeForRead),
		eraseReasonableSuspensionTimeForWrite(EraseReasonableSuspensionTimeForWrite), opened_scheduling_reqs(0)
	{
		_my_instance = this;
		Round_robin_turn_of_channel = new flash_chip_ID_type[channel_count];
		for (unsigned int channelID = 0; channelID < channel_count; channelID++) {
			Round_robin_turn_of_channel[channelID] = 0;
		}
	}

	TSU_Base::~TSU_Base()
	{
		delete[] Round_robin_turn_of_channel;
	}

	void TSU_Base::Setup_triggers()
	{
		Sim_Object::Setup_triggers();
		_NVMController->ConnectToTransactionServicedSignal(handle_transaction_serviced_signal_from_PHY);
		_NVMController->ConnectToChannelIdleSignal(handle_channel_idle_signal);
		_NVMController->ConnectToChipIdleSignal(handle_chip_idle_signal);
	}

	void TSU_Base::handle_transaction_serviced_signal_from_PHY(NVM_Transaction_Flash* transaction)
	{
		if (_my_instance->lepa) {
			_my_instance->lepa->Complete(*transaction);
		}
		if (_my_instance->qstr_med && transaction->Type == Transaction_Type::WRITE) {
			_my_instance->qstr_med->Observe_program(transaction->Address);
		}
		if (_my_instance->dlv) _my_instance->dlv->Complete(*transaction);
	}

	void TSU_Base::Enable_lepa(sim_time_type read_time, sim_time_type program_time, sim_time_type erase_time, bool wordline_aware)
	{
		lepa.reset(new LEPA(channel_count, chip_no_per_channel, die_no_per_chip, plane_no_per_die,
			read_time, program_time, erase_time, independent_wordline_multiplane, *_NVMController, wordline_aware));
	}

	void TSU_Base::handle_channel_idle_signal(flash_channel_ID_type channelID)
	{
		for (unsigned int i = 0; i < _my_instance->chip_no_per_channel; i++) {
			//The TSU does not check if the chip is idle or not since it is possible to suspend a busy chip and issue a new command
			_my_instance->process_chip_requests(_my_instance->_NVMController->Get_chip(channelID, _my_instance->Round_robin_turn_of_channel[channelID]));
			_my_instance->Round_robin_turn_of_channel[channelID] = (flash_chip_ID_type)(_my_instance->Round_robin_turn_of_channel[channelID] + 1) % _my_instance->chip_no_per_channel;

			//A transaction has been started, so TSU should stop searching for another chip
			if (_my_instance->_NVMController->Get_channel_status(channelID) == BusChannelStatus::BUSY) {
				break;
			}
		}
	}
	
	void TSU_Base::handle_chip_idle_signal(NVM::FlashMemory::Flash_Chip* chip)
	{
		if (_my_instance->_NVMController->Get_channel_status(chip->ChannelID) == BusChannelStatus::IDLE) {
			_my_instance->process_chip_requests(chip);
		}
	}

	void TSU_Base::Report_results_in_XML(std::string name_prefix, Utils::XmlWriter& xmlwriter)
	{
	}

	bool TSU_Base::issue_command_to_chip(Flash_Transaction_Queue *sourceQueue1, Flash_Transaction_Queue *sourceQueue2, Transaction_Type transactionType, bool suspensionRequired)
	{
		if (independent_wordline_multiplane) {
			return issue_independent_wordline_command(*sourceQueue1, transactionType, suspensionRequired);
		}

		flash_die_ID_type dieID = sourceQueue1->front()->Address.DieID;
		flash_page_ID_type pageID = sourceQueue1->front()->Address.PageID;
		unsigned int planeVector = 0;
		static int issueCntr = 0;
		int flag=0;

		for (unsigned int i = 0; i < die_no_per_chip; i++)
		{
			transaction_dispatch_slots.clear();
			planeVector = 0;

			for (Flash_Transaction_Queue::iterator it = sourceQueue1->begin(); it != sourceQueue1->end();)
			{
				// if (transaction_is_ready(*it) && (*it)->Address.DieID == dieID && !(planeVector & 1 << (*it)->Address.PlaneID))
				if (transaction_is_ready(*it) && (*it)->Address.DieID == dieID )
				{
					//Check for identical pages when running multiplane command
					// if (planeVector == 0 || (*it)->Address.PageID == pageID)
					// {
						(*it)->SuspendRequired = suspensionRequired;
						//planeVector |= 1 << (*it)->Address.PlaneID;
						transaction_dispatch_slots.push_back(*it);
						if((*it)->Type ==Transaction_Type::ERASE){
							flag = 1;
						}
						DEBUG(issueCntr++ << ": " << Simulator->Time() <<" Issueing Transaction - Type:" << TRTOSTR((*it)) << ", PPA:" << (*it)->PPA << ", LPA:" << (*it)->LPA << ", Channel: " << (*it)->Address.ChannelID << ", Chip: " << (*it)->Address.ChipID);
						sourceQueue1->remove(it++);
						//continue;
						break;
					//}
				}
				it++;
			}

			// if (sourceQueue2 != NULL && transaction_dispatch_slots.size() < plane_no_per_die)
			// {
			// 	for (Flash_Transaction_Queue::iterator it = sourceQueue2->begin(); it != sourceQueue2->end();)
			// 	{
			// 		if (transaction_is_ready(*it) && (*it)->Address.DieID == dieID && !(planeVector & 1 << (*it)->Address.PlaneID))
			// 		{
			// 			//Check for identical pages when running multiplane command
			// 			if (planeVector == 0 || (*it)->Address.PageID == pageID)
			// 			{
			// 				(*it)->SuspendRequired = suspensionRequired;
			// 				planeVector |= 1 << (*it)->Address.PlaneID;
			// 				transaction_dispatch_slots.push_back(*it);
			// 				DEBUG(issueCntr++ << ": " << Simulator->Time() << " Issueing Transaction - Type:" << TRTOSTR((*it)) << ", PPA:" << (*it)->PPA << ", LPA:" << (*it)->LPA << ", Channel: " << (*it)->Address.ChannelID << ", Chip: " << (*it)->Address.ChipID);
			// 				sourceQueue2->remove(it++);
			// 				continue;
			// 				//break;
			// 			}
			// 		}
			// 		it++;
			// 	}
			// }

			if (transaction_dispatch_slots.size() > 0)
			{
				_NVMController->Send_command_to_chip(transaction_dispatch_slots);
				transaction_dispatch_slots.clear();
				dieID = (dieID + 1) % die_no_per_chip;
				//return true;
				if(flag == 1){
					return true;
				}
			}
			else
			{
				transaction_dispatch_slots.clear();
				dieID = (dieID + 1) % die_no_per_chip;
				//return false;
			}			
		}

		return false;
	}

	bool TSU_Base::issue_independent_wordline_command(Flash_Transaction_Queue& queue, Transaction_Type transaction_type,
		bool suspension_required)
	{
		transaction_dispatch_slots.clear();
		std::vector<bool> selected_planes(plane_no_per_die, false);
		const NVM_Transaction_Flash* first = nullptr;
		for (auto it = queue.begin(); it != queue.end();) {
			auto* transaction = *it;
			const auto& address = transaction->Address;
			if (!transaction_is_ready(transaction) || selected_planes[address.PlaneID]
				|| (first && (address.DieID != first->Address.DieID || transaction->Source != first->Source))) {
				++it;
				continue;
			}
			if (transaction_type == Transaction_Type::WRITE
				&& static_cast<NVM_Transaction_Flash_WR*>(transaction)->ExecutionMode == WriteExecutionModeType::COPYBACK
				&& first) {
				++it;
				continue;
			}
			first = first ? first : transaction;
			transaction->SuspendRequired = suspension_required;
			selected_planes[address.PlaneID] = true;
			transaction_dispatch_slots.push_back(transaction);
			queue.remove(it++);
			if (transaction_dispatch_slots.size() == plane_no_per_die
				|| (transaction_type == Transaction_Type::WRITE
					&& static_cast<NVM_Transaction_Flash_WR*>(transaction)->ExecutionMode == WriteExecutionModeType::COPYBACK)) {
				break;
			}
		}
		if (transaction_dispatch_slots.empty()) {
			return false;
		}
		_NVMController->Send_command_to_chip(transaction_dispatch_slots);
		transaction_dispatch_slots.clear();
		return true;
	}
}
