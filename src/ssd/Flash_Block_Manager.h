#ifndef FLASH_BLOCK_MANAGER_H
#define FLASH_BLOCK_MANAGER_H

#include <list>
#include "Flash_Block_Manager_Base.h"
#include "QSTR_MED.h"
#include "../nvm_chip/flash_memory/FlashTypes.h"
#include "../nvm_chip/flash_memory/Physical_Page_Address.h"

namespace SSD_Components
{
	class Flash_Block_Manager : public Flash_Block_Manager_Base
	{
	public:
		Flash_Block_Manager(GC_and_WL_Unit_Base* gc_and_wl_unit, unsigned int max_allowed_block_erase_count, unsigned int total_concurrent_streams_no,
			unsigned int channel_count, unsigned int chip_no_per_channel, unsigned int die_no_per_chip, unsigned int plane_no_per_die,
			unsigned int block_no_per_plane, unsigned int page_no_per_block, Initial_Block_PE* initial_pe = nullptr,
			bool dynamic_wearleveling = false, bool track_valid_page_temperatures = false);
		~Flash_Block_Manager();
		QSTR_MED* Enable_qstr_med(const std::shared_ptr<const QSTR_MED::Profile>& profile,
			unsigned int pages_per_wordline, std::vector<std::vector<QSTR_MED::Address>> stream_planes);
		void Enable_dlv(NVM::FlashMemory::DLV_Media& media);
		bool Preview_dlv_write_page(NVM::FlashMemory::Physical_Page_Address& address, stream_id_type stream,
			bool strong, unsigned int offset);
		void Allocate_block_and_page_in_plane_for_user_write(stream_id_type stream_id,
			NVM::FlashMemory::Physical_Page_Address& address, LPA_type lpa, bool dlv_fast = false) override;
		void Allocate_hsap_aligned_page(stream_id_type stream,
			NVM::FlashMemory::Physical_Page_Address& address);

		/*Inconsistency*/void Allocate_block_and_page_in_plane_for_precondition(const stream_id_type stream_id, NVM::FlashMemory::Physical_Page_Address& address, LPA_type lpa);
		
		/**///void Allocate_block_and_page_in_plane_for_user_write_for_read(const stream_id_type stream_id, NVM::FlashMemory::Physical_Page_Address& page_address);
		/*Inconsistency*/void Allocate_block_and_page_in_plane_for_user_write_for_read(const stream_id_type stream_id, NVM::FlashMemory::Physical_Page_Address& page_address, LPA_type lpa);

		//void Allocate_block_and_page_in_plane_for_gc_write(const stream_id_type stream_id, NVM::FlashMemory::Physical_Page_Address& address);

		/*Inconsistency*/void Allocate_block_and_page_in_plane_for_gc_write(const stream_id_type stream_id, NVM::FlashMemory::Physical_Page_Address& address, LPA_type lpa);

		void Allocate_Pages_in_block_and_invalidate_remaining_for_preconditioning(const stream_id_type stream_id, const NVM::FlashMemory::Physical_Page_Address& plane_address, std::vector<NVM::FlashMemory::Physical_Page_Address>& page_addresses);
		//void Allocate_block_and_page_in_plane_for_translation_write(const stream_id_type stream_id, NVM::FlashMemory::Physical_Page_Address& address, bool is_for_gc);
		
		/*Inconsistency*/void Allocate_block_and_page_in_plane_for_translation_write(const stream_id_type stream_id, NVM::FlashMemory::Physical_Page_Address& address, bool is_for_gc, LPA_type mvpn);

		void Invalidate_page_in_block(const stream_id_type streamID, const NVM::FlashMemory::Physical_Page_Address& address);
		void Invalidate_page_in_block_for_preconditioning(const stream_id_type streamID, const NVM::FlashMemory::Physical_Page_Address& address);
		void Add_erased_block_to_pool(const NVM::FlashMemory::Physical_Page_Address& address);
		unsigned int Get_pool_size(const NVM::FlashMemory::Physical_Page_Address& plane_address);
	private:
		Block_Pool_Slot_Type* next_write_frontier(PlaneBookKeepingType& plane,
			const QSTR_MED::Address& address, stream_id_type stream, QSTR_MED::Destination destination);
		std::unique_ptr<QSTR_MED> qstr_med;
		NVM::FlashMemory::DLV_Media* dlv_media = nullptr;
		const bool track_valid_page_temperatures;
	};
}

#endif // !FLASH_BLOCK_MANAGER_H
