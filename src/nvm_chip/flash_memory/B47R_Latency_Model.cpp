#include "B47R_Latency_Model.h"
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <utility>

namespace NVM { namespace FlashMemory {
namespace {
struct ReadFit { int64_t intercept, slope; };
const ReadFit fits[2][3][10][4] = {
#include "B47R_Read_Coefficients.inc"
};
const unsigned int read_bounds[] = {0,45,72,81,88,90,96,134,144,172,178};

struct WearInterval {
    unsigned int lower;
    int offset, width;
    int64_t blend(int64_t first, int64_t second) const {
        return first * (width - offset) + second * offset;
    }
};

WearInterval interval(unsigned int erases)
{
    if (erases < 1000) return {0, int(std::max(erases, 300u)) - 300, 700};
    if (erases < 3000) return {1, int(erases) - 1000, 2000};
    return {2, int(std::min(erases, 5000u)) - 3000, 2000};
}

int64_t rounded(int64_t numerator, int64_t denominator)
{
    return (numerator + denominator / 2) / denominator;
}
}

sim_time_type B47R_Latency_Model::Read_ns(unsigned int temperature, unsigned int page, unsigned int erases)
{
    const unsigned int wl = page / 3;
    const auto segment = std::upper_bound(read_bounds, read_bounds + 11, wl) - read_bounds - 1;
    const int n = read_bounds[segment+1] - read_bounds[segment];
    const auto pe = interval(erases);
    const auto& anchors = fits[temperature][page % 3][segment];
    const auto line = [&](unsigned int i) {
        // The generated slope numerator is exactly divisible by n-1.
        return anchors[i].intercept + anchors[i].slope / (n-1) * (wl - read_bounds[segment]);
    };
    const int64_t divisor = int64_t(n) * (n*n-1) * pe.width;
    const int64_t ns = pe.blend(line(pe.lower), line(pe.lower+1));
    return rounded(std::max(85000 * divisor, std::min(1099000 * divisor, ns)), divisor);
}

sim_time_type B47R_Latency_Model::Program_ns(unsigned int page, unsigned int erases)
{
    static const unsigned int ends[] = {14,39,44,71,80,87,89,95,133,149,157,171,176,177};
    static const int base[] = {145185,133195,137909,149934,175928,185566,145957,
                               142642,124173,143870,140744,171471,202378,145957};
    // mu in ns, gamma scaled by 100000, D in hundredths of a microsecond.
    static const int mean[] = {1459570,1456190,1452100,1447790};
    static const int scale[] = {100000,106879,101272,101665};
    const auto pe = interval(erases);
    const int delta = base[std::lower_bound(ends, ends+14, page/3) - ends] - 145957;
    const auto at_anchor = [&](unsigned int i) { return 10000LL * mean[i] + int64_t(delta)*scale[i]; };
    return rounded(pe.blend(at_anchor(pe.lower), at_anchor(pe.lower+1)), 10000LL * pe.width);
}

B47R_Latency_Model::B47R_Latency_Model(const std::string& condition, Block_Latency_Profile::Erase_Count count)
    : temperature(condition == "PT85_RT-25"), erase_count(std::move(count)), means(5001)
{
    if (!erase_count || (condition != "PT85_RT-25" && condition != "PT-25_RT85"))
        throw std::invalid_argument("B47R formula requires a calibrated temperature and a block erase counter");
    // Only aggregate (NoWL) expectations are cached. Each addressed NAND operation
    // evaluates its fitted read or program formula using the block's current wear.
    for (unsigned int page = 0; page < 534; ++page) initial_read += Read_ns(temperature, page, 300);
    initial_read /= 534;
}

const B47R_Latency_Model::Means& B47R_Latency_Model::Means_at(unsigned int erases) const
{
    const auto e = std::max(300u, std::min(5000u, erases));
    auto& m = means[e];
    if (!m.program) {
        for (unsigned int page = 0; page < 534; ++page) {
            m.read[page%3] += Read_ns(temperature, page, e);
            if (page%3 == 0) m.program += Program_ns(page,e);
        }
        for (auto& r : m.read) r /= 178;
        m.program /= 178;
    }
    return m;
}

sim_time_type B47R_Latency_Model::Read_time(const Physical_Page_Address& a) const
{
    return Read_ns(temperature, a.PageID, erase_count(a));
}
sim_time_type B47R_Latency_Model::Program_time(const Physical_Page_Address& a) const
{
    return Program_ns(a.PageID, erase_count(a));
}
sim_time_type B47R_Latency_Model::Mean_read_time(const Physical_Page_Address& a) const
{
    return Means_at(erase_count(a)).read[a.PageID % 3];
}
sim_time_type B47R_Latency_Model::Mean_program_time(const Physical_Page_Address& a) const
{
    return Means_at(erase_count(a)).program;
}
}}
