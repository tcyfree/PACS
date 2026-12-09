#ifndef B47R_LATENCY_MODEL_H
#define B47R_LATENCY_MODEL_H

#include <memory>
#include "Block_Latency_Profile.h"

namespace NVM { namespace FlashMemory {
class B47R_Latency_Model {
public:
    B47R_Latency_Model(const std::string& condition, Block_Latency_Profile::Erase_Count count);
    B47R_Latency_Model(const std::string& condition, Block_Latency_Profile::Erase_Count count,
        const std::string& read_coefficients_file, const std::string& program_coefficients_file);
    sim_time_type Read_time(const Physical_Page_Address& address) const;
    sim_time_type Program_time(const Physical_Page_Address& address) const;
    sim_time_type Mean_read_time(const Physical_Page_Address& address) const;
    sim_time_type Mean_program_time(const Physical_Page_Address& address) const;
    sim_time_type Initial_mean_read() const { return initial_read; }
    sim_time_type Initial_mean_program() const { return Means_at(300).program; }

    static sim_time_type Read_ns(unsigned int temperature, unsigned int page, unsigned int erases);
    static sim_time_type Program_ns(unsigned int page, unsigned int erases);
private:
    unsigned int temperature = 0;
    Block_Latency_Profile::Erase_Count erase_count;
    struct Means { sim_time_type read[3] = {}; sim_time_type program = 0; };
    void Initialize_read_mean();
    sim_time_type Read_ns_at(unsigned int page, unsigned int erases) const;
    sim_time_type Program_ns_at(unsigned int page, unsigned int erases) const;
    const Means& Means_at(unsigned int erases) const;
    mutable std::vector<Means> means;
    sim_time_type initial_read = 0;
    struct Exact_Coefficients;
    std::shared_ptr<const Exact_Coefficients> exact_coefficients;
};
}}
#endif
