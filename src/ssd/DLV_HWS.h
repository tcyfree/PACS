#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>

namespace SSD_Components { namespace DLV_HWS {
	enum class Wait { Eligible, LPA, GC, WL, Space, Count };

	// Static wear leveling may coexist with a GC in the same plane.
	// Never authorize a write on the basis of the first erase alone.
	template<class Plane>
	Wait write_gate(const Plane& plane, bool stopped, bool gc_only, bool& overlaps_wl)
	{
		if (stopped) return Wait::Space;
		if (plane.Ongoing_erase_operations.empty()) return Wait::Eligible;
		for (auto id : plane.Ongoing_erase_operations)
			if (!plane.Blocks[id].Has_ongoing_wl) return Wait::GC;
		if (!gc_only) return Wait::WL;
		overlaps_wl = true;
		return Wait::Eligible;
	}

	// Cui et al., Sec. III-B. An idle request bypasses fast programming.
	inline std::vector<bool> initial_choices(std::size_t pages, bool all_idle)
	{
		return std::vector<bool>(pages, !all_idle);
	}

	inline double append(std::vector<double>& finish, std::size_t plane, double duration)
	{
		return finish[plane] += duration;
	}

	// Eq. (3) permits ties. Fig. 7 picks W4 before W1 at FT=3.
	// Prefer smaller writes on ties, preserving arrival order for equal sizes.
	inline bool prefer(double finish, std::size_t pages, double other, std::size_t other_pages)
	{
		return finish < other || (finish == other && pages < other_pages);
	}

	// Test each substitution against the request makespan. Re-evaluate the
	// physical frontiers because several pages can target the same plane.
	template<class Estimate>
	void release_slack(std::vector<bool>& fast, double& finish, Estimate estimate)
	{
		for (std::size_t i = 0; i < fast.size(); ++i) {
			if (!fast[i]) continue;
			auto trial = fast;
			trial[i] = false;
			const auto next = estimate(trial);
			if (next <= finish) {
				fast.swap(trial);
				finish = next;
			}
		}
	}
}}
