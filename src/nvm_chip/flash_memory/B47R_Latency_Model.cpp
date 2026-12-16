#include "B47R_Latency_Model.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace NVM { namespace FlashMemory {
namespace {
constexpr std::size_t wordline_count = 178;
constexpr std::size_t pages_per_wordline = 3;
constexpr std::size_t page_count = wordline_count * pages_per_wordline;
constexpr unsigned int pe_nodes[] = {300, 1000, 3000, 5000};
constexpr int64_t min_read_ns = 85 * SIM_TIME_TO_MICROSECONDS_COEFF;
constexpr int64_t max_read_ns = 1099 * SIM_TIME_TO_MICROSECONDS_COEFF;
using Anchors = std::array<int64_t, 4>;
const std::array<std::string, pages_per_wordline> page_types = {{"LP", "MP", "UP"}};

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
    const unsigned int e = std::max(pe_nodes[0], std::min(pe_nodes[3], erases));
    const unsigned int lower = e < pe_nodes[1] ? 0 : e < pe_nodes[2] ? 1 : 2;
    return {lower, int(e - pe_nodes[lower]), int(pe_nodes[lower + 1] - pe_nodes[lower])};
}

int64_t rounded(int64_t numerator, int64_t denominator)
{
    return (numerator + denominator / 2) / denominator;
}

int64_t clip_read(int64_t numerator, int64_t denominator = 1)
{
    return std::max(min_read_ns * denominator, std::min(max_read_ns * denominator, numerator));
}

template <std::size_t Columns, typename Read_Row>
void read_csv(const std::string& filename, const std::string& header, Read_Row read_row)
{
    std::ifstream input(filename);
    if (!input) throw std::invalid_argument("Cannot open PACS coefficients file " + filename);

    std::string line;
    std::getline(input, line);
    if (line.compare(0, 3, "\xef\xbb\xbf") == 0) line.erase(0, 3);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line != header) throw std::invalid_argument(filename + ": expected CSV header " + header);

    for (std::size_t line_number = 2; std::getline(input, line); ++line_number) {
        if (line.find_first_not_of(" \t\r") == std::string::npos) continue;
        try {
            std::istringstream row(line);
            std::array<std::string, Columns> cells;
            for (auto& cell : cells) {
                if (!std::getline(row, cell, ',')) throw std::invalid_argument("missing CSV field");
                const auto first = cell.find_first_not_of(" \t\r");
                if (first == std::string::npos) throw std::invalid_argument("empty CSV field");
                cell = cell.substr(first, cell.find_last_not_of(" \t\r") - first + 1);
            }
            if (!row.eof()) throw std::invalid_argument("extra CSV field");
            read_row(cells);
        } catch (const std::exception& error) {
            throw std::invalid_argument(filename + ":" + std::to_string(line_number) + ": " + error.what());
        }
    }
    if (input.bad()) throw std::runtime_error("Cannot read PACS coefficients file " + filename);
}

std::size_t wordline_id(const std::string& text)
{
    if (text.find_first_not_of("0123456789") != std::string::npos) throw std::invalid_argument("WL must be in 0..177");
    const auto wl = std::stoul(text);
    if (wl >= wordline_count) throw std::invalid_argument("WL must be in 0..177");
    return wl;
}

template <std::size_t N>
std::size_t index_of(const std::array<std::string, N>& keys, const std::string& key, const char* column)
{
    const auto position = std::find(keys.begin(), keys.end(), key);
    if (position == keys.end()) throw std::invalid_argument(std::string("unsupported ") + column + " value " + key);
    return position - keys.begin();
}

std::pair<Nand_Temperature, Nand_Temperature> temperature_pair(const std::string& condition)
{
    const auto separator = condition.find("_RT");
    if (condition.compare(0, 2, "PT") != 0 || separator == std::string::npos) {
        throw std::invalid_argument("PACS_EXACT_PE requires PT<temperature>_RT<temperature>");
    }
    return {Parse_nand_temperature(condition.substr(2, separator - 2)), Parse_nand_temperature(condition.substr(separator + 3))};
}

Anchors read_anchors(const std::string* coefficients)
{
    Anchors anchors;
    int64_t sum_ns = 0;
    // Leave headroom for summing four signed coefficients and weighting by the P/E interval.
    constexpr auto limit = std::numeric_limits<int64_t>::max() / (4 * (pe_nodes[3] - pe_nodes[2] + 1));
    for (std::size_t i = 0; i < anchors.size(); ++i) {
        std::size_t used;
        const long double ns = std::stold(coefficients[i], &used) * SIM_TIME_TO_MICROSECONDS_COEFF;
        if (used != coefficients[i].size() || !std::isfinite(ns) || std::abs(ns) > limit) {
            throw std::invalid_argument("invalid latency coefficient " + coefficients[i]);
        }
        // The CSV coefficients are given to whole nanoseconds (three decimals in microseconds).
        sum_ns += std::llround(ns);
        anchors[i] = sum_ns;
    }
    return anchors;
}
}

struct B47R_Latency_Model::Exact_Coefficients {
    using Read_At_Temperature = std::array<std::array<Anchors, wordline_count>, pages_per_wordline>;
    std::array<Anchors, wordline_count> program;
    std::array<std::array<Read_At_Temperature, nand_temperature_count>, nand_temperature_count> read;
    sim_time_type average_read, average_program;

    Exact_Coefficients(const std::string& read_file, const std::string& program_file)
    {
        std::array<bool, wordline_count> program_seen{};
        int64_t program_sum = 0;
        read_csv<5>(program_file, "WL,b0_us,b1_us,b2_us,b3_us", [&](const std::array<std::string, 5>& row) {
            const auto wl = wordline_id(row[0]);
            if (program_seen[wl]) throw std::invalid_argument("duplicate program WL " + row[0]);
            program[wl] = read_anchors(row.data() + 1);
            for (const auto ns : program[wl]) {
                if (ns <= 0) throw std::invalid_argument("program latency must be positive at every P/E node");
                program_sum += ns;
            }
            program_seen[wl] = true;
        });
        if (std::find(program_seen.begin(), program_seen.end(), false) != program_seen.end()) {
            throw std::invalid_argument(program_file + ": expected a program row for each WL in 0..177");
        }

        // Each measured P/E node and each row have equal weight in the PACS-Avg estimate.
        average_program = rounded(program_sum, program_seen.size() * program.front().size());

        std::array<bool, nand_temperature_count * nand_temperature_count * page_count> read_seen{};
        int64_t read_sum = 0;
        read_csv<8>(read_file, "PT_C,RT_C,Page,WL,a0_us,a1_us,a2_us,a3_us", [&](const std::array<std::string, 8>& row) {
            const auto pt = static_cast<std::size_t>(Parse_nand_temperature(row[0]));
            const auto rt = static_cast<std::size_t>(Parse_nand_temperature(row[1]));
            const auto page_type = index_of(page_types, row[2], "Page");
            const auto wl = wordline_id(row[3]);
            const auto key = ((pt * nand_temperature_count + rt) * pages_per_wordline + page_type) * wordline_count + wl;
            if (read_seen[key]) throw std::invalid_argument("duplicate read row for PT_C, RT_C, Page and WL");
            const auto anchors = read_anchors(row.data() + 4);
            for (const auto ns : anchors) read_sum += clip_read(ns);
            read[pt][rt][page_type][wl] = anchors;
            read_seen[key] = true;
        });
        if (std::find(read_seen.begin(), read_seen.end(), false) != read_seen.end()) {
            throw std::invalid_argument(read_file + ": expected a read row for each PT_C, RT_C, Page and WL combination");
        }
        average_read = rounded(read_sum, read_seen.size() * Anchors{}.size());
    }
};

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
    return rounded(clip_read(ns, divisor), divisor);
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
    : temperature(condition == "PT85_RT-25"), erase_count(std::move(count))
{
    if (condition != "PT85_RT-25" && condition != "PT-25_RT85")
        throw std::invalid_argument("B47R formula requires a calibrated temperature");
    Initialize_means();
}

B47R_Latency_Model::B47R_Latency_Model(const std::string& condition, Block_Latency_Profile::Erase_Count count,
    const std::string& read_coefficients_file, const std::string& program_coefficients_file)
    : B47R_Latency_Model(temperature_pair(condition), std::move(count), read_coefficients_file, program_coefficients_file)
{
}

B47R_Latency_Model::B47R_Latency_Model(Nand_Temperature initial_temperature, Block_Latency_Profile::Erase_Count count,
    const std::string& read_coefficients_file, const std::string& program_coefficients_file)
    : B47R_Latency_Model(std::make_pair(initial_temperature, initial_temperature), std::move(count), read_coefficients_file, program_coefficients_file)
{
}

B47R_Latency_Model::B47R_Latency_Model(std::pair<Nand_Temperature, Nand_Temperature> condition,
    Block_Latency_Profile::Erase_Count count, const std::string& read_coefficients_file, const std::string& program_coefficients_file)
    : exact_condition(condition), erase_count(std::move(count)),
      exact_coefficients(std::make_shared<Exact_Coefficients>(read_coefficients_file, program_coefficients_file))
{
    Initialize_means();
}

void B47R_Latency_Model::Initialize_means()
{
    if (!erase_count) throw std::invalid_argument("A P/E latency formula requires a block erase counter");
    for (unsigned int page = 0; page < page_count; ++page) {
        initial_read += Read_ns_at(page, pe_nodes[0], exact_condition.first, exact_condition.second);
    }
    for (unsigned int page = 0; page < page_count; page += pages_per_wordline) initial_program += Program_ns_at(page, pe_nodes[0]);
    initial_read /= page_count;
    initial_program /= wordline_count;
}

sim_time_type B47R_Latency_Model::Read_ns_at(unsigned int page, unsigned int erases, Nand_Temperature pt, Nand_Temperature rt) const
{
    if (!exact_coefficients) return Read_ns(temperature, page, erases);

    const auto& anchors = exact_coefficients->read[static_cast<std::size_t>(pt)][static_cast<std::size_t>(rt)]
        [page % pages_per_wordline][page / pages_per_wordline];
    const auto pe = interval(erases);
    // Completed segments contribute their full increments, represented by the lower anchor.
    const auto ns = pe.blend(anchors[pe.lower], anchors[pe.lower + 1]);
    return rounded(clip_read(ns, pe.width), pe.width);
}

sim_time_type B47R_Latency_Model::Program_ns_at(unsigned int page, unsigned int erases) const
{
    if (!exact_coefficients) return Program_ns(page, erases);

    const auto& anchors = exact_coefficients->program[page / pages_per_wordline];
    const auto pe = interval(erases);
    return rounded(pe.blend(anchors[pe.lower], anchors[pe.lower + 1]), pe.width);
}

sim_time_type B47R_Latency_Model::Average_read() const
{
    if (exact_coefficients) return exact_coefficients->average_read;

    int64_t sum = 0;
    for (const auto erases : pe_nodes) {
        for (unsigned int temp = 0; temp < 2; ++temp) {
            for (unsigned int page = 0; page < page_count; ++page) sum += Read_ns(temp, page, erases);
        }
    }
    return rounded(sum, 2 * 4 * page_count);
}

sim_time_type B47R_Latency_Model::Average_same_temperature_read() const
{
    if (!exact_coefficients) return Average_read();
    // A newly written page has PT = operating RT under fixed temperature.
    const auto rt = static_cast<std::size_t>(exact_condition.second);
    int64_t sum = 0;
    for (const auto& type : exact_coefficients->read[rt][rt]) {
        for (const auto& anchors : type) {
            for (const auto ns : anchors) sum += clip_read(ns);
        }
    }
    return rounded(sum, page_count * Anchors{}.size());
}

sim_time_type B47R_Latency_Model::Average_program() const
{
    if (exact_coefficients) return exact_coefficients->average_program;

    int64_t sum = 0;
    for (const auto erases : pe_nodes) {
        for (unsigned int page = 0; page < page_count; page += pages_per_wordline) sum += Program_ns(page, erases);
    }
    return rounded(sum, 4 * wordline_count);
}

sim_time_type B47R_Latency_Model::Read_time(const Physical_Page_Address& a) const
{
    return Read_time(a, exact_condition.first, exact_condition.second);
}

sim_time_type B47R_Latency_Model::Read_time(const Physical_Page_Address& a, Nand_Temperature pt, Nand_Temperature rt) const
{
    return Read_ns_at(a.PageID, erase_count(a), pt, rt);
}
sim_time_type B47R_Latency_Model::Program_time(const Physical_Page_Address& a) const
{
    return Program_ns_at(a.PageID, erase_count(a));
}

// Remove only the candidate WL effect, retaining the block's current P/E.
// Cache on demand, with the same endpoint clamping as Program_ns_at.
sim_time_type B47R_Latency_Model::Mean_program_at_wear(const Physical_Page_Address& a) const
{
    const auto pe = std::max(pe_nodes[0], std::min(pe_nodes[3], erase_count(a)));
    if (program_mean_by_wear.empty()) program_mean_by_wear.resize(pe_nodes[3] + 1);
    auto& mean = program_mean_by_wear[pe];
    if (!mean) {
        int64_t sum = 0;
        for (unsigned int page = 0; page < page_count; page += pages_per_wordline)
            sum += Program_ns_at(page, pe);
        mean = rounded(sum, wordline_count);
    }
    return mean;
}

std::vector<sim_time_type> B47R_Latency_Model::Wordline_program_times(unsigned int erases) const
{
    std::vector<sim_time_type> times(wordline_count);
    for (unsigned int wl = 0; wl < wordline_count; ++wl) {
        times[wl] = Program_ns_at(wl * pages_per_wordline, erases);
    }
    return times;
}
}}
