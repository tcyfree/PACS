#ifndef FLASH_PARAMETER_SET_H
#define FLASH_PARAMETER_SET_H

#include <map>
#include <string>
#include <vector>
#include "../sim/Sim_Defs.h"
#include "../nvm_chip/flash_memory/FlashTypes.h"
#include "../nvm_chip/flash_memory/Wordline_Read_Latency_Profile.h"
#include "Parameter_Set_Base.h"

class Flash_Parameter_Set : Parameter_Set_Base
{
public:
	static Flash_Technology_Type Flash_Technology;
	static NVM::FlashMemory::Command_Suspension_Mode CMD_Suspension_Support;
	static sim_time_type Page_Read_Latency_LSB;
	static sim_time_type Page_Read_Latency_CSB;
	static sim_time_type Page_Read_Latency_MSB;
	static std::string Read_Temperature_Condition;
	static std::string Temperature_Mode;
	static std::string Initial_Temperature;
	static std::string Operating_Temperature;
	static std::string Temperature_Profile_File;
	static const char* const B47R_Direct_Model;
	static const char* const PACS_Exact_Model;
	static std::string Media_Latency_Model;
	static std::string PACS_Read_Coefficients_File;
	static std::string PACS_Program_Coefficients_File;
	static std::map<std::string, NVM::FlashMemory::Wordline_Read_Latency_Profile::PE_Tables> Wordline_Read_Latencies_By_PE;
	static sim_time_type Page_Program_Latency_LSB;
	static sim_time_type Page_Program_Latency_CSB;
	static sim_time_type Page_Program_Latency_MSB;
	static std::vector<sim_time_type> Wordline_Program_Latencies; // Nanoseconds, ordered by wordline ID
	static std::map<unsigned int, std::vector<sim_time_type>> Wordline_Program_Latencies_By_PE; // Tables indexed by block P/E cycles
	static const std::vector<sim_time_type>& Initial_wordline_program_latencies();
	static std::string Block_Latency_Profile_File;
	static sim_time_type Block_Erase_Latency;//Block erase latency in nano-seconds
	static unsigned int Block_PE_Cycles_Limit;
	static std::vector<unsigned int> Initial_Block_PE_Range_Starts; // Inclusive lower endpoints, empty for fresh blocks
	static unsigned int Initial_Block_PE_Cycles;
	static bool Has_fixed_initial_block_pe();
	static sim_time_type Suspend_Erase_Time;//in nano-seconds
	static sim_time_type Suspend_Program_Time;//in nano-seconds
	static unsigned int Die_No_Per_Chip;
	static unsigned int Plane_No_Per_Die;
	static unsigned int Block_No_Per_Plane;
	static unsigned int Page_No_Per_Block;//Page no per block
	static unsigned int Page_Capacity;//Flash page capacity in bytes
	static unsigned int Page_Metadat_Capacity;//Flash page metadata capacity in bytes
	void XML_serialize(Utils::XmlWriter& xmlwriter);
	void XML_deserialize(rapidxml::xml_node<> *node);
};

#endif // !FLASH_PARAMETER_SET_H
