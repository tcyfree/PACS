#include <algorithm>
#include <vector>
#include <stdexcept>
#include <ctime>
#include <cmath>
#include <memory>
#include <numeric>
#include "SSD_Device.h"
#include "../ssd/ONFI_Channel_Base.h"
#include "../ssd/Flash_Block_Manager.h"
#include "../ssd/Data_Cache_Manager_Flash_Advanced.h"
#include "../ssd/Data_Cache_Manager_Flash_Simple.h"
#include "../ssd/Address_Mapping_Unit_Base.h"
#include "../ssd/Address_Mapping_Unit_Page_Level.h"
#include "../ssd/DLV.h"
#include "../ssd/Address_Mapping_Unit_Hybrid.h"
#include "../ssd/GC_and_WL_Unit_Page_Level.h"
#include "../ssd/TSU_OutofOrder.h"
#include "../ssd/TSU_Priority_OutOfOrder.h"
#include "../ssd/TSU_FLIN.h"
#include "../ssd/ONFI_Channel_NVDDR2.h"
#include "../ssd/NVM_PHY_ONFI_NVDDR2.h"
#include "../utils/Logical_Address_Partitioning_Unit.h"

SSD_Device *SSD_Device::my_instance; //Used in static functions

namespace {
	std::string relative_to_configuration(const std::string& configuration_file, const std::string& path)
	{
		const auto separator = configuration_file.find_last_of("/\\");
		if (separator == std::string::npos || path.empty() || path.front() == '/' || path.front() == '\\'
			|| (path.size() >= 2 && path[1] == ':')) {
			return path;
		}
		return configuration_file.substr(0, separator + 1) + path;
	}
}

SSD_Device::SSD_Device(Device_Parameter_Set *parameters, std::vector<IO_Flow_Parameter_Set *> *io_flows,
	const std::string& configuration_file) : MQSimEngine::Sim_Object("SSDDevice")
{
	SSD_Device *device = this;
	my_instance = device; //used for static functions
	Simulator->AddObject(device);

	device->Preconditioning_required = parameters->Enabled_Preconditioning;
	if (!device->Preconditioning_required && parameters->Preconditioning_Invalid_Physical_Page_Percentage > 0) {
		throw std::invalid_argument("Physical invalid-page preconditioning requires Enabled_Preconditioning");
	}
	if (parameters->Preconditioning_Physical_Page_Occupancy_Percentage > 0
		&& (!device->Preconditioning_required || parameters->Preconditioning_Invalid_Physical_Page_Percentage > 0
			|| parameters->Memory_Type != NVM::NVM_Type::FLASH || parameters->HostInterface_Type != HostInterface_Types::NVME
			|| parameters->Address_Mapping != SSD_Components::Flash_Address_Mapping_Type::PAGE_LEVEL
			|| parameters->Caching_Mechanism != SSD_Components::Caching_Mechanism::SIMPLE)) {
		throw std::invalid_argument("Trace occupancy preconditioning requires Enabled_Preconditioning, NVMe, page mapping, the simple cache, and one occupancy target");
	}
	device->Memory_Type = parameters->Memory_Type;

	switch (Memory_Type)
	{
	case NVM::NVM_Type::FLASH:
	{
		const unsigned int policies = parameters->PACS_Enabled + parameters->LEPA_Enabled + parameters->QSTR_MED_Enabled
			+ parameters->Slacker_WL_Enabled + parameters->DLV_Enabled + parameters->HsaP_Enabled + parameters->LB_Enabled;
		if (policies > 1) {
			throw std::invalid_argument("Enable at most one of PACS, LEPA, Slacker-WL, QSTR-MED, DLV, HsaP and LB");
		}
		if ((parameters->LB_Avg_Enabled || parameters->LB_Fine_Enabled) && !parameters->LB_Enabled) {
			throw std::invalid_argument("LB-Avg and LB-Fine require LB_Enabled");
		}
		if (parameters->LB_Avg_Enabled && parameters->LB_Fine_Enabled) {
			throw std::invalid_argument("LB_Avg_Enabled and LB_Fine_Enabled are mutually exclusive");
		}
		if (parameters->LB_Fine_Space_Enabled && !parameters->LB_Fine_Enabled) {
			throw std::invalid_argument("LB-Fine-Space requires LB_Fine_Enabled");
		}
		const bool lb_space = parameters->LB_Fine_Space_Enabled;
		if (parameters->LB_Fine_Space_R_Enabled && !lb_space) {
			throw std::invalid_argument("LB-Fine-Space-R requires LB_Fine_Space_Enabled");
		}
		if (parameters->LB_Fine_Space_Req_Enabled && (!parameters->LB_Fine_Space_R_Enabled || !parameters->LB_Beam_Width)) {
			throw std::invalid_argument("LB-Fine-Space-Req requires LB_Fine_Space_R_Enabled and a positive LB_Beam_Width");
		}
		if (parameters->LB_Fine_Space_Req_RA_Enabled && !parameters->LB_Fine_Space_Req_Enabled) {
			throw std::invalid_argument("LB-Fine-Space-Req-RA requires LB_Fine_Space_Req_Enabled");
		}
		if (parameters->LB_Fine_Space_Req_RA_V2_Enabled && !parameters->LB_Fine_Space_Req_RA_Enabled) {
			throw std::invalid_argument("LB-Fine-Space-Req-RA-V2 requires LB_Fine_Space_Req_RA_Enabled");
		}
		if (parameters->LB_Fine_Space_Req_RA_V3_Enabled && (!parameters->LB_Fine_Space_Req_RA_Enabled
			|| parameters->LB_Fine_Space_Req_RA_V2_Enabled)) {
			throw std::invalid_argument("LB-Fine-Space-Req-RA-V3 requires Req-RA enabled and V2 disabled");
		}
		const bool pacs_space = parameters->PACS_Fine_Space_Enabled;
		if (pacs_space && (!parameters->PACS_Enabled || !parameters->PACS_Adaptive.enabled
			|| parameters->PACS_Adaptive.use_average_latency || parameters->PACS_Request_Level_Enabled)) {
			throw std::invalid_argument("PACS-Fine-Space requires page-greedy adaptive PACS with fine latency");
		}
		using SSD_Components::LB_Mode;
		const auto lb_mode = !parameters->LB_Enabled ? LB_Mode::DISABLED
			: parameters->LB_Avg_Enabled ? LB_Mode::AVERAGE
			: parameters->LB_Fine_Space_R_Enabled ? LB_Mode::FINE_SPACE_R
			: lb_space ? LB_Mode::FINE_SPACE
			: parameters->LB_Fine_Enabled ? LB_Mode::FINE : LB_Mode::QUEUE_LENGTH;
		if (parameters->PACS_Request_Level_Enabled
			&& (!parameters->PACS_Enabled || parameters->Independent_Wordline_Multiplane
				|| parameters->Flash_Parameters.CMD_Suspension_Support != NVM::FlashMemory::Command_Suspension_Mode::NONE)) {
			throw std::invalid_argument("Request-level allocation requires PACS with single-plane commands and no command suspension");
		}
		if ((parameters->PACS_Cross_Channel_Enabled || parameters->PACS_Adaptive.enabled) && !parameters->PACS_Enabled) {
			throw std::invalid_argument("PACS cross-channel options require PACS_Enabled");
		}
		if (parameters->PACS_Request_Level_Enabled && parameters->PACS_Adaptive.enabled && !parameters->PACS_Cross_Channel_Enabled) {
			throw std::invalid_argument("Adaptive request-level PACS requires PACS_Cross_Channel_Enabled");
		}
		if ((parameters->PACS_Adaptive.use_average_latency || parameters->PACS_Adaptive.record_wl_decisions
			|| parameters->PACS_Adaptive.screening_beta >= 0 || parameters->PACS_Adaptive.read_parallelism_weight > 0
			|| parameters->PACS_Adaptive.read_write_interference_weight > 0)
			&& !parameters->PACS_Adaptive.enabled) {
			throw std::invalid_argument("PACS average prediction, WL statistics, fixed screening and read-aware costs require Adaptive PACS");
		}
		if (parameters->LEPA_WL_Aware_Enabled && (!parameters->LEPA_Enabled || parameters->Independent_Wordline_Multiplane)) {
			throw std::invalid_argument("WL-aware LEPA requires LEPA with single-plane commands");
		}
		if (policies && (parameters->Address_Mapping != SSD_Components::Flash_Address_Mapping_Type::PAGE_LEVEL
			|| parameters->Plane_Allocation_Scheme != SSD_Components::Flash_Plane_Allocation_Scheme_Type::CWDP)) {
			throw std::invalid_argument("PACS, LEPA, Slacker-WL, QSTR-MED, DLV, HsaP and LB require page-level mapping with CWDP striping");
		}
		if ((parameters->LEPA_Enabled || parameters->QSTR_MED_Enabled || parameters->Slacker_WL_Enabled || parameters->DLV_Enabled || parameters->HsaP_Enabled)
			&& parameters->Transaction_Scheduling_Policy != SSD_Components::Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER) {
			throw std::invalid_argument("LEPA, Slacker-WL, QSTR-MED, DLV and HsaP require the priority out-of-order scheduler in this MQSim");
		}
		if (parameters->HsaP_Enabled) {
			if (parameters->Independent_Wordline_Multiplane
				|| parameters->Flash_Parameters.CMD_Suspension_Support != NVM::FlashMemory::Command_Suspension_Mode::NONE) {
				throw std::invalid_argument("HsaP requires Independent_Wordline_Multiplane=false and CMD_Suspension_Support=NONE");
			}
			if (parameters->HsaP_Config.rewrite_min > parameters->HsaP_Config.rewrite_max) {
				throw std::invalid_argument("HsaP_Rewrite_Min_ns must be at most HsaP_Rewrite_Max_ns");
			}
			for (const auto* flow : *io_flows) {
				if (flow->Device_Level_Data_Caching_Mode != SSD_Components::Caching_Mode::TURNED_OFF) {
					throw std::invalid_argument("HsaP schedules complete requests with device data caching turned off");
				}
			}
		}
		std::shared_ptr<NVM::FlashMemory::DLV_Media> dlv_media;
		if (parameters->DLV_Load_Balancing && !parameters->DLV_GC_Only)
			throw std::invalid_argument("DLV_Load_Balancing requires DLV_GC_Only");
		if (parameters->DLV_GC_Only && !parameters->DLV_Enabled)
			throw std::invalid_argument("DLV_GC_Only requires DLV_Enabled");
		if (parameters->DLV_Enabled) {
			if (parameters->Independent_Wordline_Multiplane
				|| parameters->Flash_Parameters.CMD_Suspension_Support != NVM::FlashMemory::Command_Suspension_Mode::NONE) {
				throw std::invalid_argument("DLV requires single-plane NAND commands with command suspension disabled");
			}
			for (const auto* flow : *io_flows) {
				if (flow->Device_Level_Data_Caching_Mode != SSD_Components::Caching_Mode::TURNED_OFF) {
					throw std::invalid_argument("DLV schedules complete requests with device data caching turned off");
				}
			}
			dlv_media = std::make_shared<NVM::FlashMemory::DLV_Media>(parameters->Flash_Channel_Count,
				parameters->Chip_No_Per_Channel, parameters->Flash_Parameters.Die_No_Per_Chip,
				parameters->Flash_Parameters.Plane_No_Per_Die, parameters->Flash_Parameters.Block_No_Per_Plane, parameters->Seed);
		}

		sim_time_type *read_latencies, *write_latencies;
		sim_time_type average_flash_read_latency = 0, average_flash_write_latency = 0; //Required for FTL initialization
		const auto& wordline_program_latencies = parameters->Flash_Parameters.Initial_wordline_program_latencies();

		//Step 1: create memory chips (flash chips in our case)
		switch (parameters->Flash_Parameters.Flash_Technology)
		{
		case Flash_Technology_Type::SLC:
			read_latencies = new sim_time_type[1];
			read_latencies[0] = parameters->Flash_Parameters.Page_Read_Latency_LSB;
			write_latencies = new sim_time_type[1];
			write_latencies[0] = parameters->Flash_Parameters.Page_Program_Latency_LSB;
			average_flash_read_latency = read_latencies[0];
			average_flash_write_latency = write_latencies[0];
			break;
		case Flash_Technology_Type::MLC:
			read_latencies = new sim_time_type[2];
			read_latencies[0] = parameters->Flash_Parameters.Page_Read_Latency_LSB;
			read_latencies[1] = parameters->Flash_Parameters.Page_Read_Latency_MSB;
			write_latencies = new sim_time_type[2];
			write_latencies[0] = parameters->Flash_Parameters.Page_Program_Latency_LSB;
			write_latencies[1] = parameters->Flash_Parameters.Page_Program_Latency_MSB;
			average_flash_read_latency = (read_latencies[0] + read_latencies[1]) / 2;
			average_flash_write_latency = (write_latencies[0] + write_latencies[1]) / 2;
			break;
		case Flash_Technology_Type::TLC:
			read_latencies = new sim_time_type[3];
			read_latencies[0] = parameters->Flash_Parameters.Page_Read_Latency_LSB;
			read_latencies[1] = parameters->Flash_Parameters.Page_Read_Latency_CSB;
			read_latencies[2] = parameters->Flash_Parameters.Page_Read_Latency_MSB;
			write_latencies = new sim_time_type[3];
			write_latencies[0] = parameters->Flash_Parameters.Page_Program_Latency_LSB;
			write_latencies[1] = parameters->Flash_Parameters.Page_Program_Latency_CSB;
			write_latencies[2] = parameters->Flash_Parameters.Page_Program_Latency_MSB;
			average_flash_read_latency = (read_latencies[0] + read_latencies[1] + read_latencies[2]) / 3;
			average_flash_write_latency = (write_latencies[0] + write_latencies[1] + write_latencies[2]) / 3;
			break;
		default:
			throw std::invalid_argument("The specified flash technologies is not supported");
		}
		if (!wordline_program_latencies.empty()) {
			average_flash_write_latency = static_cast<sim_time_type>(std::accumulate(
				wordline_program_latencies.begin(), wordline_program_latencies.end(), 0.0L) / wordline_program_latencies.size());
			PRINT_MESSAGE("Using program latencies for " << wordline_program_latencies.size() << " wordlines")
		}
		// Read and program profiles consult the same physical block counter. It is
		// incremented on GC erase completion and first queried during simulation.
		const auto erase_count = [this](const NVM::FlashMemory::Physical_Page_Address& address) {
			return fbm->Get_plane_bookkeeping_entry(address)->Blocks[address.BlockID].Erase_count;
		};
		using NVM::FlashMemory::Wordline_Read_Latency_Profile;
		using NVM::FlashMemory::B47R_Latency_Model;
		std::shared_ptr<const B47R_Latency_Model> formula_model;
		const auto& media_model = parameters->Flash_Parameters.Media_Latency_Model;
		if (!media_model.empty()) {
			const auto& condition = parameters->Flash_Parameters.Read_Temperature_Condition;
			if (media_model == Flash_Parameter_Set::PACS_Exact_Model) {
				const auto read_file = relative_to_configuration(configuration_file, parameters->Flash_Parameters.PACS_Read_Coefficients_File);
				const auto program_file = relative_to_configuration(configuration_file, parameters->Flash_Parameters.PACS_Program_Coefficients_File);
				try {
					using namespace NVM::FlashMemory;
					if (parameters->Flash_Parameters.Temperature_Mode == "FIXED") {
						const auto initial = Parse_nand_temperature(parameters->Flash_Parameters.Initial_Temperature);
						const auto operating = Parse_nand_temperature(parameters->Flash_Parameters.Operating_Temperature);
						temperature_manager = std::make_shared<Temperature_Manager>(initial, operating);
						const auto pair = "PT" + parameters->Flash_Parameters.Initial_Temperature
							+ "_RT" + parameters->Flash_Parameters.Operating_Temperature;
						formula_model = std::make_shared<B47R_Latency_Model>(pair, erase_count, read_file, program_file);
					} else if (parameters->Flash_Parameters.Temperature_Mode == "DYNAMIC") {
						const auto& initial = parameters->Flash_Parameters.Initial_Temperature;
						const auto profile = relative_to_configuration(configuration_file, parameters->Flash_Parameters.Temperature_Profile_File);
						temperature_manager = std::make_shared<Temperature_Manager>(profile,
							initial.empty() ? Nand_Temperature::Unset : Parse_nand_temperature(initial));
						formula_model = std::make_shared<B47R_Latency_Model>(temperature_manager->Initial_temperature(), erase_count, read_file, program_file);
					} else {
						formula_model = std::make_shared<B47R_Latency_Model>(condition, erase_count, read_file, program_file);
					}
				} catch (const std::exception& error) {
					PRINT_ERROR(error.what())
				}
			} else {
				formula_model = std::make_shared<B47R_Latency_Model>(condition, erase_count);
			}
			average_flash_read_latency = formula_model->Initial_mean_read();
			average_flash_write_latency = formula_model->Initial_mean_program();
			if (temperature_manager && temperature_manager->Is_fixed()) {
				PRINT_MESSAGE("Using " << media_model << " formula with fixed operating temperature " << parameters->Flash_Parameters.Operating_Temperature)
			} else {
				PRINT_MESSAGE("Using " << media_model << (temperature_manager ? " formula with dynamic temperature" : " formula at " + condition))
			}
		}
		std::function<bool(const NVM::FlashMemory::Physical_Page_Address&)> page_is_valid;
		if (temperature_manager && temperature_manager->Is_fixed()) {
			page_is_valid = [this](const NVM::FlashMemory::Physical_Page_Address& address) {
				auto* plane = fbm->Get_plane_bookkeeping_entry(address);
				auto* block = &plane->Blocks[address.BlockID];
				return address.PageID < block->Current_page_write_index && fbm->Is_page_valid(block, address.PageID);
			};
		}
		std::shared_ptr<const Wordline_Read_Latency_Profile> read_profile;
		const auto& read_tables = parameters->Flash_Parameters.Wordline_Read_Latencies_By_PE;
		if (!read_tables.empty()) {
			const auto& condition = parameters->Flash_Parameters.Read_Temperature_Condition;
			const auto& selected = read_tables.at(condition);
			read_profile = std::make_shared<Wordline_Read_Latency_Profile>(selected, erase_count);
			average_flash_read_latency = read_profile->Initial_mean();
			PRINT_MESSAGE("Using " << condition << " wordline read latencies at " << selected.size() << " P/E levels (LP/MP/UP)")
		}

		auto pacs_adaptive = parameters->PACS_Adaptive;
		pacs_adaptive.initial_read_latency = average_flash_read_latency;
		pacs_adaptive.average_read_latency = average_flash_read_latency;
		pacs_adaptive.average_program_latency = average_flash_write_latency;
		if (pacs_adaptive.use_average_latency || pacs_adaptive.record_wl_decisions || lb_mode == LB_Mode::AVERAGE
			|| parameters->LB_Decision_Stats || lb_space || pacs_space) {
			if (formula_model) {
				pacs_adaptive.average_read_latency = formula_model->Average_read();
				pacs_adaptive.average_program_latency = formula_model->Average_program();
			} else {
				if (!read_tables.empty()) {
					long double total = 0;
					std::size_t count = 0;
					for (const auto& condition : read_tables) {
						for (const auto& profile : condition.second) {
							for (const auto& page_type : profile.second) {
								total = std::accumulate(page_type.begin(), page_type.end(), total);
								count += page_type.size();
							}
						}
					}
					pacs_adaptive.average_read_latency = static_cast<sim_time_type>(std::round(total / count));
				}
				const auto& pe_program_tables = parameters->Flash_Parameters.Wordline_Program_Latencies_By_PE;
				if (!pe_program_tables.empty()) {
					const auto& static_program = parameters->Flash_Parameters.Wordline_Program_Latencies;
					long double total = std::accumulate(static_program.begin(), static_program.end(), 0.0L);
					std::size_t count = static_program.size();
					for (const auto& profile : pe_program_tables) {
						total = std::accumulate(profile.second.begin(), profile.second.end(), total);
						count += profile.second.size();
					}
					pacs_adaptive.average_program_latency = static_cast<sim_time_type>(std::round(total / count));
				}
			}
		}

		//Step 2: create memory channels to connect chips to the controller
		this->Channel_count = parameters->Flash_Channel_Count;
		this->Chip_no_per_channel = parameters->Chip_No_Per_Channel;
		switch (parameters->Flash_Comm_Protocol)
		{
		case SSD_Components::ONFI_Protocol::NVDDR2:
		{
			SSD_Components::ONFI_Channel_NVDDR2 **channels = new SSD_Components::ONFI_Channel_NVDDR2 *[parameters->Flash_Channel_Count];
			for (unsigned int channel_cntr = 0; channel_cntr < parameters->Flash_Channel_Count; channel_cntr++)
			{
				NVM::FlashMemory::Flash_Chip **chips = new NVM::FlashMemory::Flash_Chip *[parameters->Chip_No_Per_Channel];
				for (unsigned int chip_cntr = 0; chip_cntr < parameters->Chip_No_Per_Channel; chip_cntr++)
				{
					chips[chip_cntr] = new NVM::FlashMemory::Flash_Chip(device->ID() + ".Channel." + std::to_string(channel_cntr) + ".Chip." + std::to_string(chip_cntr),
																		channel_cntr, chip_cntr, parameters->Flash_Parameters.Flash_Technology, parameters->Flash_Parameters.Die_No_Per_Chip, parameters->Flash_Parameters.Plane_No_Per_Die,
																		parameters->Flash_Parameters.Block_No_Per_Plane, parameters->Flash_Parameters.Page_No_Per_Block,
																read_latencies, write_latencies, wordline_program_latencies, parameters->Flash_Parameters.Block_Erase_Latency,
																		parameters->Flash_Parameters.Suspend_Program_Time, parameters->Flash_Parameters.Suspend_Erase_Time);
					chips[chip_cntr]->Set_wordline_read_latency_profile(read_profile);
					chips[chip_cntr]->Set_formula_model(formula_model);
					if (dlv_media) chips[chip_cntr]->Set_dlv_media(dlv_media);
					if (temperature_manager) chips[chip_cntr]->Set_temperature_manager(temperature_manager, page_is_valid);
					Simulator->AddObject(chips[chip_cntr]); //Each simulation object (a child of MQSimEngine::Sim_Object) should be added to the engine
				}
				channels[channel_cntr] = new SSD_Components::ONFI_Channel_NVDDR2(channel_cntr, parameters->Chip_No_Per_Channel,
																				 chips, parameters->Flash_Channel_Width,
																				 parameters->Flash_Parameters.Plane_No_Per_Die,
																				 (sim_time_type)((double)1000 / parameters->Channel_Transfer_Rate) * 2, (sim_time_type)((double)1000 / parameters->Channel_Transfer_Rate) * 2);
				device->Channels.push_back(channels[channel_cntr]); //Channels should not be added to the simulator core, they are passive object that do not handle any simulation event
			}

			//Step 3: create channel controller and connect channels to it
			device->PHY = new SSD_Components::NVM_PHY_ONFI_NVDDR2(device->ID() + ".PHY", channels, parameters->Flash_Channel_Count, parameters->Chip_No_Per_Channel,
																 parameters->Flash_Parameters.Die_No_Per_Chip, parameters->Flash_Parameters.Plane_No_Per_Die,
																 parameters->PACS_Enabled, parameters->PACS_Request_Level_Enabled,
																 parameters->PACS_Cross_Channel_Enabled, pacs_adaptive,
											 parameters->Workload_Intensity_Stats_Enabled, parameters->Slacker_WL_Enabled || parameters->DLV_Enabled || parameters->HsaP_Enabled,
											 lb_mode);
			if (parameters->LB_Decision_Stats) {
				if (!formula_model || (lb_mode != LB_Mode::AVERAGE && lb_mode != LB_Mode::FINE)) {
					throw std::invalid_argument("LB_Decision_Stats requires LB-Avg or LB-Fine with a B47R formula model");
				}
				static_cast<SSD_Components::NVM_PHY_ONFI_NVDDR2*>(device->PHY)->lb_decisions.model = formula_model;
			}
			Simulator->AddObject(device->PHY);
			break;
		}
		default:
			throw std::invalid_argument("No implementation is available for the specified flash communication protocol");
		}
		delete[] read_latencies;
		delete[] write_latencies;

		//Steps 4 - 8: create FTL components and connect them together
		const unsigned int initial_pe_seed = parameters->Seed;
		SSD_Components::FTL *ftl = new SSD_Components::FTL(device->ID() + ".FTL", NULL, parameters->Flash_Channel_Count,
														   parameters->Chip_No_Per_Channel, parameters->Flash_Parameters.Die_No_Per_Chip, parameters->Flash_Parameters.Plane_No_Per_Die,
														   parameters->Flash_Parameters.Block_No_Per_Plane, parameters->Flash_Parameters.Page_No_Per_Block,
														   parameters->Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE, average_flash_read_latency, average_flash_write_latency, parameters->Overprovisioning_Ratio,
														   parameters->Flash_Parameters.Block_PE_Cycles_Limit, parameters->Seed++, parameters->Set_count,
																   parameters->Preconditioning_Invalid_Physical_Page_Percentage,
																   parameters->Preconditioning_Physical_Page_Occupancy_Percentage);
		ftl->PHY = (SSD_Components::NVM_PHY_ONFI *)PHY;
		Simulator->AddObject(ftl);
		device->Firmware = ftl;

		//Step 5: create TSU
		SSD_Components::TSU_Base *tsu;
		bool erase_suspension = false, program_suspension = false;
		if (parameters->Flash_Parameters.CMD_Suspension_Support == NVM::FlashMemory::Command_Suspension_Mode::PROGRAM)
		{
			program_suspension = true;
		}
		if (parameters->Flash_Parameters.CMD_Suspension_Support == NVM::FlashMemory::Command_Suspension_Mode::ERASE)
		{
			erase_suspension = true;
		}
		if (parameters->Flash_Parameters.CMD_Suspension_Support == NVM::FlashMemory::Command_Suspension_Mode::PROGRAM_ERASE)
		{
			program_suspension = true;
			erase_suspension = true;
		}
		switch (parameters->Transaction_Scheduling_Policy)
		{
		case SSD_Components::Flash_Scheduling_Type::OUT_OF_ORDER:
			tsu = new SSD_Components::TSU_OutOfOrder(ftl->ID() + ".TSU", ftl, static_cast<SSD_Components::NVM_PHY_ONFI_NVDDR2 *>(device->PHY),
													 parameters->Flash_Channel_Count, parameters->Chip_No_Per_Channel,
													 parameters->Flash_Parameters.Die_No_Per_Chip, parameters->Flash_Parameters.Plane_No_Per_Die,
													 parameters->Preferred_suspend_write_time_for_read, parameters->Preferred_suspend_erase_time_for_read,
													 parameters->Preferred_suspend_erase_time_for_write,
													 erase_suspension, program_suspension);
			break;
		case SSD_Components::Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER:
			tsu = new SSD_Components::TSU_Priority_OutOfOrder(ftl->ID() + ".TSU", ftl, static_cast<SSD_Components::NVM_PHY_ONFI_NVDDR2 *>(device->PHY),
										  parameters->Flash_Channel_Count, parameters->Chip_No_Per_Channel,
										  parameters->Flash_Parameters.Die_No_Per_Chip, parameters->Flash_Parameters.Plane_No_Per_Die,
										  parameters->Preferred_suspend_write_time_for_read, parameters->Preferred_suspend_erase_time_for_read,
										  parameters->Preferred_suspend_erase_time_for_write,
										  erase_suspension, program_suspension);
			break;
		/*case SSD_Components::Flash_Scheduling_Type::FLIN:
				{
					unsigned int * stream_count_per_priority_class = new unsigned int[4];
					for (int i = 0; i < 4; i++)
						stream_count_per_priority_class[i] = 0;
					for (auto &flow : (*io_flows))
						stream_count_per_priority_class[(int)flow->Priority_Class]++;
					stream_id_type** stream_ids_per_priority_class = new stream_id_type*[4];
					for (int i = 0; i < 4; i++)
						stream_ids_per_priority_class[i] = new stream_id_type[stream_count_per_priority_class[i]];

					tsu = new SSD_Components::TSU_FLIN(ftl->ID() + ".TSU", ftl, static_cast<SSD_Components::NVM_PHY_ONFI_NVDDR2*>(device->PHY),
						parameters->Flash_Channel_Count, parameters->Chip_No_Per_Channel,
						parameters->Flash_Parameters.Die_No_Per_Chip, parameters->Flash_Parameters.Plane_No_Per_Die, parameters->Flash_Parameters.Page_Capacity,
						10000000, 33554432, 262144, 4, (unsigned int)io_flows->size(), stream_count_per_priority_class, stream_ids_per_priority_class,
						0.6,
						parameters->Preferred_suspend_write_time_for_read, parameters->Preferred_suspend_erase_time_for_read, parameters->Preferred_suspend_erase_time_for_write,
						erase_suspension, program_suspension);
					break;
				}*/
		default:
			throw std::invalid_argument("No implementation is available for the specified transaction scheduling algorithm");
		}
		Simulator->AddObject(tsu);
		ftl->TSU = tsu;
		if (parameters->Slacker_WL_Enabled) {
			static_cast<SSD_Components::TSU_Priority_OutOfOrder*>(tsu)->Enable_slacker_wl();
		}
		tsu->Set_independent_wordline_multiplane(parameters->Independent_Wordline_Multiplane);
		if (parameters->LEPA_Enabled) {
			tsu->Enable_lepa(average_flash_read_latency, average_flash_write_latency,
				parameters->Flash_Parameters.Block_Erase_Latency, parameters->LEPA_WL_Aware_Enabled);
		}

		//Step 6: create Flash_Block_Manager
		const auto& range_starts = parameters->Flash_Parameters.Initial_Block_PE_Range_Starts;
		if (parameters->Flash_Parameters.Has_fixed_initial_block_pe()) {
			initial_block_pe.reset(new SSD_Components::Initial_Block_PE(parameters->Flash_Parameters.Initial_Block_PE_Cycles, initial_pe_seed));
		} else if (!range_starts.empty()) {
			initial_block_pe.reset(new SSD_Components::Initial_Block_PE(range_starts,
				parameters->Flash_Parameters.Block_PE_Cycles_Limit, initial_pe_seed));
		}
		//SSD_Components::Flash_Block_Manager_Base *fbm;
		fbm = new SSD_Components::Flash_Block_Manager(NULL, parameters->Flash_Parameters.Block_PE_Cycles_Limit,
													  (unsigned int)io_flows->size(), parameters->Flash_Channel_Count, parameters->Chip_No_Per_Channel,
													  parameters->Flash_Parameters.Die_No_Per_Chip, parameters->Flash_Parameters.Plane_No_Per_Die,
													  parameters->Flash_Parameters.Block_No_Per_Plane, parameters->Flash_Parameters.Page_No_Per_Block,
															  initial_block_pe.get(), parameters->Dynamic_Wearleveling_Enabled, bool(page_is_valid));
		if (initial_block_pe) {
			PRINT_MESSAGE("Initialized block P/E with seed " << initial_pe_seed)
		}
		ftl->BlockManager = fbm;
		using NVM::FlashMemory::Block_Latency_Profile;
		std::shared_ptr<const Block_Latency_Profile> block_profiles;
		const auto& profile_file = parameters->Flash_Parameters.Block_Latency_Profile_File;
		const auto& pe_tables = parameters->Flash_Parameters.Wordline_Program_Latencies_By_PE;
		if (parameters->QSTR_MED_Enabled || !profile_file.empty() || !pe_tables.empty()) {
			Block_Latency_Profile::Program_Curve curve;
			if (formula_model) {
				curve = [formula_model](unsigned int erases) { return formula_model->Wordline_program_times(erases); };
			}
			block_profiles = std::make_shared<Block_Latency_Profile>(Channel_count, Chip_no_per_channel,
				parameters->Flash_Parameters.Die_No_Per_Chip, parameters->Flash_Parameters.Plane_No_Per_Die,
				parameters->Flash_Parameters.Block_No_Per_Plane, parameters->Flash_Parameters.Wordline_Program_Latencies,
				parameters->Flash_Parameters.Block_Erase_Latency, profile_file, pe_tables, erase_count, std::move(curve));
			if (!formula_model) {
				for (auto* channel : Channels) {
					for (unsigned int chip = 0; chip < Chip_no_per_channel; ++chip) {
						static_cast<SSD_Components::ONFI_Channel_NVDDR2*>(channel)->Chips[chip]->Set_block_latency_profile(block_profiles);
					}
				}
				PRINT_MESSAGE("Loaded " << block_profiles->Override_count() << " per-block NAND latency profiles")
			}
			if (!pe_tables.empty()) {
				PRINT_MESSAGE("Using " << block_profiles->PE_profile_count() << " wordline program latency profiles by block erase count")
			}
		}

		//Step 7: create Address_Mapping_Unit
		SSD_Components::Address_Mapping_Unit_Base *amu;
		std::vector<std::vector<flash_channel_ID_type>> flow_channel_id_assignments;
		std::vector<std::vector<flash_chip_ID_type>> flow_chip_id_assignments;
		std::vector<std::vector<flash_die_ID_type>> flow_die_id_assignments;
		std::vector<std::vector<flash_plane_ID_type>> flow_plane_id_assignments;
		unsigned int stream_count = 0;
		for (unsigned int i = 0; i < io_flows->size(); i++)
		{
			switch (parameters->HostInterface_Type)
			{
			case HostInterface_Types::SATA:
			{
				stream_count = 1;
				std::vector<flash_channel_ID_type> channel_ids;
				flow_channel_id_assignments.push_back(channel_ids);
				for (unsigned int j = 0; j < parameters->Flash_Channel_Count; j++)
				{
					flow_channel_id_assignments[i].push_back(j);
				}
				std::vector<flash_chip_ID_type> chip_ids;
				flow_chip_id_assignments.push_back(chip_ids);
				for (unsigned int j = 0; j < parameters->Chip_No_Per_Channel; j++)
				{
					flow_chip_id_assignments[i].push_back(j);
				}
				std::vector<flash_die_ID_type> die_ids;
				flow_die_id_assignments.push_back(die_ids);
				for (unsigned int j = 0; j < parameters->Flash_Parameters.Die_No_Per_Chip; j++)
				{
					flow_die_id_assignments[i].push_back(j);
				}
				std::vector<flash_plane_ID_type> plane_ids;
				flow_plane_id_assignments.push_back(plane_ids);
				for (unsigned int j = 0; j < parameters->Flash_Parameters.Plane_No_Per_Die; j++)
				{
					flow_plane_id_assignments[i].push_back(j);
				}
				break;
			}
			case HostInterface_Types::NVME:
			{
				stream_count = (unsigned int)io_flows->size();
				std::vector<flash_channel_ID_type> channel_ids;
				flow_channel_id_assignments.push_back(channel_ids);
				for (int j = 0; j < (*io_flows)[i]->Channel_No; j++)
				{
					flow_channel_id_assignments[i].push_back((*io_flows)[i]->Channel_IDs[j]);
				}
				std::vector<flash_chip_ID_type> chip_ids;
				flow_chip_id_assignments.push_back(chip_ids);
				for (int j = 0; j < (*io_flows)[i]->Chip_No; j++)
				{
					flow_chip_id_assignments[i].push_back((*io_flows)[i]->Chip_IDs[j]);
				}
				std::vector<flash_die_ID_type> die_ids;
				flow_die_id_assignments.push_back(die_ids);
				for (int j = 0; j < (*io_flows)[i]->Die_No; j++)
				{
					flow_die_id_assignments[i].push_back((*io_flows)[i]->Die_IDs[j]);
				}
				std::vector<flash_plane_ID_type> plane_ids;
				flow_plane_id_assignments.push_back(plane_ids);
				for (int j = 0; j < (*io_flows)[i]->Plane_No; j++)
				{
					flow_plane_id_assignments[i].push_back((*io_flows)[i]->Plane_IDs[j]);
				}
				break;
			}
			default:
				break;
			}
		}

		Utils::Logical_Address_Partitioning_Unit::Allocate_logical_address_for_flows(parameters->HostInterface_Type, (unsigned int)io_flows->size(),
																					 parameters->Flash_Channel_Count, parameters->Chip_No_Per_Channel, parameters->Flash_Parameters.Die_No_Per_Chip, parameters->Flash_Parameters.Plane_No_Per_Die,
																					 flow_channel_id_assignments, flow_chip_id_assignments, flow_die_id_assignments, flow_plane_id_assignments,
																					 parameters->Flash_Parameters.Block_No_Per_Plane, parameters->Flash_Parameters.Page_No_Per_Block,
																					 parameters->Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE, parameters->Overprovisioning_Ratio);
		if (parameters->QSTR_MED_Enabled) {
			using SSD_Components::QSTR_MED;
			std::vector<std::vector<QSTR_MED::Address>> stream_planes(stream_count);
			for (unsigned int stream = 0; stream < stream_count; ++stream) {
				for (const auto channel : flow_channel_id_assignments[stream]) {
					for (const auto chip : flow_chip_id_assignments[stream]) {
						for (const auto die : flow_die_id_assignments[stream]) {
							for (const auto plane : flow_plane_id_assignments[stream]) {
								stream_planes[stream].emplace_back(channel, chip, die, plane, 0, 0);
							}
						}
					}
				}
			}
			const auto pages_per_wordline = static_cast<unsigned int>(parameters->Flash_Parameters.Flash_Technology);
			tsu->Set_qstr_med(static_cast<SSD_Components::Flash_Block_Manager*>(fbm)->Enable_qstr_med(
				block_profiles, pages_per_wordline, std::move(stream_planes)));
		}
		switch (parameters->Address_Mapping)
		{
		case SSD_Components::Flash_Address_Mapping_Type::PAGE_LEVEL:
			amu = new SSD_Components::Address_Mapping_Unit_Page_Level(ftl->ID() + ".AddressMappingUnit", ftl, (SSD_Components::NVM_PHY_ONFI *)device->PHY,
																	  fbm, parameters->Ideal_Mapping_Table, parameters->CMT_Capacity, parameters->Plane_Allocation_Scheme, stream_count,
																	  parameters->Flash_Channel_Count, parameters->Chip_No_Per_Channel, parameters->Flash_Parameters.Die_No_Per_Chip, parameters->Flash_Parameters.Plane_No_Per_Die,
																	  flow_channel_id_assignments, flow_chip_id_assignments, flow_die_id_assignments, flow_plane_id_assignments,
																	  parameters->Flash_Parameters.Block_No_Per_Plane, parameters->Flash_Parameters.Page_No_Per_Block,
																	  parameters->Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE, parameters->Flash_Parameters.Page_Capacity, parameters->Overprovisioning_Ratio,
																	  parameters->CMT_Sharing_Mode);
			break;
		case SSD_Components::Flash_Address_Mapping_Type::HYBRID:
			amu = new SSD_Components::Address_Mapping_Unit_Hybrid(ftl->ID() + ".AddressMappingUnit", ftl, (SSD_Components::NVM_PHY_ONFI *)device->PHY,
																  fbm, parameters->Ideal_Mapping_Table, stream_count,
																  parameters->Flash_Channel_Count, parameters->Chip_No_Per_Channel, parameters->Flash_Parameters.Die_No_Per_Chip,
																  parameters->Flash_Parameters.Plane_No_Per_Die, parameters->Flash_Parameters.Block_No_Per_Plane, parameters->Flash_Parameters.Page_No_Per_Block,
																  parameters->Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE, parameters->Flash_Parameters.Page_Capacity, parameters->Overprovisioning_Ratio);
			break;
		default:
			throw std::invalid_argument("No implementation is available fo the secified address mapping strategy");
		}
		Simulator->AddObject(amu);
		ftl->Address_Mapping_Unit = amu;

		//Step 8: create GC_and_WL_unit
		double max_rho = 0;
		for (unsigned int i = 0; i < io_flows->size(); i++)
		{
			if ((*io_flows)[i]->Initial_Occupancy_Percentage > max_rho)
			{
				max_rho = (*io_flows)[i]->Initial_Occupancy_Percentage;
			}
		}
		max_rho /= 100; //Convert from percentage to a value between zero and 1
		SSD_Components::GC_and_WL_Unit_Base *gcwl;
		gcwl = new SSD_Components::GC_and_WL_Unit_Page_Level(ftl->ID() + ".GCandWLUnit", amu, fbm, tsu, (SSD_Components::NVM_PHY_ONFI *)device->PHY,
															 parameters->GC_Block_Selection_Policy, parameters->GC_Exec_Threshold, parameters->Preemptible_GC_Enabled, parameters->GC_Hard_Threshold,
															 parameters->Flash_Channel_Count, parameters->Chip_No_Per_Channel,
															 parameters->Flash_Parameters.Die_No_Per_Chip, parameters->Flash_Parameters.Plane_No_Per_Die,
															 parameters->Flash_Parameters.Block_No_Per_Plane, parameters->Flash_Parameters.Page_No_Per_Block,
															 parameters->Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE, parameters->Use_Copyback_for_GC, max_rho, 10,
															 parameters->Dynamic_Wearleveling_Enabled, parameters->Static_Wearleveling_Enabled, parameters->Static_Wearleveling_Threshold,
															 parameters->Seed++);
		Simulator->AddObject(gcwl);
		fbm->Set_GC_and_WL_Unit(gcwl);
		ftl->GC_and_WL_Unit = gcwl;
		if (lb_space || pacs_space) {
			// MQSim's getter returns the effective block-pool threshold, including the GC concurrency floor.
			const auto trigger = gcwl->Get_minimum_number_of_free_pages_before_GC();
			const auto safe = pacs_space ? parameters->PACS_Space_Safe_Blocks : parameters->LB_Space_Safe_Blocks;
			const auto weight = pacs_space ? parameters->PACS_Space_Lambda : parameters->LB_Space_Lambda;
			if (safe <= trigger || safe > parameters->Flash_Parameters.Block_No_Per_Plane) {
				throw std::invalid_argument(std::string(pacs_space ? "PACS" : "LB")
					+ "_Space_Safe_Blocks must exceed the GC threshold ("
					+ std::to_string(trigger) + ") and not exceed Block_No_Per_Plane");
			}
			auto* phy = static_cast<SSD_Components::NVM_PHY_ONFI_NVDDR2*>(device->PHY);
			auto& space = pacs_space ? phy->Get_pacs()->space : phy->lb_space;
			space.Configure(safe, weight, trigger, pacs_adaptive.average_program_latency);
			if (parameters->LB_Fine_Space_Req_Enabled) phy->lb_beam.width = parameters->LB_Beam_Width;
			if (parameters->LB_Fine_Space_Req_RA_Enabled) {
				auto& beam = phy->lb_beam;
				beam.read_aware = true;
				beam.use_read_pairs = parameters->LB_Fine_Space_Req_RA_V2_Enabled;
				if (parameters->LB_Fine_Space_Req_RA_V3_Enabled) beam.read_group_size = 8;
				beam.read_alpha = parameters->LB_Read_Alpha;
				beam.mean_read = formula_model && temperature_manager && temperature_manager->Is_fixed()
					? formula_model->Average_same_temperature_read() : pacs_adaptive.average_read_latency;
			}
		}
		if (dlv_media) {
			auto& blocks = *static_cast<SSD_Components::Flash_Block_Manager*>(fbm);
			blocks.Enable_dlv(*dlv_media);
			static_cast<SSD_Components::Address_Mapping_Unit_Page_Level*>(amu)->Enable_dlv(blocks, *dlv_media, parameters->DLV_GC_Only, parameters->DLV_Load_Balancing,
				parameters->HostInterface_Type == HostInterface_Types::NVME);
		}
		if (parameters->HsaP_Enabled) {
			static_cast<SSD_Components::Address_Mapping_Unit_Page_Level*>(amu)->Enable_hsap(initial_pe_seed, parameters->HsaP_Config);
		}

		//Step 9: create Data_Cache_Manager
		SSD_Components::Data_Cache_Manager_Base *dcm;
		SSD_Components::Caching_Mode *caching_modes = new SSD_Components::Caching_Mode[io_flows->size()];
		for (unsigned int i = 0; i < io_flows->size(); i++)
		{
			caching_modes[i] = (*io_flows)[i]->Device_Level_Data_Caching_Mode;
		}

		switch (parameters->Caching_Mechanism)
		{
		case SSD_Components::Caching_Mechanism::SIMPLE:
			dcm = new SSD_Components::Data_Cache_Manager_Flash_Simple(device->ID() + ".DataCache", NULL, ftl, (SSD_Components::NVM_PHY_ONFI *)device->PHY,
																	  parameters->Data_Cache_Capacity, parameters->Data_Cache_DRAM_Row_Size, parameters->Data_Cache_DRAM_Data_Rate,
																	  parameters->Data_Cache_DRAM_Data_Busrt_Size, parameters->Data_Cache_DRAM_tRCD, parameters->Data_Cache_DRAM_tCL, parameters->Data_Cache_DRAM_tRP,
																	  caching_modes, (unsigned int)io_flows->size(),
																	  parameters->Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE, parameters->Flash_Channel_Count * parameters->Chip_No_Per_Channel * parameters->Flash_Parameters.Die_No_Per_Chip * parameters->Flash_Parameters.Plane_No_Per_Die * parameters->Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE,
																	  fbm, tsu);

			break;
		case SSD_Components::Caching_Mechanism::ADVANCED:
			dcm = new SSD_Components::Data_Cache_Manager_Flash_Advanced(device->ID() + ".DataCache", NULL, ftl, (SSD_Components::NVM_PHY_ONFI *)device->PHY,
																		parameters->Data_Cache_Capacity, parameters->Data_Cache_DRAM_Row_Size, parameters->Data_Cache_DRAM_Data_Rate,
																		parameters->Data_Cache_DRAM_Data_Busrt_Size, parameters->Data_Cache_DRAM_tRCD, parameters->Data_Cache_DRAM_tCL, parameters->Data_Cache_DRAM_tRP,
																		caching_modes, parameters->Data_Cache_Sharing_Mode, (unsigned int)io_flows->size(),
																		parameters->Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE, parameters->Flash_Channel_Count * parameters->Chip_No_Per_Channel * parameters->Flash_Parameters.Die_No_Per_Chip * parameters->Flash_Parameters.Plane_No_Per_Die * parameters->Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE,
																		fbm);

			break;
		default:
			PRINT_ERROR("Unknown data caching mechanism!")
		}

		Simulator->AddObject(dcm);
		if (parameters->Workload_Intensity_Stats_Enabled) {
			dcm->Connect_to_user_request_serviced_signal(SSD_Components::NVM_PHY_ONFI_NVDDR2::Record_completed_read_request);
		}
		ftl->Data_cache_manager = dcm;
		device->Cache_manager = dcm;

		//Step 10: create Host_Interface
		switch (parameters->HostInterface_Type)
		{
		case HostInterface_Types::NVME:
			device->Host_interface = new SSD_Components::Host_Interface_NVMe(device->ID() + ".HostInterface",
																			 Utils::Logical_Address_Partitioning_Unit::Get_total_device_lha_count(), parameters->IO_Queue_Depth, parameters->IO_Queue_Depth,
																			 (unsigned int)io_flows->size(), parameters->Queue_Fetch_Size, parameters->Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE, dcm);
			break;
		case HostInterface_Types::SATA:
			device->Host_interface = new SSD_Components::Host_Interface_SATA(device->ID() + ".HostInterface",
																			 parameters->IO_Queue_Depth, Utils::Logical_Address_Partitioning_Unit::Get_total_device_lha_count(), parameters->Flash_Parameters.Page_Capacity / SECTOR_SIZE_IN_BYTE, dcm);

			break;
		default:
			break;
		}
		Simulator->AddObject(device->Host_interface);
		dcm->Set_host_interface(device->Host_interface);
		break;
	}
	default:
		throw std::invalid_argument("Undefined NVM type specified ");
	} // switch (Memory_Type)
}

SSD_Device::~SSD_Device()
{
	for (unsigned int channel_cntr = 0; channel_cntr < Channel_count; channel_cntr++)
	{
		for (unsigned int chip_cntr = 0; chip_cntr < Chip_no_per_channel; chip_cntr++)
		{
			delete ((SSD_Components::ONFI_Channel_NVDDR2 *)this->Channels[channel_cntr])->Chips[chip_cntr];
		}
		delete this->Channels[channel_cntr];
	}

	delete this->PHY;
	delete ((SSD_Components::FTL *)this->Firmware)->TSU;
	delete ((SSD_Components::FTL *)this->Firmware)->BlockManager;
	delete ((SSD_Components::FTL *)this->Firmware)->Address_Mapping_Unit;
	delete ((SSD_Components::FTL *)this->Firmware)->GC_and_WL_Unit;
	delete this->Firmware;
	delete this->Cache_manager;
	delete this->Host_interface;
}

void SSD_Device::Attach_to_host(Host_Components::PCIe_Switch *pcie_switch)
{
	this->Host_interface->Attach_to_device(pcie_switch);
}

void SSD_Device::Perform_preconditioning(std::vector<Utils::Workload_Statistics *> workload_stats)
{
	if (Preconditioning_required)
	{
		time_t start_time = time(0);
		PRINT_MESSAGE("SSD Device preconditioning started .........");
		this->Firmware->Perform_precondition(workload_stats);
		this->Cache_manager->Do_warmup(workload_stats);
		if (Device_Parameter_Set::LB_Enabled || Device_Parameter_Set::PACS_Enabled) fbm->Start_plane_stats();
		if (temperature_manager && temperature_manager->Is_fixed()) {
			sim_time_type trace_end = 0;
			for (const auto* stats : workload_stats) trace_end = std::max(trace_end, stats->Preconditioning_trace_end_ns);
			temperature_manager->Start_valid_page_sampling(trace_end);
		}
		time_t end_time = time(0);
		uint64_t duration = (uint64_t)difftime(end_time, start_time);
		PRINT_MESSAGE("Finished preconditioning. Duration of preconditioning: " << duration / 3600 << ":" << (duration % 3600) / 60 << ":" << ((duration % 3600) % 60));
	}
}

void SSD_Device::Start_simulation()
{
	if (!Preconditioning_required && (Device_Parameter_Set::LB_Enabled || Device_Parameter_Set::PACS_Enabled)) {
		fbm->Start_plane_stats();
	}
}

void SSD_Device::Validate_simulation_config()
{
}

void SSD_Device::Execute_simulator_event(MQSimEngine::Sim_Event *event)
{
}

void SSD_Device::Report_results_in_XML(std::string name_prefix, Utils::XmlWriter &xmlwriter)
{
	std::string tmp;
	tmp = ID();
	xmlwriter.Write_open_tag(tmp);

	this->Host_interface->Report_results_in_XML(ID(), xmlwriter);
	if (initial_block_pe) {
		initial_block_pe->Report(xmlwriter);
	}
	if (Memory_Type == NVM::NVM_Type::FLASH && !Flash_Parameter_Set::Media_Latency_Model.empty()) {
		xmlwriter.Write_attribute_string("Media_Latency_Model", Flash_Parameter_Set::Media_Latency_Model);
		if (temperature_manager) {
			xmlwriter.Write_attribute_string("Temperature_Mode", temperature_manager->Is_fixed() ? "FIXED" : "DYNAMIC");
			temperature_manager->Report(xmlwriter, Simulator->Time());
		} else {
			xmlwriter.Write_attribute_string("Read_Temperature_Condition", Flash_Parameter_Set::Read_Temperature_Condition);
		}
	}
	if (Memory_Type == NVM::NVM_Type::FLASH)
	{
		((SSD_Components::FTL *)this->Firmware)->Report_results_in_XML(ID(), xmlwriter);
		((SSD_Components::FTL *)this->Firmware)->TSU->Report_results_in_XML(ID(), xmlwriter);
		const auto* nvm_controller = static_cast<SSD_Components::NVM_PHY_ONFI_NVDDR2*>(PHY);
		nvm_controller->Report_workload_intensity(xmlwriter);
		nvm_controller->Report_lb(xmlwriter);
		if (const auto* pacs = nvm_controller->Get_pacs()) {
			pacs->Report_results_in_XML(xmlwriter);
		}
		if (const auto* lepa = static_cast<SSD_Components::FTL*>(Firmware)->TSU->Get_lepa()) {
			lepa->Report_results_in_XML(xmlwriter);
		}
		if (const auto* qstr_med = static_cast<SSD_Components::FTL*>(Firmware)->TSU->Get_qstr_med()) {
			qstr_med->Report_results_in_XML(xmlwriter);
		}
		if (const auto* dlv = static_cast<SSD_Components::FTL*>(Firmware)->TSU->Get_dlv()) {
			dlv->Report_results_in_XML(xmlwriter);
		}
		if (const auto* hsap = static_cast<SSD_Components::FTL*>(Firmware)->TSU->Get_hsap()) {
			hsap->Report_results_in_XML(xmlwriter);
		}
		/*****************??****************/
		unsigned int Die_no_per_chip = SSD_Components::Stats::Die_no_per_Chip;
		unsigned int Plane_no_per_die =SSD_Components::Stats::Plane_no_per_Die;
		unsigned int Block_no_per_die =SSD_Components::Stats::Block_no_per_Plane;
		/*************************************/
		double erase_count[Channel_count]={0};
		const bool plane_stats = nvm_controller->LB_enabled() || nvm_controller->Get_pacs();
		if (plane_stats) xmlwriter.Write_open_tag(nvm_controller->LB_enabled() ? "LB_Plane_Stats" : "PACS_Plane_Stats");

		for (unsigned int channel_cntr = 0; channel_cntr < Channel_count; channel_cntr++)
		{
			double sum=0;
			for (unsigned int chip_cntr = 0; chip_cntr < Chip_no_per_channel; chip_cntr++)
			{
				for (unsigned int die_cntr = 0; die_cntr < Die_no_per_chip; die_cntr++)
				{
					for (unsigned int plane_cntr = 0; plane_cntr < Plane_no_per_die; plane_cntr++)
					{
						NVM::FlashMemory::Physical_Page_Address current_plane_address(channel_cntr, chip_cntr, die_cntr, plane_cntr, 0, 0);	
						SSD_Components::PlaneBookKeepingType* current_plane_record = fbm->Get_plane_bookkeeping_entry(current_plane_address);
						unsigned int current_plane_Erase_count = fbm->Get_total_erase_count_in_plane(current_plane_address);
						sum=sum+current_plane_Erase_count;
						if (plane_stats) {
							const auto& record = *current_plane_record;
							xmlwriter.Write_start_element_tag("Plane");
							xmlwriter.Write_attribute_string_inline("Channel", std::to_string(channel_cntr));
							xmlwriter.Write_attribute_string_inline("Chip", std::to_string(chip_cntr));
							xmlwriter.Write_attribute_string_inline("Die", std::to_string(die_cntr));
							xmlwriter.Write_attribute_string_inline("Plane", std::to_string(plane_cntr));
							xmlwriter.Write_attribute_string_inline("Host_Write_Pages", std::to_string(record.Host_Write_Pages));
							xmlwriter.Write_attribute_string_inline("GC_Count", std::to_string(record.Total_GC_count));
							xmlwriter.Write_attribute_string_inline("GC_Moved_Pages", std::to_string(record.GC_Moved_Pages));
							xmlwriter.Write_attribute_string_inline("Deferred_WL_Moved_Pages", std::to_string(record.Deferred_WL_Moved_Pages));
							xmlwriter.Write_attribute_string_inline("Free_Block_Count", std::to_string(record.Free_block_pool.size()));
							xmlwriter.Write_attribute_string_inline("Min_Free_Block_Count", std::to_string(record.Min_Free_Blocks));
							xmlwriter.Write_attribute_string_inline("Average_Free_Block_Count", std::to_string(record.Average_free_blocks(Simulator->Time())));
							xmlwriter.Write_end_element_tag();
						}


					}
				}
			}
			erase_count[channel_cntr] = sum;
		}
		if (plane_stats) xmlwriter.Write_close_tag();
		for(unsigned int i=0;i<Channel_count;i++){
			xmlwriter.Write_start_element_tag("channel_erase_count");
			std::string attr = "channel_"+std::to_string(i)+"_erase_count_is_";
			std::string val = std::to_string(erase_count[i]);
			xmlwriter.Write_attribute_string_inline(attr, val);
			xmlwriter.Write_end_element_tag();
		}

		for(int i=0;i<Channel_count;i++){
			xmlwriter.Write_start_element_tag("channel_ori_write");
			std::string attr = "channel_"+std::to_string(i)+"_origin_write_is_";
			std::string val = std::to_string(SSD_Components::Stats::channel_origin[i]);
			xmlwriter.Write_attribute_string_inline(attr, val);
			xmlwriter.Write_end_element_tag();
		}
		for(int i=0;i<Channel_count;i++){
			xmlwriter.Write_start_element_tag("channel_tol_write");
			std::string attr = "channel_"+std::to_string(i)+"_total_write_is_";
			std::string val = std::to_string(SSD_Components::Stats::channel_total[i]);
			xmlwriter.Write_attribute_string_inline(attr, val);
			xmlwriter.Write_end_element_tag();
		}
	}
	xmlwriter.Write_close_tag();
}

unsigned int SSD_Device::Get_no_of_LHAs_in_an_NVM_write_unit()
{
	return Host_interface->Get_no_of_LHAs_in_an_NVM_write_unit();
}

LPA_type SSD_Device::Convert_host_logical_address_to_device_address(LHA_type lha)
{
	return my_instance->Firmware->Convert_host_logical_address_to_device_address(lha);
}

page_status_type SSD_Device::Find_NVM_subunit_access_bitmap(LHA_type lha)
{
	return my_instance->Firmware->Find_NVM_subunit_access_bitmap(lha);
}
