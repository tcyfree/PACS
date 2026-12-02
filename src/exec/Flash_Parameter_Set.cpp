#include <algorithm>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string.h>
#include "../sim/Engine.h"
#include "Flash_Parameter_Set.h"

Flash_Technology_Type Flash_Parameter_Set::Flash_Technology = Flash_Technology_Type::MLC;
NVM::FlashMemory::Command_Suspension_Mode Flash_Parameter_Set::CMD_Suspension_Support = NVM::FlashMemory::Command_Suspension_Mode::ERASE;
sim_time_type Flash_Parameter_Set::Page_Read_Latency_LSB = 75000;
sim_time_type Flash_Parameter_Set::Page_Read_Latency_CSB = 75000;
sim_time_type Flash_Parameter_Set::Page_Read_Latency_MSB = 75000;
sim_time_type Flash_Parameter_Set::Page_Program_Latency_LSB = 750000;
sim_time_type Flash_Parameter_Set::Page_Program_Latency_CSB = 750000;
sim_time_type Flash_Parameter_Set::Page_Program_Latency_MSB = 750000;
std::vector<sim_time_type> Flash_Parameter_Set::Wordline_Program_Latencies;
std::map<unsigned int, std::vector<sim_time_type>> Flash_Parameter_Set::Wordline_Program_Latencies_By_PE;
std::string Flash_Parameter_Set::Block_Latency_Profile_File;
sim_time_type Flash_Parameter_Set::Block_Erase_Latency = 3800000;//Block erase latency in nano-seconds
unsigned int Flash_Parameter_Set::Block_PE_Cycles_Limit = 10000;
sim_time_type Flash_Parameter_Set::Suspend_Erase_Time = 700000;//in nano-seconds
sim_time_type Flash_Parameter_Set::Suspend_Program_Time = 100000;//in nano-seconds
unsigned int Flash_Parameter_Set::Die_No_Per_Chip = 2;
unsigned int Flash_Parameter_Set::Plane_No_Per_Die = 2;
unsigned int Flash_Parameter_Set::Block_No_Per_Plane = 2048;
unsigned int Flash_Parameter_Set::Page_No_Per_Block = 256;//Page no per block
unsigned int Flash_Parameter_Set::Page_Capacity = 8192;//Flash page capacity in bytes
unsigned int Flash_Parameter_Set::Page_Metadat_Capacity = 1872;//Flash page capacity in bytes

namespace {
	unsigned long long positive_integer(const std::string& text, unsigned long long maximum, const char* field)
	{
		if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos) {
			throw std::invalid_argument(std::string(field) + " requires positive integers");
		}
		unsigned long long value;
		try {
			value = std::stoull(text);
		} catch (const std::out_of_range&) {
			throw std::out_of_range(std::string(field) + " value is too large");
		}
		if (value == 0 || value > maximum) {
			throw std::out_of_range(std::string(field) + " value is outside the supported range");
		}
		return value;
	}

	std::vector<sim_time_type> read_latencies(rapidxml::xml_node<>* node)
	{
		std::string values;
		for (auto child = node->first_node(); child; child = child->next_sibling()) {
			if (child->type() == rapidxml::node_element) {
				throw std::invalid_argument(std::string(node->name()) + " expects a list of nanoseconds");
			}
			if (child->type() == rapidxml::node_data || child->type() == rapidxml::node_cdata) {
				values.append(child->value(), child->value_size());
			}
		}
		std::vector<sim_time_type> result;
		std::istringstream latencies(node->first_node() ? values : node->value());
		std::string value;
		while (latencies >> value) {
			result.push_back(positive_integer(value, INVALID_TIME - 1, node->name()));
		}
		if (result.empty()) {
			throw std::invalid_argument(std::string(node->name()) + " requires wordline latencies in nanoseconds");
		}
		return result;
	}

	std::string format_latencies(const std::vector<sim_time_type>& values)
	{
		std::ostringstream latencies;
		for (const auto value : values) {
			latencies << value << ' ';
		}
		return latencies.str();
	}
}

const std::vector<sim_time_type>& Flash_Parameter_Set::Initial_wordline_program_latencies()
{
	if (!Wordline_Program_Latencies.empty() || Wordline_Program_Latencies_By_PE.empty()) {
		return Wordline_Program_Latencies;
	}
	return Wordline_Program_Latencies_By_PE.begin()->second;
}

void Flash_Parameter_Set::XML_serialize(Utils::XmlWriter& xmlwriter)
{
	std::string tmp;
	tmp = "Flash_Parameter_Set";
	xmlwriter.Write_open_tag(tmp);

	std::string attr = "Flash_Technology";
	std::string val;
	switch (Flash_Technology) {
		case Flash_Technology_Type::SLC:
			val = "SLC";
			break;
		case Flash_Technology_Type::MLC:
			val = "MLC";
			break;
		case Flash_Technology_Type::TLC:
			val = "TLC";
			break;
		default:
			break;
	}
	xmlwriter.Write_attribute_string(attr, val);

	attr = "CMD_Suspension_Support";
	switch (CMD_Suspension_Support) {
		case NVM::FlashMemory::Command_Suspension_Mode::NONE:
			val = "NONE";
			break;
		case NVM::FlashMemory::Command_Suspension_Mode::ERASE:
			val = "ERASE";
			break;
		case NVM::FlashMemory::Command_Suspension_Mode::PROGRAM:
			val = "PROGRAM";
			break;
		case NVM::FlashMemory::Command_Suspension_Mode::PROGRAM_ERASE:
			val = "PROGRAM_ERASE";
			break;
		default:
			break;
	}
	xmlwriter.Write_attribute_string(attr, val);

	attr = "Page_Read_Latency_LSB";
	val = std::to_string(Page_Read_Latency_LSB);
	xmlwriter.Write_attribute_string(attr, val);

	attr = "Page_Read_Latency_CSB";
	val = std::to_string(Page_Read_Latency_CSB);
	xmlwriter.Write_attribute_string(attr, val);

	attr = "Page_Read_Latency_MSB";
	val = std::to_string(Page_Read_Latency_MSB);
	xmlwriter.Write_attribute_string(attr, val);

	attr = "Page_Program_Latency_LSB";
	val = std::to_string(Page_Program_Latency_LSB);
	xmlwriter.Write_attribute_string(attr, val);

	attr = "Page_Program_Latency_CSB";
	val = std::to_string(Page_Program_Latency_CSB);
	xmlwriter.Write_attribute_string(attr, val);

	attr = "Page_Program_Latency_MSB";
	val = std::to_string(Page_Program_Latency_MSB);
	xmlwriter.Write_attribute_string(attr, val);

	if (!Wordline_Program_Latencies.empty()) {
		xmlwriter.Write_attribute_string("Wordline_Program_Latencies", format_latencies(Wordline_Program_Latencies));
	}
	if (!Wordline_Program_Latencies_By_PE.empty()) {
		xmlwriter.Write_open_tag("Wordline_Program_Latencies_By_PE");
		for (const auto& profile : Wordline_Program_Latencies_By_PE) {
			xmlwriter.Write_start_element_tag("Profile");
			xmlwriter.Write_attribute_string_inline("cycles", std::to_string(profile.first));
			xmlwriter.Write_end_element_tag(format_latencies(profile.second));
		}
		xmlwriter.Write_close_tag();
	}
	if (!Block_Latency_Profile_File.empty()) {
		xmlwriter.Write_attribute_string("Block_Latency_Profile_File", Block_Latency_Profile_File);
	}

	attr = "Block_Erase_Latency";
	val = std::to_string(Block_Erase_Latency);
	xmlwriter.Write_attribute_string(attr, val);

	attr = "Block_PE_Cycles_Limit";
	val = std::to_string(Block_PE_Cycles_Limit);
	xmlwriter.Write_attribute_string(attr, val);

	attr = "Suspend_Erase_Time";
	val = std::to_string(Suspend_Erase_Time);
	xmlwriter.Write_attribute_string(attr, val);

	attr = "Suspend_Program_Time";
	val = std::to_string(Suspend_Program_Time);
	xmlwriter.Write_attribute_string(attr, val);

	attr = "Die_No_Per_Chip";
	val = std::to_string(Die_No_Per_Chip);
	xmlwriter.Write_attribute_string(attr, val);

	attr = "Plane_No_Per_Die";
	val = std::to_string(Plane_No_Per_Die);
	xmlwriter.Write_attribute_string(attr, val);

	attr = "Block_No_Per_Plane";
	val = std::to_string(Block_No_Per_Plane);
	xmlwriter.Write_attribute_string(attr, val);

	attr = "Page_No_Per_Block";
	val = std::to_string(Page_No_Per_Block);
	xmlwriter.Write_attribute_string(attr, val);

	attr = "Page_Capacity";
	val = std::to_string(Page_Capacity);
	xmlwriter.Write_attribute_string(attr, val);

	attr = "Page_Metadat_Capacity";
	val = std::to_string(Page_Metadat_Capacity);
	xmlwriter.Write_attribute_string(attr, val);

	xmlwriter.Write_close_tag();
}

void Flash_Parameter_Set::XML_deserialize(rapidxml::xml_node<> *node)
{
	Wordline_Program_Latencies.clear();
	Wordline_Program_Latencies_By_PE.clear();
	Block_Latency_Profile_File.clear();
	try {
		for (auto param = node->first_node(); param; param = param->next_sibling()) {
			if (strcmp(param->name(), "Flash_Technology") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "SLC") == 0)
					Flash_Technology = Flash_Technology_Type::SLC;
				else if (strcmp(val.c_str(), "MLC") == 0)
					Flash_Technology = Flash_Technology_Type::MLC;
				else if (strcmp(val.c_str(), "TLC") == 0)
					Flash_Technology = Flash_Technology_Type::TLC;
				else PRINT_ERROR("Unknown flash technology type specified in the input file")
			} else if (strcmp(param->name(), "CMD_Suspension_Support") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "NONE") == 0) {
					CMD_Suspension_Support = NVM::FlashMemory::Command_Suspension_Mode::NONE;
				} else if (strcmp(val.c_str(), "ERASE") == 0) {
					CMD_Suspension_Support = NVM::FlashMemory::Command_Suspension_Mode::ERASE;
				} else if (strcmp(val.c_str(), "PROGRAM") == 0) {
					CMD_Suspension_Support = NVM::FlashMemory::Command_Suspension_Mode::PROGRAM;
				} else if (strcmp(val.c_str(), "PROGRAM_ERASE") == 0) {
					CMD_Suspension_Support = NVM::FlashMemory::Command_Suspension_Mode::PROGRAM_ERASE;
				} else {
					PRINT_ERROR("Unknown command suspension type specified in the input file")
				}
			} else if (strcmp(param->name(), "Page_Read_Latency_LSB") == 0) {
				std::string val = param->value();
				Page_Read_Latency_LSB = std::stoull(val);
			} else if (strcmp(param->name(), "Page_Read_Latency_CSB") == 0) {
				std::string val = param->value();
				Page_Read_Latency_CSB = std::stoull(val);
			} else if (strcmp(param->name(), "Page_Read_Latency_MSB") == 0) {
				std::string val = param->value();
				Page_Read_Latency_MSB = std::stoull(val);
			} else if (strcmp(param->name(), "Page_Program_Latency_LSB") == 0) {
				std::string val = param->value();
				Page_Program_Latency_LSB = std::stoull(val);
			} else if (strcmp(param->name(), "Page_Program_Latency_CSB") == 0) {
				std::string val = param->value();
				Page_Program_Latency_CSB = std::stoull(val);
			} else if (strcmp(param->name(), "Page_Program_Latency_MSB") == 0) {
				std::string val = param->value();
				Page_Program_Latency_MSB = std::stoull(val);
			} else if (strcmp(param->name(), "Wordline_Program_Latencies") == 0) {
				if (!Wordline_Program_Latencies.empty()) {
					PRINT_ERROR("Specify Wordline_Program_Latencies only once")
				}
				Wordline_Program_Latencies = read_latencies(param);
			} else if (strcmp(param->name(), "Wordline_Program_Latencies_By_PE") == 0) {
				if (!Wordline_Program_Latencies_By_PE.empty()) {
					PRINT_ERROR("Specify Wordline_Program_Latencies_By_PE only once")
				}
				for (auto profile = param->first_node(); profile; profile = profile->next_sibling()) {
					if (profile->type() != rapidxml::node_element || strcmp(profile->name(), "Profile") != 0) {
						PRINT_ERROR("Wordline_Program_Latencies_By_PE expects Profile elements")
					}
					const auto cycles = profile->first_attribute("cycles");
					if (!cycles) {
						PRINT_ERROR("Missing cycles attribute on wordline latency Profile")
					}
					if (cycles->next_attribute("cycles")) {
						PRINT_ERROR("Duplicate cycles attribute on wordline latency Profile")
					}
					const auto threshold = static_cast<unsigned int>(positive_integer(cycles->value(),
						std::numeric_limits<unsigned int>::max(), "Profile cycles"));
					if (!Wordline_Program_Latencies_By_PE.emplace(threshold, read_latencies(profile)).second) {
						PRINT_ERROR("Duplicate wordline latency Profile for P/E " << threshold)
					}
				}
				if (Wordline_Program_Latencies_By_PE.empty()) {
					PRINT_ERROR("Wordline_Program_Latencies_By_PE requires at least one Profile")
				}
			} else if (strcmp(param->name(), "Block_Latency_Profile_File") == 0) {
				Block_Latency_Profile_File = param->value();
			} else if (strcmp(param->name(), "Block_Erase_Latency") == 0) {
				std::string val = param->value();
				Block_Erase_Latency = std::stoull(val);
			} else if (strcmp(param->name(), "Block_PE_Cycles_Limit") == 0) {
				std::string val = param->value();
				Block_PE_Cycles_Limit = std::stoul(val);
			} else if (strcmp(param->name(), "Suspend_Erase_Time") == 0) {
				std::string val = param->value();
				Suspend_Erase_Time = std::stoull(val);
			} else if (strcmp(param->name(), "Suspend_Program_Time") == 0) {
				std::string val = param->value();
				Suspend_Program_Time = std::stoull(val);
			} else if (strcmp(param->name(), "Die_No_Per_Chip") == 0) {
				std::string val = param->value();
				Die_No_Per_Chip = std::stoul(val);
			} else if (strcmp(param->name(), "Plane_No_Per_Die") == 0) {
				std::string val = param->value();
				Plane_No_Per_Die = std::stoul(val);
			} else if (strcmp(param->name(), "Block_No_Per_Plane") == 0) {
				std::string val = param->value();
				Block_No_Per_Plane = std::stoul(val);
			} else if (strcmp(param->name(), "Page_No_Per_Block") == 0) {
				std::string val = param->value();
				Page_No_Per_Block = std::stoul(val);
			} else if (strcmp(param->name(), "Page_Capacity") == 0) {
				std::string val = param->value();
				Page_Capacity = std::stoul(val);
			} else if (strcmp(param->name(), "Page_Metadat_Capacity") == 0) {
				std::string val = param->value();
				Page_Metadat_Capacity = std::stoul(val);
			}
		}
	} catch (const std::exception& error) {
		PRINT_ERROR("Error in the Flash_Parameter_Set: " << error.what())
	}
	const auto pages_per_wordline = static_cast<unsigned int>(Flash_Technology);
	if (!Initial_wordline_program_latencies().empty() && Page_No_Per_Block % pages_per_wordline != 0) {
		PRINT_ERROR("Wordline program latency tables require a whole number of wordlines per block")
	}
	const auto wordlines_per_block = Page_No_Per_Block / pages_per_wordline;
	if (!Wordline_Program_Latencies.empty() && Wordline_Program_Latencies.size() != wordlines_per_block) {
		PRINT_ERROR("Wordline_Program_Latencies requires one entry per wordline in the block")
	}
	for (const auto& profile : Wordline_Program_Latencies_By_PE) {
		if (profile.second.size() != wordlines_per_block) {
			PRINT_ERROR("Wordline latency Profile for P/E " << profile.first << " requires one entry per wordline in the block")
		}
	}
}
