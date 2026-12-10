#include "Initial_Block_PE.h"

namespace SSD_Components
{
	Initial_Block_PE::Initial_Block_PE(const std::vector<unsigned int>& starts, unsigned int limit, unsigned int seed)
		: starts(starts), limit(limit), seed(seed), generator(seed), counts(starts.size(), 0)
	{
	}

	Initial_Block_PE::Initial_Block_PE(unsigned int cycles, unsigned int seed)
		: starts{cycles}, limit(cycles + 1), seed(seed), generator(seed), counts(1), fixed(true)
	{
	}

	unsigned int Initial_Block_PE::Draw()
	{
		const auto band = fixed ? 0 : std::uniform_int_distribution<unsigned int>(0, starts.size() - 1)(generator);
		const auto end = band + 1 == starts.size() ? limit : starts[band + 1];
		const uint32_t cycles = fixed ? starts.front() : std::uniform_int_distribution<unsigned int>(starts[band], end - 1)(generator);
		++counts[band];
		// FNV-1a over little-endian 32-bit counts in physical-address order.
		for (unsigned int shift = 0; shift < 32; shift += 8) {
			fingerprint ^= (cycles >> shift) & 0xff;
			fingerprint *= 1099511628211ULL;
		}
		return cycles;
	}

	void Initial_Block_PE::Report(Utils::XmlWriter& writer) const
	{
		writer.Write_open_tag("Initial_Block_PE");
		writer.Write_attribute_string("Seed", std::to_string(seed));
		writer.Write_attribute_string("Map_Fingerprint", std::to_string(fingerprint));
		if (fixed) writer.Write_attribute_string("Fixed_Cycles", std::to_string(starts.front()));
		for (std::size_t i = 0; i < starts.size(); ++i) {
			writer.Write_start_element_tag("Range");
			writer.Write_attribute_string_inline("First", std::to_string(starts[i]));
			writer.Write_attribute_string_inline("Last", std::to_string((i + 1 == starts.size() ? limit : starts[i + 1]) - 1));
			writer.Write_attribute_string_inline("Blocks", std::to_string(counts[i]));
			writer.Write_end_element_tag();
		}
		writer.Write_close_tag();
	}
}
