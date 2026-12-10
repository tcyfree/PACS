#include <algorithm>
#include <array>
#include <functional>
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
std::string Flash_Parameter_Set::Read_Temperature_Condition;
std::string Flash_Parameter_Set::Temperature_Mode;
std::string Flash_Parameter_Set::Initial_Temperature;
std::string Flash_Parameter_Set::Operating_Temperature;
std::string Flash_Parameter_Set::Temperature_Profile_File;
const char* const Flash_Parameter_Set::B47R_Direct_Model = "B47R_DIRECT_READ10_WRITE14_CONTINUOUS_PE";
const char* const Flash_Parameter_Set::PACS_Exact_Model = "PACS_EXACT_PE";
std::string Flash_Parameter_Set::Media_Latency_Model;
std::string Flash_Parameter_Set::PACS_Read_Coefficients_File;
std::string Flash_Parameter_Set::PACS_Program_Coefficients_File;
std::map<std::string, NVM::FlashMemory::Wordline_Read_Latency_Profile::PE_Tables> Flash_Parameter_Set::Wordline_Read_Latencies_By_PE;
sim_time_type Flash_Parameter_Set::Page_Program_Latency_LSB = 750000;
sim_time_type Flash_Parameter_Set::Page_Program_Latency_CSB = 750000;
sim_time_type Flash_Parameter_Set::Page_Program_Latency_MSB = 750000;
std::vector<sim_time_type> Flash_Parameter_Set::Wordline_Program_Latencies;
std::map<unsigned int, std::vector<sim_time_type>> Flash_Parameter_Set::Wordline_Program_Latencies_By_PE;
std::string Flash_Parameter_Set::Block_Latency_Profile_File;
sim_time_type Flash_Parameter_Set::Block_Erase_Latency = 3800000;//Block erase latency in nano-seconds
unsigned int Flash_Parameter_Set::Block_PE_Cycles_Limit = 10000;
std::vector<unsigned int> Flash_Parameter_Set::Initial_Block_PE_Range_Starts;
unsigned int Flash_Parameter_Set::Initial_Block_PE_Cycles = std::numeric_limits<unsigned int>::max();

bool Flash_Parameter_Set::Has_fixed_initial_block_pe()
{
	return Initial_Block_PE_Cycles != std::numeric_limits<unsigned int>::max();
}

sim_time_type Flash_Parameter_Set::Suspend_Erase_Time = 700000;//in nano-seconds
sim_time_type Flash_Parameter_Set::Suspend_Program_Time = 100000;//in nano-seconds
unsigned int Flash_Parameter_Set::Die_No_Per_Chip = 2;
unsigned int Flash_Parameter_Set::Plane_No_Per_Die = 2;
unsigned int Flash_Parameter_Set::Block_No_Per_Plane = 2048;
unsigned int Flash_Parameter_Set::Page_No_Per_Block = 256;//Page no per block
unsigned int Flash_Parameter_Set::Page_Capacity = 8192;//Flash page capacity in bytes
unsigned int Flash_Parameter_Set::Page_Metadat_Capacity = 1872;//Flash page capacity in bytes

namespace {
	const std::array<std::string, 3> read_page_types = {{"LP", "MP", "UP"}};

	const char* profile_attribute(rapidxml::xml_node<>* profile, const char* name)
	{
		const auto* attribute = profile->first_attribute(name);
		if (!attribute || attribute->next_attribute(name)) {
			throw std::invalid_argument(std::string("Wordline latency Profile requires exactly one ") + name + " attribute");
		}
		return attribute->value();
	}

	bool is_legacy_read_condition(const std::string& condition)
	{
		return condition == "PT-25_RT85" || condition == "PT85_RT-25";
	}

	std::string read_condition(const std::string& text)
	{
		std::istringstream input(text);
		std::string condition, extra;
		if (!(input >> condition) || input >> extra) {
			throw std::invalid_argument("Expected one read temperature condition");
		}
		return condition;
	}

	unsigned long long unsigned_integer(const std::string& text, unsigned long long maximum, const char* field, unsigned int minimum = 1)
	{
		if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos) {
			throw std::invalid_argument(std::string(field) + " requires unsigned decimal integers");
		}
		unsigned long long value;
		try {
			value = std::stoull(text);
		} catch (const std::out_of_range&) {
			throw std::out_of_range(std::string(field) + " value is too large");
		}
		if (value < minimum || value > maximum) {
			throw std::out_of_range(std::string(field) + " value is outside the supported range");
		}
		return value;
	}

	template <typename Integer>
	std::vector<Integer> read_integers(rapidxml::xml_node<>* node, Integer maximum, unsigned int minimum = 1)
	{
		std::string values;
		for (auto child = node->first_node(); child; child = child->next_sibling()) {
			if (child->type() == rapidxml::node_element) {
				throw std::invalid_argument(std::string(node->name()) + " expects a list of integers");
			}
			if (child->type() == rapidxml::node_data || child->type() == rapidxml::node_cdata) {
				values.append(child->value(), child->value_size());
			}
		}
		std::vector<Integer> result;
		std::istringstream latencies(node->first_node() ? values : node->value());
		std::string value;
		while (latencies >> value) {
			result.push_back(static_cast<Integer>(unsigned_integer(value, maximum, node->name(), minimum)));
		}
		if (result.empty()) {
			throw std::invalid_argument(std::string(node->name()) + " requires at least one integer");
		}
		return result;
	}

	std::vector<sim_time_type> read_latencies(rapidxml::xml_node<>* node)
	{
		return read_integers<sim_time_type>(node, INVALID_TIME - 1);
	}

	template <typename Integer>
	std::string format_integers(const std::vector<Integer>& values)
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

	if (!Media_Latency_Model.empty()) {
		xmlwriter.Write_attribute_string("Media_Latency_Model", Media_Latency_Model);
		if (Temperature_Mode == "FIXED") {
			xmlwriter.Write_attribute_string("Temperature_Mode", Temperature_Mode);
			xmlwriter.Write_attribute_string("Initial_Temperature", Initial_Temperature);
			xmlwriter.Write_attribute_string("Operating_Temperature", Operating_Temperature);
		} else if (Temperature_Mode == "DYNAMIC") {
			xmlwriter.Write_attribute_string("Temperature_Mode", Temperature_Mode);
			if (!Initial_Temperature.empty()) xmlwriter.Write_attribute_string("Initial_Temperature", Initial_Temperature);
			xmlwriter.Write_attribute_string("Temperature_Profile_File", Temperature_Profile_File);
		} else {
			xmlwriter.Write_attribute_string("Read_Temperature_Condition", Read_Temperature_Condition);
		}
		if (Media_Latency_Model == PACS_Exact_Model) {
			xmlwriter.Write_attribute_string("PACS_Read_Coefficients_File", PACS_Read_Coefficients_File);
			xmlwriter.Write_attribute_string("PACS_Program_Coefficients_File", PACS_Program_Coefficients_File);
		}
	}
	if (!Wordline_Read_Latencies_By_PE.empty()) {
		xmlwriter.Write_attribute_string("Read_Temperature_Condition", Read_Temperature_Condition);
		xmlwriter.Write_open_tag("Wordline_Read_Latencies_By_PE");
		for (const auto& condition : Wordline_Read_Latencies_By_PE) {
			for (const auto& profile : condition.second) {
				for (std::size_t i = 0; i < read_page_types.size(); ++i) {
					xmlwriter.Write_start_element_tag("Profile");
					xmlwriter.Write_attribute_string_inline("condition", condition.first);
					xmlwriter.Write_attribute_string_inline("cycles", std::to_string(profile.first));
					xmlwriter.Write_attribute_string_inline("page_type", read_page_types[i]);
					xmlwriter.Write_end_element_tag(format_integers(profile.second[i]));
				}
			}
		}
		xmlwriter.Write_close_tag();
	}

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
		xmlwriter.Write_attribute_string("Wordline_Program_Latencies", format_integers(Wordline_Program_Latencies));
	}
	if (!Wordline_Program_Latencies_By_PE.empty()) {
		xmlwriter.Write_open_tag("Wordline_Program_Latencies_By_PE");
		for (const auto& profile : Wordline_Program_Latencies_By_PE) {
			xmlwriter.Write_start_element_tag("Profile");
			xmlwriter.Write_attribute_string_inline("cycles", std::to_string(profile.first));
			xmlwriter.Write_end_element_tag(format_integers(profile.second));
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
	if (!Initial_Block_PE_Range_Starts.empty()) {
		xmlwriter.Write_attribute_string("Initial_Block_PE_Range_Starts", format_integers(Initial_Block_PE_Range_Starts));
	}
	if (Has_fixed_initial_block_pe()) {
		xmlwriter.Write_attribute_string("Initial_Block_PE_Cycles", std::to_string(Initial_Block_PE_Cycles));
	}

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
	Media_Latency_Model.clear();
	PACS_Read_Coefficients_File.clear();
	PACS_Program_Coefficients_File.clear();
	Read_Temperature_Condition.clear();
	Temperature_Mode.clear();
	Initial_Temperature.clear();
	Operating_Temperature.clear();
	Temperature_Profile_File.clear();
	Wordline_Read_Latencies_By_PE.clear();
	Wordline_Program_Latencies.clear();
	Wordline_Program_Latencies_By_PE.clear();
	Block_Latency_Profile_File.clear();
	Initial_Block_PE_Range_Starts.clear();
	Initial_Block_PE_Cycles = std::numeric_limits<unsigned int>::max();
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
			} else if (strcmp(param->name(), "Media_Latency_Model") == 0) {
				if (!Media_Latency_Model.empty()) {
					PRINT_ERROR("Specify Media_Latency_Model only once")
				}
				Media_Latency_Model = param->value();
				if (Media_Latency_Model != B47R_Direct_Model && Media_Latency_Model != PACS_Exact_Model) {
					PRINT_ERROR("Unknown Media_Latency_Model: " << Media_Latency_Model)
				}
			} else if (strcmp(param->name(), "PACS_Read_Coefficients_File") == 0) {
				PACS_Read_Coefficients_File = param->value();
			} else if (strcmp(param->name(), "PACS_Program_Coefficients_File") == 0) {
				PACS_Program_Coefficients_File = param->value();
			} else if (strcmp(param->name(), "Read_Temperature_Condition") == 0) {
				if (!Read_Temperature_Condition.empty()) {
					PRINT_ERROR("Specify Read_Temperature_Condition only once")
				}
				Read_Temperature_Condition = read_condition(param->value());
			} else if (strcmp(param->name(), "Temperature_Mode") == 0) {
				if (!Temperature_Mode.empty()) throw std::invalid_argument("Specify Temperature_Mode only once");
				Temperature_Mode = read_condition(param->value());
				if (Temperature_Mode != "STATIC" && Temperature_Mode != "DYNAMIC" && Temperature_Mode != "FIXED") {
					throw std::invalid_argument("Temperature_Mode must be STATIC, DYNAMIC or FIXED");
				}
			} else if (strcmp(param->name(), "Initial_Temperature") == 0) {
				if (!Initial_Temperature.empty()) throw std::invalid_argument("Specify Initial_Temperature only once");
				Initial_Temperature = read_condition(param->value());
			} else if (strcmp(param->name(), "Operating_Temperature") == 0) {
				if (!Operating_Temperature.empty()) throw std::invalid_argument("Specify Operating_Temperature only once");
				Operating_Temperature = read_condition(param->value());
			} else if (strcmp(param->name(), "Temperature_Profile_File") == 0) {
				if (!Temperature_Profile_File.empty()) throw std::invalid_argument("Specify Temperature_Profile_File only once");
				const std::string value = param->value();
				const auto start = value.find_first_not_of(" \t\r\n");
				if (start == std::string::npos) throw std::invalid_argument("Temperature_Profile_File must be a path");
				Temperature_Profile_File = value.substr(start, value.find_last_not_of(" \t\r\n") - start + 1);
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
			} else if (strcmp(param->name(), "Wordline_Program_Latencies_By_PE") == 0
				|| strcmp(param->name(), "Wordline_Read_Latencies_By_PE") == 0) {
				const bool read_table = strcmp(param->name(), "Wordline_Read_Latencies_By_PE") == 0;
				if (read_table ? !Wordline_Read_Latencies_By_PE.empty() : !Wordline_Program_Latencies_By_PE.empty()) {
					PRINT_ERROR("Specify " << param->name() << " only once")
				}
				if (!param->first_node("Profile")) {
					PRINT_ERROR(param->name() << " requires at least one Profile")
				}
				for (auto profile = param->first_node(); profile; profile = profile->next_sibling()) {
					if (profile->type() != rapidxml::node_element || strcmp(profile->name(), "Profile") != 0) {
						PRINT_ERROR(param->name() << " expects Profile elements")
					}
					const auto threshold = static_cast<unsigned int>(unsigned_integer(profile_attribute(profile, "cycles"),
						std::numeric_limits<unsigned int>::max(), "Profile cycles"));
					if (read_table) {
						const auto condition = read_condition(profile_attribute(profile, "condition"));
						if (!is_legacy_read_condition(condition)) {
							PRINT_ERROR("Read Profile condition must be PT-25_RT85 or PT85_RT-25")
						}
						const std::string page_type = profile_attribute(profile, "page_type");
						const auto type = std::find(read_page_types.begin(), read_page_types.end(), page_type);
						if (type == read_page_types.end()) {
							PRINT_ERROR("Read Profile page_type must be LP, MP or UP")
						}
						auto& values = Wordline_Read_Latencies_By_PE[condition][threshold][type - read_page_types.begin()];
						if (!values.empty()) {
							PRINT_ERROR("Duplicate read Profile for " << condition << ", P/E " << threshold << ", " << page_type)
						}
						values = read_latencies(profile);
					} else if (!Wordline_Program_Latencies_By_PE.emplace(threshold, read_latencies(profile)).second) {
						PRINT_ERROR("Duplicate wordline latency Profile for P/E " << threshold)
					}
				}
			} else if (strcmp(param->name(), "Block_Latency_Profile_File") == 0) {
				Block_Latency_Profile_File = param->value();
			} else if (strcmp(param->name(), "Block_Erase_Latency") == 0) {
				std::string val = param->value();
				Block_Erase_Latency = std::stoull(val);
			} else if (strcmp(param->name(), "Block_PE_Cycles_Limit") == 0) {
				const auto limits = read_integers(param, std::numeric_limits<unsigned int>::max(), 0);
				if (limits.size() != 1) {
					PRINT_ERROR("Block_PE_Cycles_Limit requires one nonnegative integer")
				}
				Block_PE_Cycles_Limit = limits.front();
			} else if (strcmp(param->name(), "Initial_Block_PE_Range_Starts") == 0) {
				if (!Initial_Block_PE_Range_Starts.empty()) {
					PRINT_ERROR("Specify Initial_Block_PE_Range_Starts only once")
				}
				Initial_Block_PE_Range_Starts = read_integers(param, std::numeric_limits<unsigned int>::max(), 0);
			} else if (strcmp(param->name(), "Initial_Block_PE_Cycles") == 0) {
				if (Has_fixed_initial_block_pe()) throw std::invalid_argument("Specify Initial_Block_PE_Cycles only once");
				Initial_Block_PE_Cycles = unsigned_integer(read_condition(param->value()),
					std::numeric_limits<unsigned int>::max() - 1, "Initial_Block_PE_Cycles", 0);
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
	if (!Initial_Block_PE_Range_Starts.empty()) {
		const auto& starts = Initial_Block_PE_Range_Starts;
		if (starts.front() != 0 || starts.back() >= Block_PE_Cycles_Limit
			|| std::adjacent_find(starts.begin(), starts.end(), std::greater_equal<unsigned int>()) != starts.end()) {
			PRINT_ERROR("Initial_Block_PE_Range_Starts must start at 0 and strictly increase below Block_PE_Cycles_Limit")
		}
	}
	if (Has_fixed_initial_block_pe()
		&& (Initial_Block_PE_Cycles >= Block_PE_Cycles_Limit || !Initial_Block_PE_Range_Starts.empty())) {
		throw std::invalid_argument("Initial_Block_PE_Cycles must be below Block_PE_Cycles_Limit and used without Initial_Block_PE_Range_Starts");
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
	const bool dynamic_temperature = Temperature_Mode == "DYNAMIC";
	const bool fixed_temperature = Temperature_Mode == "FIXED";
	if (fixed_temperature) {
		if (Media_Latency_Model != PACS_Exact_Model || Initial_Temperature.empty() || Operating_Temperature.empty()
			|| !Temperature_Profile_File.empty() || !Read_Temperature_Condition.empty()) {
			throw std::invalid_argument("FIXED temperature requires PACS_EXACT_PE, Initial_Temperature and Operating_Temperature");
		}
	} else if (dynamic_temperature) {
		if (Media_Latency_Model != PACS_Exact_Model || Temperature_Profile_File.empty()
			|| !Read_Temperature_Condition.empty() || !Operating_Temperature.empty()) {
			PRINT_ERROR("DYNAMIC temperature requires PACS_EXACT_PE and Temperature_Profile_File in place of Read_Temperature_Condition")
		}
	} else if (!Initial_Temperature.empty() || !Temperature_Profile_File.empty() || !Operating_Temperature.empty()) {
		throw std::invalid_argument("Use Temperature_Mode FIXED for explicit temperatures or DYNAMIC for a temperature profile");
	}
	if (!Media_Latency_Model.empty()) {
		if (Flash_Technology != Flash_Technology_Type::TLC || Page_No_Per_Block != 534
			|| (!dynamic_temperature && !fixed_temperature && Read_Temperature_Condition.empty()) || !Wordline_Read_Latencies_By_PE.empty()
			|| !Initial_wordline_program_latencies().empty() || !Block_Latency_Profile_File.empty()) {
			PRINT_ERROR(Media_Latency_Model << " requires TLC, 534 pages per block, a temperature configuration and no latency tables")
		}
	} else if (Read_Temperature_Condition.empty() != Wordline_Read_Latencies_By_PE.empty()) {
		PRINT_ERROR("Specify both Read_Temperature_Condition and Wordline_Read_Latencies_By_PE")
	}
	if (Media_Latency_Model == PACS_Exact_Model) {
		if (PACS_Read_Coefficients_File.empty() || PACS_Program_Coefficients_File.empty()) {
			PRINT_ERROR("PACS_EXACT_PE requires both PACS_Read_Coefficients_File and PACS_Program_Coefficients_File")
		}
	} else {
		if (!PACS_Read_Coefficients_File.empty() || !PACS_Program_Coefficients_File.empty()) {
			PRINT_ERROR("PACS coefficients files require Media_Latency_Model PACS_EXACT_PE")
		}
		if (!Read_Temperature_Condition.empty() && !is_legacy_read_condition(Read_Temperature_Condition)) {
			PRINT_ERROR("Read temperature condition must be PT-25_RT85 or PT85_RT-25")
		}
	}
	if (!Wordline_Read_Latencies_By_PE.empty()) {
		if (!Wordline_Read_Latencies_By_PE.count(Read_Temperature_Condition)) {
			PRINT_ERROR("Missing wordline read profiles for " << Read_Temperature_Condition)
		}
		if (Flash_Technology != Flash_Technology_Type::TLC || Page_No_Per_Block == 0 || Page_No_Per_Block % 3 != 0) {
			PRINT_ERROR("Wordline_Read_Latencies_By_PE requires TLC blocks with three pages per wordline")
		}
		for (const auto& condition : Wordline_Read_Latencies_By_PE) {
			for (const auto& profile : condition.second) {
				for (std::size_t i = 0; i < read_page_types.size(); ++i) {
					if (profile.second[i].size() != wordlines_per_block) {
						PRINT_ERROR("Read Profile for " << condition.first << ", P/E " << profile.first << ", "
							<< read_page_types[i] << " requires one entry per wordline in the block")
					}
				}
			}
		}
	}
}
