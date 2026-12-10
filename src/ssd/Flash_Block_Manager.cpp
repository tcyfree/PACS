
#include "../nvm_chip/flash_memory/Physical_Page_Address.h"
#include "Flash_Block_Manager.h"
#include "Stats.h"
#include <algorithm>

namespace SSD_Components
{
	Flash_Block_Manager::Flash_Block_Manager(GC_and_WL_Unit_Base* gc_and_wl_unit, unsigned int max_allowed_block_erase_count, unsigned int total_concurrent_streams_no,
		unsigned int channel_count, unsigned int chip_no_per_channel, unsigned int die_no_per_chip, unsigned int plane_no_per_die,
		unsigned int block_no_per_plane, unsigned int page_no_per_block, Initial_Block_PE* initial_pe, bool dynamic_wearleveling,
		bool track_valid_page_temperatures)
		: Flash_Block_Manager_Base(gc_and_wl_unit, max_allowed_block_erase_count, total_concurrent_streams_no, channel_count, chip_no_per_channel, die_no_per_chip,
			plane_no_per_die, block_no_per_plane, page_no_per_block, initial_pe, dynamic_wearleveling), track_valid_page_temperatures(track_valid_page_temperatures)
	{
	}

	Flash_Block_Manager::~Flash_Block_Manager()
	{
	}

	QSTR_MED* Flash_Block_Manager::Enable_qstr_med(const std::shared_ptr<const QSTR_MED::Profile>& profile,
		unsigned int pages_per_wordline, std::vector<std::vector<QSTR_MED::Address>> stream_planes)
	{
		qstr_med.reset(new QSTR_MED(*this, profile, pages_per_wordline, std::move(stream_planes)));
		return qstr_med.get();
	}

	void Flash_Block_Manager::Enable_dlv(NVM::FlashMemory::DLV_Media& media)
	{
		dlv_media = &media;
		for (unsigned int channel = 0; channel < channel_count; ++channel) {
			for (unsigned int chip = 0; chip < chip_no_per_channel; ++chip) {
				for (unsigned int die = 0; die < die_no_per_chip; ++die) {
					for (unsigned int plane = 0; plane < plane_no_per_die; ++plane) {
						NVM::FlashMemory::Physical_Page_Address address(channel, chip, die, plane);
						auto& record = *Get_plane_bookkeeping_entry(address);
						record.DLV_strong_wf.resize(total_concurrent_streams_no, nullptr);
						for (unsigned int block = 0; block < block_no_per_plane; ++block) {
							address.BlockID = block;
							record.Blocks[block].DLV_strong = media.Is_strong(address);
						}
						for (const auto& entry : record.Free_block_pool) {
							record.DLV_free_strong_blocks += entry.second->DLV_strong;
						}
					}
				}
			}
		}
	}

	bool Flash_Block_Manager::Preview_dlv_write_page(NVM::FlashMemory::Physical_Page_Address& address,
		stream_id_type stream, bool strong, unsigned int offset)
	{
		const auto& plane = *Get_plane_bookkeeping_entry(address);
		const auto* frontier = strong ? plane.DLV_strong_wf[stream] : plane.Data_wf[stream];
		if (frontier) {
			const auto remaining = pages_no_per_block - frontier->Current_page_write_index;
			if (offset < remaining) {
				address.BlockID = frontier->BlockID;
				address.PageID = frontier->Current_page_write_index + offset;
				return true;
			}
			offset -= remaining;
		}
		const auto free_strong = plane.DLV_free_strong_blocks;
		const auto free_normal = plane.Free_block_pool.size() - free_strong;
		auto block_offset = offset / pages_no_per_block;
		// A normal write can use a strong block if only strong blocks remain.
		const bool take_strong = strong || block_offset >= free_normal;
		if (!strong && take_strong) block_offset -= free_normal;
		if (block_offset >= (take_strong ? free_strong : free_normal)) return false;
		for (const auto& entry : plane.Free_block_pool) {
			if (entry.second->DLV_strong == take_strong && block_offset-- == 0) {
				address.BlockID = entry.second->BlockID;
				address.PageID = offset % pages_no_per_block;
				return true;
			}
		}
		return false;
	}

	Block_Pool_Slot_Type* Flash_Block_Manager::next_write_frontier(PlaneBookKeepingType& plane,
		const QSTR_MED::Address& address, stream_id_type stream, QSTR_MED::Destination destination)
	{
		if (qstr_med) return qstr_med->Take_frontier(stream, address, destination);
		const bool mapping = destination == QSTR_MED::Destination::MAPPING;
		if (dlv_media && plane.DLV_free_strong_blocks < plane.Free_block_pool.size()) {
			const auto normal = std::find_if(plane.Free_block_pool.begin(), plane.Free_block_pool.end(),
				[](const std::pair<const unsigned int, Block_Pool_Slot_Type*>& entry) { return !entry.second->DLV_strong; });
			return plane.Take_free_block(normal, stream, mapping);
		}
		return plane.Get_a_free_block(stream, mapping);
	}

	void Flash_Block_Manager::Allocate_block_and_page_in_plane_for_user_write(stream_id_type stream_id,
		NVM::FlashMemory::Physical_Page_Address& page_address, LPA_type lpa, bool dlv_fast)
	{
		auto& plane = *Get_plane_bookkeeping_entry(page_address);
		auto** frontier = &plane.Data_wf[stream_id];
		bool opened_strong_block = false;
		if (dlv_fast && dlv_media) {
			auto& strong = plane.DLV_strong_wf[stream_id];
			if (!strong && plane.DLV_free_strong_blocks) {
				const auto entry = std::find_if(plane.Free_block_pool.begin(), plane.Free_block_pool.end(),
					[](const std::pair<const unsigned int, Block_Pool_Slot_Type*>& item) { return item.second->DLV_strong; });
				strong = plane.Take_free_block(entry, stream_id, false);
				page_address.BlockID = strong->BlockID;
				dlv_media->Use_fast_programming(page_address);
				opened_strong_block = true;
			}
			if (strong) frontier = &strong;
		}
		++plane.Valid_pages_count;
		--plane.Free_pages_count;
		page_address.BlockID = (*frontier)->BlockID;
		page_address.PageID = (*frontier)->Current_page_write_index++;
		program_transaction_issued(page_address);

		if ((*frontier)->Current_page_write_index == pages_no_per_block) {
			if (frontier == &plane.Data_wf[stream_id]) {
				*frontier = next_write_frontier(plane, page_address, stream_id, QSTR_MED::Destination::HOST);
				gc_and_wl_unit->Check_gc_required(plane.Get_free_block_pool_size(), page_address);
			} else {
				*frontier = nullptr;
			}
		}
		if (opened_strong_block) {
			gc_and_wl_unit->Check_gc_required(plane.Get_free_block_pool_size(), page_address);
		}
		plane.Check_bookkeeping_correctness(page_address);
	}

	void Flash_Block_Manager::Allocate_hsap_aligned_page(stream_id_type stream,
		NVM::FlashMemory::Physical_Page_Address& address)
	{
		auto& plane = *Get_plane_bookkeeping_entry(address);
		if (plane.HsaP_aligned_wf.empty()) plane.HsaP_aligned_wf.resize(total_concurrent_streams_no, nullptr);
		auto& frontier = plane.HsaP_aligned_wf[stream];
		if (!frontier) frontier = plane.Get_a_free_block(stream, false);
		address.BlockID = frontier->BlockID;
		address.PageID = frontier->Current_page_write_index++;
		++plane.Valid_pages_count;
		--plane.Free_pages_count;
		program_transaction_issued(address);
		if (frontier->Current_page_write_index == pages_no_per_block) frontier = nullptr;
		// The mapping unit checks GC after updating the entire aligned stripe.
		plane.Check_bookkeeping_correctness(address);
	}

	void Flash_Block_Manager::Allocate_block_and_page_in_plane_for_precondition(const stream_id_type stream_id, NVM::FlashMemory::Physical_Page_Address& page_address, LPA_type lpa)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];
		plane_record->Valid_pages_count++;
		plane_record->Free_pages_count--;		
		page_address.BlockID = plane_record->Data_wf[stream_id]->BlockID;
		page_address.PageID = plane_record->Data_wf[stream_id]->Current_page_write_index++;

		//The current write frontier block is written to the end
		if(plane_record->Data_wf[stream_id]->Current_page_write_index == pages_no_per_block) {
			//Assign a new write frontier block
			plane_record->Data_wf[stream_id] = plane_record->Get_a_free_block(stream_id, false);
		}

		plane_record->Check_bookkeeping_correctness(page_address);
	}
	
	//void Flash_Block_Manager::Allocate_block_and_page_in_plane_for_user_write_for_read(const stream_id_type stream_id, NVM::FlashMemory::Physical_Page_Address& page_address)
	/*Inconsistency*/void Flash_Block_Manager::Allocate_block_and_page_in_plane_for_user_write_for_read(const stream_id_type stream_id, NVM::FlashMemory::Physical_Page_Address& page_address, LPA_type lpa)
	{
		PlaneBookKeepingType* plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];
		plane_record->Valid_pages_count++;
		plane_record->Free_pages_count--;
		page_address.BlockID = plane_record->Data_wf[stream_id]->BlockID;
		page_address.PageID = plane_record->Data_wf[stream_id]->Current_page_write_index++;
		program_transaction_issued(page_address);
		//if (page_address.ChannelID == 2 && page_address.ChipID == 0 && page_address.DieID == 0 && page_address.PlaneID == 0 && page_address.BlockID == 0) {
		//	std::cout << "看看这块上有什么写请求：user—write-Allocate_block_and_page_in_plane_for_user_write" << page_address.PageID << std::endl;
		//}

		//if (page_address.ChannelID == 2 && page_address.ChipID == 0 && page_address.DieID == 0 && page_address.PlaneID == 0 && page_address.BlockID == 510 && page_address.PageID == 127) {
		//	std::cout << "分配第510块，127页时，要checkgc" << std::endl;
		//}

		/*Inconsistency*/gc_and_wl_unit->flash_controller->Initialize_unmapped_read_page(page_address, lpa);
		if (qstr_med) {
			qstr_med->Observe_program(page_address);
		}

		/*if (page_address.ChannelID == 2 && page_address.ChipID == 1 && page_address.DieID == 0 && page_address.PlaneID == 1 && page_address.BlockID == 0 && page_address.PageID == 122) {
			std::cout << "online-写第0块，122页，要checkgc" << std::endl;
		}*/
		//if (lpa == 188714) {
		//	std::cout << "online_read写走188714" << std::endl;
		//}
		//The current write frontier block is written to the end
		if (plane_record->Data_wf[stream_id]->Current_page_write_index == pages_no_per_block) {
			//Assign a new write frontier block
			plane_record->Data_wf[stream_id] = next_write_frontier(*plane_record, page_address, stream_id, QSTR_MED::Destination::HOST);
			gc_and_wl_unit->Check_gc_required(plane_record->Get_free_block_pool_size(), page_address);
		}

		plane_record->Check_bookkeeping_correctness(page_address);
	}
	
	//void Flash_Block_Manager::Allocate_block_and_page_in_plane_for_gc_write(const stream_id_type stream_id, NVM::FlashMemory::Physical_Page_Address& page_address)
	/*Inconsistency*/void Flash_Block_Manager::Allocate_block_and_page_in_plane_for_gc_write(const stream_id_type stream_id, NVM::FlashMemory::Physical_Page_Address& page_address, LPA_type lpa)
	{
		PlaneBookKeepingType* plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];
		plane_record->Valid_pages_count++;
		plane_record->Free_pages_count--;

		page_address.BlockID = plane_record->GC_wf[stream_id]->BlockID;
		page_address.PageID = plane_record->GC_wf[stream_id]->Current_page_write_index++;



		program_transaction_issued(page_address);

		/*Inconsistency*///this->gc_and_wl_unit->flash_controller->Change_fake_flash_page_status_for_preconditioning(page_address, lpa);

		//if (page_address.ChannelID == 1 && page_address.ChipID == 0 && page_address.DieID == 1 && page_address.PlaneID == 0 && page_address.BlockID == 0) {
		//	std::cout << "gc-写第0块，122页，要checkgc,lpa为：" << lpa << std::endl;
		//}
		/*if (lpa == 1074065) {
			std::cout << "gc写该数据，地址分配为：" << page_address.ChannelID << page_address.ChipID << page_address.DieID << page_address.PlaneID << page_address.BlockID << "|" << page_address.PageID << std::endl;
		}*/

		//The current write frontier block is written to the end
		if (plane_record->GC_wf[stream_id]->Current_page_write_index == pages_no_per_block) {
			//Assign a new write frontier block
			plane_record->GC_wf[stream_id] = next_write_frontier(*plane_record, page_address, stream_id, QSTR_MED::Destination::GC);

			/*if (page_address.ChannelID == 1 && page_address.ChipID == 0 && page_address.DieID == 1 && page_address.PlaneID == 0 && plane_record->GC_wf[stream_id]->BlockID == 0) {
				std::cout << "gc池选中了一个新的，第0块" << std::endl;
			}*/

			gc_and_wl_unit->Check_gc_required(plane_record->Get_free_block_pool_size(), page_address);
		}
		plane_record->Check_bookkeeping_correctness(page_address);
	}

	void Flash_Block_Manager::Allocate_Pages_in_block_and_invalidate_remaining_for_preconditioning(const stream_id_type stream_id, const NVM::FlashMemory::Physical_Page_Address& plane_address, std::vector<NVM::FlashMemory::Physical_Page_Address>& page_addresses)
	{
		if(page_addresses.size() > pages_no_per_block) {
			PRINT_ERROR("Error while precondition a physical block: the size of the address list is larger than the pages_no_per_block!")
		}
			
		PlaneBookKeepingType *plane_record = &plane_manager[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID];
		if (plane_record->Data_wf[stream_id]->Current_page_write_index > 0) {
			PRINT_ERROR("Illegal operation: the Allocate_Pages_in_block_and_invalidate_remaining_for_preconditioning function should be executed for an erased block!")
		}

		//Assign physical addresses
		for (int i = 0; i < page_addresses.size(); i++) {
			plane_record->Valid_pages_count++;
			plane_record->Free_pages_count--;

			page_addresses[i].BlockID = plane_record->Data_wf[stream_id]->BlockID;
			page_addresses[i].PageID = plane_record->Data_wf[stream_id]->Current_page_write_index++;

			/*if (plane_address.ChannelID == 2 && plane_address.ChipID == 0 && plane_address.DieID == 0 && plane_address.PlaneID == 0 && plane_record->Data_wf[stream_id]->BlockID == 0) {
				std::cout << "开始填2,0,0,0,0块,第" << page_addresses[i].PageID << "页" << std::endl;
			}*/
			plane_record->Check_bookkeeping_correctness(page_addresses[i]);
		}


		//Invalidate the remaining pages in the block
		NVM::FlashMemory::Physical_Page_Address target_address(plane_address);
		while (plane_record->Data_wf[stream_id]->Current_page_write_index < pages_no_per_block) {
			plane_record->Free_pages_count--;
			target_address.BlockID = plane_record->Data_wf[stream_id]->BlockID;
			target_address.PageID = plane_record->Data_wf[stream_id]->Current_page_write_index++;
			Invalidate_page_in_block_for_preconditioning(stream_id, target_address);
			plane_record->Check_bookkeeping_correctness(plane_address);
		}

		//Update the write frontier
		plane_record->Data_wf[stream_id] = plane_record->Get_a_free_block(stream_id, false);
	}

	//void Flash_Block_Manager::Allocate_block_and_page_in_plane_for_translation_write(const stream_id_type streamID, NVM::FlashMemory::Physical_Page_Address& page_address, bool is_for_gc)
	/*Inconsistency*/void Flash_Block_Manager::Allocate_block_and_page_in_plane_for_translation_write(const stream_id_type streamID, NVM::FlashMemory::Physical_Page_Address& page_address, bool is_for_gc, LPA_type mvpn)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];
		plane_record->Valid_pages_count++;
		plane_record->Free_pages_count--;
		page_address.BlockID = plane_record->Translation_wf[streamID]->BlockID;
		page_address.PageID = plane_record->Translation_wf[streamID]->Current_page_write_index++;
		program_transaction_issued(page_address);

		//if (page_address.ChannelID == 2 && page_address.ChipID == 0 && page_address.DieID == 0 && page_address.PlaneID == 0 && page_address.BlockID == 0) {
		//	std::cout << "看看这块上有什么写请求：transalation—write-" << page_address.PageID << std::endl;
		//}

		/*Inconsistency*///this->gc_and_wl_unit->flash_controller->Change_fake_flash_page_status_for_preconditioning(page_address, mvpn);

		//The current write frontier block for translation pages is written to the end
		if (plane_record->Translation_wf[streamID]->Current_page_write_index == pages_no_per_block) {
			//Assign a new write frontier block
			plane_record->Translation_wf[streamID] = next_write_frontier(*plane_record, page_address, streamID, QSTR_MED::Destination::MAPPING);
			/*if (page_address.ChannelID == 2 && page_address.ChipID == 1 && page_address.DieID == 0 && page_address.PlaneID == 1 && plane_record->GC_wf[streamID]->BlockID == 0) {
				std::cout << "取到该255块--translate_write" << std::endl;
			}*/
			if (!is_for_gc) {
				gc_and_wl_unit->Check_gc_required(plane_record->Get_free_block_pool_size(), page_address);
			}
		}
		plane_record->Check_bookkeeping_correctness(page_address);
	}

	inline void Flash_Block_Manager::Invalidate_page_in_block(const stream_id_type stream_id, const NVM::FlashMemory::Physical_Page_Address& page_address)
	{
		PlaneBookKeepingType* plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];
		auto& block = plane_record->Blocks[page_address.BlockID];
		if (track_valid_page_temperatures && Is_page_valid(&block, page_address.PageID)) {
			gc_and_wl_unit->flash_controller->Invalidate_programmed_page(page_address);
		}
		plane_record->Invalid_pages_count++;
		plane_record->Valid_pages_count--;
		if (block.Stream_id != stream_id) {
			PRINT_ERROR("Inconsistent status in the Invalidate_page_in_block function! The accessed block is not allocated to stream " << stream_id << "|" << plane_record->Blocks[page_address.BlockID].Stream_id)
		}
		plane_record->Blocks[page_address.BlockID].Invalid_page_count++;
		plane_record->Blocks[page_address.BlockID].Invalid_page_bitmap[page_address.PageID / 64] |= ((uint64_t)0x1) << (page_address.PageID % 64);
	}

	inline void Flash_Block_Manager::Invalidate_page_in_block_for_preconditioning(const stream_id_type stream_id, const NVM::FlashMemory::Physical_Page_Address& page_address)
	{
		PlaneBookKeepingType* plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];
		plane_record->Invalid_pages_count++;
		if (plane_record->Blocks[page_address.BlockID].Stream_id != stream_id) {
			PRINT_ERROR("Inconsistent status in the Invalidate_page_in_block function! The accessed block is not allocated to stream " << stream_id)
		}
		plane_record->Blocks[page_address.BlockID].Invalid_page_count++;
		plane_record->Blocks[page_address.BlockID].Invalid_page_bitmap[page_address.PageID / 64] |= ((uint64_t)0x1) << (page_address.PageID % 64);
	}

	void Flash_Block_Manager::Add_erased_block_to_pool(const NVM::FlashMemory::Physical_Page_Address& block_address)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[block_address.ChannelID][block_address.ChipID][block_address.DieID][block_address.PlaneID];
		Block_Pool_Slot_Type* block = &(plane_record->Blocks[block_address.BlockID]);
		plane_record->Free_pages_count += block->Invalid_page_count;
		plane_record->Invalid_pages_count -= block->Invalid_page_count;

		auto* histogram = Stats::Block_erase_histogram[block_address.ChannelID][block_address.ChipID][block_address.DieID][block_address.PlaneID];
		--histogram[std::min(block->Erase_count, max_allowed_block_erase_count)];
		
		/*if (block_address.ChannelID == 1 && block_address.ChipID == 0 && block_address.DieID == 1 && block_address.PlaneID == 0 && block_address.BlockID == 0) {
			std::cout << "擦除1|0|1|0|0块" << std::endl;
		}*/

		if (qstr_med) {
			qstr_med->Clear_open_block_observations(block_address);
		}
		block->Erase();

		++histogram[std::min(block->Erase_count, max_allowed_block_erase_count)];

		/**/
		if (block->Erase_count == 500) {
			Stats::Trace_End_Flag = 1;
		}
		if(block->Erase_count<=250 && SSD_Components::Stats::flag==1){
			SSD_Components::Stats::stage1_end_count=SSD_Components::Stats::now_count;
			SSD_Components::Stats::stage=1;
		}
		if(block->Erase_count>250 && block->Erase_count<=375 && SSD_Components::Stats::flag!=3){
			SSD_Components::Stats::stage2_end_count=SSD_Components::Stats::now_count;
			SSD_Components::Stats::flag=2;
			SSD_Components::Stats::stage=2;
		}
		if(block->Erase_count>375 ){
			
			SSD_Components::Stats::flag=3;
			SSD_Components::Stats::stage=3;
			
		}
		plane_record->Add_to_free_block_pool(block, gc_and_wl_unit->Use_dynamic_wearleveling());
		plane_record->Check_bookkeeping_correctness(block_address);
	}

	inline unsigned int Flash_Block_Manager::Get_pool_size(const NVM::FlashMemory::Physical_Page_Address& plane_address)
	{
		return (unsigned int) plane_manager[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].Free_block_pool.size();
	}
}
