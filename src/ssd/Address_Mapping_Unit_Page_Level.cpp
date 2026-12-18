#include <algorithm>
#include <tuple>
#include <cmath>
#include <assert.h>
#include <functional>
#include <iterator>
#include <stdexcept>
#include <limits>
#include <unordered_set>
#include <utility>

#include "Address_Mapping_Unit_Page_Level.h"
#include "DLV.h"
#include "Flash_Block_Manager.h"
#include "Stats.h"
#include "../utils/Logical_Address_Partitioning_Unit.h"
#include "Data_Cache_Manager_Flash_Simple.h"

namespace SSD_Components
{
	Cached_Mapping_Table::Cached_Mapping_Table(unsigned int capacity) : capacity(capacity)
	{
	}

	Cached_Mapping_Table::~Cached_Mapping_Table()
	{
		std::unordered_map<LPA_type, CMTSlotType*> addressMap;
		std::list<std::pair<LPA_type, CMTSlotType*>> lruList;

		auto entry = addressMap.begin();
		while (entry != addressMap.end()) {
			delete (*entry).second;
			addressMap.erase(entry++);
		}
	}

	bool Cached_Mapping_Table::Exists_withoutData(const stream_id_type streamID, const LPA_type lpa)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpa);
		auto it = addressMap.find(key);
		if (it == addressMap.end()) {
			DEBUG("Address mapping table query - Stream ID:" << streamID << ", LPA:" << lpa << ", MISS")
			return false;
		}
		return true;
	}

	inline bool Cached_Mapping_Table::Exists(const stream_id_type streamID, const LPA_type lpa)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpa);
		auto it = addressMap.find(key);
		if (it == addressMap.end()) {
			DEBUG("Address mapping table query - Stream ID:" << streamID << ", LPA:" << lpa << ", MISS")
				return false;
		}
		if (it->second->Status != CMTEntryStatus::VALID) {
			DEBUG("Address mapping table query - Stream ID:" << streamID << ", LPA:" << lpa << ", MISS")
			return false;
		}

		DEBUG("Address mapping table query - Stream ID:" << streamID << ", LPA:" << lpa << ", HIT")
		return true;
	}

	PPA_type Cached_Mapping_Table::Retrieve_ppa(const stream_id_type streamID, const LPA_type lpn, bool touch)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpn);
		auto it = addressMap.find(key);
		assert(it != addressMap.end());
		assert(it->second->Status == CMTEntryStatus::VALID);
		if (touch) {
			lruList.splice(lruList.begin(), lruList, it->second->listPtr);
		}
		
		return it->second->PPA;
	}

	page_status_type Cached_Mapping_Table::Get_bitmap_vector_of_written_sectors(const stream_id_type streamID, const LPA_type lpn)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpn);
		auto it = addressMap.find(key);
		assert(it != addressMap.end());
		assert(it->second->Status == CMTEntryStatus::VALID);

		return it->second->WrittenStateBitmap;
	}

	void Cached_Mapping_Table::Update_mapping_info(const stream_id_type streamID, const LPA_type lpa, const PPA_type ppa, const page_status_type pageWriteState)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpa);
		auto it = addressMap.find(key);
		assert(it != addressMap.end());
		assert(it->second->Status == CMTEntryStatus::VALID);
		it->second->PPA = ppa;
		it->second->WrittenStateBitmap = pageWriteState;
		it->second->Dirty = true;
		it->second->Stream_id = streamID;
		DEBUG("Address mapping table update entry - Stream ID:" << streamID << ", LPA:" << lpa << ", PPA:" << ppa)
	}

	void Cached_Mapping_Table::Insert_new_mapping_info(const stream_id_type streamID, const LPA_type lpa, const PPA_type ppa, const unsigned long long pageWriteState)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpa);
		auto it = addressMap.find(key);
		if (it == addressMap.end()) {
			throw std::logic_error("No slot is reserved!");
		}

		it->second->Status = CMTEntryStatus::VALID;
		it->second->PPA = ppa;
		it->second->WrittenStateBitmap = pageWriteState;
		it->second->Dirty = false;
		it->second->Stream_id = streamID;
		DEBUG("Address mapping table insert entry - Stream ID:" << streamID << ", LPA:" << lpa << ", PPA:" << ppa)
	}
	bool Cached_Mapping_Table::Is_slot_reserved_for_lpn_and_waiting(const stream_id_type streamID, const LPA_type lpn)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpn);
		auto it = addressMap.find(key);
		if (it != addressMap.end()) {
			if (it->second->Status == CMTEntryStatus::WAITING) {
				return true;
			}
		}

		return false;
	}

	inline bool Cached_Mapping_Table::Check_free_slot_availability()
	{
		//*****
		if(addressMap.size()>Stats::CMTsize){
			Stats::CMTsize=addressMap.size();
		}
		//******
		return addressMap.size() < capacity;
	}
	
	void Cached_Mapping_Table::Reserve_slot_for_lpn(const stream_id_type streamID, const LPA_type lpn)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpn);

		if (addressMap.find(key) != addressMap.end()) {
			throw std::logic_error("Duplicate lpa insertion into CMT!");
		}
		if (addressMap.size() >= capacity) {
			throw std::logic_error("CMT overfull!");
		}

		CMTSlotType* cmtEnt = new CMTSlotType();
		cmtEnt->Dirty = false;
		cmtEnt->Stream_id = streamID;
		lruList.push_front(std::pair<LPA_type, CMTSlotType*>(key, cmtEnt));
		cmtEnt->Status = CMTEntryStatus::WAITING;
		cmtEnt->listPtr = lruList.begin();
		addressMap[key] = cmtEnt;
	}

	CMTSlotType Cached_Mapping_Table::Evict_one_slot(LPA_type& lpa)
	{
		assert(addressMap.size() > 0);
		addressMap.erase(lruList.back().first);
		lpa = UNIQUE_KEY_TO_LPN(lruList.back().second->Stream_id,lruList.back().first);
		CMTSlotType evictedItem = *lruList.back().second;
		delete lruList.back().second;
		lruList.pop_back();
	
		return evictedItem;
	}

	bool Cached_Mapping_Table::Is_dirty(const stream_id_type streamID, const LPA_type lpa)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpa);
		auto it = addressMap.find(key);
		if (it == addressMap.end())
		{
			throw std::logic_error("The requested slot does not exist!");
		}

		return it->second->Dirty;
	}

	void Cached_Mapping_Table::Make_clean(const stream_id_type streamID, const LPA_type lpn)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpn);
		auto it = addressMap.find(key);
		if (it == addressMap.end()) {
			throw std::logic_error("The requested slot does not exist!");
		}

		it->second->Dirty = false;
	}


	AddressMappingDomain::AddressMappingDomain(unsigned int cmt_capacity, unsigned int cmt_entry_size, unsigned int no_of_translation_entries_per_page,
		Cached_Mapping_Table* CMT,
		Flash_Plane_Allocation_Scheme_Type PlaneAllocationScheme,
		flash_channel_ID_type* channel_ids, unsigned int channel_no, flash_chip_ID_type* chip_ids, unsigned int chip_no,
		flash_die_ID_type* die_ids, unsigned int die_no, flash_plane_ID_type* plane_ids, unsigned int plane_no,
		PPA_type total_physical_sectors_no, LHA_type total_logical_sectors_no, unsigned int sectors_no_per_page) :
		CMT_entry_size(cmt_entry_size), Translation_entries_per_page(no_of_translation_entries_per_page), No_of_inserted_entries_in_preconditioning(0),
		PlaneAllocationScheme(PlaneAllocationScheme), Channel_no(channel_no), Chip_no(chip_no), Die_no(die_no), Plane_no(plane_no)
	{
		Total_physical_pages_no = total_physical_sectors_no / sectors_no_per_page;
		max_logical_sector_address = total_logical_sectors_no;
		Total_logical_pages_no = (max_logical_sector_address / sectors_no_per_page) + (max_logical_sector_address % sectors_no_per_page == 0? 0 : 1);
		
		Channel_ids = new flash_channel_ID_type[channel_no];
		for (flash_channel_ID_type cid = 0; cid < channel_no; cid++) {
			Channel_ids[cid] = channel_ids[cid];
		}
		
		Chip_ids = new flash_chip_ID_type[chip_no];
		for (flash_chip_ID_type cid = 0; cid < chip_no; cid++) {
			Chip_ids[cid] = chip_ids[cid];
		}
		
		Die_ids = new flash_die_ID_type[die_no];
		for (flash_die_ID_type did = 0; did < die_no; did++) {
			Die_ids[did] = die_ids[did];
		}
		
		Plane_ids = new flash_plane_ID_type[plane_no];
		for (flash_plane_ID_type pid = 0; pid < plane_no; pid++) {
			Plane_ids[pid] = plane_ids[pid];
		}

		GlobalMappingTable = new GMTEntryType[Total_logical_pages_no];
		for (unsigned int i = 0; i < Total_logical_pages_no; i++) {
			GlobalMappingTable[i].PPA = NO_PPA;
			GlobalMappingTable[i].WrittenStateBitmap = UNWRITTEN_LOGICAL_PAGE;
			GlobalMappingTable[i].TimeStamp = 0;
		}

		//If CMT is NULL, then each address mapping domain should create its own CMT
		if (CMT == NULL) {
			//Each flow (address mapping domain) has its own CMT, so CMT is create here in the constructor
			this->CMT = new Cached_Mapping_Table(cmt_capacity);
		} else {
			//The entire CMT space is shared among concurrently running flows (i.e., address mapping domains of all flow)
			this->CMT = CMT;
		}

		Total_translation_pages_no = MVPN_type(Total_logical_pages_no / Translation_entries_per_page);
		GlobalTranslationDirectory = new GTDEntryType[Total_translation_pages_no + 1];
		for (MVPN_type i = 0; i <= Total_translation_pages_no; i++) {
			GlobalTranslationDirectory[i].MPPN = (MPPN_type)NO_MPPN;
			GlobalTranslationDirectory[i].TimeStamp = INVALID_TIME_STAMP;
		}
	}

	AddressMappingDomain::~AddressMappingDomain()
	{
		delete CMT;
		delete[] GlobalMappingTable;
		delete[] GlobalTranslationDirectory;

		auto read_entry = Waiting_unmapped_read_transactions.begin();
		while (read_entry != Waiting_unmapped_read_transactions.end()) {
			delete read_entry->second;
			Waiting_unmapped_read_transactions.erase(read_entry++);
		}

		auto entry_write = Waiting_unmapped_program_transactions.begin();
		while (entry_write != Waiting_unmapped_program_transactions.end()) {
			delete entry_write->second;
			Waiting_unmapped_program_transactions.erase(entry_write++);
		}

		delete[] Channel_ids;
		delete[] Chip_ids;
		delete[] Die_ids;
		delete[] Plane_ids;
	}

	inline void AddressMappingDomain::Update_mapping_info(const bool ideal_mapping, const stream_id_type stream_id, const LPA_type lpa, const PPA_type ppa, const page_status_type page_status_bitmap)
	{
			GlobalMappingTable[lpa].PPA = ppa;
			GlobalMappingTable[lpa].WrittenStateBitmap = page_status_bitmap;
			GlobalMappingTable[lpa].TimeStamp = CurrentTimeStamp;
		if (ideal_mapping) {
			GlobalMappingTable[lpa].PPA = ppa;
			GlobalMappingTable[lpa].WrittenStateBitmap = page_status_bitmap;
			GlobalMappingTable[lpa].TimeStamp = CurrentTimeStamp;
		} else {
			CMT->Update_mapping_info(stream_id, lpa, ppa, page_status_bitmap);
		}
	}

	inline page_status_type AddressMappingDomain::Get_page_status(const bool ideal_mapping, const stream_id_type stream_id, const LPA_type lpa)
	{
		if (ideal_mapping) {
			return GlobalMappingTable[lpa].WrittenStateBitmap;
		} else {
			return CMT->Get_bitmap_vector_of_written_sectors(stream_id, lpa);
		}
	}

	inline PPA_type AddressMappingDomain::Get_ppa(const bool ideal_mapping, const stream_id_type stream_id, const LPA_type lpa, bool touch)
	{
		if (ideal_mapping) {
			return GlobalMappingTable[lpa].PPA;
		} else {
			return CMT->Retrieve_ppa(stream_id, lpa, touch);
		}
	}

	inline PPA_type AddressMappingDomain::Get_ppa_for_preconditioning(const stream_id_type stream_id, const LPA_type lpa)
	{
		return GlobalMappingTable[lpa].PPA;
	}

	inline bool AddressMappingDomain::Mapping_entry_accessible(const bool ideal_mapping, const stream_id_type stream_id, const LPA_type lpa)
	{
		if (ideal_mapping) {
			return true;
		} else {
			return CMT->Exists(stream_id, lpa);
		}
	}

	Address_Mapping_Unit_Page_Level* Address_Mapping_Unit_Page_Level::_my_instance = NULL;
	Address_Mapping_Unit_Page_Level::Address_Mapping_Unit_Page_Level(const sim_object_id_type& id, FTL* ftl, NVM_PHY_ONFI* flash_controller, Flash_Block_Manager_Base* block_manager,
		bool ideal_mapping_table, unsigned int cmt_capacity_in_byte, Flash_Plane_Allocation_Scheme_Type PlaneAllocationScheme,
		unsigned int concurrent_stream_no,
		unsigned int channel_count, unsigned int chip_no_per_channel, unsigned int die_no_per_chip, unsigned int plane_no_per_die,
		std::vector<std::vector<flash_channel_ID_type>> stream_channel_ids, std::vector<std::vector<flash_chip_ID_type>> stream_chip_ids,
		std::vector<std::vector<flash_die_ID_type>> stream_die_ids, std::vector<std::vector<flash_plane_ID_type>> stream_plane_ids,
		unsigned int Block_no_per_plane, unsigned int Page_no_per_block, unsigned int SectorsPerPage, unsigned int PageSizeInByte,
		double Overprovisioning_ratio, CMT_Sharing_Mode sharing_mode, bool fold_large_addresses)
		: Address_Mapping_Unit_Base(id, ftl, flash_controller, block_manager, ideal_mapping_table,
			concurrent_stream_no, channel_count, chip_no_per_channel, die_no_per_chip, plane_no_per_die,
			Block_no_per_plane, Page_no_per_block, SectorsPerPage, PageSizeInByte, Overprovisioning_ratio, sharing_mode, fold_large_addresses)
	{
		_my_instance = this;
		if (auto* nvddr2 = dynamic_cast<NVM_PHY_ONFI_NVDDR2*>(flash_controller)) {
			pacs = nvddr2->Get_pacs();
		}
		domains = new AddressMappingDomain*[no_of_input_streams];

		Write_transactions_for_overfull_planes = new std::set<NVM_Transaction_Flash_WR*>***[channel_count];
		for (unsigned int channel_id = 0; channel_id < channel_count; channel_id++) {
			Write_transactions_for_overfull_planes[channel_id] = new std::set<NVM_Transaction_Flash_WR*>**[chip_no_per_channel];
			for (unsigned int chip_id = 0; chip_id < chip_no_per_channel; chip_id++) {
				Write_transactions_for_overfull_planes[channel_id][chip_id] = new std::set<NVM_Transaction_Flash_WR*>*[die_no_per_chip];
				for (unsigned int die_id = 0; die_id < die_no_per_chip; die_id++) {
					Write_transactions_for_overfull_planes[channel_id][chip_id][die_id] = new std::set<NVM_Transaction_Flash_WR*>[plane_no_per_die];
				}
			}
		}

		flash_channel_ID_type* channel_ids = NULL;
		flash_channel_ID_type* chip_ids = NULL;
		flash_channel_ID_type* die_ids = NULL;
		flash_channel_ID_type* plane_ids = NULL;
		for (unsigned int domainID = 0; domainID < no_of_input_streams; domainID++) {
			/* Since we want to have the same mapping table entry size for all streams, the entry size
			*  is calculated at this level and then pass it to the constructors of mapping domains
			* entry size = sizeOf(lpa) + sizeOf(ppn) + sizeOf(bit vector that shows written sectors of a page)
			*/
			CMT_entry_size = (unsigned int)std::ceil(((2 * std::log2(total_physical_pages_no)) + sector_no_per_page) / 8);
			//In GTD we do not need to store lpa
			GTD_entry_size = (unsigned int)std::ceil((std::log2(total_physical_pages_no) + sector_no_per_page) / 8);
			no_of_translation_entries_per_page = (SectorsPerPage * SECTOR_SIZE_IN_BYTE) / GTD_entry_size;

			CMT_entry_size = CMT_entry_size/2;
			
			Cached_Mapping_Table* sharedCMT = NULL;
			unsigned int per_stream_cmt_capacity = 0;
			cmt_capacity = cmt_capacity_in_byte / CMT_entry_size;
			std::cout<<"log2(total_physical_pages_no):"<<std::log2(total_physical_pages_no)<<std::endl;
			std::cout<<"sector_no_per_page:"<<sector_no_per_page<<std::endl;
			std::cout<<"CMTentrysize:"<<CMT_entry_size<<std::endl;
			std::cout<<"CMTentrycount:"<<cmt_capacity<<std::endl;
			std::cout<<"GTD_entry_size:"<<GTD_entry_size<<std::endl;
			std::cout<<"translation_entries_per_page:"<<no_of_translation_entries_per_page<<std::endl;
			switch (sharing_mode) {
				case CMT_Sharing_Mode::SHARED:
					per_stream_cmt_capacity = cmt_capacity;
					sharedCMT = new Cached_Mapping_Table(cmt_capacity);
					break;
				case CMT_Sharing_Mode::EQUAL_SIZE_PARTITIONING:
					per_stream_cmt_capacity = cmt_capacity / no_of_input_streams;
					break;
			}


			channel_ids = new flash_channel_ID_type[stream_channel_ids[domainID].size()];
			for (unsigned int i = 0; i < stream_channel_ids[domainID].size(); i++) {
				if (stream_channel_ids[domainID][i] < channel_count) {
					channel_ids[i] = stream_channel_ids[domainID][i];
				} else {
					PRINT_ERROR("Invalid channel ID specified for I/O flow " << domainID);
				}
			}

			chip_ids = new flash_channel_ID_type[stream_chip_ids[domainID].size()];
			for (unsigned int i = 0; i < stream_chip_ids[domainID].size(); i++) {
				if (stream_chip_ids[domainID][i] < chip_no_per_channel) {
					chip_ids[i] = stream_chip_ids[domainID][i];
				} else {
					PRINT_ERROR("Invalid chip ID specified for I/O flow " << domainID);
				}
			}

			die_ids = new flash_channel_ID_type[stream_die_ids[domainID].size()];
			for (unsigned int i = 0; i < stream_die_ids[domainID].size(); i++) {
				if (stream_die_ids[domainID][i] < die_no_per_chip) {
					die_ids[i] = stream_die_ids[domainID][i];
				} else {
					PRINT_ERROR("Invalid die ID specified for I/O flow " << domainID);
				}
			}

			plane_ids = new flash_channel_ID_type[stream_plane_ids[domainID].size()];
			for (unsigned int i = 0; i < stream_plane_ids[domainID].size(); i++) {
				if (stream_plane_ids[domainID][i] < plane_no_per_die) {
					plane_ids[i] = stream_plane_ids[domainID][i];
				} else {
					PRINT_ERROR("Invalid plane ID specified for I/O flow " << domainID);
				}
			}

			domains[domainID] = new AddressMappingDomain(per_stream_cmt_capacity, CMT_entry_size, no_of_translation_entries_per_page,
				sharedCMT,
				PlaneAllocationScheme,
				channel_ids, (unsigned int)(stream_channel_ids[domainID].size()), chip_ids, (unsigned int)(stream_chip_ids[domainID].size()), die_ids, 
				(unsigned int)(stream_die_ids[domainID].size()), plane_ids, (unsigned int)(stream_plane_ids[domainID].size()),
				Utils::Logical_Address_Partitioning_Unit::PDA_count_allocate_to_flow(domainID), Utils::Logical_Address_Partitioning_Unit::LHA_count_allocate_to_flow_from_device_view(domainID),
				sector_no_per_page);
			delete[] channel_ids;
			delete[] chip_ids;
			delete[] die_ids;
			delete[] plane_ids;
		}
	}

	Address_Mapping_Unit_Page_Level::~Address_Mapping_Unit_Page_Level()
	{
		for (unsigned int i = 0; i < no_of_input_streams; i++) {
			delete domains[i];
		}
		delete[] domains;
		for(unsigned int channel_id = 0;channel_id < channel_count; channel_id++){
			for(unsigned int chip_id = 0; chip_id < chip_no_per_channel ; chip_id++){
				for(unsigned int die_id = 0; die_id < die_no_per_chip; die_id++){
					delete[] Write_transactions_for_overfull_planes[channel_id][chip_id][die_id];
				}
				delete[] Write_transactions_for_overfull_planes[channel_id][chip_id];
			}
			delete[] Write_transactions_for_overfull_planes[channel_id];
		}
		delete[] Write_transactions_for_overfull_planes;
	}

	void Address_Mapping_Unit_Page_Level::Setup_triggers()
	{
		Sim_Object::Setup_triggers();
		flash_controller->ConnectToTransactionServicedSignal(handle_transaction_serviced_signal_from_PHY);
	}

	void Address_Mapping_Unit_Page_Level::Start_simulation()
	{
		Store_mapping_table_on_flash_at_start();
	}

	void Address_Mapping_Unit_Page_Level::Validate_simulation_config()
	{
	}

	void Address_Mapping_Unit_Page_Level::Execute_simulator_event(MQSimEngine::Sim_Event* event)
	{
		if (dlv) dlv->Dispatch();
		if (hsap) hsap->Start_rewrite();
	}

	void Address_Mapping_Unit_Page_Level::Enable_dlv(Flash_Block_Manager& blocks, NVM::FlashMemory::DLV_Media& media, bool gc_only, bool balance, bool nvme)
	{
		dlv.reset(new DLV(*this, blocks, *static_cast<NVM_PHY_ONFI_NVDDR2*>(flash_controller), media, gc_only, balance, nvme));
		ftl->TSU->Set_dlv(dlv.get());
	}

	void Address_Mapping_Unit_Page_Level::Enable_hsap(unsigned int seed, HsaP_Options options)
	{
		hsap.reset(new HsaP(*this, seed, options));
		ftl->TSU->Set_hsap(hsap.get());
	}

	void Address_Mapping_Unit_Page_Level::Store_mapping_table_on_flash_at_start()
	{
		if (mapping_table_stored_on_flash) {
			return;
		}
		//Since address translation functions work on flash transactions
		//Stats::Precondition = 1;
		NVM_Transaction_Flash_WR* dummy_tr = new NVM_Transaction_Flash_WR(Transaction_Source_Type::MAPPING, 0, 0,
			NO_LPA, 0, NULL, 0, NULL, 0, 0);
		for (unsigned int stream_id = 0; stream_id < no_of_input_streams; stream_id++) {
			dummy_tr->Stream_id = stream_id;
			for (MVPN_type translation_page_id = 0; translation_page_id < domains[stream_id]->Total_translation_pages_no; translation_page_id++) {
				dummy_tr->LPA = (LPA_type)translation_page_id;
				allocate_plane_for_preconditioning(stream_id,dummy_tr->LPA,dummy_tr->Address);
				//allocate_plane_for_translation_write(dummy_tr);
				allocate_page_in_plane_for_translation_write(dummy_tr, (MVPN_type)dummy_tr->LPA, false);
				flash_controller->Change_flash_page_status_for_preconditioning(dummy_tr->Address, dummy_tr->LPA);
			}
			//std::cout<<"translation_page_count"<<domains[stream_id]->Total_translation_pages_no<<std::endl;
		}
		mapping_table_stored_on_flash = true;
		//Stats::Precondition = 0;
	}

	int Address_Mapping_Unit_Page_Level::Bring_to_CMT_for_preconditioning(stream_id_type stream_id, LPA_type lpa)
	{
		if (domains[stream_id]->GlobalMappingTable[lpa].PPA == NO_PPA) {
			PRINT_ERROR("Touching an unallocated logical address in preconditioning!")
		}

		if (domains[stream_id]->CMT->Exists(stream_id, lpa)) {
			return domains[stream_id]->No_of_inserted_entries_in_preconditioning;
		}

		if (domains[stream_id]->CMT->Check_free_slot_availability()) {
			domains[stream_id]->CMT->Reserve_slot_for_lpn(stream_id, lpa);
			domains[stream_id]->CMT->Insert_new_mapping_info(stream_id, lpa,
				domains[stream_id]->GlobalMappingTable[lpa].PPA, domains[stream_id]->GlobalMappingTable[lpa].WrittenStateBitmap);
		} else {
			LPA_type evicted_lpa;
			domains[stream_id]->CMT->Evict_one_slot(evicted_lpa);
			domains[stream_id]->CMT->Reserve_slot_for_lpn(stream_id, lpa);
			domains[stream_id]->CMT->Insert_new_mapping_info(stream_id, lpa,
				domains[stream_id]->GlobalMappingTable[lpa].PPA, domains[stream_id]->GlobalMappingTable[lpa].WrittenStateBitmap);
		}
		domains[stream_id]->No_of_inserted_entries_in_preconditioning++;
		
		return domains[stream_id]->No_of_inserted_entries_in_preconditioning;
	}

	unsigned int Address_Mapping_Unit_Page_Level::Get_cmt_capacity()
	{
		return cmt_capacity;
	}

	unsigned int Address_Mapping_Unit_Page_Level::Get_current_cmt_occupancy_for_stream(stream_id_type stream_id)
	{
		return domains[stream_id]->No_of_inserted_entries_in_preconditioning;
	}

	using NVM::FlashMemory::Physical_Page_Address;

	static bool same_page(const Physical_Page_Address& a, const Physical_Page_Address& b)
	{
		return a.ChannelID == b.ChannelID && a.ChipID == b.ChipID && a.DieID == b.DieID
			&& a.PlaneID == b.PlaneID && a.BlockID == b.BlockID && a.PageID == b.PageID;
	}

	static void set_current_write_page(Physical_Page_Address& address, const PlaneBookKeepingType& plane, stream_id_type stream)
	{
		const auto* block = plane.Data_wf[stream];
		address.BlockID = block->BlockID;
		address.PageID = block->Current_page_write_index;
	}

	static Physical_Page_Address cwdp_target(LPA_type lpa, const AddressMappingDomain& domain)
	{
		return Physical_Page_Address(domain.Channel_ids[lpa % domain.Channel_no],
			domain.Chip_ids[(lpa / domain.Channel_no) % domain.Chip_no],
			domain.Die_ids[(lpa / (domain.Chip_no * domain.Channel_no)) % domain.Die_no],
			domain.Plane_ids[(lpa / (domain.Die_no * domain.Chip_no * domain.Channel_no)) % domain.Plane_no]);
	}

	static Physical_Page_Address pcwd_target(LPA_type lpa, const AddressMappingDomain& domain)
	{
		const auto plane = domain.Plane_ids[lpa % domain.Plane_no];
		return Physical_Page_Address(domain.Channel_ids[(lpa / domain.Plane_no) % domain.Channel_no],
			domain.Chip_ids[(lpa / (domain.Plane_no * domain.Channel_no)) % domain.Chip_no],
			domain.Die_ids[(lpa / (domain.Plane_no * domain.Channel_no * domain.Chip_no)) % domain.Die_no], plane);
	}

	void Address_Mapping_Unit_Page_Level::align_hsap_writes(const std::list<NVM_Transaction*>& transactions)
	{
		if (plane_no_per_die < 2 || transactions.size() < plane_no_per_die) return;
		const auto stream = transactions.front()->Stream_id;
		auto& domain = *domains[stream];
		if (domain.Plane_no != plane_no_per_die) return;

		using Die = std::array<unsigned int, 3>;
		std::map<Die, std::vector<std::vector<NVM_Transaction_Flash_WR*>>> candidates;
		for (auto* transaction : transactions) {
			auto* write = static_cast<NVM_Transaction_Flash_WR*>(transaction);
			write->Address = write->HsaP_pcwd ? pcwd_target(write->LPA, domain) : cwdp_target(write->LPA, domain);
			const auto& address = write->Address;
			auto& by_plane = candidates[{{address.ChannelID, address.ChipID, address.DieID}}];
			if (by_plane.empty()) by_plane.resize(plane_no_per_die);
			by_plane[address.PlaneID].push_back(write);
		}
		for (const auto& die : candidates) {
			const auto& by_plane = die.second;
			const auto stripes = std::min_element(by_plane.begin(), by_plane.end(),
				[](const std::vector<NVM_Transaction_Flash_WR*>& lhs, const std::vector<NVM_Transaction_Flash_WR*>& rhs) {
					return lhs.size() < rhs.size();
				})->size();
			for (std::size_t i = 0; i < stripes; ++i) {
				bool writable = true;
				for (const auto& plane : by_plane) {
					const auto& page = *plane[i];
					writable = writable && !is_lpa_locked_for_gc(stream, page.LPA)
						&& domain.Mapping_entry_accessible(ideal_mapping_table, stream, page.LPA)
						&& !ftl->GC_and_WL_Unit->Stop_servicing_writes(page.Address);
				}
				if (!writable) continue;
				const auto group = hsap->Record_aligned_group(plane_no_per_die);
				for (const auto& plane : by_plane) {
					auto* page = plane[i];
					page->HsaP_aligned_group = group;
					if (!query_cmt(page) || page->Address.PageID != by_plane.front()[i]->Address.PageID) {
						throw std::logic_error("HsaP aligned stripe could not be allocated at one page offset");
					}
				}
				// GC must see all the new mappings before it can choose a victim.
				if (by_plane.front()[i]->Address.PageID == 0) {
					for (const auto& plane : by_plane) {
						const auto& address = plane[i]->Address;
						ftl->GC_and_WL_Unit->Check_gc_required(block_manager->Get_pool_size(address), address);
					}
				}
			}
		}
	}

	HsaP::Rewrite_Result Address_Mapping_Unit_Page_Level::start_hsap_rewrite(stream_id_type stream, LPA_type lpa)
	{
		using Result = HsaP::Rewrite_Result;
		if (is_lpa_locked_for_gc(stream, lpa)) return Result::BUSY;
		PPA_type source;
		page_status_type sectors;
		Get_data_mapping_info_for_gc(stream, lpa, source, sectors);
		if (source == NO_PPA || sectors == 0) return Result::UNNECESSARY;
		const auto old = Convert_ppa_to_address(source);
		const auto destination = cwdp_target(lpa, *domains[stream]);
		if (old.ChannelID == destination.ChannelID && old.ChipID == destination.ChipID
			&& old.DieID == destination.DieID && old.PlaneID == destination.PlaneID) return Result::UNNECESSARY;
		const auto* phy = static_cast<NVM_PHY_ONFI_NVDDR2*>(flash_controller);
		auto& source_block = block_manager->Get_plane_bookkeeping_entry(old)->Blocks[old.BlockID];
		if (source_block.Has_ongoing_gc_wl || source_block.Ongoing_user_program_count || source_block.Ongoing_user_read_count
			|| ftl->GC_and_WL_Unit->Stop_servicing_writes(destination)
			|| !phy->Get_die_load_snapshot(old).idle || !phy->Get_die_load_snapshot(destination).idle) return Result::BUSY;

		// Keep the old PPA mapped and protected until the replacement has been programmed.
		Set_barrier_for_accessing_lpa(stream, lpa);
		source_block.HsaP_rewrite_source = true;
		hsap_rewrite_source = source;
		block_manager->Read_transaction_issued(old);
		const auto bytes = count_sector_no_from_status_bitmap(sectors) * SECTOR_SIZE_IN_BYTE;
		auto* read = new NVM_Transaction_Flash_RD(Transaction_Source_Type::HSAP_REWRITE, stream, bytes, lpa,
			source, old, nullptr, 0, nullptr, sectors, Simulator->Time());
		read->RelatedWrite = new NVM_Transaction_Flash_WR(Transaction_Source_Type::HSAP_REWRITE, stream, bytes, lpa,
			NO_PPA, destination, nullptr, 0, read, sectors, Simulator->Time());
		ftl->TSU->Prepare_for_transaction_submit();
		ftl->TSU->Submit_transaction(read);
		ftl->TSU->Schedule();
		return Result::STARTED;
	}

	bool Address_Mapping_Unit_Page_Level::prepare_hsap_rewrite_program(NVM_Transaction_Flash_WR& write)
	{
		auto& destination = write.Address;
		const auto* phy = static_cast<NVM_PHY_ONFI_NVDDR2*>(flash_controller);
		if (ftl->GC_and_WL_Unit->Stop_servicing_writes(destination) || !phy->Get_die_load_snapshot(destination).idle) return false;
		block_manager->Allocate_block_and_page_in_plane_for_user_write(write.Stream_id, destination, write.LPA);
		write.PPA = Convert_address_to_ppa(destination);
		return true;
	}

	void Address_Mapping_Unit_Page_Level::complete_hsap_rewrite(const NVM_Transaction_Flash& transaction)
	{
		if (transaction.Type == Transaction_Type::READ) {
			const auto& read = static_cast<const NVM_Transaction_Flash_RD&>(transaction);
			block_manager->Read_transaction_serviced(read.Address);
			auto* write = read.RelatedWrite;
			write->RelatedRead = nullptr;
			write->Content = read.Content;
			ftl->TSU->Prepare_for_transaction_submit();
			ftl->TSU->Submit_transaction(write);
			ftl->TSU->Schedule();
			return;
		}
		const auto& write = static_cast<const NVM_Transaction_Flash_WR&>(transaction);
		const auto old = Convert_ppa_to_address(hsap_rewrite_source);
		auto& domain = *domains[write.Stream_id];
		const bool use_gmt = ideal_mapping_table || !domain.Mapping_entry_accessible(ideal_mapping_table, write.Stream_id, write.LPA);
		if (domain.Get_ppa(use_gmt, write.Stream_id, write.LPA, false) != hsap_rewrite_source) {
			throw std::logic_error("HsaP rewrite source changed during relocation");
		}
		const auto& address = write.Address;
		flash_controller->Set_metadata(address.ChannelID, address.ChipID, address.DieID, address.PlaneID,
			address.BlockID, address.PageID, write.LPA);
		domain.Update_mapping_info(use_gmt, write.Stream_id, write.LPA, write.PPA, write.write_sectors_bitmap);
		block_manager->Invalidate_page_in_block(write.Stream_id, old);
		block_manager->Get_plane_bookkeeping_entry(old)->Blocks[old.BlockID].HsaP_rewrite_source = false;
		block_manager->Program_transaction_serviced(address);
		hsap_rewrite_source = NO_PPA;
		++Stats::write_to_nand;
		Remove_barrier_for_accessing_lpa(write.Stream_id, write.LPA);
	}

	DLV_HWS::Wait Address_Mapping_Unit_Page_Level::get_dlv_target(const NVM_Transaction_Flash& transaction,
		Physical_Page_Address& address, bool gc_only, bool& overlaps_wl,
		std::vector<double>& staged, std::size_t& redirected)
	{
		const auto stream = transaction.Stream_id;
		const auto lpa = transaction.LPA;
		if (is_lpa_locked_for_gc(stream, lpa)) return DLV_HWS::Wait::LPA;
		auto& domain = *domains[stream];
		address = cwdp_target(lpa, domain);
		if (!staged.empty()) {
			// DLV-LB: plan only within the stream's domain. Account for siblings
			// not yet visible to the PHY, without reserving rejected HWS plans.
			auto& phy = *static_cast<NVM_PHY_ONFI_NVDDR2*>(flash_controller);
			const auto original = address;
			const auto count = domain.Channel_no * domain.Chip_no * domain.Die_no * domain.Plane_no;
			using Rank = std::tuple<double, long long, bool, bool>;
			Rank best;
			bool found = false, selected_wl = false;
			auto reason = DLV_HWS::Wait::Space;
			for (unsigned int i = 0; i < count; ++i) {
				auto candidate = cwdp_target(i, domain);
				auto& plane = *block_manager->Get_plane_bookkeeping_entry(candidate);
				bool wl = false;
				const auto gate = DLV_HWS::write_gate(plane, ftl->GC_and_WL_Unit->Stop_servicing_writes(candidate), gc_only, wl);
				if (gate != DLV_HWS::Wait::Eligible) {
					if (gate != DLV_HWS::Wait::Space) reason = gate;
					continue;
				}
				const auto die = die_index(candidate);
				const Rank rank(phy.Get_die_load_snapshot(candidate).ready_time + staged.at(die),
					-static_cast<long long>(plane.Get_free_block_pool_size()), die != die_index(original),
					candidate.PlaneID != original.PlaneID);
				if (!found || rank < best) {
					found = true;
					best = rank;
					address = candidate;
					selected_wl = wl;
				}
			}
			if (!found) return reason;
			overlaps_wl |= selected_wl;
			redirected += die_index(address) != die_index(original) || address.PlaneID != original.PlaneID;
			auto normal = address;
			static_cast<Flash_Block_Manager*>(block_manager)->Preview_dlv_write_page(normal, stream, false, 0);
			staged[die_index(address)] += phy.Get_chip(address.ChannelID, address.ChipID)->Get_dlv_program_latency(normal, false);
			return DLV_HWS::Wait::Eligible;
		}
		if (transaction.Type == Transaction_Type::WRITE) {
			const auto* plane = block_manager->Get_plane_bookkeeping_entry(address);
			return DLV_HWS::write_gate(*plane, ftl->GC_and_WL_Unit->Stop_servicing_writes(address), gc_only, overlaps_wl);
		}
		const auto ppa = domain.Mapping_entry_accessible(ideal_mapping_table, stream, lpa)
			? domain.Get_ppa(ideal_mapping_table, stream, lpa, false) : domain.GlobalMappingTable[lpa].PPA;
		if (ppa != NO_PPA) {
			Convert_ppa_to_address(ppa, address);
		} else {
			set_current_write_page(address, *block_manager->Get_plane_bookkeeping_entry(address), stream);
		}
		return DLV_HWS::Wait::Eligible;
	}

	void Address_Mapping_Unit_Page_Level::record_write_load(
		const std::list<NVM_Transaction*>& transactions, NVM_PHY_ONFI_NVDDR2& phy)
	{
		const auto& domain = *domains[transactions.front()->Stream_id];
		std::vector<bool> candidate_dies;
		if (domain.Die_no > 1) {
			candidate_dies.resize(die_no_per_chip);
			for (const auto* transaction : transactions) {
				candidate_dies[cwdp_target(static_cast<const NVM_Transaction_Flash*>(transaction)->LPA, domain).DieID] = true;
			}
		}
		double min_load = std::numeric_limits<double>::infinity(), max_load = 0;
		bool all_idle = true;
		for (unsigned int c = 0; c < domain.Channel_no; ++c) {
			for (unsigned int w = 0; w < domain.Chip_no; ++w) {
				for (unsigned int d = 0; d < domain.Die_no; ++d) {
					const auto die = domain.Die_ids[d];
					if (!candidate_dies.empty() && !candidate_dies[die]) {
						continue;
					}
					for (unsigned int p = 0; p < domain.Plane_no; ++p) {
						const Physical_Page_Address address(domain.Channel_ids[c], domain.Chip_ids[w], die, domain.Plane_ids[p]);
						if (ftl->GC_and_WL_Unit->Stop_servicing_writes(address)) {
							continue;
						}
						const auto snapshot = phy.Get_die_load_snapshot(address);
						min_load = std::min(min_load, snapshot.ready_time);
						max_load = std::max(max_load, snapshot.ready_time);
						all_idle = all_idle && snapshot.idle;
						break;
					}
				}
			}
		}
		if (std::isfinite(min_load)) {
			phy.Record_write_load(transactions.size() > 1, all_idle, max_load - min_load);
		}
	}

	void Address_Mapping_Unit_Page_Level::Translate_lpa_to_ppa_and_dispatch(const std::list<NVM_Transaction*>& transactionList)
	{
		if (dlv && !transactionList.empty()) {
			const auto* first = transactionList.front();
			if (first->Source == Transaction_Source_Type::USERIO && first->UserIORequest
				&& &transactionList == &first->UserIORequest->Transaction_list) {
				dlv->Enqueue(*first->UserIORequest);
				return;
			}
		}
		dispatch_transactions(transactionList);
	}

	void Address_Mapping_Unit_Page_Level::dispatch_transactions(const std::list<NVM_Transaction*>& transactionList)
	{
		const auto decision_time = Simulator->Time();
		auto* phy = static_cast<NVM_PHY_ONFI_NVDDR2*>(flash_controller);
		const auto* first = transactionList.empty() ? nullptr : transactionList.front();
		const bool observe_write = phy->Workload_intensity_stats_enabled() && first
			&& first->Type == Transaction_Type::WRITE && first->Source == Transaction_Source_Type::USERIO
			&& first->UserIORequest && &transactionList == &first->UserIORequest->Transaction_list
			&& domains[first->Stream_id]->PlaneAllocationScheme == Flash_Plane_Allocation_Scheme_Type::CWDP;
		if (observe_write) {
			record_write_load(transactionList, *phy);
		}
		if (hsap && first && first->Source == Transaction_Source_Type::USERIO && first->UserIORequest
			&& &transactionList == &first->UserIORequest->Transaction_list) {
			hsap->Begin_request(*first->UserIORequest);
			if (first->Type == Transaction_Type::WRITE) align_hsap_writes(transactionList);
		}
		const bool adaptive_single_page = transactionList.size() == 1 && pacs && pacs->Adaptive_options().enabled;
		const auto plan = pacs && pacs->Request_level_enabled() && (transactionList.size() > 1 || adaptive_single_page)
			? plan_pacs_request(transactionList) : PACS_Write_Plan{};
		const bool uses_block_timings = !plan.addresses.empty() && !pacs->Uses_online_program_profiling()
			&& phy->Get_chip(0, 0)->Has_PE_profiles();
		Write_Allocation_Batch batch;
		const bool track_lb = transactionList.size() > 1 && phy->LB_enabled();
		const auto lb_plan = track_lb && phy->lb_beam.width ? plan_lb_request(transactionList) : std::vector<Physical_Page_Address>{};
		bool applying_lb_plan = !lb_plan.empty();
		const bool track_pacs = transactionList.size() > 1 && pacs && !pacs->Request_level_enabled()
			&& std::any_of(transactionList.begin(), transactionList.end(), [](const NVM_Transaction* transaction) {
				return transaction->Type == Transaction_Type::WRITE && transaction->Source == Transaction_Source_Type::USERIO
					&& transaction->UserIORequest;
			});
		const auto die_count = static_cast<std::size_t>(channel_count) * chip_no_per_channel * die_no_per_chip;
		if (track_lb) {
			batch.lb_transactions.resize(die_count);
			if (phy->LB_uses_latency()) {
				batch.lb_load.resize(die_count);
			}
		}
		if (track_pacs) {
			batch.pacs_channel_work.resize(channel_count);
			batch.pacs_die_work.resize(die_count);
		}
		const auto* staged = track_lb || track_pacs ? &batch : nullptr;
		std::size_t next_target = 0, redirected_pages = 0, crossed_pages = 0, changed_planes = 0, placed_as_planned = 0, placed_pages = 0;
		for (std::list<NVM_Transaction*>::const_iterator it = transactionList.begin();
			it != transactionList.end(); ) {
			auto* transaction = static_cast<NVM_Transaction_Flash*>(*(it++));
			const auto* target = applying_lb_plan ? &lb_plan[next_target++]
				: plan.addresses.empty() ? nullptr : &plan.addresses[next_target++];
			// The aligned stripes already have their physical addresses.
			bool placed = hsap && transaction->Physical_address_determined;
			if (!placed) {
				if (is_lpa_locked_for_gc(transaction->Stream_id, transaction->LPA)) {
					applying_lb_plan = false;
					manage_user_transaction_facing_barrier(transaction);
					continue;
				}
				placed = query_cmt(transaction, target, staged);
			}
			// A GC barrier or frontier change invalidates all subsequent speculative offsets.
			if (applying_lb_plan) {
				applying_lb_plan = placed && same_page(transaction->Address, *target);
				if (applying_lb_plan) ++phy->lb_beam.pages;
			}
			if (placed && staged) {
				// The batch is submitted to the TSU after all of its pages have been mapped.
				const auto record = [&](const NVM_Transaction_Flash& entry) {
					if (track_lb) {
						const auto index = die_index(entry.Address);
						++batch.lb_transactions[index];
						if (phy->LB_uses_latency()) {
							phy->Stage_lb_work(batch.lb_load[index], entry);
						}
					} else {
						record_pacs_batch_work(entry, *phy, batch);
					}
				};
				record(*transaction);
				if (transaction->Type == Transaction_Type::WRITE) {
					const auto* related_read = static_cast<NVM_Transaction_Flash_WR*>(transaction)->RelatedRead;
					if (related_read) {
						record(*related_read);
					}
				}
			}
			if (placed && (!plan.addresses.empty() || observe_write)) {
				const auto original = cwdp_target(transaction->LPA, *domains[transaction->Stream_id]);
				const auto& address = transaction->Address;
				const bool channel_changed = address.ChannelID != original.ChannelID;
				const bool plane_changed = address.PlaneID != original.PlaneID;
				crossed_pages += channel_changed;
				changed_planes += plane_changed;
				redirected_pages += channel_changed || address.ChipID != original.ChipID || plane_changed;
				++placed_pages;
				placed_as_planned += target && address.ChannelID == target->ChannelID && address.ChipID == target->ChipID
					&& address.DieID == target->DieID && address.PlaneID == target->PlaneID
					&& (!uses_block_timings || (address.BlockID == target->BlockID && address.PageID == target->PageID));
			}
		}
		if (applying_lb_plan && next_target == lb_plan.size()) ++phy->lb_beam.committed;
		if (!plan.addresses.empty() && adaptive_single_page) {
			pacs->Record_single_page_plan(crossed_pages != 0, changed_planes != 0);
		} else if (!plan.addresses.empty()) {
			pacs->Record_request_plan(redirected_pages, crossed_pages, changed_planes);
			if (plan.estimated_duration > 0 && placed_as_planned == plan.addresses.size()) {
				pacs->Track_request_prediction(transactionList.front()->UserIORequest, placed_as_planned,
					decision_time, plan.estimated_duration, crossed_pages != 0);
			}
		}
		if (!plan.addresses.empty() && pacs->Adaptive_options().record_wl_decisions) {
			pacs->Record_wl_plan_commit(plan.addresses.size() > 1, placed_as_planned == plan.addresses.size());
		}
		if (observe_write && placed_pages == transactionList.size()) {
			phy->Record_write_placement(placed_pages > 1, placed_pages, crossed_pages);
		}

		if (transactionList.size() > 0) {
			ftl->TSU->Prepare_for_transaction_submit();
			for (std::list<NVM_Transaction*>::const_iterator it = transactionList.begin();
				it != transactionList.end(); it++) {
				if (((NVM_Transaction_Flash*)(*it))->Physical_address_determined) {
					ftl->TSU->Submit_transaction(static_cast<NVM_Transaction_Flash*>(*it));
					if (((NVM_Transaction_Flash*)(*it))->Type == Transaction_Type::WRITE) {
						Stats::write_to_nand++;

						if (((NVM_Transaction_Flash_WR*)(*it))->RelatedRead != NULL) {
							ftl->TSU->Submit_transaction(((NVM_Transaction_Flash_WR*)(*it))->RelatedRead);
						}
					}
				}


			}

			
			ftl->TSU->Schedule();
		}
	}

	bool Address_Mapping_Unit_Page_Level::query_cmt(NVM_Transaction_Flash* transaction, const Physical_Page_Address* planned_address,
		const Write_Allocation_Batch* batch)
	{
		stream_id_type stream_id = transaction->Stream_id;
		Stats::total_CMT_queries++;
		Stats::total_CMT_queries_per_stream[stream_id]++;

		if (domains[stream_id]->Mapping_entry_accessible(ideal_mapping_table, stream_id, transaction->LPA))//Either limited or unlimited CMT
		{
			Stats::CMT_hits_per_stream[stream_id]++;
			Stats::CMT_hits++;
			if (transaction->Type == Transaction_Type::READ) {
				Stats::total_readTR_CMT_queries_per_stream[stream_id]++;
				Stats::total_readTR_CMT_queries++;
				Stats::readTR_CMT_hits_per_stream[stream_id]++;
				Stats::readTR_CMT_hits++;
			} else {
				//This is a write transaction
				Stats::total_writeTR_CMT_queries++;
				Stats::total_writeTR_CMT_queries_per_stream[stream_id]++;
				Stats::writeTR_CMT_hits++;
				Stats::writeTR_CMT_hits_per_stream[stream_id]++;
			}

			if (translate_lpa_to_ppa(stream_id, transaction, planned_address, batch)) {
				return true;
			} else {
				mange_unsuccessful_translation(transaction);
				return false;
			}
		} else {//Limited CMT
			//Maybe we can catch mapping data from an on-the-fly write back request
				Stats::CMT_miss++;
				Stats::CMT_miss_per_stream[stream_id]++;
			if (request_mapping_entry(stream_id, transaction->LPA)) {
				if (transaction->Type == Transaction_Type::READ) {
					Stats::total_readTR_CMT_queries++;
					Stats::total_readTR_CMT_queries_per_stream[stream_id]++;
					Stats::readTR_CMT_miss++;
					Stats::readTR_CMT_miss_per_stream[stream_id]++;
				} else { //This is a write transaction
					Stats::total_writeTR_CMT_queries++;
					Stats::total_writeTR_CMT_queries_per_stream[stream_id]++;
					Stats::writeTR_CMT_miss++;
					Stats::writeTR_CMT_miss_per_stream[stream_id]++;
				}
				if (translate_lpa_to_ppa(stream_id, transaction, planned_address, batch)) {
					return true;
				} else {
					mange_unsuccessful_translation(transaction);
					return false;
				}
			} else {
				if (transaction->Type == Transaction_Type::READ) {
					Stats::total_readTR_CMT_queries++;
					Stats::total_readTR_CMT_queries_per_stream[stream_id]++;
					Stats::readTR_CMT_miss++;
					Stats::readTR_CMT_miss_per_stream[stream_id]++;
					domains[stream_id]->Waiting_unmapped_read_transactions.insert(std::pair<LPA_type, NVM_Transaction_Flash*>(transaction->LPA, transaction));
				} else {//This is a write transaction
					Stats::total_writeTR_CMT_queries++;
					Stats::total_writeTR_CMT_queries_per_stream[stream_id]++;
					Stats::writeTR_CMT_miss++;
					Stats::writeTR_CMT_miss_per_stream[stream_id]++;
					domains[stream_id]->Waiting_unmapped_program_transactions.insert(std::pair<LPA_type, NVM_Transaction_Flash*>(transaction->LPA, transaction));
				}
			}

			return false;
		}
	}

	/*This function should be invoked only if the address translation entry exists in CMT.
	* Otherwise, the call to the CMT->Rerieve_ppa, within this function, will throw an exception.
	*/
	bool Address_Mapping_Unit_Page_Level::translate_lpa_to_ppa(stream_id_type streamID, NVM_Transaction_Flash* transaction,
		const Physical_Page_Address* planned_address, const Write_Allocation_Batch* batch)
	{
		PPA_type ppa = domains[streamID]->Get_ppa(ideal_mapping_table, streamID, transaction->LPA);

		if (transaction->Type == Transaction_Type::READ) {
			if (ppa == NO_PPA) {
				//std::cout<<"read ...."<<std::endl;
				ppa = online_create_entry_for_reads(transaction->LPA, streamID, transaction->Address, ((NVM_Transaction_Flash_RD*)transaction)->read_sectors_bitmap);
				block_manager->Program_transaction_serviced(transaction->Address);
				//flash_controller->Change_flash_page_status_for_preconditioning(transaction->Address, transaction->LPA);
				Stats::online_read_count++;

				Stats::channel_origin[transaction->Address.ChannelID]++;
				Stats::channel_total[transaction->Address.ChannelID]++;
			}
			transaction->PPA = ppa;
			Convert_ppa_to_address(transaction->PPA, transaction->Address);
			block_manager->Read_transaction_issued(transaction->Address);

			transaction->Physical_address_determined = true;

			int channelid= transaction->Address.ChannelID;
			transaction->UserIORequest->read_channel[channelid]++;
			
			return true;
		} else {//This is a write transaction
			allocate_plane_for_user_write((NVM_Transaction_Flash_WR*)transaction, planned_address, batch);
			//there are too few free pages remaining only for GC
			if (ftl->GC_and_WL_Unit->Stop_servicing_writes(transaction->Address)){
				return false;
			}
			allocate_page_in_plane_for_user_write((NVM_Transaction_Flash_WR*)transaction, false);
			
			Stats::channel_origin[transaction->Address.ChannelID]++;
			if (transaction->Source == Transaction_Source_Type::USERIO || transaction->Source == Transaction_Source_Type::CACHE) {
				++block_manager->Get_plane_bookkeeping_entry(transaction->Address)->Host_Write_Pages;
			}

			transaction->Physical_address_determined = true;
			
			return true;
		}
	}
	
	void Address_Mapping_Unit_Page_Level::Precondition_trace_reads(stream_id_type stream_id,
		const std::map<LPA_type, page_status_type>& read_sectors, LPA_type occupied_pages_per_plane)
	{
		auto& domain = *domains[stream_id];
		for (const auto& page : read_sectors) {
			const auto lpa = page.first;
			if (lpa >= domain.Total_logical_pages_no) throw std::out_of_range("Trace preconditioning LPA is outside the stream");
			Physical_Page_Address address;
			allocate_plane_for_preconditioning(stream_id, lpa, address);
			const auto* plane = block_manager->Get_plane_bookkeeping_entry(address);
			if (plane->Valid_pages_count >= occupied_pages_per_plane) {
				throw std::invalid_argument("Trace read footprint exceeds the physical preconditioning target on a plane");
			}
			block_manager->Allocate_block_and_page_in_plane_for_precondition(stream_id, address, lpa);
			flash_controller->Change_flash_page_status_for_preconditioning(address, lpa);
			domain.GlobalMappingTable[lpa] = {Convert_address_to_ppa(address), page.second, 0};
		}
	}

	void Address_Mapping_Unit_Page_Level::Allocate_address_for_preconditioning(const stream_id_type stream_id, std::map<LPA_type, page_status_type>& lpa_list, std::vector<double>& steady_state_distribution)
	{
		int idx = 0;
		std::vector<LPA_type>**** assigned_lpas = new std::vector<LPA_type>***[channel_count];
		for (unsigned int channel_cntr = 0; channel_cntr < channel_count; channel_cntr++) {
			assigned_lpas[channel_cntr] = new std::vector<LPA_type>**[chip_no_per_channel];
			for (unsigned int chip_cntr = 0; chip_cntr < chip_no_per_channel; chip_cntr++) {
				assigned_lpas[channel_cntr][chip_cntr] = new std::vector<LPA_type>*[die_no_per_chip];
				for (unsigned int die_cntr = 0; die_cntr < die_no_per_chip; die_cntr++) {
					assigned_lpas[channel_cntr][chip_cntr][die_cntr] = new std::vector<LPA_type>[plane_no_per_die];
				}
			}
		}

		//First: distribute LPAs to planes
		NVM::FlashMemory::Physical_Page_Address plane_address;
		for (auto lpa = lpa_list.begin(); lpa != lpa_list.end();) {
			if ((*lpa).first >= domains[stream_id]->Total_logical_pages_no) {
				PRINT_ERROR("Out of range LPA specified for preconditioning! LPA shoud be smaller than " << domains[stream_id]->Total_logical_pages_no << ", but it is " << (*lpa).first)
			}
			PPA_type ppa = domains[stream_id]->Get_ppa_for_preconditioning(stream_id, (*lpa).first);
			if (ppa != NO_LPA) {
				PRINT_ERROR("Calling address allocation for a previously allocated LPA during preconditioning!")
			}
			allocate_plane_for_preconditioning(stream_id, (*lpa).first, plane_address);
			if (LPA_type(Utils::Logical_Address_Partitioning_Unit::Get_share_of_physcial_pages_in_plane(plane_address.ChannelID, plane_address.ChipID, plane_address.DieID, plane_address.PlaneID) * page_no_per_plane)
				> assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size()) {
				assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].push_back((*lpa).first);
				lpa++;
			} else {
				lpa_list.erase(lpa++);
			}
		}

		//Second: distribute LPAs within planes based on the steady-state status of blocks
		//unsigned int safe_guard_band = ftl->GC_and_WL_Unit->Get_minimum_number_of_free_pages_before_GC();
		for (unsigned int channel_cntr = 0; channel_cntr < domains[stream_id]->Channel_no; channel_cntr++) {
			for (unsigned int chip_cntr = 0; chip_cntr < domains[stream_id]->Chip_no; chip_cntr++) {
				for (unsigned int die_cntr = 0; die_cntr < domains[stream_id]->Die_no; die_cntr++) {
					for (unsigned int plane_cntr = 0; plane_cntr < domains[stream_id]->Plane_no; plane_cntr++) {
						plane_address.ChannelID = domains[stream_id]->Channel_ids[channel_cntr];
						plane_address.ChipID = domains[stream_id]->Chip_ids[chip_cntr];
						plane_address.DieID = domains[stream_id]->Die_ids[die_cntr];
						plane_address.PlaneID = domains[stream_id]->Plane_ids[plane_cntr];

						unsigned int physical_block_consumption_goal = (unsigned int)(double(block_no_per_plane - ftl->GC_and_WL_Unit->Get_minimum_number_of_free_pages_before_GC() * 2)
							* Utils::Logical_Address_Partitioning_Unit::Get_share_of_physcial_pages_in_plane(plane_address.ChannelID, plane_address.ChipID, plane_address.DieID, plane_address.PlaneID));

						//Adjust the average
						double model_average = 0;
						std::vector<double> adjusted_steady_state_distribution;
						//Check if probability distribution is correct 
						for (unsigned int i = 0; i <= pages_no_per_block; i++) {
							model_average += steady_state_distribution[i] * double(i) / double(pages_no_per_block);
							adjusted_steady_state_distribution.push_back(steady_state_distribution[i]);
						}
						double real_average = double(assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size()) / (physical_block_consumption_goal * pages_no_per_block);
						if (std::abs(model_average - real_average) * pages_no_per_block > 0.9999) {
							int displacement_index = int((real_average - model_average) * pages_no_per_block);
							if (displacement_index > 0) {
								for (int i = 0; i < displacement_index; i++) {
									adjusted_steady_state_distribution[i] = 0;
								}
								for (int i = displacement_index; i < int(pages_no_per_block); i++) {
									adjusted_steady_state_distribution[i] = steady_state_distribution[i - displacement_index];
								}
							} else {
								displacement_index *= -1;
								for (int i = 0; i < int(pages_no_per_block) - displacement_index; i++) {
									adjusted_steady_state_distribution[i] = steady_state_distribution[i + displacement_index];
								}
								for (int i = int(pages_no_per_block) - displacement_index; i < int(pages_no_per_block); i++) {
									adjusted_steady_state_distribution[i] = 0;
								}
							}
						}

						//Check if it is possible to find a PPA for each LPA with current proability assignments 
						unsigned int total_valid_pages = 0;
						for (int valid_pages_in_block = pages_no_per_block; valid_pages_in_block >= 0; valid_pages_in_block--) {
							total_valid_pages += valid_pages_in_block * (unsigned int)(adjusted_steady_state_distribution[valid_pages_in_block] * physical_block_consumption_goal);
						}
						unsigned int pages_need_PPA = 0;//The number of LPAs that remain unassigned due to imperfect probability assignments
						if (total_valid_pages < assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size()) {
							pages_need_PPA = (unsigned int)(assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size()) - total_valid_pages;
						}
						
						unsigned int remaining_blocks_to_consume = physical_block_consumption_goal;
						for (int valid_pages_in_block = pages_no_per_block; valid_pages_in_block >= 0; valid_pages_in_block--) {
							unsigned int block_no_with_x_valid_page = (unsigned int)(adjusted_steady_state_distribution[valid_pages_in_block] * physical_block_consumption_goal);
							if (block_no_with_x_valid_page > 0 && pages_need_PPA > 0) {
								block_no_with_x_valid_page += (pages_need_PPA / valid_pages_in_block) + (pages_need_PPA % valid_pages_in_block == 0 ? 0 : 1);
								pages_need_PPA = 0;
							}

							if (block_no_with_x_valid_page <= remaining_blocks_to_consume) {
								remaining_blocks_to_consume -= block_no_with_x_valid_page;
							} else {
								block_no_with_x_valid_page = remaining_blocks_to_consume;
								remaining_blocks_to_consume = 0;
							}

							for (unsigned int block_cntr = 0; block_cntr < block_no_with_x_valid_page; block_cntr++) {
								//Assign physical addresses
								std::vector<NVM::FlashMemory::Physical_Page_Address> addresses;
								if (assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size() < valid_pages_in_block) {
									valid_pages_in_block = int(assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size());
								}
								for (int page_cntr = 0; page_cntr < valid_pages_in_block; page_cntr++) {
									NVM::FlashMemory::Physical_Page_Address addr(plane_address.ChannelID, plane_address.ChipID, plane_address.DieID, plane_address.PlaneID, 0, 0);
									addresses.push_back(addr);
								}

								block_manager->Allocate_Pages_in_block_and_invalidate_remaining_for_preconditioning(stream_id, plane_address, addresses);

								//Update mapping table
								for (auto const &address : addresses) {
									LPA_type lpa = assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].back();
									assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].pop_back();
									

									PPA_type ppa = Convert_address_to_ppa(address);
									

									flash_controller->Change_memory_status_preconditioning(&address, &lpa);

									domains[stream_id]->GlobalMappingTable[lpa].PPA = ppa;
									domains[stream_id]->GlobalMappingTable[lpa].WrittenStateBitmap = (*lpa_list.find(lpa)).second;
									domains[stream_id]->GlobalMappingTable[lpa].TimeStamp = 0;
								}
							}
						}
						if (assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size() > 0) {
							PRINT_ERROR("It is not possible to assign PPA to all LPAs in Allocate_address_for_preconditioning! It is not safe to continue preconditioning." << assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size())
						}
					}
				}
			}
		}

		for (unsigned int channel_cntr = 0; channel_cntr < channel_count; channel_cntr++) {
			for (unsigned int chip_cntr = 0; chip_cntr < chip_no_per_channel; chip_cntr++) {
				for (unsigned int die_cntr = 0; die_cntr < die_no_per_chip; die_cntr++) {
					delete[] assigned_lpas[channel_cntr][chip_cntr][die_cntr];
				}
				delete[] assigned_lpas[channel_cntr][chip_cntr];
			}
			delete[] assigned_lpas[channel_cntr];
		}
		delete[] assigned_lpas;
	}

	void Address_Mapping_Unit_Page_Level::Allocate_new_page_for_gc(NVM_Transaction_Flash_WR* transaction, bool is_translation_page)
	{
		if (is_translation_page) {
			MPPN_type mppn = domains[transaction->Stream_id]->GlobalTranslationDirectory[transaction->LPA].MPPN;
			if (mppn == NO_MPPN) {
				PRINT_ERROR("Unexpected situation occured for gc write in Allocate_new_page_for_gc function!")
			}

			allocate_page_in_plane_for_translation_write(transaction, (MVPN_type)transaction->LPA, true);
			transaction->Physical_address_determined = true;
		} else {
			if (!domains[transaction->Stream_id]->Mapping_entry_accessible(ideal_mapping_table, transaction->Stream_id, transaction->LPA)) {
				 if(!domains[transaction->Stream_id]->CMT->Exists_withoutData(transaction->Stream_id, transaction->LPA)){
					if (!domains[transaction->Stream_id]->CMT->Check_free_slot_availability()) {
						LPA_type evicted_lpa;
						CMTSlotType evictedItem = domains[transaction->Stream_id]->CMT->Evict_one_slot(evicted_lpa);
						if (evictedItem.Dirty) {
							/* In order to eliminate possible race conditions for the requests that
							* will access the evicted lpa in the near future (before the translation
							* write finishes), MQSim updates GMT (the on flash mapping table) right
							* after eviction happens.*/
							domains[transaction->Stream_id]->GlobalMappingTable[evicted_lpa].PPA = evictedItem.PPA;
							domains[transaction->Stream_id]->GlobalMappingTable[evicted_lpa].WrittenStateBitmap = evictedItem.WrittenStateBitmap;
							if (domains[transaction->Stream_id]->GlobalMappingTable[evicted_lpa].TimeStamp > CurrentTimeStamp) {
								throw std::logic_error("Unexpected situation occured in handling GMT!");
							}
							domains[transaction->Stream_id]->GlobalMappingTable[evicted_lpa].TimeStamp = CurrentTimeStamp;
							generate_flash_writeback_request_for_mapping_data(transaction->Stream_id, evicted_lpa);
						}
					}
					domains[transaction->Stream_id]->CMT->Reserve_slot_for_lpn(transaction->Stream_id, transaction->LPA);
				 }

				domains[transaction->Stream_id]->CMT->Insert_new_mapping_info(transaction->Stream_id, transaction->LPA, Convert_address_to_ppa(transaction->Address), transaction->write_sectors_bitmap);
			}

			allocate_page_in_plane_for_user_write(transaction, true);
			transaction->Physical_address_determined = true;

			//the mapping entry should be updated
			stream_id_type stream_id = transaction->Stream_id;
			Stats::total_CMT_queries++;
			Stats::total_CMT_queries_per_stream[stream_id]++;

			//either limited or unlimited mapping
			// if (domains[stream_id]->Mapping_entry_accessible(ideal_mapping_table, stream_id, transaction->LPA)|| domains[stream_id]->CMT->Exists_withoutData(stream_id, transaction->LPA))
			if (domains[stream_id]->Mapping_entry_accessible(ideal_mapping_table, stream_id, transaction->LPA)){
				Stats::CMT_hits++;
				Stats::CMT_hits_per_stream[stream_id]++;
				Stats::total_writeTR_CMT_queries++;
				Stats::total_writeTR_CMT_queries_per_stream[stream_id]++;
				Stats::writeTR_CMT_hits++;
				Stats::writeTR_CMT_hits_per_stream[stream_id]++;
				domains[stream_id]->Update_mapping_info(ideal_mapping_table, stream_id, transaction->LPA, transaction->PPA, transaction->write_sectors_bitmap);
			} 
			// domains[stream_id]->Update_mapping_info(true, stream_id, transaction->LPA, transaction->PPA, transaction->write_sectors_bitmap);
			else { //the else block only executed for non-ideal mapping table in which CMT has a limited capacity and mapping data is read/written from/to the flash storage
				if (!domains[stream_id]->CMT->Check_free_slot_availability()) {
					LPA_type evicted_lpa;
					CMTSlotType evictedItem = domains[stream_id]->CMT->Evict_one_slot(evicted_lpa);
					if (evictedItem.Dirty) {
						/* In order to eliminate possible race conditions for the requests that
						* will access the evicted lpa in the near future (before the translation
						* write finishes), MQSim updates GMT (the on flash mapping table) right
						* after eviction happens.*/
						domains[stream_id]->GlobalMappingTable[evicted_lpa].PPA = evictedItem.PPA;
						domains[stream_id]->GlobalMappingTable[evicted_lpa].WrittenStateBitmap = evictedItem.WrittenStateBitmap;
						if (domains[stream_id]->GlobalMappingTable[evicted_lpa].TimeStamp > CurrentTimeStamp)
							throw std::logic_error("Unexpected situation occured in handling GMT!");
						domains[stream_id]->GlobalMappingTable[evicted_lpa].TimeStamp = CurrentTimeStamp;
						generate_flash_writeback_request_for_mapping_data(stream_id, evicted_lpa);
					}
				}
				domains[stream_id]->CMT->Reserve_slot_for_lpn(stream_id, transaction->LPA);
				domains[stream_id]->CMT->Insert_new_mapping_info(stream_id, transaction->LPA, transaction->PPA, transaction->write_sectors_bitmap);
			}
		}
	}

	void Address_Mapping_Unit_Page_Level::allocate_plane_for_preconditioning(stream_id_type stream_id, LPA_type lpn, NVM::FlashMemory::Physical_Page_Address& targetAddress)
	{
		AddressMappingDomain* domain = domains[stream_id];

		switch (domain->PlaneAllocationScheme) {
			case Flash_Plane_Allocation_Scheme_Type::CWDP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CWPD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Channel_no * domain->Chip_no * domain->Plane_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Channel_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CDWP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CDPW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CPWD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CPDW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Plane_no)];
				break;
				//Static: Way first
			case Flash_Plane_Allocation_Scheme_Type::WCDP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no * domain->Die_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WCPD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no * domain->Plane_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WDCP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WDPC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WPCD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WPDC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Plane_no)];
				break;
				//Static: Die first
			case Flash_Plane_Allocation_Scheme_Type::DCWP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Die_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DCPW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Die_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no * domain->Plane_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DWCP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Die_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DWPC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Die_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DPCW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Die_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DPWC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Die_no) % domain->Plane_no)];
				break;
				//Static: Plane first
			case Flash_Plane_Allocation_Scheme_Type::PCWD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no * domain->Chip_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PCDW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no * domain->Die_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PWCD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PWDC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PDCW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PDWC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			default:
				PRINT_ERROR("Unknown plane allocation scheme type!")
		}
	}

	void Address_Mapping_Unit_Page_Level::allocate_plane_for_user_write(NVM_Transaction_Flash_WR* transaction,
		const Physical_Page_Address* planned_address, const Write_Allocation_Batch* batch)
	{
		LPA_type lpn = transaction->LPA;
		NVM::FlashMemory::Physical_Page_Address& targetAddress = transaction->Address;
		AddressMappingDomain* domain = domains[transaction->Stream_id];

		switch (domain->PlaneAllocationScheme) {
			case Flash_Plane_Allocation_Scheme_Type::CWDP:{
				// The HWS reservation and the submitted program must use the same plane.
				if (!(dlv && dlv->Balancing() && transaction->DLV_tracked)) {
					targetAddress = transaction->HsaP_pcwd ? pcwd_target(lpn, *domain) : cwdp_target(lpn, *domain);
				}

				if (pacs && transaction->Source == Transaction_Source_Type::USERIO && transaction->UserIORequest) {
					if (planned_address && !ftl->GC_and_WL_Unit->Stop_servicing_writes(*planned_address)) {
						targetAddress = *planned_address;
					} else if (!pacs->Request_level_enabled()) {
						select_pacs_greedy_write_target(transaction, *domain, batch);
					} else {
						select_pacs_write_target(transaction, *domain);
					}
				} else if (auto* lepa = ftl->TSU->Get_lepa()) {
					if (transaction->Source == Transaction_Source_Type::USERIO || transaction->Source == Transaction_Source_Type::CACHE) {
						select_lepa_write_target(transaction, *domain, *lepa);
					}
				} else if (static_cast<NVM_PHY_ONFI_NVDDR2*>(flash_controller)->LB_enabled()
					&& (transaction->Source == Transaction_Source_Type::USERIO || transaction->Source == Transaction_Source_Type::CACHE)) {
					select_lb_write_target(transaction, *domain, batch, planned_address);
				}

				if (auto* tsu = dynamic_cast<TSU_Priority_OutOfOrder*>(ftl->TSU)) {
					Stats::write_count++;
					Stats::write_wait += tsu->get_write_transaction_wait(targetAddress);
				}
				//*****
				// NVM_Transaction*  nvmtran = dynamic_cast<NVM_Transaction*>(transaction);
				// TSU_Base* tsu = dynamic_cast<TSU_Base*>(ftl->TSU);
				// TSU_Priority_OutOfOrder* tsupo=dynamic_cast<TSU_Priority_OutOfOrder*>(tsu);
				// targetAddress.ChannelID=tsupo->get_target_channel(targetAddress);
				// //******
				break;	
			}
			case Flash_Plane_Allocation_Scheme_Type::CWPD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Channel_no * domain->Chip_no * domain->Plane_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Channel_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CDWP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CDPW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CPWD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CPDW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Plane_no)];
				break;
				//Static: Way first
			case Flash_Plane_Allocation_Scheme_Type::WCDP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no * domain->Die_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WCPD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no * domain->Plane_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WDCP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WDPC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WPCD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WPDC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Plane_no)];
				break;
				//Static: Die first
			case Flash_Plane_Allocation_Scheme_Type::DCWP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Die_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DCPW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Die_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no * domain->Plane_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DWCP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Die_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DWPC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Die_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DPCW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Die_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DPWC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Die_no) % domain->Plane_no)];
				break;
				//Static: Plane first
			case Flash_Plane_Allocation_Scheme_Type::PCWD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no * domain->Chip_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PCDW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no * domain->Die_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PWCD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PWDC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PDCW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PDWC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			default:
				PRINT_ERROR("Unknown plane allocation scheme type!")
		}
	}

	// Snapshot the resident part of one aligned logical group. Do not use stale
	// mappings for pages this request replaces or issue extra CMT reads.
	std::vector<uint8_t> Address_Mapping_Unit_Page_Level::lb_group_neighbors(
		stream_id_type stream, LPA_type lpa, LPA_type group_size, const std::unordered_set<LPA_type>* replaced)
	{
		auto& domain = *domains[stream];
		std::vector<uint8_t> counts(std::size_t(channel_count) * chip_no_per_channel * die_no_per_chip);
		const auto start = lpa - lpa % group_size;
		const auto end = start + std::min(group_size, domain.Total_logical_pages_no - start);
		for (auto neighbor = start; neighbor < end; ++neighbor) {
			if (neighbor == lpa || (replaced && replaced->count(neighbor)) || is_lpa_locked_for_gc(stream, neighbor)
				|| !domain.Mapping_entry_accessible(ideal_mapping_table, stream, neighbor)) continue;
			const auto ppa = domain.Get_ppa(ideal_mapping_table, stream, neighbor, false);
			if (ppa != NO_PPA) ++counts[die_index(Convert_ppa_to_address(ppa))];
		}
		return counts;
	}

	// Search in transaction order. Only retained prefixes own resource clocks and
	// frontier offsets. No speculative allocation mutates the FTL or LB counters.
	std::vector<Physical_Page_Address> Address_Mapping_Unit_Page_Level::plan_lb_request(
		const std::list<NVM_Transaction*>& transactions)
	{
		const auto* first = transactions.front();
		const auto* request = first->UserIORequest;
		const auto stream = first->Stream_id;
		auto& domain = *domains[stream];
		if (first->Type != Transaction_Type::WRITE || first->Source != Transaction_Source_Type::USERIO
			|| !request || &transactions != &request->Transaction_list
			|| domain.PlaneAllocationScheme != Flash_Plane_Allocation_Scheme_Type::CWDP) return {};

		auto& phy = *static_cast<NVM_PHY_ONFI_NVDDR2*>(flash_controller);
		auto& stats = phy.lb_beam;
		++stats.requests;
		std::unordered_set<LPA_type> seen;
		struct Group { std::size_t remaining = 0, offset = std::numeric_limits<std::size_t>::max(); };
		std::unordered_map<LPA_type, Group> groups;
		const auto group_size = stats.read_group_size;
		for (const auto* entry : transactions) {
			if (entry->Type != Transaction_Type::WRITE || entry->Source != Transaction_Source_Type::USERIO
				|| entry->Stream_id != stream || entry->UserIORequest != request) return {};
			const auto* write = static_cast<const NVM_Transaction_Flash_WR*>(entry);
			if (write->Physical_address_determined || !seen.insert(write->LPA).second || is_lpa_locked_for_gc(stream, write->LPA)
				|| !domain.Mapping_entry_accessible(ideal_mapping_table, stream, write->LPA)) return {};
			if (group_size) ++groups[write->LPA / group_size].remaining;
		}

		struct State {
			std::vector<sim_time_type> die;
			std::vector<std::size_t> visits;
			// Future reads are a layout estimate, independent of the write clocks.
			std::vector<std::size_t> read_pages;
			std::size_t read_peak = 0;
			uint64_t read_pairs = 0;
			std::vector<uint8_t> group_pages;
			uint64_t group_pairs = 0;
			sim_time_type peak = 0;
			long double penalty = 0;
			std::size_t path = 0;
		};
		struct Slot {
			Physical_Page_Address page;
			sim_time_type program;
			long double penalty;
		};
		struct Lane {
			Physical_Page_Address base;
			const PlaneBookKeepingType* plane;
			std::size_t die;
			std::vector<Slot> slots;
		};
		std::vector<State> beam(1), next;
		beam[0].die.resize(std::size_t(channel_count) * chip_no_per_channel * die_no_per_chip);
		std::vector<Lane> lanes;
		for (unsigned int c = 0; c < domain.Channel_no; ++c) {
			const auto channel = domain.Channel_ids[c];
			for (unsigned int w = 0; w < domain.Chip_no; ++w) {
				for (unsigned int d = 0; d < domain.Die_no; ++d) {
					Physical_Page_Address address(channel, domain.Chip_ids[w], domain.Die_ids[d]);
					const auto die = die_index(address);
					beam[0].die[die] = phy.Get_die_queued_media_time(address) + phy.Get_lb_remaining_time(address);
					for (unsigned int p = 0; p < domain.Plane_no; ++p) {
						address.PlaneID = domain.Plane_ids[p];
						if (ftl->GC_and_WL_Unit->Stop_servicing_writes(address)) continue;
						auto* plane = block_manager->Get_plane_bookkeeping_entry(address);
						set_current_write_page(address, *plane, stream);
						lanes.push_back({address, plane, die, {}});
					}
				}
			}
		}
		beam[0].visits.resize(lanes.size());
		if (stats.read_aware) beam[0].read_pages.resize(beam[0].die.size());
		const long double read_weight = static_cast<long double>(stats.read_alpha) * stats.mean_read;
		// The nth visit to a plane uses the same physical page on every path.
		const auto resolve = [&](Lane& lane, std::size_t visit) -> const Slot* {
			if (visit < lane.slots.size()) return &lane.slots[visit];
			auto page = lane.base;
			const auto offset = page.PageID + visit;
			const auto consumed = offset / pages_no_per_block;
			const auto& pool = lane.plane->Free_block_pool;
			if (consumed > pool.size() || ftl->GC_and_WL_Unit->Insufficient_free_blocks_for_writes(pool.size() - consumed)) return nullptr;
			if (consumed) page.BlockID = std::next(pool.begin(), consumed - 1)->second->BlockID;
			page.PageID = static_cast<flash_page_ID_type>(offset % pages_no_per_block);
			lane.slots.push_back({page, phy.Estimate_lb_media_time(page, Transaction_Type::WRITE),
				phy.lb_space.Estimate(pool.size() - consumed)});
			return &lane.slots.back();
		};
		struct Step { std::size_t previous; Physical_Page_Address page; };
		struct Child {
			std::size_t parent, lane;
			sim_time_type finish, peak;
			long double penalty, score;
			bool other_die, other_plane;
		};
		const auto better = [](const Child& a, const Child& b) {
			return std::tie(a.score, a.peak, a.finish, a.other_die, a.other_plane, a.parent, a.lane)
				< std::tie(b.score, b.peak, b.finish, b.other_die, b.other_plane, b.parent, b.lane);
		};
		std::vector<Step> history;
		std::vector<Child> children;
		std::vector<std::size_t> free_offsets;
		std::size_t depth = 0;
		for (const auto* entry : transactions) {
			++depth;
			const auto* write = static_cast<const NVM_Transaction_Flash_WR*>(entry);
			// Each live group needs one bin per physical die on each path.
			// Reuse bins after the last visit, including for interleaved groups.
			std::size_t group_offset = 0;
			if (group_size) {
				auto& group = groups.at(write->LPA / group_size);
				if (group.offset == std::numeric_limits<std::size_t>::max()) {
					const auto resident = lb_group_neighbors(stream, write->LPA, group_size, &seen);
					group.offset = free_offsets.empty() ? beam.front().group_pages.size() : free_offsets.back();
					if (!free_offsets.empty()) free_offsets.pop_back();
					for (auto& state : beam) {
						if (group.offset == state.group_pages.size()) state.group_pages.resize(group.offset + resident.size());
						std::copy(resident.begin(), resident.end(), state.group_pages.begin() + group.offset);
					}
				}
				group_offset = group.offset;
				if (--group.remaining == 0) free_offsets.push_back(group_offset);
			}
			const auto original = cwdp_target(write->LPA, domain);
			const auto old = domain.Get_ppa(ideal_mapping_table, stream, write->LPA, false);
			const auto missing = domain.Get_page_status(ideal_mapping_table, stream, write->LPA) & ~write->write_sectors_bitmap;
			// Reuse R's media-only estimates. The PHY still schedules actual bus transfers.
			const bool needs_read = old != NO_PPA && missing;
			std::size_t source_die = 0;
			sim_time_type read_time = 0;
			if (needs_read) {
				const auto source = Convert_ppa_to_address(old);
				source_die = die_index(source);
				read_time = phy.Estimate_lb_media_time(source, Transaction_Type::READ);
			}
			children.clear();
			for (std::size_t i = 0; i < beam.size(); ++i) {
				auto& state = beam[i];
				// Charge the dependent read once, even when its destination shares this die.
				sim_time_type data_ready = 0;
				if (needs_read) {
					state.die[source_die] += read_time;
					data_ready = state.die[source_die];
				}
				for (std::size_t j = 0; j < lanes.size(); ++j) {
					auto& lane = lanes[j];
					const auto* slot = resolve(lane, state.visits[j]);
					if (!slot) continue;
					const auto finish = std::max(data_ready, state.die[lane.die]) + slot->program;
					const auto peak = std::max(state.peak, finish);
					const auto penalty = state.penalty + slot->penalty;
					// Score every extension before pruning. Only retained children need a counter update.
					auto score = peak + penalty / depth;
					if (read_weight > 0) {
						// A new page forms one pair with every earlier page on this die.
						const auto prior = state.read_pages[lane.die];
						const auto read_units = group_size ? state.group_pairs + state.group_pages[group_offset + lane.die]
							: stats.use_read_pairs ? state.read_pairs + prior
							: std::max(state.read_peak, prior + 1);
						score += read_weight * read_units;
					}
					children.push_back({i, j, finish, peak, penalty, score,
						lane.die != die_index(original), lane.base.PlaneID != original.PlaneID});
				}
			}
			if (children.empty()) return {};
			stats.expansions += children.size();
			const auto keep = std::min<std::size_t>(stats.width, children.size());
			std::partial_sort(children.begin(), children.begin() + keep, children.end(), better);
			next.resize(keep);
			for (std::size_t k = 0; k < keep; ++k) {
				const auto& choice = children[k];
				const auto& lane = lanes[choice.lane];
				auto& state = next[k];
				state = beam[choice.parent];
				const auto& slot = lane.slots[state.visits[choice.lane]++];
				history.push_back({state.path, slot.page});
				state.path = history.size() - 1;
				state.die[lane.die] = choice.finish;
				if (group_size) {
					// Only count pairs involving a new page. Resident-resident
					// pairs are constant across all paths at this depth.
					state.group_pairs += state.group_pages[group_offset + lane.die]++;
				}
				if (stats.read_aware) {
					state.read_pairs += state.read_pages[lane.die];
					state.read_peak = std::max(state.read_peak, ++state.read_pages[lane.die]);
				}
				state.peak = choice.peak;
				state.penalty = choice.penalty;
			}
			beam.swap(next);
		}
		std::vector<Physical_Page_Address> plan(depth);
		auto path = beam.front().path;
		while (depth) {
			plan[--depth] = history[path].page;
			path = history[path].previous;
		}
		++stats.planned;
		stats.planned_read_peak_sum += beam.front().read_peak;
		stats.planned_read_conflict_pairs += beam.front().read_pairs;
		stats.planned_group_pairs += beam.front().group_pairs;
		return plan;
	}

	Address_Mapping_Unit_Page_Level::PACS_Write_Plan Address_Mapping_Unit_Page_Level::plan_pacs_request(
		const std::list<NVM_Transaction*>& transactions)
	{
		const auto* first = transactions.front();
		const auto* request = first->UserIORequest;
		if (first->Type != Transaction_Type::WRITE || first->Source != Transaction_Source_Type::USERIO
			|| !request || &transactions != &request->Transaction_list) {
			return {};
		}
		const auto stream = first->Stream_id;
		auto& domain = *domains[stream];
		const bool cross_channel = pacs->Cross_channel_enabled() && domain.Channel_no > 1;
		const bool online_profiling = pacs->Uses_online_program_profiling();
		const auto& adaptive = pacs->Adaptive_options();
		const bool need_average = adaptive.use_average_latency || adaptive.record_wl_decisions;
		const bool need_configured = !adaptive.use_average_latency || adaptive.record_wl_decisions;
		const auto plane_options = online_profiling ? 1U : domain.Plane_no;
		if (domain.PlaneAllocationScheme != Flash_Plane_Allocation_Scheme_Type::CWDP
			|| (domain.Chip_no < 2 && plane_options < 2 && !cross_channel)) {
			return {};
		}

		struct Page {
			LPA_type lpa;
			Physical_Page_Address original, old_page;
			NVM_PHY_ONFI_NVDDR2::PACS_Read_Timing configured_read, average_read;
			unsigned int write_bytes;
			unsigned int reference_type;
		};
		const auto* phy = static_cast<NVM_PHY_ONFI_NVDDR2*>(flash_controller);
		std::vector<Page> pages;
		std::vector<Physical_Page_Address> original_plan;
		pages.reserve(transactions.size());
		original_plan.reserve(transactions.size());
		std::unordered_set<LPA_type> logical_pages;
		for (const auto* transaction : transactions) {
			if (transaction->Type != Transaction_Type::WRITE || transaction->Source != Transaction_Source_Type::USERIO
				|| transaction->Stream_id != stream || transaction->UserIORequest != request) {
				return {};
			}
			const auto* write = static_cast<const NVM_Transaction_Flash_WR*>(transaction);
			if (write->Physical_address_determined || !logical_pages.insert(write->LPA).second || is_lpa_locked_for_gc(stream, write->LPA)
				|| !domain.Mapping_entry_accessible(ideal_mapping_table, stream, write->LPA)) {
				return {};
			}
			Page page{};
			page.lpa = write->LPA;
			page.original = cwdp_target(write->LPA, domain);
			page.write_bytes = write->Data_and_metadata_size_in_byte;
			const auto old_ppa = domain.Get_ppa(ideal_mapping_table, stream, write->LPA, false);
			const auto read_sectors = domain.Get_page_status(ideal_mapping_table, stream, write->LPA) & ~write->write_sectors_bitmap;
			if (old_ppa != NO_PPA && read_sectors) {
				page.old_page = Convert_ppa_to_address(old_ppa);
				const auto bytes = count_sector_no_from_status_bitmap(read_sectors) * SECTOR_SIZE_IN_BYTE;
				if (need_configured) {
					page.configured_read = phy->Estimate_pacs_read(page.old_page, bytes, false);
				}
				if (need_average) {
					page.average_read = phy->Estimate_pacs_read(page.old_page, bytes, true);
				}
			}
			original_plan.push_back(page.original);
			pages.push_back(page);
		}

		const auto die_index = [this](const Physical_Page_Address& address) {
			return (std::size_t(address.ChannelID) * chip_no_per_channel + address.ChipID) * die_no_per_chip + address.DieID;
		};
		const auto plane_index = [this, &die_index](const Physical_Page_Address& address) {
			return die_index(address) * plane_no_per_die + address.PlaneID;
		};
		const auto die_count = std::size_t(channel_count) * chip_no_per_channel * die_no_per_chip;
		const auto read_weight = adaptive.read_parallelism_weight;
		const auto interference_weight = adaptive.read_write_interference_weight;
		const bool interference_aware = interference_weight > 0;
		std::vector<LPA_type> read_stripe_starts;
		std::vector<std::size_t> read_stripes;
		std::vector<unsigned int> resident_read_pages, planned_read_pages;
		const auto read_bins_per_stripe = die_count + channel_count;
		sim_time_type read_bus_time = 0;
		const auto add_read_page = [&](std::vector<unsigned int>& bins, std::size_t stripe, const Physical_Page_Address& address) {
			const auto offset = stripe * read_bins_per_stripe;
			++bins[offset + die_index(address)];
			++bins[offset + die_count + address.ChannelID];
		};
		if (read_weight > 0) {
			// One CWDP stripe covers one logical page per eligible die.
			const auto stripe_width = LPA_type(domain.Channel_no) * domain.Chip_no * domain.Die_no;
			for (const auto& page : pages) {
				const auto start = page.lpa - page.lpa % stripe_width;
				const auto found = std::find(read_stripe_starts.begin(), read_stripe_starts.end(), start);
				read_stripes.push_back(found - read_stripe_starts.begin());
				if (found == read_stripe_starts.end()) {
					read_stripe_starts.push_back(start);
				}
			}
			resident_read_pages.resize(read_stripe_starts.size() * read_bins_per_stripe);
			for (std::size_t stripe = 0; stripe < read_stripe_starts.size(); ++stripe) {
				const auto start = read_stripe_starts[stripe];
				const auto end = start + std::min(stripe_width, domain.Total_logical_pages_no - start);
				for (auto lpa = start; lpa < end; ++lpa) {
					if (logical_pages.count(lpa) || !domain.Mapping_entry_accessible(ideal_mapping_table, stream, lpa)) {
						continue;
					}
					const auto ppa = domain.Get_ppa(ideal_mapping_table, stream, lpa, false);
					if (ppa != NO_PPA) {
						add_read_page(resident_read_pages, stripe, Convert_ppa_to_address(ppa));
					}
				}
			}
			const auto read = phy->Estimate_pacs_read(original_plan.front(), page_size_in_byte);
			read_bus_time = read.command + read.data_out;
		}
		const auto estimate_read_cost = [&](const std::vector<Physical_Page_Address>& plan, bool use_average) {
			const auto read_latency = use_average ? adaptive.average_read_latency : adaptive.initial_read_latency;
			planned_read_pages = resident_read_pages;
			for (std::size_t i = 0; i < plan.size(); ++i) {
				add_read_page(planned_read_pages, read_stripes[i], plan[i]);
			}
			double time = 0;
			for (std::size_t stripe = 0; stripe < read_stripe_starts.size(); ++stripe) {
				const auto begin = planned_read_pages.begin() + stripe * read_bins_per_stripe;
				const auto channels_begin = begin + die_count;
				time += double(*std::max_element(begin, channels_begin)) * read_latency
					+ double(*std::max_element(channels_begin, begin + read_bins_per_stripe)) * read_bus_time;
			}
			return time / read_stripe_starts.size();
		};
		const auto objective = [&](double write_finish, const std::vector<Physical_Page_Address>& plan, double interference, bool use_average) {
			auto score = write_finish + static_cast<long double>(interference_weight) * interference;
			if (read_weight > 0) {
				score += static_cast<long double>(read_weight) * estimate_read_cost(plan, use_average);
			}
			return score;
		};
		std::vector<double> configured_die_ready(need_configured ? die_count : 0);
		std::vector<double> average_die_ready(need_average ? die_count : 0);
		std::vector<double> initial_channel_ready(channel_count);
		std::vector<double> read_activity(interference_aware ? die_count : 0);
		std::vector<std::size_t> initial_frontier(die_count * plane_no_per_die);
		std::vector<const PlaneBookKeepingType*> planes(initial_frontier.size());
		std::vector<bool> blocked(initial_frontier.size());
		const auto now = Simulator->Time();
		for (unsigned int channel = 0; channel < channel_count; ++channel) {
			initial_channel_ready[channel] = phy->Estimate_pacs_channel_ready(channel);
			for (unsigned int chip = 0; chip < chip_no_per_channel; ++chip) {
				for (unsigned int die = 0; die < die_no_per_chip; ++die) {
					Physical_Page_Address address(channel, chip, die);
					if (need_configured) {
						configured_die_ready[die_index(address)] = phy->Estimate_pacs_die_ready(address, false);
					}
					if (need_average) {
						average_die_ready[die_index(address)] = phy->Estimate_pacs_die_ready(address, true);
					}
					if (interference_aware) {
						read_activity[die_index(address)] = pacs->Recent_host_read_activity(address, now);
					}
					for (unsigned int plane = 0; plane < plane_no_per_die; ++plane) {
						address.PlaneID = plane;
						const auto index = plane_index(address);
						planes[index] = block_manager->Get_plane_bookkeeping_entry(address);
						initial_frontier[index] = planes[index]->Data_wf[stream]->Current_page_write_index;
						blocked[index] = ftl->GC_and_WL_Unit->Stop_servicing_writes(address);
					}
				}
			}
		}
		auto frontier = initial_frontier;
		const bool uses_block_timings = !online_profiling && flash_controller->Get_chip(0, 0)->Has_PE_profiles();
		const auto resolve_slot = [&](Physical_Page_Address& address, std::size_t slot) {
			const auto& plane = *planes[plane_index(address)];
			if (slot < pages_no_per_block) {
				address.BlockID = plane.Data_wf[stream]->BlockID;
				address.PageID = static_cast<flash_page_ID_type>(slot);
				return true;
			}
			address.PageID = static_cast<flash_page_ID_type>(slot % pages_no_per_block);
			// A static WL table and online page-type profiling only need the wrapped page ID.
			if (!uses_block_timings) {
				return true;
			}
			const auto blocks_consumed = slot / pages_no_per_block;
			if (blocks_consumed > plane.Free_block_pool.size()
				|| ftl->GC_and_WL_Unit->Insufficient_free_blocks_for_writes(plane.Free_block_pool.size() - blocks_consumed)) {
				return false;
			}
			// PACS and QSTR-MED are mutually exclusive. The host allocator takes
			// successive replacement frontiers from the front of this ordered pool.
			address.BlockID = std::next(plane.Free_block_pool.begin(), blocks_consumed - 1)->second->BlockID;
			return true;
		};
		const auto page_type_at = [this](const Physical_Page_Address& address) {
			return flash_controller->Get_chip(address.ChannelID, address.ChipID)->Get_page_type(address.PageID);
		};
		for (std::size_t i = 0; i < pages.size(); ++i) {
			auto& page = pages[i];
			const auto lane = plane_index(page.original);
			if (blocked[lane] || !resolve_slot(page.original, frontier[lane]++)) {
				return {};
			}
			if (online_profiling) {
				page.reference_type = page_type_at(page.original);
			}
			original_plan[i] = page.original;
		}

		enum class Pending { READ_COMMAND, READ_DATA_OUT, PROGRAM, DONE };
		std::vector<Pending> pending(pages.size());
		std::vector<double> program_times(pages.size()), data_ready(pages.size()), die_ready, channel_ready;
		const auto impossible = std::numeric_limits<double>::infinity();
		const auto estimate_plan = [&](const std::vector<Physical_Page_Address>& plan, std::vector<double>& finish, bool use_average) {
			frontier = initial_frontier;
			die_ready = use_average ? average_die_ready : configured_die_ready;
			channel_ready = initial_channel_ready;
			std::fill(data_ready.begin(), data_ready.end(), 0.0);
			for (std::size_t i = 0; i < pages.size(); ++i) {
				auto address = plan[i];
				if (!resolve_slot(address, frontier[plane_index(address)]++)) {
					return impossible;
				}
				const auto& original = pages[i].original;
				if (online_profiling && (plan[i].ChannelID != original.ChannelID || plan[i].ChipID != original.ChipID)) {
					const auto type = page_type_at(address);
					if (type != pages[i].reference_type || pacs->Estimate_program_latency(address, type) == 0) {
						return impossible;
					}
				}
				program_times[i] = phy->Estimate_pacs_page_program(address, use_average);
				const auto& read = use_average ? pages[i].average_read : pages[i].configured_read;
				pending[i] = read.command ? Pending::READ_COMMAND : Pending::PROGRAM;
			}

			// Reserve the bus only during command/data transfer. A source die stays occupied
			// by a read until the data is returned, even while the bus services other dies.
			double request_finish = 0;
			for (std::size_t programs_left = pages.size(); programs_left;) {
				std::size_t next = pages.size();
				double start = impossible;
				for (std::size_t i = 0; i < pages.size(); ++i) {
					if (pending[i] == Pending::DONE) {
						continue;
					}
					const auto& address = pending[i] == Pending::PROGRAM ? plan[i] : pages[i].old_page;
					const auto die_available = pending[i] == Pending::READ_DATA_OUT ? 0.0 : die_ready[die_index(address)];
					const auto earliest = std::max({channel_ready[address.ChannelID], die_available, data_ready[i]});
					if (earliest < start || (earliest == start && next < pages.size() && pending[i] < pending[next])) {
						start = earliest;
						next = i;
					}
				}
				if (next == pages.size()) {
					return impossible;
				}
				const auto& page = pages[next];
				const auto& read = use_average ? page.average_read : page.configured_read;
				switch (pending[next]) {
					case Pending::READ_COMMAND:
						channel_ready[page.old_page.ChannelID] = start + read.command;
						data_ready[next] = start + read.command + read.execution;
						die_ready[die_index(page.old_page)] = impossible;
						pending[next] = Pending::READ_DATA_OUT;
						break;
					case Pending::READ_DATA_OUT:
						data_ready[next] = start + read.data_out;
						channel_ready[page.old_page.ChannelID] = die_ready[die_index(page.old_page)] = data_ready[next];
						pending[next] = Pending::PROGRAM;
						break;
					case Pending::PROGRAM: {
						const auto channel = plan[next].ChannelID;
						channel_ready[channel] = start + phy->Estimate_pacs_write_transfer(channel, page.write_bytes);
						finish[next] = channel_ready[channel] + program_times[next];
						die_ready[die_index(plan[next])] = finish[next];
						request_finish = std::max(request_finish, finish[next]);
						pending[next] = Pending::DONE;
						--programs_left;
						break;
					}
					case Pending::DONE:
						break;
				}
			}
			return request_finish;
		};

		std::vector<double> finish(pages.size());
		const auto program_read_wait = [&](const Physical_Page_Address& address, double start, double duration) {
			const auto activity = read_activity[die_index(address)];
			if (activity == 0) {
				return 0.0;
			}
			const double decay = PACS::read_activity_decay_ns;
			// Integrate the remaining program time against the decaying arrival rate.
			const auto residual = duration + decay * std::expm1(-duration / decay);
			return activity * std::exp(-start / decay) * std::max(0.0, residual);
		};
		const auto plan_read_wait = [&](const std::vector<Physical_Page_Address>& plan) {
			double expected_wait = 0;
			for (std::size_t i = 0; i < plan.size(); ++i) {
				expected_wait += program_read_wait(plan[i], std::max(0.0, finish[i] - program_times[i]), program_times[i]);
			}
			return expected_wait;
		};
		const auto optimize_plan = [&](bool use_average, PACS_Search_Statistics& search_stats) -> PACS_Write_Plan {
			const auto score_plan = [&](double write_finish, const std::vector<Physical_Page_Address>& plan) {
				const auto interference = interference_aware && std::isfinite(write_finish) ? plan_read_wait(plan) : 0.0;
				return objective(write_finish, plan, interference, use_average);
			};
			auto plan = original_plan;
			const auto& initial_die_ready = use_average ? average_die_ready : configured_die_ready;
			double best_finish = estimate_plan(plan, finish, use_average);
			auto best_score = score_plan(best_finish, plan);
			std::vector<std::size_t> order;
			for (std::size_t i = 0; i < pages.size(); ++i) {
				order.push_back(i);
			}
			std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return finish[a] > finish[b]; });
			for (const auto i : order) {
				const auto& page = pages[i];
				if (online_profiling && pacs->Estimate_program_latency(page.original, page.reference_type) == 0) {
					continue;
				}
				auto best_address = page.original;
				for (unsigned int chip = 0; chip < domain.Chip_no; ++chip) {
					for (unsigned int plane = 0; plane < plane_options; ++plane) {
						const auto plane_id = online_profiling ? page.original.PlaneID : domain.Plane_ids[plane];
						const Physical_Page_Address candidate(page.original.ChannelID, domain.Chip_ids[chip], page.original.DieID, plane_id);
						if (plane_index(candidate) == plane_index(page.original) || blocked[plane_index(candidate)]) {
							continue;
						}
						plan[i] = candidate;
						const auto trial_finish = estimate_plan(plan, finish, use_average);
						const auto trial_score = score_plan(trial_finish, plan);
						if (trial_score < best_score || (trial_score == best_score
							&& candidate.PlaneID == page.original.PlaneID && best_address.PlaneID != page.original.PlaneID)) {
							best_score = trial_score;
							best_address = candidate;
						}
					}
				}
				plan[i] = best_address;
			}
			if (!cross_channel) {
				return {std::move(plan), 0};
			}

			const double local_finish = estimate_plan(plan, finish, use_average);
			if (!std::isfinite(local_finish)) {
				return {std::move(plan), 0};
			}
			const auto critical_page = std::max_element(finish.begin(), finish.end()) - finish.begin();
			if (adaptive.enabled) {
				const double minimum_gain = adaptive.gain_beta * program_times[critical_page];
				const double target_finish = local_finish - adaptive.Effective_screening_beta() * program_times[critical_page];
				struct Candidate {
					Physical_Page_Address address;
					long double priority;
					bool crosses_channel;
				};
				struct Critical_Page {
					std::size_t index;
					std::vector<Candidate> candidates;
				};
				std::vector<Critical_Page> critical_pages;
				for (std::size_t i = 0; i < finish.size(); ++i) {
					// Keep the last-finishing pages even when the screening margin is zero.
					if (finish[i] > target_finish || finish[i] == local_finish) {
						critical_pages.push_back({i, {}});
					}
				}
				unsigned int evaluations = 0;
				bool exhausted = false;
				std::vector<Physical_Page_Address> best_plan;
				std::size_t best_crossed_pages = 0;
				best_finish = local_finish;
				best_score = score_plan(local_finish, plan);
				if (target_finish > 0 || adaptive.screening_beta >= 0) {
					const auto page_after_prefix = [&](Physical_Page_Address& address, std::size_t i) {
						const auto lane = plane_index(address);
						std::size_t next_page = initial_frontier[lane];
						for (std::size_t earlier = 0; earlier < i; ++earlier) {
							next_page += plane_index(plan[earlier]) == lane;
						}
						return resolve_slot(address, next_page);
					};
					for (auto& critical : critical_pages) {
						const auto i = critical.index;
						const auto& page = pages[i];
						const auto local_address = plan[i];
						const auto candidate_priority = [&](const Physical_Page_Address& address, double program_time) {
							const auto start = std::max(initial_channel_ready[address.ChannelID], initial_die_ready[die_index(address)])
								+ phy->Estimate_pacs_write_transfer(address.ChannelID, page.write_bytes);
							const auto interference = interference_aware ? program_read_wait(address, start, program_time) : 0.0;
							plan[i] = address;
							const auto priority = objective(start + program_time, plan, interference, use_average);
							plan[i] = local_address;
							return priority;
						};
						critical.candidates.push_back({local_address, candidate_priority(local_address, program_times[i]), false});
						for (unsigned int c = 0; c < domain.Channel_no; ++c) {
							const auto channel = domain.Channel_ids[c];
							if (channel == local_address.ChannelID) {
								continue;
							}
							for (unsigned int w = 0; w < domain.Chip_no; ++w) {
								for (unsigned int d = 0; d < domain.Die_no; ++d) {
									for (unsigned int p = 0; p < domain.Plane_no; ++p) {
										Physical_Page_Address address(channel, domain.Chip_ids[w], domain.Die_ids[d], domain.Plane_ids[p]);
										if (!blocked[plane_index(address)] && page_after_prefix(address, i)) {
											const double program = phy->Estimate_pacs_page_program(address, use_average);
											critical.candidates.push_back({address, candidate_priority(address, program), true});
										}
									}
								}
							}
						}
						std::stable_sort(critical.candidates.begin(), critical.candidates.end(), [](const Candidate& a, const Candidate& b) {
							return a.priority < b.priority;
						});
					}

					const std::function<void(std::size_t, std::size_t)> search = [&](std::size_t position, std::size_t crossed_pages) {
						if (position == critical_pages.size()) {
							if (crossed_pages == 0) {
								return;
							}
							if (evaluations == adaptive.search_budget) {
								exhausted = true;
								return;
							}
							++evaluations;
							const double candidate_finish = estimate_plan(plan, finish, use_average);
							const double gain = local_finish - candidate_finish;
							search_stats.rejected_by_beta += gain > 0 && gain < minimum_gain;
							// A read advantage can rank eligible plans but cannot waive the write gain.
							if ((read_weight > 0 || interference_aware) && (gain <= 0 || gain < minimum_gain)) {
								return;
							}
							const auto score = score_plan(candidate_finish, plan);
							if (score < best_score || (score == best_score && crossed_pages < best_crossed_pages)) {
								best_finish = candidate_finish;
								best_score = score;
								best_crossed_pages = crossed_pages;
								best_plan = plan;
							}
							return;
						}

						const auto& critical = critical_pages[position];
						const auto i = critical.index;
						const auto local_address = plan[i];
						for (const auto& candidate : critical.candidates) {
							if (exhausted) {
								break;
							}
							plan[i] = candidate.address;
							search(position + 1, crossed_pages + candidate.crosses_channel);
						}
						plan[i] = local_address;
					};
					search(0, 0);
				}
				search_stats.critical_pages = critical_pages.size();
				search_stats.evaluations = evaluations;
				search_stats.budget_exhausted = exhausted;
				const bool accepted = !best_plan.empty() && local_finish - best_finish >= minimum_gain;
				search_stats.only_below_beta = !accepted && search_stats.rejected_by_beta > 0;
				if (accepted) {
					return {std::move(best_plan), best_finish};
				}
				return {std::move(plan), local_finish};
			}

			// In the original hybrid mode only the last-finishing page can cross a channel.
			const auto& page = pages[critical_page];
			if (pacs->Estimate_program_latency(page.original, page.reference_type) == 0) {
				return {std::move(plan), 0};
			}
			const auto local_address = plan[critical_page];
			auto best_address = local_address;
			const double minimum_gain = program_times[critical_page];
			best_finish = local_finish;
			for (unsigned int c = 0; c < domain.Channel_no; ++c) {
				const auto channel = domain.Channel_ids[c];
				if (channel == local_address.ChannelID) {
					continue;
				}
				for (unsigned int w = 0; w < domain.Chip_no; ++w) {
					const Physical_Page_Address candidate(channel, domain.Chip_ids[w], local_address.DieID, local_address.PlaneID);
					if (blocked[plane_index(candidate)]) {
						continue;
					}
					plan[critical_page] = candidate;
					const auto candidate_finish = estimate_plan(plan, finish, use_average);
					if (candidate_finish < best_finish && local_finish - candidate_finish >= minimum_gain) {
						best_finish = candidate_finish;
						best_address = candidate;
					}
				}
			}
			plan[critical_page] = best_address;
			return {std::move(plan), 0};
		};
		PACS_Search_Statistics selected_search;
		const bool use_average = adaptive.use_average_latency;
		auto selected = optimize_plan(use_average, selected_search);
		const auto resolve_plan = [&](PACS_Write_Plan& plan) {
			frontier = initial_frontier;
			for (auto& address : plan.addresses) {
				if (!resolve_slot(address, frontier[plane_index(address)]++)) {
					return false;
				}
			}
			return true;
		};
		if (!resolve_plan(selected)) {
			return {};
		}
		if (read_weight > 0) {
			const auto original_cost = estimate_read_cost(original_plan, use_average);
			pacs->Record_read_parallelism(original_cost, estimate_read_cost(selected.addresses, use_average));
		}
		if (interference_aware && std::isfinite(estimate_plan(original_plan, finish, use_average))) {
			const auto original_wait = plan_read_wait(original_plan);
			if (std::isfinite(estimate_plan(selected.addresses, finish, use_average))) {
				pacs->Record_read_write_interference(original_wait, plan_read_wait(selected.addresses));
			}
		}
		if (pages.size() > 1 && selected_search.critical_pages) {
			pacs->Record_adaptive_search(selected_search.critical_pages, selected_search.evaluations, selected_search.budget_exhausted);
		}
		if (!adaptive.record_wl_decisions) {
			return selected;
		}

		PACS_Search_Statistics shadow_search;
		auto shadow = optimize_plan(!use_average, shadow_search);
		if (!resolve_plan(shadow)) {
			return selected;
		}
		const auto& mean_plan = use_average ? selected.addresses : shadow.addresses;
		const auto& fine_plan = use_average ? shadow.addresses : selected.addresses;

		// Score all three placements with real WL times on the shared snapshot.
		PACS_Decision_Comparison comparison{};
		comparison.pages = pages.size();
		comparison.mean_search = use_average ? selected_search : shadow_search;
		comparison.fine_search = use_average ? shadow_search : selected_search;
		comparison.cwdp_finish = estimate_plan(original_plan, finish, false);
		comparison.mean_plan_finish = estimate_plan(mean_plan, finish, false);
		comparison.fine_finish = estimate_plan(fine_plan, finish, false);

		auto original_slots = initial_frontier;
		auto mean_slots = initial_frontier;
		auto fine_slots = initial_frontier;
		for (std::size_t i = 0; i < pages.size(); ++i) {
			const auto& a = original_plan[i];
			const auto& b = mean_plan[i];
			const auto& c = fine_plan[i];
			const auto a_lane = plane_index(a), b_lane = plane_index(b), c_lane = plane_index(c);
			const auto a_slot = original_slots[a_lane], b_slot = mean_slots[b_lane]++, c_slot = fine_slots[c_lane]++;
			comparison.cwdp_to_mean += a_lane != b_lane || a_slot != b_slot;
			comparison.cwdp_to_fine += a_lane != c_lane || a_slot != c_slot;
			comparison.mean_to_fine += b_lane != c_lane || b_slot != c_slot;
			comparison.mean_to_fine_lanes += b_lane != c_lane;
			comparison.same_die_plane_changes += die_index(a) == die_index(c) && a.PlaneID != c.PlaneID;

			const double original_program = phy->Estimate_pacs_page_program(a, false);
			const double selected_program = phy->Estimate_pacs_page_program(c, false);
			double min_program = impossible, max_program = 0, min_load = impossible, max_load = 0;
			// Use the CWDP prefix for every candidate so the measured gap has a
			// common write frontier even when the two optimizers diverge.
			for (unsigned int ci = 0; ci < domain.Channel_no; ++ci) {
				const auto channel = domain.Channel_ids[ci];
				const bool vary_die = cross_channel && channel != a.ChannelID;
				const auto die_options = vary_die ? domain.Die_no : 1U;
				for (unsigned int wi = 0; wi < domain.Chip_no; ++wi) {
					for (unsigned int di = 0; di < die_options; ++di) {
						const auto die = vary_die ? domain.Die_ids[di] : a.DieID;
						for (unsigned int pi = 0; pi < domain.Plane_no; ++pi) {
							Physical_Page_Address candidate(channel, domain.Chip_ids[wi], die, domain.Plane_ids[pi]);
							const auto lane = plane_index(candidate);
							if (blocked[lane] || !resolve_slot(candidate, original_slots[lane])) {
								continue;
							}
							const double program = phy->Estimate_pacs_page_program(candidate, false);
							const double load = std::max(initial_channel_ready[candidate.ChannelID], configured_die_ready[die_index(candidate)]);
							min_program = std::min(min_program, program);
							max_program = std::max(max_program, program);
							min_load = std::min(min_load, load);
							max_load = std::max(max_load, load);
						}
					}
				}
			}
			++original_slots[a_lane];
			pacs->Record_wl_candidates(pages.size() > 1, max_program - min_program, max_load - min_load,
				original_program, selected_program);
			if (pages.size() == 1) {
				comparison.single_page_program_gain = original_program - selected_program;
			}
		}
		pacs->Record_wl_decision(comparison);
		return selected;
	}

	void Address_Mapping_Unit_Page_Level::record_pacs_batch_work(const NVM_Transaction_Flash& transaction,
		const NVM_PHY_ONFI_NVDDR2& phy, Write_Allocation_Batch& batch) const
	{
		const auto& address = transaction.Address;
		const auto bytes = transaction.Data_and_metadata_size_in_byte;
		const auto use_average = pacs->Adaptive_options().use_average_latency;
		sim_time_type transfer;
		double execution;
		if (transaction.Type == Transaction_Type::READ) {
			const auto read = phy.Estimate_pacs_read(address, bytes, use_average);
			transfer = read.command + read.data_out;
			execution = read.execution;
		} else {
			transfer = phy.Estimate_pacs_write_transfer(address.ChannelID, bytes);
			execution = phy.Estimate_pacs_page_program(address, use_average);
		}
		batch.pacs_channel_work[address.ChannelID] += transfer;
		batch.pacs_die_work[die_index(address)] += transfer + execution;
	}

	void Address_Mapping_Unit_Page_Level::select_pacs_greedy_write_target(NVM_Transaction_Flash_WR* transaction,
		AddressMappingDomain& domain, const Write_Allocation_Batch* batch)
	{
		auto* phy = static_cast<NVM_PHY_ONFI_NVDDR2*>(flash_controller);
		auto original = transaction->Address;
		const auto stream = transaction->Stream_id;
		const auto& options = pacs->Adaptive_options();
		const bool use_average = options.use_average_latency;
		const bool online_profiling = pacs->Uses_online_program_profiling();
		set_current_write_page(original, *block_manager->Get_plane_bookkeeping_entry(original), stream);
		const auto original_type = phy->Get_chip(original.ChannelID, original.ChipID)->Get_page_type(original.PageID);
		if (online_profiling && !ftl->GC_and_WL_Unit->Stop_servicing_writes(original)
			&& pacs->Estimate_program_latency(original, original_type) == 0) {
			return;
		}

		const auto channel_ready = [&](flash_channel_ID_type channel) {
			return double(phy->Estimate_pacs_channel_ready(channel)) + (batch ? batch->pacs_channel_work[channel] : 0);
		};
		const auto die_ready = [&](const Physical_Page_Address& address) {
			return phy->Estimate_pacs_die_ready(address, use_average) + (batch ? batch->pacs_die_work[die_index(address)] : 0);
		};
		double data_ready = 0;
		const auto old_ppa = domain.Get_ppa(ideal_mapping_table, stream, transaction->LPA, false);
		const auto read_sectors = domain.Get_page_status(ideal_mapping_table, stream, transaction->LPA) & ~transaction->write_sectors_bitmap;
		if (old_ppa != NO_PPA && read_sectors) {
			const auto old_page = Convert_ppa_to_address(old_ppa);
			const auto bytes = count_sector_no_from_status_bitmap(read_sectors) * SECTOR_SIZE_IN_BYTE;
			const auto read = phy->Estimate_pacs_read(old_page, bytes, use_average);
			data_ready = std::max(channel_ready(old_page.ChannelID), die_ready(old_page)) + read.command + read.execution + read.data_out;
		}

		struct Candidate {
			Physical_Page_Address address;
			double finish, program;
			long double penalty;
		};
		const bool use_space = pacs->space.Enabled();
		const auto unavailable = std::numeric_limits<double>::infinity();
		Candidate local{original, unavailable, 0, 0}, remote = local;
		Candidate fine_local = local, fine_remote = local;
		const auto evaluate = [&](Physical_Page_Address address, Candidate& best, Candidate& fine) {
			if (ftl->GC_and_WL_Unit->Stop_servicing_writes(address)) {
				return;
			}
			auto& plane = *block_manager->Get_plane_bookkeeping_entry(address);
			set_current_write_page(address, plane, stream);
			if (online_profiling && (phy->Get_chip(address.ChannelID, address.ChipID)->Get_page_type(address.PageID) != original_type
				|| pacs->Estimate_program_latency(address, original_type) == 0)) {
				return;
			}
			const auto program = phy->Estimate_pacs_page_program(address, use_average);
			const auto transfer = phy->Estimate_pacs_write_transfer(address.ChannelID, transaction->Data_and_metadata_size_in_byte);
			const double finish = std::max({channel_ready(address.ChannelID), die_ready(address), data_ready}) + transfer + program;
			long double penalty = 0;
			if (use_space) {
				++pacs->space_candidates;
				penalty = pacs->space.Penalty(plane.Get_free_block_pool_size());
				// Counterfactual PACS-Fine on this same snapshot, including its own beta gate.
				if (finish < fine.finish) fine = {address, finish, program, 0};
			}
			// Compare differences to avoid adding a small penalty to a large timestamp.
			if (finish - best.finish < best.penalty - penalty) {
				best = {address, finish, program, penalty};
			}
		};
		evaluate(original, local, fine_local);
		const auto plane_options = online_profiling ? 1U : domain.Plane_no;
		for (unsigned int c = 0; c < domain.Channel_no; ++c) {
			const auto channel = domain.Channel_ids[c];
			const bool same_channel = channel == original.ChannelID;
			if (!same_channel && !pacs->Cross_channel_enabled()) {
				continue;
			}
			for (unsigned int w = 0; w < domain.Chip_no; ++w) {
				for (unsigned int d = 0; d < (same_channel ? 1U : domain.Die_no); ++d) {
					const auto die = same_channel ? original.DieID : domain.Die_ids[d];
					for (unsigned int p = 0; p < plane_options; ++p) {
						const auto plane = online_profiling ? original.PlaneID : domain.Plane_ids[p];
						if (same_channel && domain.Chip_ids[w] == original.ChipID && plane == original.PlaneID) {
							continue;
						}
						evaluate(Physical_Page_Address(channel, domain.Chip_ids[w], die, plane),
							same_channel ? local : remote, same_channel ? fine_local : fine_remote);
					}
				}
			}
		}
		const auto choose = [&](const Candidate& same, const Candidate& other) -> const Candidate& {
			if (!std::isfinite(same.finish)) return other;
			if (!std::isfinite(other.finish)) return same;
			const auto gain = (same.finish - other.finish) + (same.penalty - other.penalty);
			return gain > 0 && gain >= options.gain_beta * same.program ? other : same;
		};
		const auto& best = choose(local, remote);
		if (std::isfinite(best.finish)) {
			if (use_space) {
				const auto& fine = choose(fine_local, fine_remote);
				if (die_index(best.address) != die_index(fine.address) || best.address.PlaneID != fine.address.PlaneID) {
					pacs->space.Record_change();
				}
			}
			transaction->Address = best.address;
			pacs->Record_ranked_allocation(die_index(best.address) != die_index(original) || best.address.PlaneID != original.PlaneID);
		}
	}

	void Address_Mapping_Unit_Page_Level::select_pacs_write_target(NVM_Transaction_Flash_WR* transaction, const AddressMappingDomain& domain)
	{
		auto& baseline = transaction->Address;
		const bool online_profiling = pacs->Uses_online_program_profiling();
		const auto plane_options = online_profiling ? 1U : domain.Plane_no;
		if ((domain.Chip_no < 2 && plane_options < 2) || ftl->GC_and_WL_Unit->Stop_servicing_writes(baseline)) {
			return;
		}

		// Keep CWDP's placement when siblings on this channel need their original chip or die stripes.
		for (const auto* sibling : transaction->UserIORequest->Transaction_list) {
			if (sibling != transaction && sibling->Type == Transaction_Type::WRITE
				&& domain.Channel_ids[static_cast<const NVM_Transaction_Flash*>(sibling)->LPA % domain.Channel_no] == baseline.ChannelID) {
				return;
			}
		}

		const auto page_type_at = [this](const Physical_Page_Address& address) {
			return flash_controller->Get_chip(address.ChannelID, address.ChipID)->Get_page_type(address.PageID);
		};
		const auto* phy = static_cast<NVM_PHY_ONFI_NVDDR2*>(flash_controller);
		set_current_write_page(baseline, *block_manager->Get_plane_bookkeeping_entry(baseline), transaction->Stream_id);
		const auto baseline_page_type = page_type_at(baseline);
		const bool use_average = pacs->Adaptive_options().use_average_latency;
		const auto estimate_cost = [&](const Physical_Page_Address& address) {
			return online_profiling ? pacs->Estimate_completion_cost(address, baseline_page_type)
				: phy->Estimate_pacs_die_ready(address, use_average) + phy->Estimate_pacs_page_program(address, use_average);
		};
		double best_cost = estimate_cost(baseline);
		if (best_cost == 0) {
			return;
		}

		unsigned int eligible_targets = 1;
		auto best_address = baseline;
		for (unsigned int index = 0; index < domain.Chip_no; ++index) {
			const auto chip = domain.Chip_ids[index];
			for (unsigned int plane = 0; plane < plane_options; ++plane) {
				const auto plane_id = online_profiling ? baseline.PlaneID : domain.Plane_ids[plane];
				Physical_Page_Address candidate(baseline.ChannelID, chip, baseline.DieID, plane_id);
				if ((chip == baseline.ChipID && plane_id == baseline.PlaneID)
					|| ftl->GC_and_WL_Unit->Stop_servicing_writes(candidate)) {
					continue;
				}
				set_current_write_page(candidate, *block_manager->Get_plane_bookkeeping_entry(candidate), transaction->Stream_id);
				if (online_profiling && page_type_at(candidate) != baseline_page_type) {
					continue;
				}
				const double cost = estimate_cost(candidate);
				if (cost == 0) {
					return;
				}
				++eligible_targets;
				if (cost < best_cost) {
					best_cost = cost;
					best_address = candidate;
				}
			}
		}
		if (eligible_targets > 1) {
			pacs->Record_ranked_allocation(best_address.ChipID != baseline.ChipID || best_address.PlaneID != baseline.PlaneID);
			baseline = best_address;
		}
	}

	std::size_t Address_Mapping_Unit_Page_Level::die_index(const Physical_Page_Address& address) const
	{
		return (static_cast<std::size_t>(address.ChannelID) * chip_no_per_channel + address.ChipID) * die_no_per_chip + address.DieID;
	}

	void Address_Mapping_Unit_Page_Level::select_lb_write_target(NVM_Transaction_Flash_WR* transaction,
		const AddressMappingDomain& domain, const Write_Allocation_Batch* batch,
		const Physical_Page_Address* planned_address)
	{
		auto& phy = *static_cast<NVM_PHY_ONFI_NVDDR2*>(flash_controller);
		const bool use_latency = phy.LB_uses_latency();
		const bool use_space = phy.LB_space_enabled();
		const auto original = transaction->Address;
		const auto original_die = die_index(original);
		const bool use_remaining = phy.LB_remaining_enabled();
		auto& beam = phy.lb_beam;
		// Single-page writes bypass the beam. Score their new pairs without
		// changing the existing R selection or fallback rules for multi-page I/O.
		std::vector<uint8_t> neighbors;
		if (beam.read_group_size && !batch && transaction->Source == Transaction_Source_Type::USERIO
			&& transaction->UserIORequest && transaction->UserIORequest->Transaction_list.size() == 1) {
			neighbors = lb_group_neighbors(transaction->Stream_id, transaction->LPA, beam.read_group_size);
		}
		auto shortest_queue = std::numeric_limits<uint64_t>::max();
		uint64_t selected_queue = 0, candidates = 0, busy_candidates = 0;
		bool plan_valid = false;
		uint64_t planned_queue = 0;
		struct Choice {
			Physical_Page_Address address;
			std::size_t die;
			long double cost;
		};
		Choice best{original, original_die, 0}, without_space = best, without_remaining = best;
		auto& stats = phy.lb_decisions;
		Choice load_only = best, target_only = best, no_read = best, no_program = best, no_erase = best;
		Choice no_wl = best, avg = best, avg_load = best;
		sim_time_type selected_load = 0, max_load = 0, no_wl_load = 0;
		sim_time_type min_load_full_cost = 0;
		long double higher_load_mean_cost = std::numeric_limits<long double>::infinity();
		bool tied_dies = false;
		// Apply identical CWDP tie-breaking to the decision and its diagnostics.
		const auto consider = [&](Choice& choice, const Physical_Page_Address& page, std::size_t index, long double cost) {
			const bool prefer = index == choice.die ? page.PlaneID == original.PlaneID : index == original_die;
			if (candidates && !(cost < choice.cost || (cost == choice.cost && prefer))) return false;
			choice = {page, index, cost};
			return true;
		};
		for (unsigned int channel = 0; channel < domain.Channel_no; ++channel) {
			for (unsigned int chip = 0; chip < domain.Chip_no; ++chip) {
				for (unsigned int die = 0; die < domain.Die_no; ++die) {
					// Planes share their die's queue, but each has its own write frontier.
					const Physical_Page_Address target_die(domain.Channel_ids[channel], domain.Chip_ids[chip], domain.Die_ids[die]);
					const auto index = die_index(target_die);
					const auto queue = phy.Get_die_queue_length(target_die) + (batch ? batch->lb_transactions[index] : 0);
					const auto work = use_latency ? phy.Get_lb_load(target_die, batch ? &batch->lb_load[index] : nullptr) : LB_Load{};
					const auto load = use_latency ? work.Total() : queue;
					const auto remaining = use_remaining ? phy.Get_lb_remaining_time(target_die) : 0;
					const long double read_penalty = neighbors.empty() ? 0
						: static_cast<long double>(beam.read_alpha) * beam.mean_read * neighbors[index];
					for (unsigned int p = 0; p < domain.Plane_no; ++p) {
						auto candidate = target_die;
						candidate.PlaneID = domain.Plane_ids[p];
						if (ftl->GC_and_WL_Unit->Stop_servicing_writes(candidate)) {
							continue;
						}
						auto& plane = *block_manager->Get_plane_bookkeeping_entry(candidate);
						set_current_write_page(candidate, plane, transaction->Stream_id);
						if (planned_address && same_page(candidate, *planned_address)) {
							plan_valid = true;
							planned_queue = queue;
						}
						const auto target = use_latency ? phy.Estimate_lb_media_time(candidate, Transaction_Type::WRITE) : 0;
						const auto media_cost = load + target;
						if (stats.model) {
							// Re-score the same eligible frontiers before committing any placement.
							if (!candidates || load < load_only.cost) tied_dies = false;
							else if (load == load_only.cost && index != load_only.die) tied_dies = true;
							max_load = std::max(max_load, load);
							// Track the cheapest full score at minimum load. When the minimum
							// falls, every prior candidate belongs to the higher-load set.
							if (!candidates || load < load_only.cost) {
								min_load_full_cost = media_cost;
								if (candidates) higher_load_mean_cost = no_wl.cost;
							} else if (load == load_only.cost) {
								min_load_full_cost = std::min(min_load_full_cost, media_cost);
							}
							consider(load_only, candidate, index, load);
							consider(target_only, candidate, index, target);
							consider(no_read, candidate, index, media_cost - work.read);
							consider(no_program, candidate, index, media_cost - work.program);
							consider(no_erase, candidate, index, media_cost - work.erase);
							// Constant program and R/B delays cancel between candidates.
							const auto wl_mean = phy.LB_fine_enabled() ? stats.model->Mean_program_at_wear(candidate) : target;
							const long double mean_cost = load + wl_mean;
							if (load > load_only.cost) higher_load_mean_cost = std::min(higher_load_mean_cost, mean_cost);
							if (consider(no_wl, candidate, index, mean_cost)) no_wl_load = load;
							consider(avg, candidate, index, work.average);
							consider(avg_load, candidate, index, work.average + target);
						}
						const auto penalty = use_space ? phy.lb_space.Penalty(plane.Get_free_block_pool_size()) : 0;
						if (use_space) consider(without_space, candidate, index, media_cost + remaining + read_penalty);
						if (use_remaining) {
							busy_candidates += remaining > 0;
							consider(without_remaining, candidate, index, media_cost + penalty + read_penalty);
						}
						if (consider(best, candidate, index, media_cost + remaining + penalty + read_penalty)) {
							selected_queue = queue;
							selected_load = load;
						}
						shortest_queue = std::min(shortest_queue, queue);
						++candidates;
					}
				}
			}
		}
		if (candidates) {
			transaction->Address = best.address;
			if (!neighbors.empty()) {
				++beam.single_pages;
				beam.single_group_pairs += neighbors[best.die];
			}
			const auto differs = [&](const Choice& other) {
				return best.die != other.die || best.address.PlaneID != other.address.PlaneID;
			};
			if (stats.model) {
				stats.single += candidates == 1;
				stats.equal_load += max_load == load_only.cost;
				stats.min_load_tied_dies += tied_dies;
				if (differs(load_only)) {
					if (best.die == load_only.die) ++stats.target_plane_only;
					else if (selected_load == load_only.cost) ++stats.target_tied_die;
					else ++stats.target_higher_load;
				}
				stats.drop_load += differs(target_only);
				stats.drop_read += differs(no_read);
				stats.drop_program += differs(no_program);
				stats.drop_erase += differs(no_erase);
				stats.drop_wl += differs(no_wl);
				stats.wl_higher += selected_load > no_wl_load;
				stats.wl_lower += selected_load < no_wl_load;
				// Exclude ties on both sides of the minimum-load boundary.
				stats.wl_strict_override += no_wl.cost < higher_load_mean_cost && best.cost < min_load_full_cost;
				stats.drop_wl_die += best.die != no_wl.die;
				stats.average_changed += differs(avg);
				stats.average_load_changed += differs(avg_load);
			}
			if (use_space && differs(without_space)) phy.lb_space.Record_change();
			if (use_remaining) phy.Record_lb_remaining(busy_candidates, differs(without_remaining));
			// Keep R's per-page counterfactuals separate from the request decision.
			if (plan_valid) {
				phy.lb_beam.changes += !same_page(best.address, *planned_address);
				transaction->Address = *planned_address;
				selected_queue = planned_queue;
			}
			phy.Record_lb_placement(die_index(transaction->Address) != original_die, selected_queue > shortest_queue, candidates);
		}
	}

	void Address_Mapping_Unit_Page_Level::select_lepa_write_target(NVM_Transaction_Flash_WR* transaction,
		const AddressMappingDomain& domain, LEPA& lepa)
	{
		using NVM::FlashMemory::Physical_Page_Address;
		const auto original = transaction->Address;
		auto best = original;
		auto static_target = original;
		auto best_load = std::numeric_limits<uint64_t>::max();
		auto static_load = best_load;
		for (unsigned int c = 0; c < domain.Channel_no; ++c) {
			for (unsigned int w = 0; w < domain.Chip_no; ++w) {
				for (unsigned int d = 0; d < domain.Die_no; ++d) {
					Physical_Page_Address candidate(domain.Channel_ids[c], domain.Chip_ids[w], domain.Die_ids[d], 0, 0, 0);
					const auto next_plane = lepa.Next_write_plane(candidate);
					auto nearest_distance = plane_no_per_die;
					for (unsigned int p = 0; p < domain.Plane_no; ++p) {
						const auto plane = domain.Plane_ids[p];
						const auto distance = (plane + plane_no_per_die - next_plane) % plane_no_per_die;
						if (distance >= nearest_distance) {
							continue;
						}
						auto target = candidate;
						target.PlaneID = plane;
						if (!ftl->GC_and_WL_Unit->Stop_servicing_writes(target)) {
							candidate = target;
							nearest_distance = distance;
						}
					}
					if (nearest_distance == plane_no_per_die) {
						continue;
					}
					if (lepa.Wordline_aware()) {
						set_current_write_page(candidate, *block_manager->Get_plane_bookkeeping_entry(candidate), transaction->Stream_id);
					}
					const auto load = lepa.Write_allocation_cost(candidate);
					if (candidate.ChannelID == original.ChannelID && candidate.ChipID == original.ChipID
						&& candidate.DieID == original.DieID) {
						static_target = candidate;
						static_load = load;
					}
					if (load < best_load) {
						best = candidate;
						best_load = load;
					}
				}
			}
		}
		if (best_load == std::numeric_limits<uint64_t>::max()) {
			return; // The mapping unit will wait for GC on the static target.
		}
		const bool redirect = static_load == std::numeric_limits<uint64_t>::max()
			|| (best_load < static_load && static_load - best_load >= lepa.Redirection_threshold(static_target));
		transaction->Address = redirect ? best : static_target;
		lepa.Record_selection(redirect);
	}

	void Address_Mapping_Unit_Page_Level::allocate_page_in_plane_for_user_write(NVM_Transaction_Flash_WR* transaction, bool is_for_gc)
	{
		
		Stats::channel_total[transaction->Address.ChannelID]++;


		AddressMappingDomain* domain = domains[transaction->Stream_id];
		PPA_type old_ppa = domain->Get_ppa(ideal_mapping_table, transaction->Stream_id, transaction->LPA);

		if (old_ppa == NO_PPA)  /*this is the first access to the logical page*/
		{
			if (is_for_gc) {
				PRINT_ERROR("Unexpected mapping table status in allocate_page_in_plane_for_user_write function for a GC/WL write!")
			}
		} else {
			if (is_for_gc) {
				NVM::FlashMemory::Physical_Page_Address addr;
				Convert_ppa_to_address(old_ppa, addr);


				block_manager->Invalidate_page_in_block(transaction->Stream_id, addr);
				page_status_type page_status_in_cmt = domain->Get_page_status(ideal_mapping_table, transaction->Stream_id, transaction->LPA);
				if(page_status_in_cmt != transaction->write_sectors_bitmap){
					page_status_type page_status_in_Gmt = domain->Get_page_status(true, transaction->Stream_id, transaction->LPA);
					page_status_in_cmt = page_status_in_Gmt;
				}
				if (page_status_in_cmt != transaction->write_sectors_bitmap){
					page_status_type page_status_in_GMT = domain->Get_page_status(true, transaction->Stream_id, transaction->LPA);
					std::cout<<"page_status_in_cmt is "<<page_status_in_cmt<<std::endl;
					std::cout<<"page_status_in_Gmt is "<<page_status_in_GMT<<std::endl;
					std::cout<<"transaction->write_sectors_bitmap is "<<transaction->write_sectors_bitmap<<std::endl;
					PRINT_ERROR("Unexpected mapping table status in allocate_page_in_plane_for_user_write for a GC/WL write!")
				}
			} else {
				page_status_type prev_page_status = domain->Get_page_status(ideal_mapping_table, transaction->Stream_id, transaction->LPA);
				page_status_type status_intersection = transaction->write_sectors_bitmap & prev_page_status;
				//check if an update read is required
				if (status_intersection == prev_page_status) {
					NVM::FlashMemory::Physical_Page_Address addr;
					Convert_ppa_to_address(old_ppa, addr);


					block_manager->Invalidate_page_in_block(transaction->Stream_id, addr);
				} else {
					page_status_type read_pages_bitmap = status_intersection ^ prev_page_status;
					NVM_Transaction_Flash_RD *update_read_tr = new NVM_Transaction_Flash_RD(transaction->Source, transaction->Stream_id,
						count_sector_no_from_status_bitmap(read_pages_bitmap) * SECTOR_SIZE_IN_BYTE, transaction->LPA, old_ppa, transaction->UserIORequest,
						transaction->Content, transaction, read_pages_bitmap, domain->GlobalMappingTable[transaction->LPA].TimeStamp);
					Convert_ppa_to_address(old_ppa, update_read_tr->Address);

					block_manager->Read_transaction_issued(update_read_tr->Address);//Inform block manager about a new transaction as soon as the transaction's target address is determined

					block_manager->Invalidate_page_in_block(transaction->Stream_id, update_read_tr->Address);
					transaction->RelatedRead = update_read_tr;
				}
			}
		}

		/*The following lines should not be ordered with respect to the block_manager->Invalidate_page_in_block
		* function call in the above code blocks. Otherwise, GC may be invoked (due to the call to Allocate_block_....) and
		* may decide to move a page that is just invalidated.*/
		if (is_for_gc) {
			//block_manager->Allocate_block_and_page_in_plane_for_gc_write(transaction->Stream_id, transaction->Address);

			/*Inconsistency*/block_manager->Allocate_block_and_page_in_plane_for_gc_write(transaction->Stream_id, transaction->Address, transaction->LPA);

		} else if (transaction->HsaP_aligned_group) {
			static_cast<Flash_Block_Manager*>(block_manager)->Allocate_hsap_aligned_page(transaction->Stream_id, transaction->Address);
		} else {
			//block_manager->Allocate_block_and_page_in_plane_for_user_write(transaction->Stream_id, transaction->Address);

			block_manager->Allocate_block_and_page_in_plane_for_user_write(transaction->Stream_id, transaction->Address,
				transaction->LPA, transaction->DLV_prefer_fast);

		}

		transaction->PPA = Convert_address_to_ppa(transaction->Address);
		flash_controller->Set_metadata(transaction->Address.ChannelID, transaction->Address.ChipID, transaction->Address.DieID, transaction->Address.PlaneID, transaction->Address.BlockID, transaction->Address.PageID, transaction->LPA);

		domain->Update_mapping_info(ideal_mapping_table, transaction->Stream_id, transaction->LPA, transaction->PPA,
			((NVM_Transaction_Flash_WR*)transaction)->write_sectors_bitmap | domain->Get_page_status(ideal_mapping_table, transaction->Stream_id, transaction->LPA));
		if (!is_for_gc && (transaction->Source == Transaction_Source_Type::USERIO || transaction->Source == Transaction_Source_Type::CACHE)) {
			if (hsap) hsap->Record_write(*transaction);
			if (auto* lepa = ftl->TSU->Get_lepa()) {
				lepa->Allocate_write(*transaction);
			}
		}
	}

	void Address_Mapping_Unit_Page_Level::allocate_page_in_plane_for_precondition(NVM::FlashMemory::Physical_Page_Address page_address)
	{

		block_manager->Allocate_block_and_page_in_plane_for_precondition(0, page_address, 0);

	}

	void Address_Mapping_Unit_Page_Level::allocate_plane_for_translation_write(NVM_Transaction_Flash* transaction)
	{
		allocate_plane_for_user_write((NVM_Transaction_Flash_WR*)transaction);
	}

	void Address_Mapping_Unit_Page_Level::allocate_page_in_plane_for_translation_write(NVM_Transaction_Flash* transaction, MVPN_type mvpn, bool is_for_gc)
	{
		AddressMappingDomain* domain = domains[transaction->Stream_id];

		MPPN_type old_MPPN = domain->GlobalTranslationDirectory[mvpn].MPPN;
		/*this is the first access to the mvpn*/
		if (old_MPPN == NO_MPPN) {
			if (is_for_gc) {
				PRINT_ERROR("Unexpected mapping table status in allocate_page_in_plane_for_translation_write for a GC/WL write!")
			}
		} else {
			NVM::FlashMemory::Physical_Page_Address prevAddr;
			Convert_ppa_to_address(old_MPPN, prevAddr);
			block_manager->Invalidate_page_in_block(transaction->Stream_id, prevAddr);
		}

		//block_manager->Allocate_block_and_page_in_plane_for_translation_write(transaction->Stream_id, transaction->Address, false);

		/*Inconsistency*/block_manager->Allocate_block_and_page_in_plane_for_translation_write(transaction->Stream_id, transaction->Address, false, mvpn);

		transaction->PPA = Convert_address_to_ppa(transaction->Address);

		flash_controller->Set_metadata(transaction->Address.ChannelID, transaction->Address.ChipID, transaction->Address.DieID, transaction->Address.PlaneID, transaction->Address.BlockID, transaction->Address.PageID, transaction->LPA);

		domain->GlobalTranslationDirectory[mvpn].MPPN = (MPPN_type)transaction->PPA;
		domain->GlobalTranslationDirectory[mvpn].TimeStamp = CurrentTimeStamp;
	}

	PPA_type Address_Mapping_Unit_Page_Level::online_create_entry_for_reads(LPA_type lpa, const stream_id_type stream_id, NVM::FlashMemory::Physical_Page_Address& read_address, uint64_t read_sectors_bitmap)
	{
		AddressMappingDomain* domain = domains[stream_id];
		switch (domain->PlaneAllocationScheme) {
			//Static: Channel first
			case Flash_Plane_Allocation_Scheme_Type::CWDP:{
				// read_address.ChannelID = domain->Channel_ids[(unsigned int)(lpa % domain->Channel_no)];
				// read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / domain->Channel_no) % domain->Chip_no)];
				// read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Chip_no)) % domain->Die_no)];
				// read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Chip_no * domain->Die_no)) % domain->Plane_no)];
				// break;
				read_address.ChannelID = domain->Channel_ids[(unsigned int)(lpa % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / domain->Channel_no) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Chip_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Chip_no * domain->Die_no)) % domain->Plane_no)];
				break;
				//*****
				// TSU_Base* tsu = dynamic_cast<TSU_Base*>(ftl->TSU);
				// TSU_Priority_OutOfOrder* tsupo=dynamic_cast<TSU_Priority_OutOfOrder*>(tsu);
				// read_address.ChannelID=tsupo->get_target_channel(read_address);
			}
			case Flash_Plane_Allocation_Scheme_Type::CWPD:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)(lpa % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / domain->Channel_no) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Chip_no * domain->Plane_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CDWP:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)(lpa % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Die_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / domain->Channel_no) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Die_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CDPW:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)(lpa % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Die_no * domain->Plane_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / domain->Channel_no) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Die_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CPWD:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)(lpa % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Plane_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Plane_no * domain->Chip_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / domain->Channel_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CPDW:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)(lpa % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Plane_no * domain->Die_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Plane_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / domain->Channel_no) % domain->Plane_no)];
				break;
				//Static: Way first
			case Flash_Plane_Allocation_Scheme_Type::WCDP:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / domain->Chip_no) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)(lpa % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Channel_no * domain->Die_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WCPD:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / domain->Chip_no) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)(lpa % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Channel_no * domain->Plane_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WDCP:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Die_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)(lpa % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / domain->Chip_no) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WDPC:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Die_no * domain->Plane_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)(lpa % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / domain->Chip_no) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Die_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WPCD:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Plane_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)(lpa % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / domain->Chip_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WPDC:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Plane_no * domain->Die_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)(lpa % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Plane_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / domain->Chip_no) % domain->Plane_no)];
				break;
				//Static: Die first
			case Flash_Plane_Allocation_Scheme_Type::DCWP:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / domain->Die_no) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)(lpa % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Die_no * domain->Channel_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DCPW:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / domain->Die_no) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Die_no * domain->Channel_no * domain->Plane_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)(lpa % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DWCP:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Die_no * domain->Chip_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / domain->Die_no) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)(lpa % domain->Die_no)];
				read_address.PlaneID = domain->Die_ids[(unsigned int)((lpa / (domain->Die_no * domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DWPC:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Die_no * domain->Chip_no * domain->Plane_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / domain->Die_no) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)(lpa % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Die_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DPCW:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Die_no * domain->Plane_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Die_no * domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)(lpa % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / domain->Die_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DPWC:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Die_no * domain->Plane_no * domain->Chip_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Die_no * domain->Plane_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)(lpa % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / domain->Die_no) % domain->Plane_no)];
				break;
				//Static: Plane first
			case Flash_Plane_Allocation_Scheme_Type::PCWD:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / domain->Plane_no) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Channel_no * domain->Chip_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)(lpa % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PCDW:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / domain->Plane_no) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Channel_no * domain->Die_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)(lpa % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PWCD:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Chip_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / domain->Plane_no) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)(lpa % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PWDC:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Chip_no * domain->Die_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / domain->Plane_no) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Chip_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)(lpa % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PDCW:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Die_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / domain->Plane_no) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)(lpa % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PDWC:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Die_no * domain->Chip_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Die_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / domain->Plane_no) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)(lpa % domain->Plane_no)];
				break;
			default:
				PRINT_ERROR("Unknown plane allocation scheme type!")
		}

		//block_manager->Allocate_block_and_page_in_plane_for_user_write(stream_id, read_address);
		block_manager->Allocate_block_and_page_in_plane_for_user_write_for_read(stream_id, read_address, lpa);

		PPA_type ppa = Convert_address_to_ppa(read_address);
		domain->Update_mapping_info(ideal_mapping_table, stream_id, lpa, ppa, read_sectors_bitmap);

		return ppa;
	}

	inline void Address_Mapping_Unit_Page_Level::Get_data_mapping_info_for_gc(const stream_id_type stream_id, const LPA_type lpa, PPA_type& ppa, page_status_type& page_state)
	{
		if (domains[stream_id]->Mapping_entry_accessible(ideal_mapping_table, stream_id, lpa)) {
			ppa = domains[stream_id]->Get_ppa(ideal_mapping_table, stream_id, lpa);
			page_state = domains[stream_id]->Get_page_status(ideal_mapping_table, stream_id, lpa);
		} else {
			ppa = domains[stream_id]->GlobalMappingTable[lpa].PPA;
			page_state = domains[stream_id]->GlobalMappingTable[lpa].WrittenStateBitmap;
		}
	}

	void Address_Mapping_Unit_Page_Level::Get_data_mapping_info_for_gc_GMT(const stream_id_type stream_id, const LPA_type lpa, PPA_type& ppa, page_status_type& page_state)
	{
		
			ppa = domains[stream_id]->GlobalMappingTable[lpa].PPA;
			page_state = domains[stream_id]->GlobalMappingTable[lpa].WrittenStateBitmap;
		
	}


	inline void Address_Mapping_Unit_Page_Level::Get_translation_mapping_info_for_gc(const stream_id_type stream_id, const MVPN_type mvpn, MPPN_type& mppa, sim_time_type& timestamp)
	{
		mppa = domains[stream_id]->GlobalTranslationDirectory[mvpn].MPPN;
		timestamp = domains[stream_id]->GlobalTranslationDirectory[mvpn].TimeStamp;
	}

	inline MVPN_type Address_Mapping_Unit_Page_Level::get_MVPN(const LPA_type lpn, stream_id_type stream_id)
	{
		//return (MVPN_type)((lpn % (domains[stream_id]->Total_logical_pages_no)) / no_of_translation_entries_per_page);
		return (MVPN_type)(lpn / no_of_translation_entries_per_page);
	}

	inline LPA_type Address_Mapping_Unit_Page_Level::get_start_LPN_in_MVP(const MVPN_type mvpn)
	{
		return (MVPN_type)(mvpn * no_of_translation_entries_per_page);
	}

	inline LPA_type Address_Mapping_Unit_Page_Level::get_end_LPN_in_MVP(const MVPN_type mvpn)
	{
		return (MVPN_type)(mvpn * no_of_translation_entries_per_page + no_of_translation_entries_per_page - 1);
	}

	LPA_type Address_Mapping_Unit_Page_Level::Get_logical_pages_count(stream_id_type stream_id)
	{
		return this->domains[stream_id]->Total_logical_pages_no;
	}
	
	inline NVM::FlashMemory::Physical_Page_Address Address_Mapping_Unit_Page_Level::Convert_ppa_to_address(const PPA_type ppa)
	{
		NVM::FlashMemory::Physical_Page_Address target;
		target.ChannelID = (flash_channel_ID_type)(ppa / page_no_per_channel);
		target.ChipID = (flash_chip_ID_type)((ppa % page_no_per_channel) / page_no_per_chip);
		target.DieID = (flash_die_ID_type)(((ppa % page_no_per_channel) % page_no_per_chip) / page_no_per_die);
		target.PlaneID = (flash_plane_ID_type)((((ppa % page_no_per_channel) % page_no_per_chip) % page_no_per_die) / page_no_per_plane);
		target.BlockID = (flash_block_ID_type)(((((ppa % page_no_per_channel) % page_no_per_chip) % page_no_per_die) % page_no_per_plane) / pages_no_per_block);
		target.PageID = (flash_page_ID_type)((((((ppa % page_no_per_channel) % page_no_per_chip) % page_no_per_die) % page_no_per_plane) % pages_no_per_block) % pages_no_per_block);

		return target;
	}

	inline void Address_Mapping_Unit_Page_Level::Convert_ppa_to_address(const PPA_type ppn, NVM::FlashMemory::Physical_Page_Address& address)
	{
		address.ChannelID = (flash_channel_ID_type)(ppn / page_no_per_channel);
		address.ChipID = (flash_chip_ID_type)((ppn % page_no_per_channel) / page_no_per_chip);
		address.DieID = (flash_die_ID_type)(((ppn % page_no_per_channel) % page_no_per_chip) / page_no_per_die);
		address.PlaneID = (flash_plane_ID_type)((((ppn % page_no_per_channel) % page_no_per_chip) % page_no_per_die) / page_no_per_plane);
		address.BlockID = (flash_block_ID_type)(((((ppn % page_no_per_channel) % page_no_per_chip) % page_no_per_die) % page_no_per_plane) / pages_no_per_block);
		address.PageID = (flash_page_ID_type)((((((ppn % page_no_per_channel) % page_no_per_chip) % page_no_per_die) % page_no_per_plane) % pages_no_per_block) % pages_no_per_block);

	}

	inline PPA_type Address_Mapping_Unit_Page_Level::Convert_address_to_ppa(const NVM::FlashMemory::Physical_Page_Address& pageAddress)
	{
		return (PPA_type)this->page_no_per_chip * (PPA_type)(pageAddress.ChannelID * this->chip_no_per_channel + pageAddress.ChipID)
			+ this->page_no_per_die * pageAddress.DieID + this->page_no_per_plane * pageAddress.PlaneID
			+ this->pages_no_per_block * pageAddress.BlockID + pageAddress.PageID;
	}

	bool Address_Mapping_Unit_Page_Level::request_mapping_entry(const stream_id_type stream_id, const LPA_type lpa)
	{
		AddressMappingDomain* domain = domains[stream_id];
		MVPN_type mvpn = get_MVPN(lpa, stream_id);

		/*This is the first time that a user request accesses this address.
		Just create an entry in cache! No flash read is needed.*/
		if (domain->GlobalTranslationDirectory[mvpn].MPPN == NO_MPPN) {
			if (!domain->CMT->Check_free_slot_availability()) {
				LPA_type evicted_lpa;
				CMTSlotType evictedItem = domain->CMT->Evict_one_slot(evicted_lpa);
				if (evictedItem.Dirty) {
					/* In order to eliminate possible race conditions for the requests that
					* will access the evicted lpa in the near future (before the translation
					* write finishes), MQSim updates GMT (the on flash mapping table) right
					* after eviction happens.*/
					domain->GlobalMappingTable[evicted_lpa].PPA = evictedItem.PPA;
					domain->GlobalMappingTable[evicted_lpa].WrittenStateBitmap = evictedItem.WrittenStateBitmap;
					if (domain->GlobalMappingTable[evicted_lpa].TimeStamp > CurrentTimeStamp)
						throw std::logic_error("Unexpected situation occurred in handling GMT!");
					domain->GlobalMappingTable[evicted_lpa].TimeStamp = CurrentTimeStamp;
					generate_flash_writeback_request_for_mapping_data(stream_id, evicted_lpa);
				}
			}
			domain->CMT->Reserve_slot_for_lpn(stream_id, lpa);
			domain->CMT->Insert_new_mapping_info(stream_id, lpa, NO_PPA, UNWRITTEN_LOGICAL_PAGE);
			
			return true;
		}

		/*A read transaction is already under process to retrieve the MVP content.
		* This situation may happen in two different cases:
		* 1. A read has been issued to retrieve unchanged parts of the mapping data and merge them
		*     with the changed parts (i.e., an update read of MVP). This read will be followed
		*     by a writeback of MVP content to a new flash page.
		* 2. A read has been issued to retrieve the mapping data for some previous user requests*/
		if (domain->ArrivingMappingEntries.find(mvpn) != domain->ArrivingMappingEntries.end())
		{
			if (domain->CMT->Is_slot_reserved_for_lpn_and_waiting(stream_id, lpa)) {
				return false;
			} else { //An entry should be created in the cache
				if (!domain->CMT->Check_free_slot_availability()) {
					LPA_type evicted_lpa;
					CMTSlotType evictedItem = domain->CMT->Evict_one_slot(evicted_lpa);
					if (evictedItem.Dirty) {
						/* In order to eliminate possible race conditions for the requests that
						* will access the evicted lpa in the near future (before the translation
						* write finishes), MQSim updates GMT (the on flash mapping table) right
						* after eviction happens.*/
						domain->GlobalMappingTable[evicted_lpa].PPA = evictedItem.PPA;
						domain->GlobalMappingTable[evicted_lpa].WrittenStateBitmap = evictedItem.WrittenStateBitmap;
						if (domain->GlobalMappingTable[evicted_lpa].TimeStamp > CurrentTimeStamp)
							throw std::logic_error("Unexpected situation occured in handling GMT!");
						domain->GlobalMappingTable[evicted_lpa].TimeStamp = CurrentTimeStamp;
						generate_flash_writeback_request_for_mapping_data(stream_id, evicted_lpa);
					}
				}
				domain->CMT->Reserve_slot_for_lpn(stream_id, lpa);
				domain->ArrivingMappingEntries.insert(std::pair<MVPN_type, LPA_type>(mvpn, lpa));

				return false;
			}
		}

		/*MQSim assumes that the data of all departing (evicted from CMT) translation pages are in memory, until
		the flash program operation finishes and the entry it is cleared from DepartingMappingEntries.*/
		if (domain->DepartingMappingEntries.find(mvpn) != domain->DepartingMappingEntries.end()) {
			if (!domain->CMT->Check_free_slot_availability()) {
				LPA_type evicted_lpa;
				CMTSlotType evictedItem = domain->CMT->Evict_one_slot(evicted_lpa);
				if (evictedItem.Dirty) {
					/* In order to eliminate possible race conditions for the requests that
					* will access the evicted lpa in the near future (before the translation
					* write finishes), MQSim updates GMT (the on flash mapping table) right
					* after eviction happens.*/
					domain->GlobalMappingTable[evicted_lpa].PPA = evictedItem.PPA;
					domain->GlobalMappingTable[evicted_lpa].WrittenStateBitmap = evictedItem.WrittenStateBitmap;
					if (domain->GlobalMappingTable[evicted_lpa].TimeStamp > CurrentTimeStamp)
						throw std::logic_error("Unexpected situation occured in handling GMT!");
					domain->GlobalMappingTable[lpa].TimeStamp = CurrentTimeStamp;
					generate_flash_writeback_request_for_mapping_data(stream_id, evicted_lpa);
				}
			}
			domain->CMT->Reserve_slot_for_lpn(stream_id, lpa);
			/*Hack: since we do not actually save the values of translation requests, we copy the mapping
			data from GlobalMappingTable (which actually must be stored on flash)*/
			domain->CMT->Insert_new_mapping_info(stream_id, lpa,
				domain->GlobalMappingTable[lpa].PPA, domain->GlobalMappingTable[lpa].WrittenStateBitmap);
			
			return true;
		}

		//Non of the above options provide mapping data. So, MQSim, must read the translation data from flash memory
		if (!domain->CMT->Check_free_slot_availability()) {
			LPA_type evicted_lpa;
			CMTSlotType evictedItem = domain->CMT->Evict_one_slot(evicted_lpa);
			if (evictedItem.Dirty) {
				/* In order to eliminate possible race conditions for the requests that
				* will access the evicted lpa in the near future (before the translation
				* write finishes), MQSim updates GMT (the on flash mapping table) right
				* after eviction happens.*/
				domain->GlobalMappingTable[evicted_lpa].PPA = evictedItem.PPA;
				domain->GlobalMappingTable[evicted_lpa].WrittenStateBitmap = evictedItem.WrittenStateBitmap;
				if (domain->GlobalMappingTable[evicted_lpa].TimeStamp > CurrentTimeStamp) {
					throw std::logic_error("Unexpected situation occured in handling GMT!");
				}
				domain->GlobalMappingTable[evicted_lpa].TimeStamp = CurrentTimeStamp;
				generate_flash_writeback_request_for_mapping_data(stream_id, evicted_lpa);
			}
		}
		domain->CMT->Reserve_slot_for_lpn(stream_id, lpa);
		generate_flash_read_request_for_mapping_data(stream_id, lpa);//consult GTD and create read transaction
		
		return false;
	}

	void Address_Mapping_Unit_Page_Level::generate_flash_writeback_request_for_mapping_data(const stream_id_type stream_id, const LPA_type lpn)
	{
		MVPN_type mvpn = get_MVPN(lpn, stream_id);
		if (is_mvpn_locked_for_gc(stream_id, mvpn)) {
			manage_mapping_transaction_facing_barrier(stream_id, mvpn, false);
			domains[stream_id]->DepartingMappingEntries.insert(get_MVPN(lpn, stream_id));
		} else {
			ftl->TSU->Prepare_for_transaction_submit();

			//Writing back all dirty CMT entries that fall into the same translation virtual page (MVPN)
			unsigned int read_size = 0;
			page_status_type readSectorsBitmap = 0;
			LPA_type startLPN = get_start_LPN_in_MVP(mvpn);
			LPA_type endLPN = get_end_LPN_in_MVP(mvpn);
			for (LPA_type lpn_itr = startLPN; lpn_itr <= endLPN; lpn_itr++) {
				if (domains[stream_id]->CMT->Exists(stream_id, lpn_itr)) {
					if (domains[stream_id]->CMT->Is_dirty(stream_id, lpn_itr)) {
						domains[stream_id]->CMT->Make_clean(stream_id, lpn_itr);
						domains[stream_id]->GlobalMappingTable[lpn_itr].PPA = domains[stream_id]->CMT->Retrieve_ppa(stream_id, lpn_itr);
					} else {
						page_status_type bitlocation = (((page_status_type)0x1) << (((lpn_itr - startLPN) * GTD_entry_size) / SECTOR_SIZE_IN_BYTE));
						if ((readSectorsBitmap & bitlocation) == 0) {
							readSectorsBitmap |= bitlocation;
							read_size += SECTOR_SIZE_IN_BYTE;
						}
					}
				}
			}

			//Read the unchaged mapping entries from flash to merge them with updated parts of MVPN
			NVM_Transaction_Flash_RD* readTR = NULL;
			MPPN_type mppn = domains[stream_id]->GlobalTranslationDirectory[mvpn].MPPN;
			if (mppn != NO_MPPN) {
				readTR = new NVM_Transaction_Flash_RD(Transaction_Source_Type::MAPPING, stream_id, read_size,
					mvpn, mppn, NULL, mvpn, NULL, readSectorsBitmap, CurrentTimeStamp);
				Convert_ppa_to_address(mppn, readTR->Address);
				block_manager->Read_transaction_issued(readTR->Address);//Inform block_manager as soon as the transaction's target address is determined

				domains[stream_id]->ArrivingMappingEntries.insert(std::pair<MVPN_type, LPA_type>(mvpn, lpn));
				ftl->TSU->Submit_transaction(readTR);
			}

			NVM_Transaction_Flash_WR* writeTR = new NVM_Transaction_Flash_WR(Transaction_Source_Type::MAPPING, stream_id, SECTOR_SIZE_IN_BYTE * sector_no_per_page,
				mvpn, mppn, NULL, mvpn, readTR, (((page_status_type)0x1) << sector_no_per_page) - 1, CurrentTimeStamp);
			//allocate_plane_for_preconditioning(stream_id,writeTR->LPA,writeTR->Address);
			allocate_plane_for_translation_write(writeTR);
			domains[stream_id]->DepartingMappingEntries.insert(get_MVPN(lpn, stream_id));
			if(readTR){
				readTR->RelatedWrite = writeTR;
			}

			if (ftl->GC_and_WL_Unit->Stop_servicing_writes(writeTR->Address)){
				mange_unsuccessful_translation(writeTR);
				ftl->TSU->Schedule();
				return;
			}

			allocate_page_in_plane_for_translation_write(writeTR, mvpn, false);
			
			ftl->TSU->Submit_transaction(writeTR);

			Stats::Total_flash_reads_for_mapping++;
			Stats::Total_flash_writes_for_mapping++;
			Stats::Total_flash_reads_for_mapping_per_stream[stream_id]++;
			Stats::Total_flash_writes_for_mapping_per_stream[stream_id]++;

			ftl->TSU->Schedule();
		}
	}

	void Address_Mapping_Unit_Page_Level::generate_flash_read_request_for_mapping_data(const stream_id_type stream_id, const LPA_type lpn)
	{
		MVPN_type mvpn = get_MVPN(lpn, stream_id);

		if (mvpn > domains[stream_id]->Total_translation_pages_no) {
			PRINT_ERROR("Out of range virtual translation page number!")
		}

		domains[stream_id]->ArrivingMappingEntries.insert(std::pair<MVPN_type, LPA_type>(mvpn, lpn));

		if (is_mvpn_locked_for_gc(stream_id, mvpn)) {
			manage_mapping_transaction_facing_barrier(stream_id, mvpn, true);
		} else {
			ftl->TSU->Prepare_for_transaction_submit();

			PPA_type ppn = domains[stream_id]->GlobalTranslationDirectory[mvpn].MPPN;

			if (ppn == NO_MPPN){
				PRINT_ERROR("Reading an invalid physical flash page address in function generate_flash_read_request_for_mapping_data!")
			}

			NVM_Transaction_Flash_RD* readTR = new NVM_Transaction_Flash_RD(Transaction_Source_Type::MAPPING, stream_id,
					SECTOR_SIZE_IN_BYTE, NO_LPA, NO_PPA, NULL, mvpn, ((page_status_type)0x1) << sector_no_per_page, CurrentTimeStamp);
			Convert_ppa_to_address(ppn, readTR->Address);
			block_manager->Read_transaction_issued(readTR->Address);//Inform block_manager as soon as the transaction's target address is determined

			readTR->PPA = ppn;
			ftl->TSU->Submit_transaction(readTR);

			Stats::Total_flash_reads_for_mapping++;
			Stats::Total_flash_reads_for_mapping_per_stream[stream_id]++;

			ftl->TSU->Schedule();
		}
	}

	inline void Address_Mapping_Unit_Page_Level::handle_transaction_serviced_signal_from_PHY(NVM_Transaction_Flash* transaction)
	{
		//First check if the transaction source is Mapping Module
		if (transaction->Source != Transaction_Source_Type::MAPPING) {
			return;
		}

		if (_my_instance->ideal_mapping_table){
			throw std::logic_error("There should not be any flash read/write when ideal mapping is enabled!");
		}

		if (transaction->Type == Transaction_Type::WRITE) {
			_my_instance->domains[transaction->Stream_id]->DepartingMappingEntries.erase((MVPN_type)((NVM_Transaction_Flash_WR*)transaction)->Content);
		} else {
			/*If this is a read for an MVP that is required for merging unchanged mapping enries
			* (stored on flash) with those updated entries that are evicted from CMT*/
			if (((NVM_Transaction_Flash_RD*)transaction)->RelatedWrite != NULL) {
				((NVM_Transaction_Flash_RD*)transaction)->RelatedWrite->RelatedRead = NULL;
			}

			_my_instance->ftl->TSU->Prepare_for_transaction_submit();
			MVPN_type mvpn = (MVPN_type)((NVM_Transaction_Flash_RD*)transaction)->Content;
			std::multimap<MVPN_type, LPA_type>::iterator it = _my_instance->domains[transaction->Stream_id]->ArrivingMappingEntries.find(mvpn);
			while (it != _my_instance->domains[transaction->Stream_id]->ArrivingMappingEntries.end()) {
				if ((*it).first == mvpn) {
					LPA_type lpa = (*it).second;

					//This mapping entry may arrived due to an update read request that is required for merging new and old mapping entries.
					//If that is the case, we should not insert it into CMT
					if (_my_instance->domains[transaction->Stream_id]->CMT->Is_slot_reserved_for_lpn_and_waiting(transaction->Stream_id, lpa)) {
						_my_instance->domains[transaction->Stream_id]->CMT->Insert_new_mapping_info(transaction->Stream_id, lpa,
							_my_instance->domains[transaction->Stream_id]->GlobalMappingTable[lpa].PPA,
							_my_instance->domains[transaction->Stream_id]->GlobalMappingTable[lpa].WrittenStateBitmap);
						auto it2 = _my_instance->domains[transaction->Stream_id]->Waiting_unmapped_read_transactions.find(lpa);
						while (it2 != _my_instance->domains[transaction->Stream_id]->Waiting_unmapped_read_transactions.end() &&
							(*it2).first == lpa) {
							if (_my_instance->is_lpa_locked_for_gc(transaction->Stream_id, lpa)) {
								_my_instance->manage_user_transaction_facing_barrier(it2->second);
							} else {
								if (_my_instance->translate_lpa_to_ppa(transaction->Stream_id, it2->second)) {
									_my_instance->ftl->TSU->Submit_transaction(it2->second);
								}
								else {
									_my_instance->mange_unsuccessful_translation(it2->second);
								}
							}
							_my_instance->domains[transaction->Stream_id]->Waiting_unmapped_read_transactions.erase(it2++);
							it2 = _my_instance->domains[transaction->Stream_id]->Waiting_unmapped_read_transactions.find(lpa);
						}
						it2 = _my_instance->domains[transaction->Stream_id]->Waiting_unmapped_program_transactions.find(lpa);
						while (it2 != _my_instance->domains[transaction->Stream_id]->Waiting_unmapped_program_transactions.end() &&
							(*it2).first == lpa) {
							if (_my_instance->is_lpa_locked_for_gc(transaction->Stream_id, lpa)) {
								_my_instance->manage_user_transaction_facing_barrier(it2->second);
							} else {
								if (_my_instance->translate_lpa_to_ppa(transaction->Stream_id, it2->second)) {
									_my_instance->ftl->TSU->Submit_transaction(it2->second);
									if (((NVM_Transaction_Flash_WR*)it2->second)->RelatedRead != NULL) {
										_my_instance->ftl->TSU->Submit_transaction(((NVM_Transaction_Flash_WR*)it2->second)->RelatedRead);
									}
								} else {
									_my_instance->mange_unsuccessful_translation(it2->second);
								}
							}
							_my_instance->domains[transaction->Stream_id]->Waiting_unmapped_program_transactions.erase(it2++);
							it2 = _my_instance->domains[transaction->Stream_id]->Waiting_unmapped_program_transactions.find(lpa);
						}
					}
				} else {
					break;
				}
				_my_instance->domains[transaction->Stream_id]->ArrivingMappingEntries.erase(it++);
				it = _my_instance->domains[transaction->Stream_id]->ArrivingMappingEntries.find(mvpn);
			}
			_my_instance->ftl->TSU->Schedule();
		}
	}

	inline bool Address_Mapping_Unit_Page_Level::is_lpa_locked_for_gc(stream_id_type stream_id, LPA_type lpa)
	{
		//return domains[stream_id]->Locked_LPAs.find(lpa) != domains[stream_id]->Locked_LPAs.end();

		/**/bool T = (domains[stream_id]->Locked_LPAs.find(lpa) != domains[stream_id]->Locked_LPAs.end());
		bool F = (domains[stream_id]->Locked_LPAs_user_write.find(lpa) != domains[stream_id]->Locked_LPAs_user_write.end());

		if (T || F) {
			return true;
		}
		return false;
	}

	inline bool Address_Mapping_Unit_Page_Level::is_mvpn_locked_for_gc(stream_id_type stream_id, MVPN_type mvpn)
	{
		//return domains[stream_id]->Locked_MVPNs.find(mvpn) != domains[stream_id]->Locked_MVPNs.end();

		/**/bool T = (domains[stream_id]->Locked_MVPNs.find(mvpn) != domains[stream_id]->Locked_MVPNs.end());
		bool F = (domains[stream_id]->Locked_MVPNs_user_write.find(mvpn) != domains[stream_id]->Locked_MVPNs_user_write.end());

		if (T || F) {
			return true;
		}
		//return domains[stream_id]->Locked_LPAs.find(lpa) != domains[stream_id]->Locked_LPAs.end();
		return false;
	}

	inline void Address_Mapping_Unit_Page_Level::Set_barrier_for_accessing_lpa(stream_id_type stream_id, LPA_type lpa)
	{
		auto itr = domains[stream_id]->Locked_LPAs.find(lpa);
		if (itr != domains[stream_id]->Locked_LPAs.end()) {
			PRINT_ERROR("Illegal operation: Locking an LPA that has already been locked!");
			//PRINT_MESSAGE("Illegal operation: Locking an LPA that has already been locked!");
			///**/domains[stream_id]->Locked_LPAs_identity.insert(lpa);
			//return;
		}
		domains[stream_id]->Locked_LPAs.insert(lpa);
	}

	/**/inline void Address_Mapping_Unit_Page_Level::Set_barrier_for_accessing_lpa_for_user_write(stream_id_type stream_id, LPA_type lpa)
	{
		auto itr = domains[stream_id]->Locked_LPAs_user_write.find(lpa);
		if (itr != domains[stream_id]->Locked_LPAs_user_write.end()) {
			PRINT_ERROR("Illegal operation: Locking an LPA that has already been locked!");
			//PRINT_MESSAGE("Illegal operation: Locking an LPA that has already been locked!");
			///**/domains[stream_id]->Locked_LPAs_identity.insert(lpa);
			//return;
		}
		domains[stream_id]->Locked_LPAs_user_write.insert(lpa);
	}

	inline void Address_Mapping_Unit_Page_Level::Set_barrier_for_accessing_mvpn(stream_id_type stream_id, MVPN_type mvpn)
	{
		auto itr = domains[stream_id]->Locked_MVPNs.find(mvpn);
		if (itr != domains[stream_id]->Locked_MVPNs.end()) {
			PRINT_ERROR("Illegal operation: Locking an MVPN that has already been locked!");
		}
		domains[stream_id]->Locked_MVPNs.insert(mvpn);
	}

	/**/inline void Address_Mapping_Unit_Page_Level::Set_barrier_for_accessing_mvpn_for_user_write(stream_id_type stream_id, MVPN_type mvpn)
	{
		auto itr = domains[stream_id]->Locked_MVPNs_user_write.find(mvpn);
		if (itr != domains[stream_id]->Locked_MVPNs_user_write.end()) {
			PRINT_ERROR("Illegal operation: Locking an MVPN that has already been locked!");
		}
		domains[stream_id]->Locked_MVPNs_user_write.insert(mvpn);
	}

	inline void Address_Mapping_Unit_Page_Level::Set_barrier_for_accessing_physical_block(const NVM::FlashMemory::Physical_Page_Address& block_address)
	{
		//The LPAs are actually not known until they are read one-by-one from flash storage. But, to reduce MQSim's complexity, we assume that LPAs are stored in DRAM and thus no read from flash storage is needed.
		Block_Pool_Slot_Type* block = &(block_manager->plane_manager[block_address.ChannelID][block_address.ChipID][block_address.DieID][block_address.PlaneID].Blocks[block_address.BlockID]);
		NVM::FlashMemory::Physical_Page_Address addr(block_address);
		for (flash_page_ID_type pageID = 0; pageID < block->Current_page_write_index; pageID++) {
			if (block_manager->Is_page_valid(block, pageID)) {
				addr.PageID = pageID;
				if (block->Holds_mapping_data) {
					MVPN_type mpvn = (MVPN_type)flash_controller->Get_metadata(addr.ChannelID, addr.ChipID, addr.DieID, addr.PlaneID, addr.BlockID, addr.PageID);
					if (domains[block->Stream_id]->GlobalTranslationDirectory[mpvn].MPPN != Convert_address_to_ppa(addr)) {
						PRINT_ERROR("Inconsistency in the global translation directory when locking an MPVN!")
					}
					Set_barrier_for_accessing_mvpn(block->Stream_id, mpvn);

				} else {
					LPA_type lpa = flash_controller->Get_metadata(addr.ChannelID, addr.ChipID, addr.DieID, addr.PlaneID, addr.BlockID, addr.PageID);

					///*Inconsistency*/if (lpa == NO_LPA) {
					//	lpa = flash_controller->Get_fake_metadata(addr.ChannelID, addr.ChipID, addr.DieID, addr.PlaneID, addr.BlockID, addr.PageID);
					//}

					LPA_type ppa = domains[block->Stream_id]->GlobalMappingTable[lpa].PPA;
					if (domains[block->Stream_id]->CMT->Exists(block->Stream_id, lpa)) {
						ppa = domains[block->Stream_id]->CMT->Retrieve_ppa(block->Stream_id, lpa);
					}

					///*Inconsistency*/if (flash_controller->Get_metadata(addr.ChannelID, addr.ChipID, addr.DieID, addr.PlaneID, addr.BlockID, addr.PageID) != lpa) {
					//	ppa = Convert_address_to_ppa(addr);
					//}
					if (ppa != Convert_address_to_ppa(addr)) {
						ppa = domains[block->Stream_id]->GlobalMappingTable[lpa].PPA;
					}


					if (ppa != Convert_address_to_ppa(addr)) {
						PRINT_ERROR("Inconsistency in the global mapping table when locking an LPA!")
					}

					Set_barrier_for_accessing_lpa(block->Stream_id, lpa);
				}
			}
		}
	}

	inline bool Address_Mapping_Unit_Page_Level::Has_Set_barrier_for_accessing_physical_block(const NVM::FlashMemory::Physical_Page_Address& block_address){
		Block_Pool_Slot_Type* block = &(block_manager->plane_manager[block_address.ChannelID][block_address.ChipID][block_address.DieID][block_address.PlaneID].Blocks[block_address.BlockID]);
		NVM::FlashMemory::Physical_Page_Address addr(block_address);

		for (flash_page_ID_type pageID = 0; pageID < block->Current_page_write_index; pageID++) {
			if (block_manager->Is_page_valid(block, pageID)) {
				addr.PageID = pageID;
				if (block->Holds_mapping_data) {
					MVPN_type mvpn = (MVPN_type)flash_controller->Get_metadata(addr.ChannelID, addr.ChipID, addr.DieID, addr.PlaneID, addr.BlockID, addr.PageID);
					auto itr = domains[block->Stream_id]->Locked_MVPNs.find(mvpn);
					if (itr != domains[block->Stream_id]->Locked_MVPNs.end()) {
						std::cout<<"transaction block:"<<addr.BlockID<<"has set barrier"<<std::endl;
					return true;
		            }
				} else {
					LPA_type lpa = flash_controller->Get_metadata(addr.ChannelID, addr.ChipID, addr.DieID, addr.PlaneID, addr.BlockID, addr.PageID);
					auto itr = domains[block->Stream_id]->Locked_LPAs.find(lpa);
					if (itr != domains[block->Stream_id]->Locked_LPAs.end()) {
						std::cout<<"block:"<<addr.BlockID<<"has set barrier"<<std::endl;
					return true;
					}
					
				}
			}
		}
		return false;
	}

	/**/inline void Address_Mapping_Unit_Page_Level::Set_barrier_for_accessing_physical_block_for_user_write(const NVM::FlashMemory::Physical_Page_Address& block_address)
	{
		//The LPAs are actually not known until they are read one-by-one from flash storage. But, to reduce MQSim's complexity, we assume that LPAs are stored in DRAM and thus no read from flash storage is needed.
		Block_Pool_Slot_Type* block = &(block_manager->plane_manager[block_address.ChannelID][block_address.ChipID][block_address.DieID][block_address.PlaneID].Blocks[block_address.BlockID]);
		NVM::FlashMemory::Physical_Page_Address addr(block_address);
		for (flash_page_ID_type pageID = 0; pageID < block->Current_page_write_index; pageID++) {
			if (block_manager->Is_page_valid(block, pageID)) {
				addr.PageID = pageID;
				if (block->Holds_mapping_data) {
					MVPN_type mpvn = (MVPN_type)flash_controller->Get_metadata(addr.ChannelID, addr.ChipID, addr.DieID, addr.PlaneID, addr.BlockID, addr.PageID);
					if (domains[block->Stream_id]->GlobalTranslationDirectory[mpvn].MPPN != Convert_address_to_ppa(addr)) {
						PRINT_ERROR("Inconsistency in the global translation directory when locking an MPVN!")
					}
					Set_barrier_for_accessing_mvpn_for_user_write(block->Stream_id, mpvn);

				}
				else {
					LPA_type lpa = flash_controller->Get_metadata(addr.ChannelID, addr.ChipID, addr.DieID, addr.PlaneID, addr.BlockID, addr.PageID);

					LPA_type ppa = domains[block->Stream_id]->GlobalMappingTable[lpa].PPA;
					if (domains[block->Stream_id]->CMT->Exists(block->Stream_id, lpa)) {
						ppa = domains[block->Stream_id]->CMT->Retrieve_ppa(block->Stream_id, lpa);
					}

					if (ppa != Convert_address_to_ppa(addr)) {
						PRINT_ERROR("Inconsistency in the global mapping table when locking an LPA!")
					}

					Set_barrier_for_accessing_lpa_for_user_write(block->Stream_id, lpa);
				}
			}
		}
	}

	inline void Address_Mapping_Unit_Page_Level::Remove_barrier_for_accessing_lpa(stream_id_type stream_id, LPA_type lpa)
	{
		std::list<NVM_Transaction*> transactions;
		auto itr = domains[stream_id]->Locked_LPAs.find(lpa);
		if (itr == domains[stream_id]->Locked_LPAs.end()) {
			PRINT_ERROR("Illegal operation: Unlocking an LPA that has not been locked!");
		}
		domains[stream_id]->Locked_LPAs.erase(itr);
		if (dlv) dlv->Observe_release(DLV_Diagnostics::Mapping);

		//If there are read requests waiting behind the barrier, then MQSim assumes they can be serviced with the actual page data that is accessed during GC execution
		auto read_tr = domains[stream_id]->Read_transactions_behind_LPA_barrier.find(lpa);
		while (read_tr != domains[stream_id]->Read_transactions_behind_LPA_barrier.end()) {
			NVM_Transaction* transaction = dynamic_cast<NVM_Transaction*>((*read_tr).second);
			transactions.push_back(transaction);
			//handle_transaction_serviced_signal_from_PHY((*read_tr).second);
			//SSD_Components::Data_Cache_Manager_Flash_Simple::handle_transaction_serviced_signal_from_PHY((*read_tr).second);
			//SSD_Components::GC_and_WL_Unit_Base::handle_transaction_serviced_signal_from_PHY((*read_tr).second);


			//delete (*read_tr).second;
			domains[stream_id]->Read_transactions_behind_LPA_barrier.erase(read_tr);
			read_tr = domains[stream_id]->Read_transactions_behind_LPA_barrier.find(lpa);
		}

		//If there are write requests waiting behind the barrier, then MQSim assumes they can be serviced with the actual page data that is accessed during GC execution. This may not be 100% true for all write requests, but, to avoid more complexity in the simulation, we accept this assumption.
		auto write_tr = domains[stream_id]->Write_transactions_behind_LPA_barrier.find(lpa);
		while (write_tr != domains[stream_id]->Write_transactions_behind_LPA_barrier.end()) {
			NVM_Transaction* transaction = dynamic_cast<NVM_Transaction*>((*write_tr).second);
			transactions.push_back(transaction);
			//handle_transaction_serviced_signal_from_PHY((*write_tr).second);
			//SSD_Components::Data_Cache_Manager_Flash_Simple::handle_transaction_serviced_signal_from_PHY((*write_tr).second);
			//SSD_Components::GC_and_WL_Unit_Base::handle_transaction_serviced_signal_from_PHY((*write_tr).second);



			//delete (*write_tr).second;
			domains[stream_id]->Write_transactions_behind_LPA_barrier.erase(write_tr);
			write_tr = domains[stream_id]->Write_transactions_behind_LPA_barrier.find(lpa);
		}

		if(transactions.size() > 0){
			Translate_lpa_to_ppa_and_dispatch(transactions);
		}

	}

	inline void Address_Mapping_Unit_Page_Level::Remove_barrier_for_accessing_mvpn(stream_id_type stream_id, MVPN_type mvpn)
	{
		auto itr = domains[stream_id]->Locked_MVPNs.find(mvpn);
		if (itr == domains[stream_id]->Locked_MVPNs.end()) {
			PRINT_ERROR("Illegal operation: Unlocking an MVPN that has not been locked!");
		}
		domains[stream_id]->Locked_MVPNs.erase(itr);

		///**/auto itr_2 = domains[stream_id]->Locked_MVPNs_user_write.find(mvpn);
		//if (itr_2 == domains[stream_id]->Locked_MVPNs_user_write.end()) {
		//	PRINT_ERROR("Illegal operation: Unlocking an MVPN that has not been locked!");
		//}
		//domains[stream_id]->Locked_MVPNs_user_write.erase(itr);



		//If there are read requests waiting behind the barrier, then MQSim assumes they can be serviced with the actual page data that is accessed during GC execution
		if (domains[stream_id]->MVPN_read_transactions_waiting_behind_barrier.find(mvpn) != domains[stream_id]->MVPN_read_transactions_waiting_behind_barrier.end()) {
			domains[stream_id]->MVPN_read_transactions_waiting_behind_barrier.erase(mvpn);
			PPA_type ppn = domains[stream_id]->GlobalTranslationDirectory[mvpn].MPPN;
			if (ppn == NO_MPPN) {
				PRINT_ERROR("Reading an invalid physical flash page address in function generate_flash_read_request_for_mapping_data!")
			}

			NVM_Transaction_Flash_RD* readTR = new NVM_Transaction_Flash_RD(Transaction_Source_Type::MAPPING, stream_id,
					SECTOR_SIZE_IN_BYTE, NO_LPA, NO_PPA, NULL, mvpn, ((page_status_type)0x1) << sector_no_per_page, CurrentTimeStamp);
			Convert_ppa_to_address(ppn, readTR->Address);
			readTR->PPA = ppn;
			Stats::Total_flash_reads_for_mapping++;
			Stats::Total_flash_reads_for_mapping_per_stream[stream_id]++;

			handle_transaction_serviced_signal_from_PHY(readTR);
			
			delete readTR;
		}

		//If there are write requests waiting behind the barrier, then MQSim assumes they can be serviced with the actual page data that is accessed during GC execution. This may not be 100% true for all write requests, but, to avoid more complexity in the simulation, we accept this assumption.
		if (domains[stream_id]->MVPN_write_transaction_waiting_behind_barrier.find(mvpn) != domains[stream_id]->MVPN_write_transaction_waiting_behind_barrier.end()) {
			domains[stream_id]->MVPN_write_transaction_waiting_behind_barrier.erase(mvpn);
			//Writing back all dirty CMT entries that fall into the same translation virtual page (MVPN)
			unsigned int read_size = 0;
			page_status_type readSectorsBitmap = 0;
			LPA_type start_lpn = get_start_LPN_in_MVP(mvpn);
			LPA_type end_lpn = get_end_LPN_in_MVP(mvpn);
			for (LPA_type lpn_itr = start_lpn; lpn_itr <= end_lpn; lpn_itr++) {
				if (domains[stream_id]->CMT->Exists(stream_id, lpn_itr)) {
					if (domains[stream_id]->CMT->Is_dirty(stream_id, lpn_itr)) {
						domains[stream_id]->CMT->Make_clean(stream_id, lpn_itr);
					} else {
						page_status_type bitlocation = (((page_status_type)0x1) << (((lpn_itr - start_lpn) * GTD_entry_size) / SECTOR_SIZE_IN_BYTE));
						if ((readSectorsBitmap & bitlocation) == 0) {
							readSectorsBitmap |= bitlocation;
							read_size += SECTOR_SIZE_IN_BYTE;
						}
					}
				}
			}

			//Read the unchaged mapping entries from flash to merge them with updated parts of MVPN
			MPPN_type mppn = domains[stream_id]->GlobalTranslationDirectory[mvpn].MPPN;
			NVM_Transaction_Flash_WR* writeTR = new NVM_Transaction_Flash_WR(Transaction_Source_Type::MAPPING, stream_id, SECTOR_SIZE_IN_BYTE * sector_no_per_page,
				mvpn, mppn, NULL, mvpn, NULL, (((page_status_type)0x1) << sector_no_per_page) - 1, CurrentTimeStamp);

			Stats::Total_flash_reads_for_mapping++;
			Stats::Total_flash_writes_for_mapping++;
			Stats::Total_flash_reads_for_mapping_per_stream[stream_id]++;
			Stats::Total_flash_writes_for_mapping_per_stream[stream_id]++;

			handle_transaction_serviced_signal_from_PHY(writeTR);

			delete writeTR;
		}
	}

	inline void Address_Mapping_Unit_Page_Level::manage_user_transaction_facing_barrier(NVM_Transaction_Flash* transaction)
	{
		std::pair<LPA_type, NVM_Transaction_Flash*> entry(transaction->LPA, transaction);
		if (transaction->Type == Transaction_Type::READ) {
			domains[transaction->Stream_id]->Read_transactions_behind_LPA_barrier.insert(entry);
		} else {
			domains[transaction->Stream_id]->Write_transactions_behind_LPA_barrier.insert(entry);
		}
	}

	inline void Address_Mapping_Unit_Page_Level::manage_mapping_transaction_facing_barrier(stream_id_type stream_id, MVPN_type mvpn, bool read)
	{
		if (read) {
			domains[stream_id]->MVPN_read_transactions_waiting_behind_barrier.insert(mvpn);
		} else {
			domains[stream_id]->MVPN_write_transaction_waiting_behind_barrier.insert(mvpn);
		}
	}

	void Address_Mapping_Unit_Page_Level::mange_unsuccessful_translation(NVM_Transaction_Flash* transaction)
	{
		//Currently, the only unsuccessfull translation would be for program translations that are accessing a plane that is running out of free pages
		Write_transactions_for_overfull_planes[transaction->Address.ChannelID][transaction->Address.ChipID][transaction->Address.DieID][transaction->Address.PlaneID].insert((NVM_Transaction_Flash_WR*)transaction);
	}

	void Address_Mapping_Unit_Page_Level::Start_servicing_writes_for_overfull_plane(const NVM::FlashMemory::Physical_Page_Address plane_address)
	{
		if (dlv) dlv->Observe_release(DLV_Diagnostics::Erase);
		std::set<NVM_Transaction_Flash_WR*>& waiting_write_list = Write_transactions_for_overfull_planes[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID];
		
		auto program = waiting_write_list.begin();
		std::list<NVM_Transaction*> transactionList;
		std::list<NVM_Transaction*> transactionListMapping;
		while (program != waiting_write_list.end()) {
			
			if((*program)->Source == Transaction_Source_Type::MAPPING){
				transactionListMapping.push_back(*program);
			}else{
				transactionList.push_back(*program);
			}
			program++;
		}
		waiting_write_list.clear();
		// for(auto tr :transactionList){
		// 	std::cout << tr << std::endl;
		// }
		Translate_lpa_to_ppa_and_dispatch(transactionList);
		ftl->TSU->Prepare_for_transaction_submit();
		std::list<NVM_Transaction*>::iterator it = transactionListMapping.begin();
		while (it != transactionListMapping.end()){
			NVM_Transaction_Flash_WR* writeTR = (NVM_Transaction_Flash_WR*)(*it);
			if (ftl->GC_and_WL_Unit->Stop_servicing_writes(writeTR->Address)){
				mange_unsuccessful_translation(writeTR);
				it++;
				continue;
			}
			allocate_page_in_plane_for_translation_write(writeTR, writeTR->LPA, false);
			
			ftl->TSU->Submit_transaction(writeTR);
			Stats::Total_flash_writes_for_mapping++;
			Stats::Total_flash_reads_for_mapping_per_stream[writeTR->Stream_id]++;
			Stats::Total_flash_writes_for_mapping_per_stream[writeTR->Stream_id]++;
			it++;
		}
		ftl->TSU->Schedule();
	}
}
