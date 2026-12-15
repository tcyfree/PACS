#ifndef PLANE_SPACE_PRESSURE_H
#define PLANE_SPACE_PRESSURE_H

#include <cstdint>
#include "../sim/Sim_Defs.h"
#include "../utils/XMLWriter.h"

namespace SSD_Components
{
	// A ranking cost in ns, never part of the simulated queue or NAND service time.
	class Plane_Space_Pressure
	{
	public:
		void Configure(unsigned int safe, double weight, unsigned int trigger, sim_time_type mean)
		{
			safe_blocks = safe;
			gc_trigger = trigger;
			lambda = weight;
			mean_program = mean;
			penalty_per_block = static_cast<long double>(weight) * mean / safe;
		}

		bool Enabled() const { return safe_blocks != 0; }
		long double Estimate(unsigned int free_blocks) const
		{
			return free_blocks >= safe_blocks ? 0 : penalty_per_block * (safe_blocks - free_blocks);
		}
		long double Penalty(unsigned int free_blocks)
		{
			if (free_blocks < safe_blocks) ++under_threshold;
			return Estimate(free_blocks);
		}
		void Record_change() { ++changed; }

		void Report(Utils::XmlWriter& xml) const
		{
			xml.Write_attribute_string("Space_Safe_Blocks", std::to_string(safe_blocks));
			xml.Write_attribute_double("Space_Lambda", lambda);
			xml.Write_attribute_string("GC_Trigger_Blocks", std::to_string(gc_trigger));
			xml.Write_attribute_string("Space_Mean_Program_ns", std::to_string(mean_program));
			xml.Write_attribute_string("Under_Threshold_Candidates", std::to_string(under_threshold));
			xml.Write_attribute_string("Space_Changed_Selections", std::to_string(changed));
		}

	private:
		unsigned int safe_blocks = 0, gc_trigger = 0;
		double lambda = 0;
		sim_time_type mean_program = 0;
		long double penalty_per_block = 0;
		uint64_t under_threshold = 0, changed = 0;
	};
}

#endif
