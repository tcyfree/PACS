// g++ -std=c++11 experiments/test_dlv_hws.cpp -o /tmp/test_dlv_hws && /tmp/test_dlv_hws
#include "../src/ssd/DLV_HWS.h"
#include <cassert>
#include <iostream>
#include <string>

static void test_write_gate()
{
	using namespace SSD_Components::DLV_HWS;
	struct Block { bool Has_ongoing_wl; };
	struct Plane {
		Block Blocks[3];
		std::vector<unsigned> Ongoing_erase_operations;
	};
	Plane plane{{{true}, {false}, {true}}, {}};
	for (bool gc_only : {false, true}) {
		bool overlap = false;
		plane.Ongoing_erase_operations.clear();
		assert(write_gate(plane, false, gc_only, overlap) == Wait::Eligible);
		assert(write_gate(plane, true, gc_only, overlap) == Wait::Space);
		for (const auto& ids : std::vector<std::vector<unsigned>>{{1}, {0, 1}, {1, 0}}) {
			plane.Ongoing_erase_operations = ids;
			assert(write_gate(plane, false, gc_only, overlap) == Wait::GC);
			assert(!overlap);
		}
		plane.Ongoing_erase_operations = {0, 2};
		assert(write_gate(plane, true, gc_only, overlap) == Wait::Space);
		assert(!overlap);
		assert(write_gate(plane, false, gc_only, overlap) == (gc_only ? Wait::Eligible : Wait::WL));
		assert(overlap == gc_only);
		// Retain overlap across pages, but reject the whole request on a later GC.
		plane.Ongoing_erase_operations.clear();
		assert(write_gate(plane, false, gc_only, overlap) == Wait::Eligible);
		assert(overlap == gc_only);
		plane.Ongoing_erase_operations = {1};
		assert(write_gate(plane, false, gc_only, overlap) == Wait::GC);
	}
}

int main()
{
	using namespace SSD_Components::DLV_HWS;
	test_write_gate();
	// Cui et al. Fig. 7: one plane per channel, no transfer delay.
	const std::vector<std::vector<unsigned>> requests{
		{1,2}, {2,3,0}, {2,3}, {0,1,2,3,0,1}, {3,0}, {0,1,2,3}};
	std::vector<double> idle{2,4,1,0};
	std::vector<unsigned> count{20,40,64,32};
	const unsigned order[] = {2,4,1,0,5,3};
	const double first[] = {5,3,2,6,3,5};
	const std::string speeds[] = {"FN","FF","NFF","FF","NFFN","FFNNFF"};
	std::vector<bool> done(requests.size());
	double total = 0;
	for (unsigned round = 0; round < requests.size(); ++round) {
		auto predict = [&](unsigned id, const std::vector<bool>& fast) {
			auto until = idle;
			double peak = 0;
			for (unsigned j = 0; j < fast.size(); ++j)
				peak = std::max(peak, append(until, requests[id][j], fast[j] ? 1 : 2));
			return peak;
		};
		unsigned best = requests.size();
		double finish = 0;
		std::vector<bool> flags;
		for (unsigned i = 0; i < requests.size(); ++i) {
			if (done[i]) continue;
			auto candidate = initial_choices(requests[i].size(), false);
			const auto ft = predict(i, candidate);
			if (!round) assert(ft == first[i]);
			if (best == requests.size() || prefer(ft, candidate.size(), finish, flags.size())) {
				best = i;
				finish = ft;
				flags = candidate;
			}
		}
		assert(best == order[round]);
		done[best] = true;
		release_slack(flags, finish, [&](const std::vector<bool>& f) { return predict(best, f); });
		std::string speed;
		for (unsigned j = 0; j < flags.size(); ++j) {
			const auto p = requests[best][j];
			count[p] -= flags[j];
			append(idle, p, flags[j] ? 1 : 2);
			speed += flags[j] ? 'F' : 'N';
		}
		assert(speed == speeds[round]);
		total += finish;
		std::cout << "W" << best << " " << speed << " FT=" << finish << '\n';
	}
	assert(total == 28);
	assert(count == std::vector<unsigned>({16,36,61,30}));
	assert(idle == std::vector<double>({8,8,8,8}));
	assert(initial_choices(6, true) == std::vector<bool>(6, false));
}
