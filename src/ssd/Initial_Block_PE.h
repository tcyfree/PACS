#ifndef INITIAL_BLOCK_PE_H
#define INITIAL_BLOCK_PE_H

#include <cstdint>
#include <random>
#include <vector>
#include "../utils/XMLWriter.h"

namespace SSD_Components
{
	class Initial_Block_PE
	{
	public:
		Initial_Block_PE(const std::vector<unsigned int>& starts, unsigned int limit, unsigned int seed);
		Initial_Block_PE(unsigned int cycles, unsigned int seed);
		unsigned int Draw();
		void Report(Utils::XmlWriter& writer) const;

	private:
		std::vector<unsigned int> starts;
		unsigned int limit;
		unsigned int seed;
		std::mt19937 generator;
		std::vector<uint64_t> counts;
		bool fixed = false;
		uint64_t fingerprint = 14695981039346656037ULL;
	};
}
#endif
