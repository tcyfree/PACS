#ifndef B47R_LATENCY_MODEL_H
#define B47R_LATENCY_MODEL_H

#include <memory>
#include <utility>
#include "Block_Latency_Profile.h"
#include "Temperature_Manager.h"

namespace NVM { namespace FlashMemory {
class B47R_Latency_Model {
public:
    B47R_Latency_Model(const std::string& condition, Block_Latency_Profile::Erase_Count count);
    B47R_Latency_Model(const std::string& condition, Block_Latency_Profile::Erase_Count count,
        const std::string& read_coefficients_file, const std::string& program_coefficients_file);
    B47R_Latency_Model(Nand_Temperature initial_temperature, Block_Latency_Profile::Erase_Count count,
        const std::string& read_coefficients_file, const std::string& program_coefficients_file);
    sim_time_type Read_time(const Physical_Page_Address& address) const;
    sim_time_type Read_time(const Physical_Page_Address& address, Nand_Temperature pt, Nand_Temperature rt) const;
    sim_time_type Program_time(const Physical_Page_Address& address) const;
    std::vector<sim_time_type> Wordline_program_times(unsigned int erases) const;
    sim_time_type Mean_program_at_wear(const Physical_Page_Address& address) const;
    sim_time_type Average_read() const;
    sim_time_type Average_same_temperature_read() const;
    sim_time_type Average_program() const;
    sim_time_type Initial_mean_read() const { return initial_read; }
    sim_time_type Initial_mean_program() const { return initial_program; }

    static sim_time_type Read_ns(unsigned int temperature, unsigned int page, unsigned int erases);
    static sim_time_type Program_ns(unsigned int page, unsigned int erases);
private:
    B47R_Latency_Model(std::pair<Nand_Temperature, Nand_Temperature> condition, Block_Latency_Profile::Erase_Count count,
        const std::string& read_coefficients_file, const std::string& program_coefficients_file);
    unsigned int temperature = 0;
    std::pair<Nand_Temperature, Nand_Temperature> exact_condition{};
    Block_Latency_Profile::Erase_Count erase_count;
    void Initialize_means();
    sim_time_type Read_ns_at(unsigned int page, unsigned int erases, Nand_Temperature pt, Nand_Temperature rt) const;
    sim_time_type Program_ns_at(unsigned int page, unsigned int erases) const;
    sim_time_type initial_read = 0, initial_program = 0;
    mutable std::vector<sim_time_type> program_mean_by_wear;
    struct Exact_Coefficients;
    std::shared_ptr<const Exact_Coefficients> exact_coefficients;
};
}}
#endif
