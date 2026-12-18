#pragma once
#include <array>
#include <cstdint>
#include <deque>
#include <unordered_map>
#include "../sim/Sim_Defs.h"
#include "../utils/XMLWriter.h"

namespace SSD_Components {
class User_Request;

// Passive observer for the single-controller NVMe simulation. No events, no
// changes to SQE size or PCIe payload. Command IDs are scoped to a flow.
class DLV_Diagnostics {
public:
	static DLV_Diagnostics* current;
	~DLV_Diagnostics();
	enum Stage { Submit, Fetch, Enqueue, Dispatch, DeviceDone, HostDone, Count };
	void submit(uint16_t stream, uint16_t cid, bool write, sim_time_type now);
	void fetch(uint16_t stream, sim_time_type now);
	void mark(const User_Request& request, Stage stage, sim_time_type now);
	void finish(uint16_t stream, uint16_t cid, sim_time_type now);
	void report(Utils::XmlWriter& xml, sim_time_type now) const;

	enum Release { Active, Mapping, Erase, ReleaseCount };
	void release(Release kind, sim_time_type now);
	void rescan(sim_time_type now);
private:
	struct Command {
		bool write = false;
		Stage next = Submit;
		std::array<sim_time_type, Count> at{};
		void stamp(Stage stage, sim_time_type now);
	};
	struct Lag {
		uint64_t events = 0, pending = 0, delayed = 0;
		sim_time_type first = 0, last = 0, sum = 0, max = 0;
	};
	Lag lags[ReleaseCount];
	std::unordered_map<uint32_t, Command> commands;
	std::unordered_map<uint16_t, std::deque<uint32_t>> queues;
	uint64_t depth = 0, peak = 0, area = 0, all_wait = 0, writes = 0, response = 0;
	sim_time_type last = 0;
	uint64_t totals[Count] = {};
	void integrate(sim_time_type now);
};
}
